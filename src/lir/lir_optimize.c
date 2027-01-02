/* ir_optimize.c — IR optimization passes for the Iron compiler.
 *
 * Houses all IR transformation passes that run between lowering and C emission:
 *   Phase 0:  phi_eliminate           (phi -> alloca+store+load)
 *   Phase 0a: analyze_array_param_modes (PARAM-01/02 pointer-mode analysis)
 *   Phase 0b: optimize_array_repr     (ARR-01 stack vs heap array selection)
 *
 * Fixpoint loop (copy-prop -> const-fold -> DCE -> store-load-elim -> strength-reduction)
 *
 * Post-fixpoint:
 *   run_dead_alloca_elimination (PHI-01/PHI-02): removes allocas with no live loads
 *   run_scalar_copy_coalescing (P2b): aliases safe scalar loads to their C slot
 *   iron_lir_compute_inline_info (Phase 16)
 */

#include "hir/stdlib_origin.h"
#include "lir/lir_optimize.h"
#include "lir/shared_change.h"
#include "lir/print.h"
#include "lir/verify.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <assert.h>

/* ── Pass selection for differential testing ─────────────────────────────── */

/* IRON_LIR_SKIP=name,name,... leaves the named optimization passes out
 * (or `all` of them). For the differential fuzzer (tests/fuzz/cg_fuzz.py):
 * a program must print the same with any subset of the passes, so a pass
 * that changes behavior shows up as a difference. The structural passes
 * (phi elimination, array representation, generation check lowering) are
 * not optional. Names: inline copyprop constfold dce sle sr dae coalesce
 * rcpe gencheck bce emitinline. `keepmove` names the move of a kept copy
 * (src/lir/keep_move.c), which runs before these and is left out by the
 * same variable (read in src/cli/build.c). `taskpins` alone leaves out
 * iron_lir_pin_views_of_tasks, and `sharedcolumns` what
 * iron_lir_object_crosses_library says of an archive; the two are for
 * correct programs and optimize nothing, so `all` does not name them
 * (scripts/regen_protocol_kernels.py). `prelude` compiles an archive
 * without the library's prelude (src/cli/build.c), for the same script. */
bool iron_lir_skip_names(const char *name) {
    const char *env = getenv("IRON_LIR_SKIP");
    if (!env || !*env) return false;
    size_t n = strlen(name);
    for (const char *p = env; *p;) {
        const char *e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len == n && strncmp(p, name, n) == 0) return true;
        if (!e) break;
        p = e + 1;
    }
    return false;
}

static bool lir_pass_skipped(const char *name) {
    return iron_lir_skip_names(name) || iron_lir_skip_names("all");
}

/* ── Internal helpers ─────────────────────────────────────────────────────── */

/* Find a block within a function by ID */
static IronLIR_Block *find_block(IronLIR_Func *fn, IronLIR_BlockId id) {
    for (int i = 0; i < fn->block_count; i++) {
        if (fn->blocks[i]->id == id) return fn->blocks[i];
    }
    return NULL;
}

/* Find index of the terminator instruction in a block */
static int find_terminator_idx(IronLIR_Block *block) {
    for (int i = 0; i < block->instr_count; i++) {
        if (iron_lir_is_terminator(block->instrs[i]->kind)) return i;
    }
    return block->instr_count;  /* no terminator found — append at end */
}

/* Insert a pre-built instruction into a block before the terminator */
static void insert_store_before_terminator_instr(IronLIR_Block *block,
                                                   IronLIR_Instr *store) {
    int term_idx = find_terminator_idx(block);

    /* Shift all instructions from term_idx onward by one */
    arrput(block->instrs, NULL);  /* grow by 1 */
    block->instr_count++;
    for (int i = block->instr_count - 1; i > term_idx; i--) {
        block->instrs[i] = block->instrs[i - 1];
    }
    block->instrs[term_idx] = store;
}

/* Create an alloca instruction directly (without appending to any block).
 * This is used by phi_eliminate to create alloca instructions that will be
 * manually inserted into the entry block. */
static IronLIR_Instr *make_alloca_instr(IronLIR_Func *fn, Iron_Type *alloc_type,
                                        Iron_Span span) {
    IronLIR_Instr *instr = iron_lir_instr_new(fn);
    if (!instr) iron_oom_abort("lir_optimize.c:make_alloca_instr");
    memset(instr, 0, sizeof(*instr));
    instr->kind             = IRON_LIR_ALLOCA;
    instr->type             = alloc_type;  /* alloca result "type" for load */
    instr->span             = span;
    instr->alloca.alloc_type = alloc_type;
    instr->alloca.name_hint  = NULL;

    /* Assign a value ID */
    instr->id = fn->next_value_id++;
    while (arrlen(fn->value_table) <= (ptrdiff_t)instr->id) {
        arrput(fn->value_table, NULL);
    }
    fn->value_table[instr->id] = instr;
    return instr;
}

/* Create a store instruction directly (without appending to any block). */
static IronLIR_Instr *make_store_instr(IronLIR_Func *fn, IronLIR_ValueId ptr,
                                       IronLIR_ValueId value, Iron_Span span) {
    IronLIR_Instr *instr = iron_lir_instr_new(fn);
    if (!instr) iron_oom_abort("lir_optimize.c:make_store_instr");
    memset(instr, 0, sizeof(*instr));
    instr->kind        = IRON_LIR_STORE;
    instr->span        = span;
    instr->id          = IRON_LIR_VALUE_INVALID;
    instr->store.ptr   = ptr;
    instr->store.value = value;
    return instr;
}

/* ── Phi elimination pre-pass ─────────────────────────────────────────────── */

/* Phi elimination: walk all functions, replace phi nodes with alloca+store+load */
static void phi_eliminate(IronLIR_Module *module) {
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;

        /* Collect all phi nodes first to avoid modifying while iterating */
        IronLIR_Instr **phis = NULL;  /* stb_ds array of phi instrs */
        Iron_Span *phi_lines = NULL;  /* the span each phi's LOAD takes */

        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *block = fn->blocks[bi];
            /* The load that replaces a phi runs at the top of its block:
             * it takes the block's first statement's line, not the merged
             * variable's (a nested loop's pass showed the outer loop's
             * header under --debug). */
            Iron_Span first = {0};
            for (int ii = 0; ii < block->instr_count; ii++) {
                IronLIR_Instr *instr = block->instrs[ii];
                if (instr->kind != IRON_LIR_PHI && instr->kind != IRON_LIR_JUMP &&
                    instr->kind != IRON_LIR_BRANCH && instr->span.line > 0) {
                    first = instr->span;
                    break;
                }
            }
            for (int ii = 0; ii < block->instr_count; ii++) {
                IronLIR_Instr *instr = block->instrs[ii];
                if (instr->kind == IRON_LIR_PHI) {
                    arrput(phis, instr);
                    arrput(phi_lines, first);
                }
            }
        }

        /* Process each phi */
        for (int pi = 0; pi < (int)arrlen(phis); pi++) {
            IronLIR_Instr *phi = phis[pi];
            Iron_Span span = phi->span;

            /* 1. Create an alloca instruction (without appending to a block) */
            IronLIR_Instr *alloca_instr = make_alloca_instr(fn, phi->type, span);
            IronLIR_ValueId alloca_id = alloca_instr->id;

            /* Insert alloca at the top of the entry block */
            IronLIR_Block *entry = fn->blocks[0];
            arrput(entry->instrs, NULL);  /* grow by 1 */
            entry->instr_count++;
            for (int i = entry->instr_count - 1; i > 0; i--) {
                entry->instrs[i] = entry->instrs[i - 1];
            }
            entry->instrs[0] = alloca_instr;

            /* 2. In each predecessor block, insert store before terminator */
            for (int i = 0; i < phi->phi.count; i++) {
                IronLIR_BlockId pred_id = phi->phi.pred_blocks[i];
                IronLIR_ValueId val     = phi->phi.values[i];
                IronLIR_Block  *pred    = find_block(fn, pred_id);
                if (!pred) continue;

                IronLIR_Instr *store = make_store_instr(fn, alloca_id, val, span);
                insert_store_before_terminator_instr(pred, store);
            }

            /* 2b. Find the block containing this phi and ensure ALL its
             * predecessors have a store for the alloca.  Predecessors not
             * covered by the phi operands (e.g., elif branches with array
             * indexing that introduce intermediate ValueIds) get a default
             * store using the first phi value as a safe fallback. */
            {
                IronLIR_Block *phi_block = NULL;
                for (int bi = 0; bi < fn->block_count; bi++) {
                    IronLIR_Block *blk = fn->blocks[bi];
                    for (int ii = 0; ii < blk->instr_count; ii++) {
                        if (blk->instrs[ii] == phi) {
                            phi_block = blk;
                            break;
                        }
                    }
                    if (phi_block) break;
                }
                if (phi_block && phi->phi.count > 0) {
                    IronLIR_ValueId default_val = phi->phi.values[0];
                    for (int pi2 = 0; pi2 < (int)arrlen(phi_block->preds); pi2++) {
                        IronLIR_BlockId pred_id = phi_block->preds[pi2];
                        /* Check if this predecessor is already covered */
                        bool covered = false;
                        for (int k = 0; k < phi->phi.count; k++) {
                            if (phi->phi.pred_blocks[k] == pred_id) {
                                covered = true;
                                break;
                            }
                        }
                        if (!covered) {
                            IronLIR_Block *pred = find_block(fn, pred_id);
                            if (pred) {
                                IronLIR_Instr *store = make_store_instr(
                                    fn, alloca_id, default_val, span);
                                insert_store_before_terminator_instr(pred, store);
                            }
                        }
                    }
                }
            }

            /* 3. Replace phi with a LOAD from the alloca */
            /* PROT-03 rows 31 + 32 (AUDIT-01 M-severity): phi-to-load
             * in-place rewrite. The previous IRON_LIR_PHI payload at
             * phi->phi (24 bytes: two stb_ds pointers + count) is
             * overwritten with the IRON_LIR_LOAD payload at phi->load
             * (one ValueId). Both payloads share the same union slot in
             * struct IronLIR_Instr (src/lir/lir.h), so the rewrite is
             * structurally safe — the union grows to whichever variant
             * is largest, and load is strictly smaller than phi. The
             * _Static_assert below makes the union-fit invariant
             * grep-visible. If a future change adds a larger variant to
             * IronLIR_Instr's union AND shrinks phi to less than load,
             * this rewrite would silently overflow into adjacent fields
             * — the assert would still fire because it pins the
             * load-size <= phi-size relationship explicitly. */
            _Static_assert(sizeof(((IronLIR_Instr *)0)->load) <=
                           sizeof(((IronLIR_Instr *)0)->phi),
                           "phi-to-load in-place rewrite requires "
                           "sizeof(load) <= sizeof(phi)");
            /* The destructor dispatches on kind. Release PHI-owned arrays
             * before overwriting the union with LOAD's scalar payload. */
            arrfree(phi->phi.values);
            arrfree(phi->phi.pred_blocks);
            phi->kind     = IRON_LIR_LOAD;
            phi->load.ptr = alloca_id;
            phi->span = phi_lines[pi];   /* none (an if's merge): no line */
            /* phi->id and phi->type remain the same — the load produces the
             * same ValueId so all existing uses are automatically valid */
        }

        arrfree(phis);
        arrfree(phi_lines);
    }
}

/* ── Array parameter mode helpers (PARAM-01/PARAM-02) ────────────────────── */

/* Build a key for the array_param_modes map: "func_name\tparam_index" */
static const char *make_param_mode_key(const char *func_name, int param_index,
                                        Iron_Arena *arena) {
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", param_index);
    size_t fn_len = strlen(func_name);
    size_t idx_len = strlen(buf);
    size_t total = fn_len + 1 + idx_len + 1;
    char *key = (char *)iron_arena_alloc(arena, total, 1);
    if (!key) iron_oom_abort("lir_optimize.c:make_param_mode_key");
    memcpy(key, func_name, fn_len);
    key[fn_len] = '\t';
    memcpy(key + fn_len + 1, buf, idx_len + 1);
    return key;
}

/* Look up the ArrayParamMode for a given function + param index. */
ArrayParamMode iron_lir_get_array_param_mode(IronLIR_OptimizeInfo *info,
                                             const char *func_name,
                                             int param_index,
                                             Iron_Arena *arena) {
    const char *key = make_param_mode_key(func_name, param_index, arena);
    ptrdiff_t idx = shgeti(info->array_param_modes, key);
    if (idx >= 0) return (ArrayParamMode)info->array_param_modes[idx].value;
    return ARRAY_PARAM_LIST;
}

/* Find an IronLIR_Func in the module by IR name. */
static IronLIR_Func *find_ir_func(IronLIR_Module *module, const char *ir_name) {
    return iron_lir_module_find_func(module, ir_name);
}

/* A library archive is called by programs built later, from the signatures
 * in its stub alone: every function of it keeps the signature its
 * declaration gives it (#1616). */
static bool g_lock_ranks = false;

void iron_lir_set_lock_ranks(bool on) {
    g_lock_ranks = on;
}

bool iron_lir_lock_ranks(void) {
    return g_lock_ranks;
}

static bool g_archive_abi = false;

void iron_lir_set_archive_abi(bool on) {
    g_archive_abi = on;
}

bool iron_lir_archive_abi(void) {
    return g_archive_abi;
}

/* Whether a list of objects of `decl` can cross between a library and the
 * program that links it (#3117). A list of either layout is one type, so
 * neither build sees whether the other keeps some list of the object in
 * columns (`layout: soa`), and both must be ready for it. True of every
 * object of a library archive, and in a program of every object a library's
 * stub declares. An object of the standard library does not cross: a
 * library is built without it. (The kernels of the standard library are
 * archives that only the C of the runtime calls, with no list of objects:
 * `IRON_LIR_SKIP=sharedcolumns`.) */
bool iron_lir_object_crosses_library(const Iron_ObjectDecl *decl) {
    if (!decl) return false;
    if (g_archive_abi) return !iron_lir_skip_names("sharedcolumns");
    return iron_origin_is_library_stub(decl->span.filename);
}

/* Whether lists of the interface `decl` cross between a library and the
 * program that links it (#2546): every interface of a library archive,
 * and in a program every interface a library's stub declares. The two are
 * separate builds, and what one does with an element of such a list (it
 * assigns it, lends it by address, holds it for a round of a loop or for
 * an arm of a type match) says nothing about the other. Each build
 * therefore treats such an interface as if the other did all of it. */
bool iron_lir_iface_crosses_library(const Iron_InterfaceDecl *decl) {
    return decl && (g_archive_abi || iron_origin_is_library_stub(decl->span.filename));
}

/* Analyze all functions and determine which array parameters can be passed
 * as pointer+length instead of Iron_List_T.
 *
 * A parameter qualifies when it is ONLY used for:
 *   - GET_INDEX (read access)
 *   - SET_INDEX (write access, mutable ptr)
 *   - GET_FIELD .count (len() builtin)
 *   - STORE of param value into its own alloca (entry-block pattern)
 *
 * Disqualified when:
 *   - Loaded alias is stored into another alloca (var a = arr pattern)
 *   - Alias passed as CALL argument
 *   - Alias used in RETURN, SET_FIELD, CONSTRUCT, MAKE_CLOSURE, SLICE
 *   - Alloca is reassigned with a non-alias value */
static void analyze_array_param_modes(IronLIR_Module *module,
                                       IronLIR_OptimizeInfo *info,
                                       Iron_Arena *arena) {
    if (g_archive_abi) return;
    /* Iterate until convergence: if a callee's array param already has
     * pointer mode, passing an array to it shouldn't disqualify the caller.
     * First pass resolves leaf functions; subsequent passes propagate. */
    for (int iteration = 0; iteration < 8; iteration++) {
        bool changed = false;

        for (int fi = 0; fi < module->func_count; fi++) {
            IronLIR_Func *fn = module->funcs[fi];
            if (fn->is_extern || fn->block_count == 0) continue;
            /* main(args: [String]) is called by the generated C main with
             * the list itself (emit_c.c main wrapper), never by Iron code
             * that would pass a pointer and a length. */
            if (fn->name && strcmp(fn->name, "main") == 0) continue;
            /* Lifted functions are invoked through a closure, spawn, or
             * parallel-loop ABI whose function type still contains one
             * list value. Rewriting only the lifted C signature to
             * pointer+length makes indirect callers pass the wrong number
             * and shape of arguments (#848). */
            if (fn->name && strncmp(fn->name, "__", 2) == 0) continue;

            for (int pi = 0; pi < fn->param_count; pi++) {
                Iron_Type *pt = fn->params[pi].type;
                if (!pt || pt->kind != IRON_TYPE_ARRAY) continue;
                /* Bounded vectors [T; <=N] are flat Iron_BVec_T_N structs
                 * passed by value — they have no .items/.count members, so
                 * pointer+length mode would splat a nonexistent List ABI at
                 * call sites (and the struct already avoids the Iron_List
                 * indirection this analysis exists to bypass). Keep LIST. */
                if (pt->array.is_bounded) continue;
                /* var parameters use the mutable-reference ABI (T *): their
                 * signature slot is owned by the by-ref convention, never by
                 * pointer+length array mode. */
                if ((fn->param_is_var && fn->param_is_var[pi]) ||
                    (fn->param_is_lent && fn->param_is_lent[pi]) ||
                    (fn->param_lends_source && fn->param_lends_source[pi])) continue;

                /* Skip if already resolved */
                ArrayParamMode existing = iron_lir_get_array_param_mode(info, fn->name, pi, arena);
                if (existing != ARRAY_PARAM_LIST) continue;

                /* HIR pipeline: params are IDs 1..param_count, allocas are
                 * param_count+1..2*param_count (all params first, then allocas). */
                IronLIR_ValueId param_val_id = (IronLIR_ValueId)(pi + 1);
                IronLIR_ValueId alloca_id    = (IronLIR_ValueId)(fn->param_count + pi + 1);

                /* Build alias set: param_val and alloca, plus LOADs from alloca */
                struct { IronLIR_ValueId key; bool value; } *aliases = NULL;
                hmput(aliases, param_val_id, true);
                hmput(aliases, alloca_id, true);

                for (int bi = 0; bi < fn->block_count; bi++) {
                    IronLIR_Block *block = fn->blocks[bi];
                    for (int ii = 0; ii < block->instr_count; ii++) {
                        IronLIR_Instr *instr = block->instrs[ii];
                        if (instr->kind == IRON_LIR_LOAD) {
                            if (hmgeti(aliases, instr->load.ptr) >= 0) {
                                hmput(aliases, instr->id, true);
                            }
                        }
                    }
                }

                /* Scan for disqualifying uses */
                bool has_write = false;
                bool disqualified = false;

                for (int bi = 0; bi < fn->block_count && !disqualified; bi++) {
                    IronLIR_Block *block = fn->blocks[bi];
                    for (int ii = 0; ii < block->instr_count && !disqualified; ii++) {
                        IronLIR_Instr *instr = block->instrs[ii];

                        switch ((int)(instr->kind)) {
                        case IRON_LIR_GET_INDEX:
                            break;
                        case IRON_LIR_SET_INDEX:
                            if (hmgeti(aliases, instr->index.array) >= 0)
                                has_write = true;
                            break;
                        case IRON_LIR_GET_FIELD:
                            break;
                        case IRON_LIR_STORE:
                            if (hmgeti(aliases, instr->store.ptr) >= 0 &&
                                hmgeti(aliases, instr->store.value) < 0) {
                                disqualified = true;
                            }
                            if (hmgeti(aliases, instr->store.ptr) < 0 &&
                                hmgeti(aliases, instr->store.value) >= 0) {
                                disqualified = true;
                            }
                            break;
                        case IRON_LIR_CALL:
                            for (int ai = 0; ai < instr->call.arg_count; ai++) {
                                if (hmgeti(aliases, instr->call.args[ai]) < 0) continue;
                                /* Check if callee accepts pointer mode for this param */
                                const char *callee_name = NULL;
                                if (instr->call.func_decl && !instr->call.func_decl->is_extern)
                                    callee_name = instr->call.func_decl->name;
                                else if (!instr->call.func_decl) {
                                    IronLIR_ValueId fptr = instr->call.func_ptr;
                                    if (fptr != IRON_LIR_VALUE_INVALID &&
                                        fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                                        fn->value_table[fptr] != NULL &&
                                        fn->value_table[fptr]->kind == IRON_LIR_FUNC_REF)
                                        callee_name = fn->value_table[fptr]->func_ref.func_name;
                                }
                                if (callee_name) {
                                    /* Recursive call: same function, same param index.
                                     * The param will get the same mode we're computing. */
                                    if (strcmp(callee_name, fn->name) == 0 && ai == pi) {
                                        has_write = true; /* conservative: assume mutable */
                                        continue;
                                    }
                                    ArrayParamMode cpm = iron_lir_get_array_param_mode(info, callee_name, ai, arena);
                                    if (cpm == ARRAY_PARAM_CONST_PTR || cpm == ARRAY_PARAM_MUT_PTR) {
                                        /* Callee uses pointer mode — propagate write flag */
                                        if (cpm == ARRAY_PARAM_MUT_PTR) has_write = true;
                                        continue; /* not an escape */
                                    }
                                }
                                disqualified = true;
                            }
                            break;
                        case IRON_LIR_RETURN:
                            if (!instr->ret.is_void &&
                                hmgeti(aliases, instr->ret.value) >= 0)
                                disqualified = true;
                            break;
                        case IRON_LIR_SET_FIELD:
                            if (hmgeti(aliases, instr->field.value) >= 0)
                                disqualified = true;
                            break;
                        case IRON_LIR_CONSTRUCT:
                            for (int fj = 0; fj < instr->construct.field_count; fj++) {
                                if (hmgeti(aliases, instr->construct.field_vals[fj]) >= 0)
                                    disqualified = true;
                            }
                            break;
                        case IRON_LIR_MAKE_CLOSURE:
                            for (int ci = 0; ci < instr->make_closure.capture_count; ci++) {
                                if (hmgeti(aliases, instr->make_closure.captures[ci]) >= 0)
                                    disqualified = true;
                            }
                            break;
                        case IRON_LIR_SLICE:
                            if (hmgeti(aliases, instr->slice.array) >= 0)
                                disqualified = true;
                            break;
                        /* -Wswitch-enum opt-out: array-param-mode scanner
                         * only inspects opcodes that can write, alias, or
                         * escape an array; every other LIR opcode is a
                         * non-disqualifying no-op. */
                        default:
                            break;
                        }
                    }
                }

                hmfree(aliases);

                /* An interface array is an Iron_SplitList (one array per
                 * implementor): callers pass the list itself, so there is no
                 * element pointer to pass instead. */
                {
                    Iron_Type *ipt = fn->params[pi].type;
                    if (ipt && ipt->kind == IRON_TYPE_ARRAY && ipt->array.elem &&
                        ipt->array.elem->kind == IRON_TYPE_INTERFACE)
                        disqualified = true;
                }
                if (!disqualified) {
                    ArrayParamMode mode = has_write
                        ? ARRAY_PARAM_MUT_PTR : ARRAY_PARAM_CONST_PTR;
                    const char *key = make_param_mode_key(fn->name, pi, arena);
                    shput(info->array_param_modes, key, (int)mode);
                    changed = true;
                }
            }
        }

        if (!changed) break;
    }
}

/* ── Module-global slot helper (2026-07 remediation) ─────────────────────── */

/* True when vid is a per-function GLOBAL SLOT alloca (alloca.global_name set
 * by hir_to_lir): a pointer alias to the file-scope static backing a module
 * global. Passes must treat it as opaque, externally-visible memory:
 *   - copy-propagation / store→load forwarding: a CALL may write the global
 *     (any function can), so loads must stay real loads;
 *   - dead-alloca elimination: a STORE through the slot IS the global write
 *     and must survive even with no load in this function;
 *   - stack-array repr: an array literal stored into a global must keep the
 *     heap List representation (the static outlives every frame). */
static bool lir_vid_is_global_slot(IronLIR_Func *fn, IronLIR_ValueId vid) {
    if (!fn || vid == IRON_LIR_VALUE_INVALID) return false;
    if ((ptrdiff_t)vid >= arrlen(fn->value_table)) return false;
    IronLIR_Instr *in = fn->value_table[vid];
    /* An over-aligned local (`//iron:align=N`) is storage with a stated
     * address property: keep it, and every access to it, real. */
    return in && in->kind == IRON_LIR_ALLOCA &&
           (in->alloca.global_name || in->alloca.reference_param || in->alloca.align != 0);
}

/* Returns true if the alloca with the given ID is a capture-alias alloca in fn.
 * Capture alias allocas represent fields of the env struct and must NOT be
 * forwarded by copy-propagation or store-load-elimination — they are effectively
 * aliased across multiple invocations through the env pointer. */
static bool alloca_is_capture_alias(IronLIR_Func *fn, IronLIR_ValueId alloca_id) {
    if (alloca_id == IRON_LIR_VALUE_INVALID ||
        (ptrdiff_t)alloca_id >= arrlen(fn->value_table)) return false;
    return iron_lir_slot_capture(fn, fn->value_table[alloca_id]) != NULL;
}

/* Whether `slot` is an ALLOCA that is another name for storage outside this
 * function's own variables: a global, the place a `var` parameter is, or a
 * variable a closure shares. Code that does not name the slot can write it. */
static bool lir_slot_is_shared(IronLIR_Func *fn, IronLIR_ValueId slot) {
    if (!fn || slot == IRON_LIR_VALUE_INVALID || (ptrdiff_t)slot >= arrlen(fn->value_table)) return false;
    const IronLIR_Instr *in = fn->value_table[slot];
    return in && in->kind == IRON_LIR_ALLOCA &&
           (in->alloca.global_name || in->alloca.reference_param || alloca_is_capture_alias(fn, slot));
}

/* ── Stack-array optimization pre-pass (ARR-01) ─────────────────────────── */

/* Element types a fill() result may keep in a stack array: values with no
 * ownership (no release, drop or clone on copy). */
static bool fill_elem_is_scalar(const Iron_Type *t) {
    if (!t) return false;
    if (t->kind == IRON_TYPE_ENUM)
        return t->enu.decl && !t->enu.decl->has_payloads;
    return iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL;
}

/* True when the count of a `__builtin_fill(count, value)` call is a constant
 * from 1 to IRON_FILL_STACK_MAX_COUNT: the only fills that are emitted as a
 * C array of fixed size. Any other count is checked when the program runs
 * (#1919). */
bool iron_lir_fill_count_fits_stack(const IronLIR_Func *fn, const IronLIR_Instr *fill) {
    if (!fn || !fill || fill->kind != IRON_LIR_CALL || fill->call.arg_count != 2) return false;
    IronLIR_ValueId cid = fill->call.args[0];
    if (cid == IRON_LIR_VALUE_INVALID || cid >= (IronLIR_ValueId)arrlen(fn->value_table))
        return false;
    const IronLIR_Instr *c = fn->value_table[cid];
    return c && c->kind == IRON_LIR_CONST_INT && c->const_int.value > 0 &&
           c->const_int.value <= IRON_FILL_STACK_MAX_COUNT;
}

/* The origin is local to this function. Keep the decision on the
 * instruction, including when inlining copies it into another function. */
static void revoke_stack_array(IronLIR_Func *fn, IronLIR_ValueId id) {
    if (id >= (IronLIR_ValueId)arrlen(fn->value_table)) return;
    IronLIR_Instr *origin = fn->value_table[id];
    if (!origin) return;
    if (origin->kind == IRON_LIR_ARRAY_LIT)
        origin->array_lit.use_stack_repr = false;
    else if (origin->kind == IRON_LIR_CALL)
        origin->call.fill_requires_heap = true;
}

/* Mark ARRAY_LIT instructions with known element counts <= 256 as
 * stack-array eligible.  This runs after phi elimination so the IR is stable. */
static void optimize_array_repr(IronLIR_Module *module, IronLIR_OptimizeInfo *info) {
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;

        /* Pass 1: Mark array literals as stack-eligible */
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *block = fn->blocks[bi];
            for (int ii = 0; ii < block->instr_count; ii++) {
                IronLIR_Instr *instr = block->instrs[ii];
                if (instr->kind == IRON_LIR_ARRAY_LIT) {
                    /* Interface-element arrays are split collections with
                     * their own representation (Iron_SplitList_<Iface>).
                     * Marking them stack arrays declared the binding as
                     * `Iface *` + `_len` and, once loads were not forwarded
                     * (--no-optimize), the generated C mixed both forms. */
                    bool is_split =
                        instr->array_lit.elem_type &&
                        instr->array_lit.elem_type->kind == IRON_TYPE_INTERFACE;
                    /* A bounded vector (and a fixed-size array, which
                     * shares its representation) is an inline value struct
                     * built by the emitter's own literal arm. */
                    bool is_bvec = instr->type &&
                                   instr->type->kind == IRON_TYPE_ARRAY &&
                                   instr->type->array.is_bounded;
                    /* A stack array has no cleanup, so elements that must
                     * be released or dropped stay in a List. */
                    if (!is_split && !is_bvec && !instr->array_lit.elems_need_cleanup &&
                        !(instr->type && instr->type->kind == IRON_TYPE_ARRAY && instr->type->array.storage_align) &&
                        instr->array_lit.element_count > 0 &&
                        instr->array_lit.element_count <= 256) {
                        instr->array_lit.use_stack_repr = true;
                    }
                }
            }
        }

        /* Pass 2: Check if any stack array escapes the function via RETURN.
         * If an array value (directly or through alloca/load chain) reaches a
         * RETURN instruction, revoke its stack eligibility since the stack
         * memory would be invalid after the function returns.
         *
         * We build a set of stack-array ValueIds and alloca ValueIds that
         * hold stack arrays, then check if any RETURN references them. */
        /* For simplicity, we track: STORE(alloca, stack_array) -> alloca is "tainted".
         * LOAD(alloca) -> loaded value is "tainted".
         * RETURN(tainted_value) -> revoke the original array_lit. */
        struct { IronLIR_ValueId key; IronLIR_ValueId value; } *sa_map = NULL;
        /* Mark all stack array lits and ALL fill() calls (constant or dynamic count) */
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *block = fn->blocks[bi];
            for (int ii = 0; ii < block->instr_count; ii++) {
                IronLIR_Instr *instr = block->instrs[ii];
                if (instr->kind == IRON_LIR_ARRAY_LIT && instr->array_lit.use_stack_repr) {
                    hmput(sa_map, instr->id, instr->id);
                }
                /* __builtin_fill — all calls (constant or dynamic count) */
                if (instr->kind == IRON_LIR_CALL && instr->call.arg_count == 2 &&
                    instr->type && instr->type->kind == IRON_TYPE_ARRAY) {
                    IronLIR_ValueId fptr = instr->call.func_ptr;
                    if (fptr != IRON_LIR_VALUE_INVALID &&
                        fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                        fn->value_table[fptr] != NULL &&
                        fn->value_table[fptr]->kind == IRON_LIR_FUNC_REF &&
                        strcmp(fn->value_table[fptr]->func_ref.func_name,
                               "__builtin_fill") == 0) {
                        hmput(sa_map, instr->id, instr->id);
                        /* A stack array has no cleanup and no per-element
                         * copy: only plain scalar elements may live in one
                         * (a fill of lists, strings or handles shared one
                         * buffer between every element). */
                        if (!fill_elem_is_scalar(instr->type->array.elem))
                            instr->call.fill_requires_heap = true;
                    }
                }
            }
        }
        /* A slot written more than once (`var a = [1, 2]` then `a = [9]`)
         * holds whichever list the path stored last; the slot's C type must
         * be one representation, so every stack array stored into such a
         * slot reverts to a list. (Only the last store's array used to be
         * revoked by the return check below, leaving `int64_t *` and
         * Iron_List values mixed in one variable.) */
        {
            struct { IronLIR_ValueId key; int value; } *store_count = NULL;
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *block = fn->blocks[bi];
                for (int ii = 0; ii < block->instr_count; ii++) {
                    IronLIR_Instr *instr = block->instrs[ii];
                    if (instr->kind != IRON_LIR_STORE) continue;
                    ptrdiff_t ci = hmgeti(store_count, instr->store.ptr);
                    hmput(store_count, instr->store.ptr, ci >= 0 ? store_count[ci].value + 1 : 1);
                }
            }
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *block = fn->blocks[bi];
                for (int ii = 0; ii < block->instr_count; ii++) {
                    IronLIR_Instr *instr = block->instrs[ii];
                    if (instr->kind != IRON_LIR_STORE) continue;
                    ptrdiff_t ci = hmgeti(store_count, instr->store.ptr);
                    if (ci < 0 || store_count[ci].value < 2) continue;
                    ptrdiff_t vi = hmgeti(sa_map, instr->store.value);
                    if (vi < 0) continue;
                    IronLIR_ValueId orig = sa_map[vi].value;
                    /* Fixed-size arrays are values in every representation. */
                    if (orig < (IronLIR_ValueId)arrlen(fn->value_table) &&
                        fn->value_table[orig] && fn->value_table[orig]->type &&
                        fn->value_table[orig]->type->kind == IRON_TYPE_ARRAY &&
                        fn->value_table[orig]->type->array.size >= 0)
                        continue;
                    revoke_stack_array(fn, orig);
                    hmdel(sa_map, instr->store.value);
                }
            }
            hmfree(store_count);
        }
        /* Propagate through store/load */
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *block = fn->blocks[bi];
            for (int ii = 0; ii < block->instr_count; ii++) {
                IronLIR_Instr *instr = block->instrs[ii];
                if (instr->kind == IRON_LIR_STORE) {
                    ptrdiff_t vi = hmgeti(sa_map, instr->store.value);
                    /* A global, by-reference parameter or capture can outlive
                     * this frame. Store a full list in its existing slot. */
                    if (vi >= 0 && (lir_vid_is_global_slot(fn, instr->store.ptr) ||
                                    alloca_is_capture_alias(fn, instr->store.ptr))) {
                        IronLIR_ValueId orig = sa_map[vi].value;
                        revoke_stack_array(fn, orig);
                        hmdel(sa_map, instr->store.value);
                        continue;
                    }
                    if (vi >= 0) {
                        hmput(sa_map, instr->store.ptr, sa_map[vi].value);
                    } else {
                        /* If the alloca already holds a stack array but is now
                         * receiving a non-stack value (e.g. a function call
                         * return), revoke the original fill/array_lit to avoid
                         * type mismatch (int64_t* vs Iron_List_T). */
                        ptrdiff_t pi = hmgeti(sa_map, instr->store.ptr);
                        if (pi >= 0) {
                            IronLIR_ValueId orig = sa_map[pi].value;
                            revoke_stack_array(fn, orig);
                            hmdel(sa_map, instr->store.ptr);
                        }
                    }
                } else if (instr->kind == IRON_LIR_LOAD) {
                    ptrdiff_t vi = hmgeti(sa_map, instr->load.ptr);
                    if (vi >= 0) hmput(sa_map, instr->id, sa_map[vi].value);
                }
            }
        }
        /* Check returns and function call arguments for escapes */
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *block = fn->blocks[bi];
            for (int ii = 0; ii < block->instr_count; ii++) {
                IronLIR_Instr *instr = block->instrs[ii];
                if (instr->kind == IRON_LIR_RETURN && !instr->ret.is_void) {
                    ptrdiff_t vi = hmgeti(sa_map, instr->ret.value);
                    if (vi >= 0) {
                        IronLIR_ValueId orig = sa_map[vi].value;
                        revoke_stack_array(fn, orig);
                    }
                }
                /* Check if stack array is passed as argument to a function call.
                 * If the callee param uses pointer mode (PARAM-01/02), the stack
                 * array can be passed directly. Otherwise revoke stack repr. */
                if (instr->kind == IRON_LIR_CALL) {
                    /* Resolve callee IR name for pointer-mode check */
                    const char *call_ir_name = NULL;
                    if (instr->call.func_decl && !instr->call.func_decl->is_extern) {
                        call_ir_name = instr->call.func_decl->name;
                    } else if (!instr->call.func_decl) {
                        IronLIR_ValueId fptr = instr->call.func_ptr;
                        if (fptr != IRON_LIR_VALUE_INVALID &&
                            fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                            fn->value_table[fptr] != NULL &&
                            fn->value_table[fptr]->kind == IRON_LIR_FUNC_REF) {
                            const char *rn = fn->value_table[fptr]->func_ref.func_name;
                            IronLIR_Func *cf = find_ir_func(module, rn);
                            if (cf && !cf->is_extern) call_ir_name = rn;
                        }
                    }
                    /* Lifecycle glue ($drop / $copy) runs in place; a stack
                     * array's $drop emits nothing. */
                    bool is_glue = false;
                    if (!instr->call.func_decl) {
                        IronLIR_ValueId gp = instr->call.func_ptr;
                        if (gp != IRON_LIR_VALUE_INVALID &&
                            gp < (IronLIR_ValueId)arrlen(fn->value_table) &&
                            fn->value_table[gp] &&
                            fn->value_table[gp]->kind == IRON_LIR_FUNC_REF &&
                            fn->value_table[gp]->func_ref.func_name &&
                            fn->value_table[gp]->func_ref.func_name[0] == '$')
                            is_glue = true;
                    }
                    for (int ai = 0; !is_glue && ai < instr->call.arg_count; ai++) {
                        ptrdiff_t vi = hmgeti(sa_map, instr->call.args[ai]);
                        if (vi >= 0) {
                            /* Check if callee accepts pointer mode for this param */
                            /* Note: arena not available here; use module->arena if needed.
                             * For find_ir_func lookup we only need the module. */
                            ArrayParamMode cpmode = ARRAY_PARAM_LIST;
                            if (call_ir_name && module->arena)
                                cpmode = iron_lir_get_array_param_mode(info, call_ir_name, ai, module->arena);
                            if (cpmode == ARRAY_PARAM_CONST_PTR ||
                                cpmode == ARRAY_PARAM_MUT_PTR)
                                continue; /* callee accepts pointer+len */
                            IronLIR_ValueId orig = sa_map[vi].value;
                            revoke_stack_array(fn, orig);
                        }
                    }
                }
                /* A list wrapped into an optional (`return [1, 2]` from a
                 * function returning [Int]?) is an Iron_List inside the
                 * optional: never a stack array (the C stored the array's
                 * address as the list's items with count 0, and returned
                 * stack memory). */
                if (instr->kind == IRON_LIR_CAST) {
                    ptrdiff_t vi = hmgeti(sa_map, instr->cast.value);
                    if (vi >= 0) {
                        IronLIR_ValueId orig = sa_map[vi].value;
                        revoke_stack_array(fn, orig);
                    }
                }
                /* A literal that is an element of another list literal is
                 * owned by that list (lists of lists, #176): never a stack
                 * array. */
                if (instr->kind == IRON_LIR_ARRAY_LIT) {
                    for (int ei = 0; ei < instr->array_lit.element_count; ei++) {
                        ptrdiff_t vi = hmgeti(sa_map, instr->array_lit.elements[ei]);
                        if (vi < 0) continue;
                        IronLIR_ValueId orig = sa_map[vi].value;
                        revoke_stack_array(fn, orig);
                    }
                }
                /* Check if stack array is used in SET_FIELD (stored into object) */
                if (instr->kind == IRON_LIR_SET_FIELD) {
                    ptrdiff_t vi = hmgeti(sa_map, instr->field.value);
                    if (vi >= 0) {
                        IronLIR_ValueId orig = sa_map[vi].value;
                        revoke_stack_array(fn, orig);
                    }
                }
                /* A list stored into a list element, through a pointer or
                 * into a heap, rc or arena box is owned there (#1241:
                 * `xs[i] = [..]` on a list of lists assigned a C array to an
                 * Iron_List element). */
                {
                    IronLIR_ValueId stored = IRON_LIR_VALUE_INVALID;
                    if (instr->kind == IRON_LIR_SET_INDEX) stored = instr->index.value;
                    else if (instr->kind == IRON_LIR_PTR_STORE) stored = instr->ptr_store.value;
                    else if (instr->kind == IRON_LIR_HEAP_ALLOC) stored = instr->heap_alloc.inner_val;
                    else if (instr->kind == IRON_LIR_RC_ALLOC) stored = instr->rc_alloc.inner_val;
                    else if (instr->kind == IRON_LIR_ARENA_ALLOC) stored = instr->arena_alloc.inner_val;
                    ptrdiff_t vi = stored != IRON_LIR_VALUE_INVALID ? hmgeti(sa_map, stored) : -1;
                    if (vi >= 0) {
                        IronLIR_ValueId orig = sa_map[vi].value;
                        revoke_stack_array(fn, orig);
                    }
                }
                /* Check if stack array is used as field in CONSTRUCT (stored into struct) */
                if (instr->kind == IRON_LIR_CONSTRUCT) {
                    for (int fi2 = 0; fi2 < instr->construct.field_count; fi2++) {
                        ptrdiff_t vi = hmgeti(sa_map, instr->construct.field_vals[fi2]);
                        if (vi >= 0) {
                            IronLIR_ValueId orig = sa_map[vi].value;
                            revoke_stack_array(fn, orig);
                        }
                    }
                }
                /* A stack array captured by a closure, spawn or parallel-for
                 * body is stored in the task environment as a list: revoke
                 * the stack representation (parallel-for captures used to
                 * keep it, so the env received an `int64_t **` where it
                 * expected an Iron_List_* and the body indexed an empty
                 * list). */
                {
                    IronLIR_ValueId *caps = NULL;
                    int ncap = 0;
                    if (instr->kind == IRON_LIR_MAKE_CLOSURE) {
                        caps = instr->make_closure.captures;
                        ncap = instr->make_closure.capture_count;
                    } else if (instr->kind == IRON_LIR_SPAWN) {
                        caps = instr->spawn.captures;
                        ncap = instr->spawn.capture_count;
                    } else if (instr->kind == IRON_LIR_PARALLEL_FOR) {
                        caps = instr->parallel_for.captures;
                        ncap = instr->parallel_for.capture_count;
                    }
                    for (int ci = 0; ci < ncap; ci++) {
                        ptrdiff_t vi = hmgeti(sa_map, caps[ci]);
                        if (vi < 0) continue;
                        IronLIR_ValueId orig = sa_map[vi].value;
                        revoke_stack_array(fn, orig);
                    }
                }
                /* Check if stack array is used in INTERP_STRING */
                if (instr->kind == IRON_LIR_INTERP_STRING) {
                    for (int pi = 0; pi < instr->interp_string.part_count; pi++) {
                        ptrdiff_t vi = hmgeti(sa_map, instr->interp_string.parts[pi]);
                        if (vi >= 0) {
                            IronLIR_ValueId orig = sa_map[vi].value;
                            revoke_stack_array(fn, orig);
                        }
                    }
                }
            }
        }
        hmfree(sa_map);
    }
}

/* ── New optimization passes (Plan 02) ───────────────────────────────────── */

/* Named type for the value-replacement hashmap (used by copy propagation). */
typedef struct { IronLIR_ValueId key; IronLIR_ValueId value; } ValueReplEntry;

/* Named type for the block-ID remap hashmap (used by function inlining). */
typedef struct { IronLIR_BlockId key; IronLIR_BlockId value; } BlockIdRemap;

/* Named type for the per-alloca store-count info hashmap. */
typedef struct { int count; IronLIR_ValueId val; } StoreInfoVal;
typedef struct { IronLIR_ValueId key; StoreInfoVal value; } StoreInfoEntry;

/* Apply replacement map to all ValueId operands of instr.
 * Returns true if any operand was changed. */
static bool apply_replacements(IronLIR_Instr *instr, ValueReplEntry *repl_map) {
    bool changed = false;

#define REPL(field) do { \
    if ((field) != IRON_LIR_VALUE_INVALID) { \
        ptrdiff_t _idx = hmgeti(repl_map, (field)); \
        if (_idx >= 0) { (field) = repl_map[_idx].value; changed = true; } \
    } \
} while (0)

    switch ((int)(instr->kind)) {
    case IRON_LIR_CONST_INT: case IRON_LIR_CONST_FLOAT:
    case IRON_LIR_CONST_BOOL: case IRON_LIR_CONST_STRING:
    case IRON_LIR_CONST_NULL: case IRON_LIR_FUNC_REF:
        break; /* no operands */

    case IRON_LIR_ADD: case IRON_LIR_SUB: case IRON_LIR_MUL:
    case IRON_LIR_DIV: case IRON_LIR_MOD:
    case IRON_LIR_EQ: case IRON_LIR_NEQ: case IRON_LIR_LT:
    case IRON_LIR_LTE: case IRON_LIR_GT: case IRON_LIR_GTE:
    case IRON_LIR_AND: case IRON_LIR_OR:
    case IRON_LIR_SHL: case IRON_LIR_SHR:
    case IRON_LIR_BAND: case IRON_LIR_BOR: case IRON_LIR_BXOR:
        REPL(instr->binop.left);
        REPL(instr->binop.right);
        break;

    case IRON_LIR_NEG: case IRON_LIR_NOT: case IRON_LIR_BNOT:
        REPL(instr->unop.operand);
        break;

    case IRON_LIR_ALLOCA:
        break; /* no value operands */

    case IRON_LIR_LOAD:
        REPL(instr->load.ptr);
        break;

    case IRON_LIR_STORE:
        REPL(instr->store.ptr);
        REPL(instr->store.value);
        break;

    case IRON_LIR_GET_FIELD:
        REPL(instr->field.object);
        break;

    case IRON_LIR_SET_FIELD:
        REPL(instr->field.object);
        REPL(instr->field.value);
        break;

    case IRON_LIR_GET_INDEX:
        REPL(instr->index.array);
        REPL(instr->index.index);
        REPL(instr->index.bounds_ok);
        REPL(instr->index.gone);
        break;

    case IRON_LIR_SET_INDEX:
        REPL(instr->index.array);
        REPL(instr->index.index);
        REPL(instr->index.bounds_ok);
        REPL(instr->index.value);
        break;

    case IRON_LIR_CALL:
        if (instr->call.func_decl == NULL) {
            REPL(instr->call.func_ptr);
        }
        for (int i = 0; i < instr->call.arg_count; i++)
            REPL(instr->call.args[i]);
        break;

    case IRON_LIR_CAST:
        REPL(instr->cast.value);
        break;

    case IRON_LIR_HEAP_ALLOC:
        REPL(instr->heap_alloc.inner_val);
        break;

    case IRON_LIR_RC_ALLOC:
        REPL(instr->rc_alloc.inner_val);
        break;

    /* Phase 28 ARENA-03/04 (Plan 28-04): arena opcode operand replacement. */
    case IRON_LIR_ARENA_ALLOC:
        REPL(instr->arena_alloc.inner_val);
        if (instr->arena_alloc.arena_val != IRON_LIR_VALUE_INVALID)
            REPL(instr->arena_alloc.arena_val);
        break;

    case IRON_LIR_ARENA_PUSH:
        REPL(instr->arena_push.arena_val);
        break;

    case IRON_LIR_FREE:
        REPL(instr->free_instr.value);
        break;

    case IRON_LIR_CONSTRUCT:
        for (int i = 0; i < instr->construct.field_count; i++)
            REPL(instr->construct.field_vals[i]);
        break;

    case IRON_LIR_ARRAY_LIT:
        for (int i = 0; i < instr->array_lit.element_count; i++)
            REPL(instr->array_lit.elements[i]);
        break;

    case IRON_LIR_SLICE:
        REPL(instr->slice.array);
        REPL(instr->slice.start);
        REPL(instr->slice.end);
        break;

    case IRON_LIR_IS_NULL: case IRON_LIR_IS_NOT_NULL:
        REPL(instr->null_check.value);
        break;

    case IRON_LIR_INTERP_STRING:
        for (int i = 0; i < instr->interp_string.part_count; i++)
            REPL(instr->interp_string.parts[i]);
        break;

    case IRON_LIR_MAKE_CLOSURE:
        for (int i = 0; i < instr->make_closure.capture_count; i++)
            REPL(instr->make_closure.captures[i]);
        break;

    case IRON_LIR_SPAWN:
        REPL(instr->spawn.pool_val);
        for (int i = 0; i < instr->spawn.capture_count; i++)
            REPL(instr->spawn.captures[i]);
        break;

    case IRON_LIR_PARALLEL_FOR:
        REPL(instr->parallel_for.range_val);
        REPL(instr->parallel_for.pool_val);
        for (int i = 0; i < instr->parallel_for.capture_count; i++)
            REPL(instr->parallel_for.captures[i]);
        break;

    case IRON_LIR_AWAIT:
        REPL(instr->await.handle);
        break;

    case IRON_LIR_BRANCH:
        REPL(instr->branch.cond);
        break;

    case IRON_LIR_SWITCH:
        REPL(instr->sw.subject);
        break;

    case IRON_LIR_RETURN:
        if (!instr->ret.is_void)
            REPL(instr->ret.value);
        break;

    case IRON_LIR_JUMP:
        break; /* no value operands */

    case IRON_LIR_PHI:
        for (int i = 0; i < instr->phi.count; i++)
            REPL(instr->phi.values[i]);
        break;

    case IRON_LIR_POISON:
        break; /* no operands */

    /* NB: rc/weak/ptr/gencheck operand REWRITING is intentionally NOT done
     * here. Those arms exist in iron_lir_operands (DCE liveness — marking
     * an operand live is always safe) but adding them to this copy-prop
     * rewriter regressed convergence: rewriting an ADDR_OF/PTR/rc operand
     * mid-fixpoint perturbed the store-load-elim escape analysis enough to
     * blow past the iteration budget and exhaust memory on ordinary
     * method-call code. The DCE liveness fix alone resolves the weak-rc
     * codegen bug; operand rewriting for these opcodes is a separate,
     * riskier change deferred out of this PR. */

    /* -Wswitch-enum opt-out: operand-replacement walker handles every opcode
     * that carries a value operand; opcodes with no value operands (sentinel
     * / never-reachable kinds) short-circuit through this arm. */
    default:
        break;
    }

#undef REPL
    return changed;
}

static bool instr_uses_value(const IronLIR_Instr *instr, IronLIR_ValueId value);
bool iron_lir_instr_uses_value(const IronLIR_Instr *instr, IronLIR_ValueId value) {
    return instr_uses_value(instr, value);
}

/* PARM-02 mutable-reference params: true when vid is the synthetic ValueId
 * of an honored `var` param of fn (ids 1..param_count, no backing instr).
 * In the by-ref ABI the C slot behind such an id is a POINTER (`T *_vN`);
 * forwarding a load of the param's alloca copy to this id substitutes the
 * pointer where the pointee value is required — store→load forwarding and
 * copy propagation must both refuse it. Mirrors emit_c.c vid_is_var_param. */
static bool lir_vid_is_caller_address(IronLIR_Func *fn, IronLIR_ValueId vid) {
    if (!fn || vid < 1 || vid > (IronLIR_ValueId)fn->param_count) return false;
    if ((ptrdiff_t)vid < arrlen(fn->value_table) && fn->value_table[vid])
        return false;
    /* (`self` of a method that is given its receiver by address: `var b =
     * self` read what the method did to `self` later, #3356. A readonly one
     * is given the address of an object that has no copy, which holds a lock:
     * what it lends to a task is that place, not a load of it.) */
    if (vid == 1 && ((fn->is_mut_receiver_method && !fn->is_readonly) || fn->is_init)) return true;
    return fn->param_is_var && fn->param_is_var[vid - 1];
}

/* A bounded vector is a value struct holding its elements inline, so an
 * element of one in storage is storage too (unlike a dynamic list's
 * elements, which live in a heap buffer every copy of the header shares). */
static bool lir_vid_is_bvec(IronLIR_Func *fn, IronLIR_ValueId vid) {
    if (vid == IRON_LIR_VALUE_INVALID || (ptrdiff_t)vid >= arrlen(fn->value_table)) return false;
    IronLIR_Instr *in = fn->value_table[vid];
    Iron_Type *t = in ? (in->kind == IRON_LIR_ALLOCA ? in->alloca.alloc_type : in->type) : NULL;
    return t && t->kind == IRON_TYPE_ARRAY && (t->array.is_bounded || t->array.size >= 0);
}

/* An element write that changes the list value itself, not only memory
 * its buffer points to: a bounded vector holds its elements inline, and
 * an interface list (a split collection, #180) keeps its per-type counts
 * and order inline and moves the element between its per-type arrays.
 * `xs[i] = x` on either writes the slot at the root of the operand chain,
 * like a field write: forwarding an earlier stored copy of the slot made
 * the write land in that copy (#1242: the old element dropped by the
 * write and again by the list's own drop). */
static bool lir_set_index_writes_slot(IronLIR_Func *fn, IronLIR_ValueId vid) {
    if (lir_vid_is_bvec(fn, vid)) return true;
    if (vid == IRON_LIR_VALUE_INVALID || (ptrdiff_t)vid >= arrlen(fn->value_table)) return false;
    IronLIR_Instr *in = fn->value_table[vid];
    Iron_Type *t = in ? (in->kind == IRON_LIR_ALLOCA ? in->alloca.alloc_type : in->type) : NULL;
    return t && t->kind == IRON_TYPE_ARRAY && !t->array.is_bounded && t->array.size < 0 &&
           t->array.elem && t->array.elem->kind == IRON_TYPE_INTERFACE;
}

/* The store of what the keep of a round yields into the loop variable
 * (`store var, $lent_pin_round(slot, value)`, keep_for_round, #2359), where
 * the variable was stored `value` earlier in the same block and is not
 * read in between: the two stores are one for every read that follows, so
 * the variable is forwarded as it is with the one store it had. `first` is
 * the value of the only store counted so far. */
static bool round_yield_restores(IronLIR_Func *fn, IronLIR_Block *blk, int at, IronLIR_ValueId first) {
    IronLIR_Instr *st = blk->instrs[at];
    IronLIR_ValueId rv = st->store.value;
    IronLIR_Instr *pin = rv != IRON_LIR_VALUE_INVALID && (ptrdiff_t)rv < arrlen(fn->value_table)
                         ? fn->value_table[rv] : NULL;
    if (!pin || pin->kind != IRON_LIR_CALL || pin->call.arg_count != 2 ||
        !iron_lir_hold_yields(fn, pin) || pin->call.args[1] != first ||
        at < 1 || blk->instrs[at - 1] != pin)
        return false;
    const char *n = fn->value_table[pin->call.func_ptr]->func_ref.func_name;
    if (strcmp(n, "$lent_pin_round") != 0) return false;
    for (int ii = at - 2; ii >= 0; ii--) {
        IronLIR_Instr *in = blk->instrs[ii];
        if (in->kind == IRON_LIR_STORE && in->store.ptr == st->store.ptr)
            return in->store.value == first;
        if (in->kind == IRON_LIR_LOAD && in->load.ptr == st->store.ptr) return false;
    }
    return false;
}

/* Copy Propagation: eliminate LOAD of single-store allocas.
 * For each alloca stored exactly once, replace all LOADs of that alloca
 * with the stored value, then rewrite all operands referencing the LOAD result. */
/* For a pointer-receiver call argument (self_by_addr args[0]), find the
 * ALLOCA whose storage the callee will mutate: the arg itself, the slot a
 * LOAD reads, or the root slot of a GET_FIELD chain (`&(slot.a.b)`).
 * Returns IRON_LIR_VALUE_INVALID when the receiver is not rooted in a
 * local slot (param pointer, global, heap pointee). */
static IronLIR_ValueId lir_receiver_root_alloca(IronLIR_Func *fn, IronLIR_ValueId vid) {
    for (int guard = 0; guard < 64; guard++) {
        if (vid == IRON_LIR_VALUE_INVALID ||
            (ptrdiff_t)vid >= arrlen(fn->value_table)) return IRON_LIR_VALUE_INVALID;
        IronLIR_Instr *in = fn->value_table[vid];
        if (!in) return IRON_LIR_VALUE_INVALID;
        switch ((int)in->kind) {
        case IRON_LIR_ALLOCA:
            /* A pointer-shaped slot (rc / heap / arena, checked ptr) is not
             * the receiver's storage — the pointee is. The slot itself is
             * never handed out, so it stays eligible for forwarding. */
            if (in->alloca.alloc_type &&
                (in->alloca.alloc_type->kind == IRON_TYPE_RC ||
                 in->alloca.alloc_type->kind == IRON_TYPE_WEAK_RC ||
                 in->alloca.alloc_type->kind == IRON_TYPE_PTR))
                return IRON_LIR_VALUE_INVALID;
            return vid;
        case IRON_LIR_LOAD:      vid = in->load.ptr;     break;
        case IRON_LIR_GET_FIELD: vid = in->field.object; break;
        case IRON_LIR_GET_INDEX:
            /* An element of an array of fixed size or of a bounded vector
             * is inside the array's storage, and an element of a list of
             * interface values is addressed through its list (as
             * lir_storage_chain_root knows): `slot.rows[i].push(x)` changes
             * the slot. An element of a dynamic list lives in the heap
             * buffer every copy of the header shares. Without this step a
             * later load of the slot was forwarded to the value stored
             * before the call, and the object came back as it was before
             * the pushes (#2322). */
            if (!lir_set_index_writes_slot(fn, in->index.array))
                return IRON_LIR_VALUE_INVALID;
            vid = in->index.array;
            break;
        case IRON_LIR_CAST: {
            /* The payload of a narrowed `T?` or interface binding is storage
             * inside the binding (`c.bump()` after `if c != null` renders
             * `&c.value`): the callee changes the binding's slot, as
             * lir_storage_chain_root knows for the receiver's own load. */
            IronLIR_ValueId cv = in->cast.value;
            IronLIR_Instr *cin = (cv != IRON_LIR_VALUE_INVALID &&
                                  (ptrdiff_t)cv < arrlen(fn->value_table))
                                 ? fn->value_table[cv] : NULL;
            if (!cin || !cin->type || (cin->type->kind != IRON_TYPE_NULLABLE &&
                                       cin->type->kind != IRON_TYPE_INTERFACE))
                return IRON_LIR_VALUE_INVALID;
            vid = cv;
            break;
        }
        default:                 return IRON_LIR_VALUE_INVALID;
        }
    }
    return IRON_LIR_VALUE_INVALID;
}

/* The set of LOAD ids that sit on a pointer-receiver chain: a load of the
 * slot whose FIELD is the receiver (`&(slot.a.b)` renders through the
 * load's slot). Forwarding such a load to the stored value would turn
 * "address of the slot's field" into "address of a temporary's field",
 * so store-to-load forwarding and copy propagation both skip them. */
/* Walk a receiver / field-write object chain (GET_FIELD* then LOAD) back to
 * the value-typed alloca it names. Returns that alloca, or INVALID when the
 * chain is rooted elsewhere (a pointer-shaped slot, a call result, a param).
 * *out_load receives the LOAD at the root. */
static IronLIR_ValueId lir_storage_chain_root(IronLIR_Func *fn, IronLIR_ValueId vid,
                                              IronLIR_ValueId *out_load) {
    for (int guard = 0; guard < 64; guard++) {
        if (vid == IRON_LIR_VALUE_INVALID ||
            (ptrdiff_t)vid >= arrlen(fn->value_table)) break;
        IronLIR_Instr *cur = fn->value_table[vid];
        if (!cur) break;
        if (cur->kind == IRON_LIR_GET_FIELD) { vid = cur->field.object; continue; }
        /* An element of a bounded vector is inside the vector's storage.
         * An element of a list of interface values is addressed by its
         * list and its position (a row, #1574), and a store through that
         * address changes the list value itself: another implementor
         * moves the element between the per-type arrays and changes
         * their counts. A forwarded copy of the list took that change
         * and the variable freed the old element again (#2114). */
        if (cur->kind == IRON_LIR_GET_INDEX &&
            lir_set_index_writes_slot(fn, cur->index.array)) {
            vid = cur->index.array;
            continue;
        }
        if (cur->kind == IRON_LIR_CAST) {
            /* The payload of a narrowed `T?` or interface binding is storage
             * inside the binding. */
            IronLIR_ValueId cv = cur->cast.value;
            IronLIR_Instr *cin = (cv != IRON_LIR_VALUE_INVALID &&
                                  (ptrdiff_t)cv < arrlen(fn->value_table))
                                 ? fn->value_table[cv] : NULL;
            if (cin && cin->type && (cin->type->kind == IRON_TYPE_NULLABLE ||
                                     cin->type->kind == IRON_TYPE_INTERFACE)) {
                vid = cv;
                continue;
            }
            break;
        }
        if (cur->kind == IRON_LIR_LOAD) {
            IronLIR_ValueId p = cur->load.ptr;
            IronLIR_Instr *pin = (p != IRON_LIR_VALUE_INVALID &&
                                  (ptrdiff_t)p < arrlen(fn->value_table))
                                 ? fn->value_table[p] : NULL;
            if (pin && pin->kind == IRON_LIR_ALLOCA && pin->alloca.alloc_type &&
                pin->alloca.alloc_type->kind != IRON_TYPE_RC &&
                pin->alloca.alloc_type->kind != IRON_TYPE_WEAK_RC &&
                pin->alloca.alloc_type->kind != IRON_TYPE_PTR) {
                if (out_load) *out_load = cur->id;
                return p;
            }
        }
        break;
    }
    return IRON_LIR_VALUE_INVALID;
}

static bool lir_type_is_plain_list(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_ARRAY && t->array.size < 0 && !t->array.is_bounded &&
           !(t->array.elem && t->array.elem->kind == IRON_TYPE_INTERFACE);
}

/* Which places a value of type `t` can be written over: 1 for a number, 2
 * for a Bool, 3 for a String, 4 for a growable list, 5 for a view and 6 for a
 * handle, whose elements or object are not in their own bytes. Values of two of these are never in
 * one place. 0 for every other type, whose bytes may include any of them (a
 * list of interface values too: a store to its element changes the list,
 * #2114). */
static int lir_place_class(const Iron_Type *t) {
    if (!t) return 0;
    if (iron_type_is_numeric(t)) return 1;
    if (t->kind == IRON_TYPE_BOOL) return 2;
    if (t->kind == IRON_TYPE_STRING) return 3;
    if (t->kind == IRON_TYPE_VIEW) return 5;
    if (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC) return 6;
    return lir_type_is_plain_list(t) ? 4 : 0;
}

/* Whether the write `in` (a STORE, SET_FIELD, SET_INDEX or PTR_STORE) may
 * change what `slot` holds under another name (#4027). A `var` parameter is
 * the caller's place, which may be a global this function also writes by
 * name, a field of one, an element of a list, or the place of another `var`
 * parameter. A pass that knows what a slot holds from the last store to it
 * asks this of every write in between.
 *
 * Calls, releases and the like are not asked here: they may write every
 * shared slot, and each pass treats them so already. `false` is for a write
 * that cannot reach the slot:
 *   - the slot, or the place written, is a variable of this function's own;
 *   - both are globals, of different names;
 *   - a global is a static, and an element of a growable list is on the heap;
 *   - the types are of two kinds that are never in one place. */
static IronLIR_ValueId lir_type_view_subject(IronLIR_Func *fn, IronLIR_Instr *slot);
static bool lir_write_may_reach(IronLIR_Func *fn, const IronLIR_Instr *in, IronLIR_ValueId slot) {
    if (slot == IRON_LIR_VALUE_INVALID || (ptrdiff_t)slot >= arrlen(fn->value_table)) return false;
    IronLIR_Instr *held = fn->value_table[slot];
    if (!held || held->kind != IRON_LIR_ALLOCA) return false;

    IronLIR_ValueId to = IRON_LIR_VALUE_INVALID;   /* the slot written into, when it is known */
    IronLIR_ValueId value = IRON_LIR_VALUE_INVALID;
    switch ((int)in->kind) {
    case IRON_LIR_STORE:
        to = in->store.ptr;
        value = in->store.value;
        if (to == slot) return true;
        break;
    case IRON_LIR_SET_FIELD:
        to = lir_storage_chain_root(fn, in->field.object, NULL);
        value = in->field.value;
        break;
    case IRON_LIR_SET_INDEX: {
        IronLIR_ValueId list = in->index.array;
        const IronLIR_Instr *ld = (ptrdiff_t)list < arrlen(fn->value_table) ? fn->value_table[list] : NULL;
        const Iron_Type *lt = ld ? (ld->kind == IRON_LIR_ALLOCA ? ld->alloca.alloc_type : ld->type)
                              : list >= 1 && list <= (IronLIR_ValueId)fn->param_count ? fn->params[list - 1].type
                              : NULL;
        if (held->alloca.global_name && lir_type_is_plain_list(lt)) return false;
        if (lir_set_index_writes_slot(fn, list)) to = lir_storage_chain_root(fn, list, NULL);
        value = in->index.value;
        break;
    }
    case IRON_LIR_PTR_STORE:
        return lir_slot_is_shared(fn, slot);
    default:
        return false;
    }

    IronLIR_Instr *dest = to != IRON_LIR_VALUE_INVALID && (ptrdiff_t)to < arrlen(fn->value_table)
                                ? fn->value_table[to] : NULL;
    if (dest && dest->kind != IRON_LIR_ALLOCA) dest = NULL;
    /* The view an arm of a type match has of its subject is a second name of
     * the subject, which may be a variable of this function. */
    bool view = lir_type_view_subject(fn, held) != IRON_LIR_VALUE_INVALID ||
                (dest && lir_type_view_subject(fn, dest) != IRON_LIR_VALUE_INVALID);
    if (!view) {
        if (!lir_slot_is_shared(fn, slot)) return false;
        if (dest && !lir_slot_is_shared(fn, to)) return false;
        if (dest && dest->alloca.global_name && held->alloca.global_name &&
            strcmp(dest->alloca.global_name, held->alloca.global_name) != 0)
            return false;
    }
    const Iron_Type *written = NULL;
    if (in->kind == IRON_LIR_STORE && dest) written = dest->alloca.alloc_type;
    else if (value != IRON_LIR_VALUE_INVALID && (ptrdiff_t)value < arrlen(fn->value_table) && fn->value_table[value])
        written = fn->value_table[value]->type;
    else if (value >= 1 && value <= (IronLIR_ValueId)fn->param_count)
        written = fn->params[value - 1].type;
    int a = lir_place_class(written), b = lir_place_class(held->alloca.alloc_type);
    return !a || !b || a == b;
}

/* `$lent_guard(place, key, round)`: the guard of a call that is lent the
 * variable of a loop or a part of it, which moves to the element. */
static bool lir_lent_guard_of_round(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (in->kind != IRON_LIR_CALL || in->call.func_decl || in->call.arg_count != 3 ||
        in->call.func_ptr == IRON_LIR_VALUE_INVALID ||
        (ptrdiff_t)in->call.func_ptr >= arrlen(fn->value_table))
        return false;
    IronLIR_Instr *ref = fn->value_table[in->call.func_ptr];
    return ref && ref->kind == IRON_LIR_FUNC_REF && ref->func_ref.func_name &&
           strcmp(ref->func_ref.func_name, "$lent_guard") == 0;
}

/* The set of LOAD ids that name storage being mutated in place: the root
 * load of a pointer-receiver chain (`&(slot.a.b)` renders through the
 * load's slot) or of a field write (`slot.a.b = v`). Forwarding such a load
 * to the stored value would turn "the slot's field" into "a temporary's
 * field", so store-to-load forwarding and copy propagation both skip them. */
typedef struct { IronLIR_ValueId key; bool value; } LirRecvLoadEntry;

/* `vid` given by address, when it is the result of a keep that yields
 * (`$lent_pin(slot, value)`) and `value` is read out of the variable of a
 * `for` loop: where the keep yields nothing the callee is given the place
 * of `value`, which is a part of the variable. Forwarded to the value
 * stored in the variable, the read of the element, it was the part of
 * whatever the list holds there by then (#2659; ssa_mark_kept_for_variable
 * in hir_to_lir.c is the same for the slot). */
static void lir_keep_load_of_for_variable(IronLIR_Func *fn, IronLIR_ValueId vid,
                                          LirRecvLoadEntry **set) {
    if (vid == IRON_LIR_VALUE_INVALID || (ptrdiff_t)vid >= arrlen(fn->value_table)) return;
    IronLIR_Instr *keep = fn->value_table[vid];
    if (!keep || keep->kind != IRON_LIR_CALL || keep->call.arg_count != 2 ||
        !iron_lir_hold_yields(fn, keep))
        return;
    IronLIR_ValueId load = IRON_LIR_VALUE_INVALID;
    IronLIR_ValueId root = lir_storage_chain_root(fn, keep->call.args[1], &load);
    if (root != IRON_LIR_VALUE_INVALID && load != IRON_LIR_VALUE_INVALID &&
        fn->value_table[root]->alloca.for_variable)
        hmput(*set, load, true);
}

static LirRecvLoadEntry *lir_collect_receiver_loads(IronLIR_Func *fn) {
    LirRecvLoadEntry *set = NULL;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (!in) continue;
            IronLIR_ValueId chain = IRON_LIR_VALUE_INVALID;
            /* A field or element handed to a `var` parameter is addressed
             * in its own storage too (`f(obj.field)`). */
            if (in->kind == IRON_LIR_CALL && in->call.args_by_addr) {
                for (int ai = 0; ai < in->call.arg_count; ai++) {
                    if (!in->call.args_by_addr[ai]) continue;
                    IronLIR_ValueId arg_load = IRON_LIR_VALUE_INVALID;
                    if (lir_storage_chain_root(fn, in->call.args[ai], &arg_load) !=
                            IRON_LIR_VALUE_INVALID && arg_load != IRON_LIR_VALUE_INVALID)
                        hmput(set, arg_load, true);
                    lir_keep_load_of_for_variable(fn, in->call.args[ai], &set);
                }
            }
            /* A borrowed capture (the env points at the binding) of the
             * variable of a `for` loop is the address of the variable:
             * forwarded to the value stored in it, the read of the
             * element, the lambda or the task was given the element
             * where it lies (#2388). */
            if (in->kind == IRON_LIR_MAKE_CLOSURE || in->kind == IRON_LIR_SPAWN ||
                in->kind == IRON_LIR_PARALLEL_FOR) {
                int n = in->kind == IRON_LIR_MAKE_CLOSURE ? in->make_closure.capture_count
                      : in->kind == IRON_LIR_SPAWN ? in->spawn.capture_count
                      : in->parallel_for.capture_count;
                IronLIR_ValueId *caps = in->kind == IRON_LIR_MAKE_CLOSURE ? in->make_closure.captures
                                      : in->kind == IRON_LIR_SPAWN ? in->spawn.captures
                                      : in->parallel_for.captures;
                const Iron_CaptureEntry *meta =
                    in->kind == IRON_LIR_MAKE_CLOSURE ? in->make_closure.capture_metadata
                    : in->kind == IRON_LIR_SPAWN ? in->spawn.capture_metadata
                    : in->parallel_for.capture_metadata;
                for (int ci = 0; meta && caps && ci < n; ci++) {
                    if (!meta[ci].is_borrowed) continue;
                    IronLIR_ValueId cap_load = IRON_LIR_VALUE_INVALID;
                    IronLIR_ValueId root = lir_storage_chain_root(fn, caps[ci], &cap_load);
                    if (root != IRON_LIR_VALUE_INVALID && cap_load != IRON_LIR_VALUE_INVALID &&
                        fn->value_table[root]->alloca.for_variable)
                        hmput(set, cap_load, true);
                }
            }
            if (in->kind == IRON_LIR_CALL && in->call.self_by_addr && in->call.arg_count > 0)
                lir_keep_load_of_for_variable(fn, in->call.args[0], &set);
            if (in->kind == IRON_LIR_CALL && in->call.self_by_addr &&
                in->call.arg_count > 0)
                chain = in->call.args[0];
            else if (in->kind == IRON_LIR_CALL && !in->call.func_decl &&
                     (in->call.arg_count == 2 || iron_lir_hold_yields(fn, in)) &&
                     in->call.func_ptr != IRON_LIR_VALUE_INVALID &&
                     (ptrdiff_t)in->call.func_ptr < arrlen(fn->value_table) &&
                     fn->value_table[in->call.func_ptr] &&
                     fn->value_table[in->call.func_ptr]->kind == IRON_LIR_FUNC_REF &&
                     fn->value_table[in->call.func_ptr]->func_ref.func_name &&
                     (strcmp(fn->value_table[in->call.func_ptr]->func_ref.func_name,
                             "$match_hold") == 0 ||
                      strcmp(fn->value_table[in->call.func_ptr]->func_ref.func_name,
                             "$lent_guard") == 0 ||
                      strcmp(fn->value_table[in->call.func_ptr]->func_ref.func_name,
                             "$hold_elem") == 0 ||
                      strcmp(fn->value_table[in->call.func_ptr]->func_ref.func_name,
                             "$match_moved") == 0))
                /* The hold of a match subject names the place the subject
                 * was read from (#1994), and an element that is replaced
                 * the place it is in: the address of a forwarded copy
                 * would hold nothing. */
                chain = in->call.args[0];
            else if (in->kind == IRON_LIR_CALL && !in->call.func_decl &&
                     in->call.arg_count == 2 &&
                     in->call.func_ptr != IRON_LIR_VALUE_INVALID &&
                     (ptrdiff_t)in->call.func_ptr < arrlen(fn->value_table) &&
                     fn->value_table[in->call.func_ptr] &&
                     fn->value_table[in->call.func_ptr]->kind == IRON_LIR_FUNC_REF &&
                     fn->value_table[in->call.func_ptr]->func_ref.func_name &&
                     strcmp(fn->value_table[in->call.func_ptr]->func_ref.func_name,
                            "$match_view") == 0)
                /* The view of a `for` variable is held at the element the
                 * variable copied (#2192), named by the second operand. */
                chain = in->call.args[1];
            else if (lir_lent_guard_of_round(fn, in))
                /* What a call reads of the variable of a loop is recorded
                 * out of the variable (`$lent_guard(place, key, round)`,
                 * #3042): forwarded to the value stored in it, the read of
                 * an element of a view, it was what lies in the view by
                 * then, another element or none (#3105). */
                chain = in->call.args[0];
            else if (in->kind == IRON_LIR_CALL && !in->call.func_decl && in->call.arg_count == 1 &&
                     in->call.func_ptr != IRON_LIR_VALUE_INVALID &&
                     (ptrdiff_t)in->call.func_ptr < arrlen(fn->value_table) &&
                     fn->value_table[in->call.func_ptr] &&
                     fn->value_table[in->call.func_ptr]->kind == IRON_LIR_FUNC_REF &&
                     fn->value_table[in->call.func_ptr]->func_ref.func_name &&
                     strncmp(fn->value_table[in->call.func_ptr]->func_ref.func_name, "$lent_changed", 13) == 0)
                /* The question asked of a place that is handed out to be
                 * written names the place itself (#2420). */
                chain = in->call.args[0];
            else if (in->kind == IRON_LIR_SET_FIELD)
                chain = in->field.object;
            else if (in->kind == IRON_LIR_SET_INDEX &&
                     lir_set_index_writes_slot(fn, in->index.array))
                chain = in->index.array;   /* `bv[i] = x` writes inside the slot's vector */
            if (chain == IRON_LIR_VALUE_INVALID) continue;
            IronLIR_ValueId root_load = IRON_LIR_VALUE_INVALID;
            if (lir_storage_chain_root(fn, chain, &root_load) != IRON_LIR_VALUE_INVALID)
                hmput(set, root_load, true);
        }
    }
    return set;
}

/* Slots whose address is taken with `&` (the root of an ADDR_OF target):
 * the pointer can be written through (by a callee, or later in this
 * function), so a load of the slot must not be replaced by the value
 * stored before. */
static LirRecvLoadEntry *lir_collect_addr_of_slots(IronLIR_Func *fn) {
    LirRecvLoadEntry *set = NULL;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (!in || in->kind != IRON_LIR_ADDR_OF) continue;
            IronLIR_ValueId root = lir_storage_chain_root(fn, in->addr_of.target, NULL);
            if (root != IRON_LIR_VALUE_INVALID) hmput(set, root, true);
        }
    }
    return set;
}

/* The slot the arms of a type match read an optional interface value from,
 * when the match was lent it (`lower_lent_subject`): the value stored is what
 * the hold of the place yields. An object that cannot be copied for a call
 * (a lock, a `nocopy` object in it) is given to it by its address, and the
 * address of the hold's result is that of the place itself where the
 * implementor lies in the value: with the slot forwarded away the call read
 * the place, as it is and not as it was, and the place was pinned for it, so
 * assigning the place stopped the program (#3051). The slot of a subject that
 * is no optional is never forwarded (it is of interface type). */
static bool lir_store_fills_lent_optional(IronLIR_Func *fn, const IronLIR_Instr *store) {
    IronLIR_Instr *slot = fn->value_table[store->store.ptr];
    IronLIR_ValueId v = store->store.value;
    if (!slot || !slot->type || slot->type->kind != IRON_TYPE_NULLABLE || !slot->type->nullable.inner ||
        slot->type->nullable.inner->kind != IRON_TYPE_INTERFACE ||
        v == IRON_LIR_VALUE_INVALID || (ptrdiff_t)v >= arrlen(fn->value_table))
        return false;
    return iron_lir_hold_yields(fn, fn->value_table[v]);
}

static bool run_copy_propagation(IronLIR_Module *module) {
    bool changed = false;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;

        /* Step 1: Count stores per alloca.
         * Key: alloca ValueId. Value: { store_count, stored_value }
         * A SET_INDEX targeting an alloca also counts as a mutation (increments count)
         * so that copy propagation does not forward the original STORE value past it. */
        StoreInfoEntry *store_info = NULL;
        LirRecvLoadEntry *recv_loads = lir_collect_receiver_loads(fn);

        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind == IRON_LIR_STORE) {
                    IronLIR_ValueId ptr = in->store.ptr;
                    /* Only track stores to ALLOCA values that are not capture aliases.
                     * Capture alias allocas represent env struct fields that can be
                     * modified across invocations — must not be forwarded. */
                    if (ptr != IRON_LIR_VALUE_INVALID &&
                        (ptrdiff_t)ptr < arrlen(fn->value_table) &&
                        fn->value_table[ptr] != NULL &&
                        fn->value_table[ptr]->kind == IRON_LIR_ALLOCA &&
                        !alloca_is_capture_alias(fn, ptr) &&
                        !fn->value_table[ptr]->alloca.holds_moved &&
                        /* Module-global slot (2026-07 remediation): any CALL
                         * can rewrite the global — loads must stay real. */
                        !lir_vid_is_global_slot(fn, ptr) &&
                        /* Do not copy-propagate through interface-typed allocas:
                         * the STORE wraps concrete→interface (tagged union),
                         * and the LOAD preserves the interface type. */
                        !(fn->value_table[ptr]->type &&
                          fn->value_table[ptr]->type->kind == IRON_TYPE_INTERFACE)) {
                        ptrdiff_t idx = hmgeti(store_info, ptr);
                        if (lir_store_fills_lent_optional(fn, in)) {
                            StoreInfoVal sv;
                            sv.count = 2;  /* signal: not safe for copy-prop */
                            sv.val   = IRON_LIR_VALUE_INVALID;
                            hmput(store_info, ptr, sv);
                        } else if (idx < 0) {
                            StoreInfoVal sv;
                            sv.count = 1;
                            sv.val   = in->store.value;
                            hmput(store_info, ptr, sv);
                        } else if (store_info[idx].value.count == 1 &&
                                   round_yield_restores(fn, blk, ii, store_info[idx].value.val)) {
                            /* The variable of a `for` loop given the bytes
                             * its round keeps (#2359): one value for every
                             * read of the round. */
                            store_info[idx].value.val = in->store.value;
                        } else {
                            store_info[idx].value.count++;
                        }
                    }
                } else if (in->kind == IRON_LIR_SET_FIELD ||
                           in->kind == IRON_LIR_ADDR_OF) {
                    /* A field write mutates the slot in place, and `&slot`
                     * lets anything holding the pointer do so: the original
                     * STORE value no longer describes it. */
                    IronLIR_ValueId root = lir_storage_chain_root(
                        fn, in->kind == IRON_LIR_SET_FIELD ? in->field.object
                                                           : in->addr_of.target, NULL);
                    if (root != IRON_LIR_VALUE_INVALID) {
                        ptrdiff_t idx = hmgeti(store_info, root);
                        if (idx < 0) {
                            StoreInfoVal sv;
                            sv.count = 2;  /* signal: not safe for copy-prop */
                            sv.val   = IRON_LIR_VALUE_INVALID;
                            hmput(store_info, root, sv);
                        } else {
                            store_info[idx].value.count++;
                        }
                    }
                } else if (in->kind == IRON_LIR_SET_INDEX) {
                    /* SET_INDEX mutates an element of an array alloca — treat as a
                     * second mutation so copy_prop will not forward the whole-array
                     * STORE value past this instruction. */
                    IronLIR_ValueId arr = in->index.array;
                    /* A bounded vector's or an interface list's element
                     * write lands in the slot at the root of the operand
                     * chain (`bv[i] = x` through a load of bv), like a field
                     * write. */
                    if (lir_set_index_writes_slot(fn, arr)) {
                        IronLIR_ValueId root = lir_storage_chain_root(fn, arr, NULL);
                        if (root != IRON_LIR_VALUE_INVALID) arr = root;
                    }
                    if (arr != IRON_LIR_VALUE_INVALID &&
                        (ptrdiff_t)arr < arrlen(fn->value_table) &&
                        fn->value_table[arr] != NULL &&
                        fn->value_table[arr]->kind == IRON_LIR_ALLOCA) {
                        ptrdiff_t idx = hmgeti(store_info, arr);
                        if (idx < 0) {
                            StoreInfoVal sv;
                            sv.count = 2;  /* signal: not safe for copy-prop */
                            sv.val   = IRON_LIR_VALUE_INVALID;
                            hmput(store_info, arr, sv);
                        } else {
                            store_info[idx].value.count++;
                        }
                    }
                }
            }
        }

        /* Step 1b: Remove allocas whose address is captured by MAKE_CLOSURE.
         * These allocas are aliased through the env struct pointer and may be
         * mutated by the closure body — copy-propagation must not forward them. */
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind == IRON_LIR_MAKE_CLOSURE) {
                    for (int ci = 0; ci < in->make_closure.capture_count; ci++) {
                        IronLIR_ValueId cap = in->make_closure.captures[ci];
                        /* The capture may be the alloca itself or a LOAD of it.
                         * Remove any alloca that appears as a capture operand. */
                        if (cap != IRON_LIR_VALUE_INVALID &&
                            (ptrdiff_t)cap < arrlen(fn->value_table) &&
                            fn->value_table[cap] != NULL &&
                            fn->value_table[cap]->kind == IRON_LIR_ALLOCA) {
                            if (store_info) hmdel(store_info, cap);
                        }
                    }
                }
                /* A `var` captured by a spawn or a parallel loop is written
                 * by the thread through its environment (manual 7.1): after
                 * `await` the variable holds what the thread stored, not the
                 * single store this function makes. */
                if (in->kind == IRON_LIR_SPAWN || in->kind == IRON_LIR_PARALLEL_FOR) {
                    int n = in->kind == IRON_LIR_SPAWN ? in->spawn.capture_count
                                                       : in->parallel_for.capture_count;
                    IronLIR_ValueId *caps = in->kind == IRON_LIR_SPAWN
                                                ? in->spawn.captures
                                                : in->parallel_for.captures;
                    for (int ci = 0; ci < n; ci++) {
                        IronLIR_ValueId cap = caps[ci];
                        if (store_info && cap != IRON_LIR_VALUE_INVALID &&
                            (ptrdiff_t)cap < arrlen(fn->value_table) &&
                            fn->value_table[cap] != NULL &&
                            fn->value_table[cap]->kind == IRON_LIR_ALLOCA)
                            hmdel(store_info, cap);
                    }
                }
                /* A var parameter ID denotes a pointer. A store through its alias
                 * invalidates value propagation for the entire slot. */
                if (in->kind == IRON_LIR_STORE &&
                    lir_vid_is_caller_address(fn, in->store.value)) {
                    if (store_info) hmdel(store_info, in->store.ptr);
                }
                /* PARM-02 (caller side): an alloca passed by address to a
                 * callee's var param is mutated behind this pass's back —
                 * post-call loads must stay real loads. */
                if (in->kind == IRON_LIR_CALL && in->call.args_by_addr) {
                    for (int ai = 0; ai < in->call.arg_count; ai++) {
                        if (in->call.args_by_addr[ai]) {
                            if (store_info) hmdel(store_info, in->call.args[ai]);
                            /* `f(slot.a[i])`: the callee writes inside the
                             * slot at the root of the place. */
                            IronLIR_ValueId root =
                                lir_receiver_root_alloca(fn, in->call.args[ai]);
                            if (store_info && root != IRON_LIR_VALUE_INVALID)
                                hmdel(store_info, root);
                        }
                    }
                }
                /* Pointer-receiver method call: hir_to_lir passes the
                 * receiver binding's ALLOCA as args[0] (self_by_addr renders
                 * `&slot`), so the callee mutates the slot in place. A
                 * post-call load must observe that mutation, not the
                 * single init store. */
                if (in->kind == IRON_LIR_CALL && in->call.self_by_addr &&
                    in->call.arg_count > 0) {
                    IronLIR_ValueId root =
                        lir_receiver_root_alloca(fn, in->call.args[0]);
                    /* store_info is NULL when the function has no tracked
                     * stores; stb_ds hmdel dereferences the map pointer to
                     * size its key, which UBSan reports on NULL. */
                    if (store_info && root != IRON_LIR_VALUE_INVALID)
                        hmdel(store_info, root);
                }
            }
        }

        /* Step 2: Build replacement map for LOADs of single-store allocas.
         * load_result_id -> stored_value */
        ValueReplEntry *repl_map = NULL;

        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind == IRON_LIR_LOAD && in->id != IRON_LIR_VALUE_INVALID &&
                    hmgeti(recv_loads, in->id) < 0) {
                    IronLIR_ValueId ptr = in->load.ptr;
                    ptrdiff_t idx = hmgeti(store_info, ptr);
                    if (idx >= 0 && store_info[idx].value.count == 1) {
                        IronLIR_ValueId replacement = store_info[idx].value.val;
                        if (replacement != IRON_LIR_VALUE_INVALID) {
                            hmput(repl_map, in->id, replacement);
                        }
                    }
                }
            }
        }

        /* Step 3: Apply replacements to all operands in all instructions */
        if (hmlen(repl_map) > 0) {
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    if (apply_replacements(blk->instrs[ii], repl_map)) {
                        changed = true;
                    }
                }
            }
        }

        hmfree(store_info);
        hmfree(recv_loads);
        hmfree(repl_map);
    }
    return changed;
}

static bool is_arithmetic_binop(IronLIR_InstrKind kind) {
    return kind == IRON_LIR_ADD || kind == IRON_LIR_SUB ||
           kind == IRON_LIR_MUL || kind == IRON_LIR_DIV ||
           kind == IRON_LIR_MOD;
}

static bool is_comparison_binop(IronLIR_InstrKind kind) {
    return kind == IRON_LIR_EQ  || kind == IRON_LIR_NEQ ||
           kind == IRON_LIR_LT  || kind == IRON_LIR_LTE ||
           kind == IRON_LIR_GT  || kind == IRON_LIR_GTE;
}

static bool fold_type_is_unsigned64(const Iron_Type *t) {
    return t && (t->kind == IRON_TYPE_UINT64 || t->kind == IRON_TYPE_UINT);
}

/* v wrapped to the width of integer type t (unchanged for 64-bit types). */
static int64_t fold_wrap_to_type(int64_t v, const Iron_Type *t) {
    if (!t) return v;
    switch ((int)t->kind) {
        case IRON_TYPE_INT8:   return (int8_t)(uint8_t)(uint64_t)v;
        case IRON_TYPE_INT16:  return (int16_t)(uint16_t)(uint64_t)v;
        case IRON_TYPE_INT32:  return (int32_t)(uint32_t)(uint64_t)v;
        case IRON_TYPE_UINT8:  return (uint8_t)(uint64_t)v;
        case IRON_TYPE_UINT16: return (uint16_t)(uint64_t)v;
        case IRON_TYPE_UINT32: return (uint32_t)(uint64_t)v;
        default:               return v;
    }
}

/* Does `L op R` not fit in the integer type t? The operands are values of t,
 * 64-bit unsigned ones as bit patterns. */
static bool fold_overflows(IronLIR_InstrKind kind, int64_t L, int64_t R, const Iron_Type *t) {
    int64_t s = 0;
    if (kind == IRON_LIR_DIV) {
        if (!t || R != -1) return false;   /* (set on signed types only) */
        return L == INT64_MIN || fold_wrap_to_type(-L, t) != -L;
    }
    if (fold_type_is_unsigned64(t)) {
        uint64_t u, a = (uint64_t)L, b = (uint64_t)R;
        return kind == IRON_LIR_ADD ? __builtin_add_overflow(a, b, &u)
             : kind == IRON_LIR_SUB ? __builtin_sub_overflow(a, b, &u)
             : kind == IRON_LIR_MUL ? __builtin_mul_overflow(a, b, &u) : false;
    }
    bool over = kind == IRON_LIR_ADD ? __builtin_add_overflow(L, R, &s)
              : kind == IRON_LIR_SUB ? __builtin_sub_overflow(L, R, &s)
              : kind == IRON_LIR_MUL ? __builtin_mul_overflow(L, R, &s) : false;
    return over || fold_wrap_to_type(s, t) != s;
}

/* Constant Folding: evaluate CONST_INT op CONST_INT at compile time.
 * Also folds integer comparisons to CONST_BOOL. */
static bool run_constant_folding(IronLIR_Module *module) {
    bool changed = false;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;

        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];

                if (is_arithmetic_binop(in->kind)) {
                    IronLIR_Instr *left_def  = NULL;
                    IronLIR_Instr *right_def = NULL;
                    if (in->binop.left != IRON_LIR_VALUE_INVALID &&
                        (ptrdiff_t)in->binop.left < arrlen(fn->value_table))
                        left_def = fn->value_table[in->binop.left];
                    if (in->binop.right != IRON_LIR_VALUE_INVALID &&
                        (ptrdiff_t)in->binop.right < arrlen(fn->value_table))
                        right_def = fn->value_table[in->binop.right];

                    if (left_def && right_def &&
                        left_def->kind == IRON_LIR_CONST_INT &&
                        right_def->kind == IRON_LIR_CONST_INT) {
                        int64_t L = left_def->const_int.value;
                        int64_t R = right_def->const_int.value;
                        int64_t result = 0;
                        bool can_fold = true;
                        /* Two's complement arithmetic at the result's own
                         * width (manual 2.1): `m + m < 0` with m = 100 :
                         * Int8 folded 200 and compared it unwrapped. */
                        bool uns = fold_type_is_unsigned64(in->type);
                        /* (A checked one that overflows stays, and stops
                         * the program where it is reached.) */
                        if (in->overflow_checked && fold_overflows(in->kind, L, R, in->type))
                            continue;
                        switch ((int)(in->kind)) {
                            case IRON_LIR_ADD: result = (int64_t)((uint64_t)L + (uint64_t)R); break;
                            case IRON_LIR_SUB: result = (int64_t)((uint64_t)L - (uint64_t)R); break;
                            case IRON_LIR_MUL: result = (int64_t)((uint64_t)L * (uint64_t)R); break;
                            case IRON_LIR_DIV:
                                if (R == 0) { can_fold = false; break; }
                                if (uns) result = (int64_t)((uint64_t)L / (uint64_t)R);
                                else if (L == INT64_MIN && R == -1) result = INT64_MIN;
                                else result = L / R;
                                break;
                            case IRON_LIR_MOD:
                                if (R == 0) { can_fold = false; break; }
                                if (uns) result = (int64_t)((uint64_t)L % (uint64_t)R);
                                else if (R == -1) result = 0;
                                else result = L % R;
                                break;
                            /* -Wswitch-enum opt-out: constant folder only
                             * knows integer arithmetic; every other binop
                             * opcode defers folding. */
                            default: can_fold = false; break;
                        }
                        if (can_fold) {
                            in->kind = IRON_LIR_CONST_INT;
                            in->const_int.value = fold_wrap_to_type(result, in->type);
                            changed = true;
                        }
                    }
                }

                if (is_comparison_binop(in->kind)) {
                    IronLIR_Instr *left_def  = NULL;
                    IronLIR_Instr *right_def = NULL;
                    if (in->binop.left != IRON_LIR_VALUE_INVALID &&
                        (ptrdiff_t)in->binop.left < arrlen(fn->value_table))
                        left_def = fn->value_table[in->binop.left];
                    if (in->binop.right != IRON_LIR_VALUE_INVALID &&
                        (ptrdiff_t)in->binop.right < arrlen(fn->value_table))
                        right_def = fn->value_table[in->binop.right];

                    if (left_def && right_def &&
                        left_def->kind == IRON_LIR_CONST_INT &&
                        right_def->kind == IRON_LIR_CONST_INT) {
                        int64_t L = fold_wrap_to_type(left_def->const_int.value, left_def->type);
                        int64_t R = fold_wrap_to_type(right_def->const_int.value, right_def->type);
                        bool result = false;
                        /* UInt64 values above the largest Int are stored as
                         * negative bit patterns: order them unsigned. */
                        bool uns = fold_type_is_unsigned64(left_def->type) ||
                                   fold_type_is_unsigned64(right_def->type);
                        uint64_t UL = (uint64_t)L, UR = (uint64_t)R;
                        switch ((int)(in->kind)) {
                            case IRON_LIR_EQ:  result = (L == R); break;
                            case IRON_LIR_NEQ: result = (L != R); break;
                            case IRON_LIR_LT:  result = uns ? UL < UR : L < R;  break;
                            case IRON_LIR_LTE: result = uns ? UL <= UR : L <= R; break;
                            case IRON_LIR_GT:  result = uns ? UL > UR : L > R;  break;
                            case IRON_LIR_GTE: result = uns ? UL >= UR : L >= R; break;
                            /* -Wswitch-enum opt-out: only the comparison
                             * opcodes fold to a constant bool; caller
                             * already gated on is_comparison_binop. */
                            default: break;
                        }
                        in->kind = IRON_LIR_CONST_BOOL;
                        in->const_bool.value = result;
                        changed = true;
                    }
                }
            }
        }
    }
    return changed;
}

/* An instruction that can stop the program: a checked list index, an
 * integer division or modulo by a value not known to be nonzero, a shift
 * by a count not known to be non-negative, or arithmetic whose overflow is
 * checked (#3613). It has no other effect, but an
 * unused `val v = xs[i]` must still panic when i is out of bounds (and
 * `val q = a / b` when b is 0, `val s = a << n` when n is negative), so DCE
 * keeps it and the emitter does not fold it into a use it never has. */
bool iron_lir_instr_may_trap(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (!in) return false;
    if (in->kind == IRON_LIR_GET_INDEX)
        return !in->index.bounds_elide && !in->index.bounds_unchecked && !in->index.gone;
    if (in->kind == IRON_LIR_ADD || in->kind == IRON_LIR_SUB || in->kind == IRON_LIR_MUL ||
        in->kind == IRON_LIR_NEG)
        return in->overflow_checked;
    if (in->kind == IRON_LIR_SHL || in->kind == IRON_LIR_SHR) {
        IronLIR_ValueId n = in->binop.right;
        if (fn && n != IRON_LIR_VALUE_INVALID && n < (IronLIR_ValueId)arrlen(fn->value_table)) {
            IronLIR_Instr *ni = fn->value_table[n];
            if (ni && ni->kind == IRON_LIR_CONST_INT && ni->const_int.value >= 0) return false;
        }
        return true;
    }
    if (in->kind == IRON_LIR_DIV || in->kind == IRON_LIR_MOD) {
        if (!in->type || !iron_type_is_integer(in->type)) return false;
        IronLIR_ValueId d = in->binop.right;
        if (fn && d != IRON_LIR_VALUE_INVALID && d < (IronLIR_ValueId)arrlen(fn->value_table)) {
            IronLIR_Instr *di = fn->value_table[d];
            if (di && di->kind == IRON_LIR_CONST_INT && di->const_int.value != 0)
                return in->overflow_checked && di->const_int.value == -1;
        }
        return true;
    }
    return false;
}

/* DCE: remove pure instructions whose results are never referenced.
 * Algorithm: seed live set with all side-effecting instructions,
 * propagate liveness transitively through operands, remove non-live pure instrs. */
static bool run_dce(IronLIR_Module *module) {
    bool changed = false;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;

        /* Step 1: Seed live set with side-effecting instructions */
        struct { IronLIR_ValueId key; bool value; } *live = NULL;
        IronLIR_ValueId *worklist = NULL; /* stb_ds dynamic array */

        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                /* Live if: side-effecting, or has no result (STORE, terminators),
                 * or is a capturing closure (must not be DCE-eliminated) */
                if (!iron_lir_instr_is_pure(in->kind) ||
                    iron_lir_instr_may_trap(fn, in) ||
                    (in->kind == IRON_LIR_MAKE_CLOSURE &&
                     in->make_closure.capture_count > 0) ||
                    in->id == IRON_LIR_VALUE_INVALID) {
                    if (in->id != IRON_LIR_VALUE_INVALID) {
                        hmput(live, in->id, true);
                    }
                    /* Mark this instruction's operands as live seeds */
                    IronLIR_Operands operands = iron_lir_operands(in);
                    IronLIR_ValueId op;
                    while (iron_lir_next_operand(&operands, &op)) {
                        if (hmgeti(live, op) < 0) {
                            hmput(live, op, true);
                            arrput(worklist, op);
                        }
                    }
                }
            }
        }

        /* Step 2: Worklist propagation — mark operands of live instrs as live */
        for (int wi = 0; wi < (int)arrlen(worklist); wi++) {
            IronLIR_ValueId vid = worklist[wi];
            if (vid == IRON_LIR_VALUE_INVALID ||
                (ptrdiff_t)vid >= arrlen(fn->value_table) ||
                fn->value_table[vid] == NULL) continue;

            IronLIR_Instr *prod = fn->value_table[vid];
            IronLIR_Operands operands = iron_lir_operands(prod);
            IronLIR_ValueId op;
            while (iron_lir_next_operand(&operands, &op)) {
                if (hmgeti(live, op) < 0) {
                    hmput(live, op, true);
                    arrput(worklist, op);
                }
            }
        }

        /* Step 3: Remove non-live pure instructions */
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            int new_count = 0;
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                bool is_live = false;

                /* Always keep side-effecting instructions, terminators,
                 * and capturing closures (must not be DCE-eliminated) */
                /* (an instruction that may trap is in the live set from
                 * step 1: asking again here would look at operands this
                 * loop has already removed) */
                if (!iron_lir_instr_is_pure(in->kind) ||
                    (in->kind == IRON_LIR_MAKE_CLOSURE &&
                     in->make_closure.capture_count > 0) ||
                    in->id == IRON_LIR_VALUE_INVALID) {
                    is_live = true;
                } else {
                    /* Pure instruction — keep only if its result is in live set */
                    is_live = (hmgeti(live, in->id) >= 0);
                }

                if (is_live) {
                    blk->instrs[new_count++] = in;
                } else {
                    /* Null out value_table entry for dead instruction */
                    if (in->id != IRON_LIR_VALUE_INVALID &&
                        (ptrdiff_t)in->id < arrlen(fn->value_table)) {
                        fn->value_table[in->id] = NULL;
                    }
                    changed = true;
                }
            }
            blk->instr_count = new_count;
        }

        hmfree(live);
        arrfree(worklist);
    }
    return changed;
}

/* ── Store/load elimination pass (Phase 17) ─────────────────────────────── */

/* Compute the set of ALLOCA value IDs whose address escapes this function.
 * An alloca "escapes" if its ValueId appears as:
 *   - A CALL argument (address passed to callee)
 *   - The VALUE field of a STORE (address written into memory, not the pointed-to value)
 *   - The return value of a RETURN instruction
 * Returns a stb_ds hashmap (IronLIR_EscapeEntry *).  Caller must hmfree() it. */
static IronLIR_EscapeEntry *compute_escape_set(IronLIR_Func *fn) {
    IronLIR_EscapeEntry *escaped = NULL;

    /* Seed all allocas as non-escaped */
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind == IRON_LIR_ALLOCA) {
                /* A global slot aliases the module static, which any
                 * callee may write: it is escaped from the start. */
                hmput(escaped, in->id, in->alloca.global_name || in->alloca.reference_param ||
                                       in->alloca.source_lent || in->alloca.align != 0);
            }
        }
    }

    /* Walk all instructions; for each, check whether any alloca ID escapes */
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];

            switch ((int)(in->kind)) {
            case IRON_LIR_CALL:
                /* If an alloca address is passed as a call argument, it escapes */
                for (int ai = 0; ai < in->call.arg_count; ai++) {
                    IronLIR_ValueId arg = in->call.args[ai];
                    ptrdiff_t idx = hmgeti(escaped, arg);
                    if (idx >= 0) escaped[idx].value = true;
                    /* A place handed to a `var` parameter (`f(slot.a[i])`):
                     * the callee writes inside the slot at its root. */
                    if (in->call.args_by_addr && in->call.args_by_addr[ai]) {
                        IronLIR_ValueId aroot = lir_receiver_root_alloca(fn, arg);
                        ptrdiff_t ridx = aroot != IRON_LIR_VALUE_INVALID
                                             ? hmgeti(escaped, aroot) : -1;
                        if (ridx >= 0) escaped[ridx].value = true;
                    }
                }
                /* Pointer-receiver call: the callee mutates the root slot of
                 * the receiver chain (`&(slot.a.b)`), so that slot escapes
                 * too and post-call loads must stay real loads. */
                if (in->call.self_by_addr && in->call.arg_count > 0) {
                    IronLIR_ValueId root =
                        lir_receiver_root_alloca(fn, in->call.args[0]);
                    if (root != IRON_LIR_VALUE_INVALID) {
                        ptrdiff_t idx = hmgeti(escaped, root);
                        if (idx >= 0) escaped[idx].value = true;
                    }
                }
                break;

            case IRON_LIR_STORE:
                /* If an alloca address is the VALUE being stored (not the ptr), it escapes */
                {
                    ptrdiff_t idx = hmgeti(escaped, in->store.value);
                    if (idx >= 0) escaped[idx].value = true;
                }
                break;

            case IRON_LIR_GET_INDEX:
                /* The slot an element is read from, or addressed in, where
                 * its vector no longer has it (#2361). */
                {
                    ptrdiff_t idx = hmgeti(escaped, in->index.gone);
                    if (idx >= 0) escaped[idx].value = true;
                }
                break;

            case IRON_LIR_RETURN:
                if (!in->ret.is_void) {
                    ptrdiff_t idx = hmgeti(escaped, in->ret.value);
                    if (idx >= 0) escaped[idx].value = true;
                }
                break;

            case IRON_LIR_MAKE_CLOSURE:
                /* If an alloca address is captured by a closure, it escapes.
                 * The closure holds a pointer into the caller's stack frame. */
                for (int ci = 0; ci < in->make_closure.capture_count; ci++) {
                    ptrdiff_t idx = hmgeti(escaped, in->make_closure.captures[ci]);
                    if (idx >= 0) escaped[idx].value = true;
                }
                break;

            /* A spawn or parallel-for body reads the slot through its
             * environment just the same. Without these, store-load
             * elimination deleted the store into a captured parameter's
             * slot once nothing else loaded it, and the C read an
             * undeclared variable. */
            case IRON_LIR_SPAWN:
                for (int ci = 0; ci < in->spawn.capture_count; ci++) {
                    ptrdiff_t idx = hmgeti(escaped, in->spawn.captures[ci]);
                    if (idx >= 0) escaped[idx].value = true;
                }
                break;
            case IRON_LIR_PARALLEL_FOR:
                for (int ci = 0; ci < in->parallel_for.capture_count; ci++) {
                    ptrdiff_t idx = hmgeti(escaped, in->parallel_for.captures[ci]);
                    if (idx >= 0) escaped[idx].value = true;
                }
                break;

            /* -Wswitch-enum opt-out: alloca-escape scanner only reacts to
             * opcodes that can leak an alloca address; all other opcodes
             * are safe no-ops here. */
            default:
                break;
            }
        }
    }

    return escaped;
}

/* ── Dead alloca elimination pass (PHI-01/PHI-02) ───────────────────────── */

typedef struct { IronLIR_ValueId key; bool value; } SlotSet;
/* A LOAD of `from` that is only stored, in the slot `to`. */
typedef struct { IronLIR_ValueId from, to; } SlotMove;

/* The LOADs whose value is only stored in other slots, and those moves. A
 * variable that a loop carries from round to round goes through the slots of
 * its phis (`a = c; b = a; c = b`): each of them has a load, and none is read
 * when the program does not look at the variable after the round. */
static SlotSet *find_moved_loads(IronLIR_Func *fn, SlotMove **moves) {
    SlotSet *loads = NULL;   /* true: only moved, and at least once */
    for (int bi = 0; bi < fn->block_count; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            IronLIR_Instr *to = in->kind == IRON_LIR_STORE && in->store.ptr < (IronLIR_ValueId)arrlen(fn->value_table)
                              ? fn->value_table[in->store.ptr] : NULL;
            IronLIR_Instr *from = to && to->kind == IRON_LIR_ALLOCA && in->store.value < (IronLIR_ValueId)arrlen(fn->value_table)
                                ? fn->value_table[in->store.value] : NULL;
            if (!from || from->kind != IRON_LIR_LOAD) continue;
            SlotMove move = {from->load.ptr, to->id};
            arrput(*moves, move);
            hmput(loads, from->id, true);
        }
    if (!loads) return NULL;
    for (int bi = 0; bi < fn->block_count; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            bool store = in->kind == IRON_LIR_STORE && in->store.ptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                         fn->value_table[in->store.ptr] && fn->value_table[in->store.ptr]->kind == IRON_LIR_ALLOCA;
            IronLIR_Operands operands = iron_lir_operands(in);
            IronLIR_ValueId op;
            while (iron_lir_next_operand(&operands, &op)) {
                ptrdiff_t at = store ? -1 : hmgeti(loads, op);
                if (at >= 0) loads[at].value = false;
            }
        }
    return loads;
}

/* Dead alloca elimination: remove allocas with no live loads, and all their
 * stores.  Runs post-fixpoint so copy-propagation has already eliminated
 * single-store alloca loads.
 *
 * An alloca is considered "live" if:
 *   - Any LOAD references it as load.ptr, unless its value is only stored in
 *     allocas that are not live themselves, OR
 *   - Any GET_INDEX or SET_INDEX references it as index.array, OR
 *   - Any GET_FIELD or SET_FIELD references it as field.object, OR
 *   - It appears in the escape set (address passed to CALL, stored as value,
 *     or returned).
 *
 * If none of the above apply, the alloca and all STORE instructions targeting
 * it are removed.  Returns true if any change was made. */
static bool run_dead_alloca_elimination(IronLIR_Module *module) {
    bool changed = false;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;

        /* Step 1: Build "loaded" set — alloca IDs that are live */
        struct { IronLIR_ValueId key; bool value; } *loaded = NULL;
        SlotMove *moves = NULL;
        SlotSet *moved = find_moved_loads(fn, &moves);

        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                switch ((int)(in->kind)) {
                case IRON_LIR_LOAD: {
                    ptrdiff_t at = hmgeti(moved, in->id);
                    if (at < 0 || !moved[at].value) hmput(loaded, in->load.ptr, true);
                    break;
                }
                case IRON_LIR_ADDR_OF:
                    /* Taking a slot's address is itself an observable use.
                     * The pointer may be consumed by PTR_LOAD/PTR_STORE or
                     * generation checks even when no ordinary LOAD exists. */
                    hmput(loaded, in->addr_of.target, true);
                    break;
                case IRON_LIR_GET_INDEX:
                case IRON_LIR_SET_INDEX:
                    hmput(loaded, in->index.array, true);
                    break;
                case IRON_LIR_GET_FIELD:
                case IRON_LIR_SET_FIELD:
                    hmput(loaded, in->field.object, true);
                    break;
                /* A slot passed to a call is read by the callee: the
                 * lifecycle glue ($drop on a scope exit) is such a call,
                 * and deleting the slot left the glue pointing at nothing
                 * (an enum's boxed payloads were never freed, #231). */
                case IRON_LIR_CALL:
                    for (int ai = 0; ai < in->call.arg_count; ai++)
                        hmput(loaded, in->call.args[ai], true);
                    break;
                /* A captured slot is read by the task / closure body through
                 * its environment. Deleting it left `captures: [%1]`
                 * pointing at nothing (a parallel-for over `var xs` failed
                 * LIR verification). */
                case IRON_LIR_MAKE_CLOSURE:
                    for (int ci = 0; ci < in->make_closure.capture_count; ci++)
                        hmput(loaded, in->make_closure.captures[ci], true);
                    break;
                case IRON_LIR_SPAWN:
                    for (int ci = 0; ci < in->spawn.capture_count; ci++)
                        hmput(loaded, in->spawn.captures[ci], true);
                    break;
                case IRON_LIR_PARALLEL_FOR:
                    for (int ci = 0; ci < in->parallel_for.capture_count; ci++)
                        hmput(loaded, in->parallel_for.captures[ci], true);
                    break;
                /* -Wswitch-enum opt-out: live-slot scanner only needs to
                 * track direct reads/address-taking of allocas; all other
                 * opcodes are intentional no-ops. */
                default:
                    break;
                }
            }
        }

        /* Step 1b: Escape safety check — keep escaped allocas */
        IronLIR_EscapeEntry *escape_set = compute_escape_set(fn);
        for (ptrdiff_t ei = 0; ei < hmlen(escape_set); ei++) {
            if (escape_set[ei].value) {
                hmput(loaded, escape_set[ei].key, true);
            }
        }
        hmfree(escape_set);

        /* Step 1c: Capture alias safety check — lifted lambda functions use allocas
         * as aliases for env fields. Such an alloca must not be eliminated
         * (emit_c.c redirects stores to it into *_e->field writes). */
        if (fn->capture_count > 0 && fn->capture_metadata) {
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                for (int ii = 0; ii < blk->instr_count; ii++)
                    if (iron_lir_slot_capture(fn, blk->instrs[ii]))
                        hmput(loaded, blk->instrs[ii]->id, true);
            }
        }

        /* Step 1d: a slot is live when its value is moved to a live one. A
         * slot that is never removed is live. */
        for (bool more = arrlen(moves) > 0; more;) {
            more = false;
            for (ptrdiff_t i = 0; i < arrlen(moves); i++) {
                IronLIR_Instr *to = fn->value_table[moves[i].to];
                if (hmgeti(loaded, moves[i].from) >= 0) continue;
                if (hmgeti(loaded, moves[i].to) < 0 &&
                    !(to->alloca.global_name || to->alloca.reference_param || to->alloca.align))
                    continue;
                hmput(loaded, moves[i].from, true);
                more = true;
            }
        }
        arrfree(moves);
        hmfree(moved);

        /* Step 2: Identify dead allocas (not in loaded set) */
        struct { IronLIR_ValueId key; bool value; } *dead_alloca = NULL;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind == IRON_LIR_ALLOCA) {
                    /* Module-global slot (2026-07 remediation): a STORE
                     * through the slot IS the observable global write —
                     * never delete the slot or its stores. */
                    if (in->alloca.global_name || in->alloca.reference_param || in->alloca.align) continue;
                    if (hmgeti(loaded, in->id) < 0) {
                        hmput(dead_alloca, in->id, true);
                    }
                }
            }
        }

        /* Step 3: Remove dead allocas, their stores and the loads that only
         * moved their values to one another */
        SlotSet *dead_loads = NULL;
        if (hmlen(dead_alloca) > 0) {
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                int new_count = 0;
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    IronLIR_Instr *in = blk->instrs[ii];
                    bool remove = false;
                    if (in->kind == IRON_LIR_ALLOCA &&
                        hmgeti(dead_alloca, in->id) >= 0) {
                        remove = true;
                    } else if (in->kind == IRON_LIR_STORE &&
                               hmgeti(dead_alloca, in->store.ptr) >= 0) {
                        remove = true;
                    } else if (in->kind == IRON_LIR_LOAD &&
                               hmgeti(dead_alloca, in->load.ptr) >= 0) {
                        remove = true;
                        hmput(dead_loads, in->id, true);
                    }
                    if (!remove) {
                        blk->instrs[new_count++] = in;
                    } else {
                        if (in->id != IRON_LIR_VALUE_INVALID &&
                            (ptrdiff_t)in->id < arrlen(fn->value_table)) {
                            fn->value_table[in->id] = NULL;
                        }
                        changed = true;
                    }
                }
                blk->instr_count = new_count;
            }
            /* A check whose root was a removed slot keys to its own pointer
             * (its root is only the elision hint; a pointer read out of a
             * field of such a slot left an undefined operand). */
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    IronLIR_Instr *in = blk->instrs[ii];
                    if (in->kind == IRON_LIR_GENCHECK &&
                        (hmgeti(dead_alloca, in->gencheck.root_alloc) >= 0 ||
                         hmgeti(dead_loads, in->gencheck.root_alloc) >= 0))
                        in->gencheck.root_alloc = in->gencheck.ptr;
                }
            }
        }

        hmfree(loaded);
        hmfree(dead_alloca);
        hmfree(dead_loads);
    }
    return changed;
}

/* ── Scalar copy coalescing (P2b) ──────────────────────────────────────── */

/* The C backend represents an ALLOCA as a normal C local, not as an address.
 * Consequently a LOAD whose uses all remain in the same block can refer to
 * the ALLOCA's C local directly, provided that local is not stored again
 * between the LOAD and its final use.  This removes the multi-store
 * alloca/load copies left by phi elimination without changing the LIR memory
 * model for aggregates, aliases, captures, globals, or cross-block snapshots.
 *
 * Example after phi elimination:
 *
 *   then:  store %slot, %a
 *   else:  store %slot, %b
 *   merge: %v = load %slot; %x = add %v, 1; return %x
 *
 * becomes (at the C-local level):
 *
 *   then:  _slot = _a;
 *   else:  _slot = _b;
 *   merge: _x = _slot + 1; return _x;
 *
 * The same-block/no-intervening-store rule is the key snapshot-safety guard:
 * `%v = load %slot; store %slot, ...; use %v` must retain `%v` as a distinct
 * value.  Cross-block uses are likewise retained because a path may update the
 * slot before reaching the use. */
static bool type_is_coalescible_scalar(const Iron_Type *type) {
    if (!type) return false;
    switch ((int)type->kind) {
    case IRON_TYPE_INT:
    case IRON_TYPE_INT8:
    case IRON_TYPE_INT16:
    case IRON_TYPE_INT32:
    case IRON_TYPE_INT64:
    case IRON_TYPE_UINT:
    case IRON_TYPE_UINT8:
    case IRON_TYPE_UINT16:
    case IRON_TYPE_UINT32:
    case IRON_TYPE_UINT64:
    case IRON_TYPE_FLOAT:
    case IRON_TYPE_FLOAT32:
    case IRON_TYPE_FLOAT64:
    case IRON_TYPE_BOOL:
        return true;
    default:
        return false;
    }
}

/* apply_replacements() intentionally excludes pointer/refcount opcodes.  A
 * candidate load is accepted only when every user is handled by that walker,
 * so deleting the LOAD can never leave a dangling ValueId behind. */
static bool copy_coalesce_user_supported(IronLIR_InstrKind kind) {
    switch ((int)kind) {
    case IRON_LIR_ADD: case IRON_LIR_SUB: case IRON_LIR_MUL:
    case IRON_LIR_DIV: case IRON_LIR_MOD:
    case IRON_LIR_EQ: case IRON_LIR_NEQ: case IRON_LIR_LT:
    case IRON_LIR_LTE: case IRON_LIR_GT: case IRON_LIR_GTE:
    case IRON_LIR_AND: case IRON_LIR_OR:
    case IRON_LIR_SHL: case IRON_LIR_SHR:
    case IRON_LIR_BAND: case IRON_LIR_BOR: case IRON_LIR_BXOR:
    case IRON_LIR_NEG: case IRON_LIR_NOT: case IRON_LIR_BNOT:
    case IRON_LIR_LOAD: case IRON_LIR_STORE:
    case IRON_LIR_GET_FIELD: case IRON_LIR_SET_FIELD:
    case IRON_LIR_GET_INDEX: case IRON_LIR_SET_INDEX:
    case IRON_LIR_CALL: case IRON_LIR_CAST:
    case IRON_LIR_HEAP_ALLOC: case IRON_LIR_RC_ALLOC:
    case IRON_LIR_ARENA_ALLOC: case IRON_LIR_ARENA_PUSH:
    case IRON_LIR_FREE: case IRON_LIR_CONSTRUCT:
    case IRON_LIR_ARRAY_LIT: case IRON_LIR_SLICE:
    case IRON_LIR_IS_NULL: case IRON_LIR_IS_NOT_NULL:
    case IRON_LIR_INTERP_STRING: case IRON_LIR_MAKE_CLOSURE:
    case IRON_LIR_SPAWN: case IRON_LIR_PARALLEL_FOR:
    case IRON_LIR_AWAIT: case IRON_LIR_BRANCH:
    case IRON_LIR_SWITCH: case IRON_LIR_RETURN: case IRON_LIR_PHI:
        return true;
    default:
        return false;
    }
}

static bool instr_uses_value(const IronLIR_Instr *instr,
                             IronLIR_ValueId value) {
    IronLIR_Operands operands = iron_lir_operands(instr);
    IronLIR_ValueId op;
    while (iron_lir_next_operand(&operands, &op))
        if (op == value) return true;
    return false;
}

static IronLIR_EscapeEntry *compute_observable_allocas(IronLIR_Func *fn) {
    IronLIR_EscapeEntry *observable = compute_escape_set(fn);
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind == IRON_LIR_ADDR_OF &&
                in->addr_of.target != IRON_LIR_VALUE_INVALID)
                hmput(observable, in->addr_of.target, true);
            if (in->kind == IRON_LIR_CALL && in->call.args_by_addr) {
                for (int ai = 0; ai < in->call.arg_count; ai++) {
                    if (in->call.args_by_addr[ai] &&
                        in->call.args[ai] != IRON_LIR_VALUE_INVALID)
                        hmput(observable, in->call.args[ai], true);
                }
            }
            if (in->kind == IRON_LIR_CALL && in->call.self_by_addr &&
                in->call.arg_count > 0)
                hmput(observable, in->call.args[0], true);
            if (in->kind == IRON_LIR_ALLOCA &&
                (alloca_is_capture_alias(fn, in->id) ||
                 lir_vid_is_global_slot(fn, in->id)))
                hmput(observable, in->id, true);
        }
    }
    return observable;
}

static bool run_scalar_copy_coalescing(IronLIR_Module *module) {
    bool changed = false;

    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (!fn || fn->is_extern || fn->block_count == 0) continue;

        ValueReplEntry *repl_map = NULL;
        struct { IronLIR_ValueId key; bool value; } *remove_loads = NULL;
        IronLIR_EscapeEntry *observable_allocas =
            compute_observable_allocas(fn);

        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int li = 0; li < blk->instr_count; li++) {
                IronLIR_Instr *load = blk->instrs[li];
                if (load->kind != IRON_LIR_LOAD ||
                    load->id == IRON_LIR_VALUE_INVALID) continue;

                IronLIR_ValueId slot_id = load->load.ptr;
                if (slot_id == IRON_LIR_VALUE_INVALID ||
                    (ptrdiff_t)slot_id >= arrlen(fn->value_table)) continue;
                IronLIR_Instr *slot = fn->value_table[slot_id];
                ptrdiff_t observable_idx = hmgeti(observable_allocas, slot_id);
                if (!slot || slot->kind != IRON_LIR_ALLOCA ||
                    !type_is_coalescible_scalar(slot->alloca.alloc_type) ||
                    (observable_idx >= 0 &&
                     observable_allocas[observable_idx].value)) continue;

                bool has_use = false;
                bool safe = true;
                int last_use = li;

                /* Every use must be in this block. */
                for (int ubi = 0; ubi < fn->block_count && safe; ubi++) {
                    IronLIR_Block *use_blk = fn->blocks[ubi];
                    for (int ui = 0; ui < use_blk->instr_count; ui++) {
                        IronLIR_Instr *user = use_blk->instrs[ui];
                        if (user == load || !instr_uses_value(user, load->id))
                            continue;
                        has_use = true;
                        if (ubi != bi || ui <= li ||
                            !copy_coalesce_user_supported(user->kind)) {
                            safe = false;
                            break;
                        }
                        if (user->kind == IRON_LIR_CALL &&
                            user->call.self_by_addr && user->call.arg_count > 0 &&
                            user->call.args[0] == load->id) {
                            safe = false;
                            break;
                        }
                        if (user->kind == IRON_LIR_CALL &&
                            user->call.args_by_addr) {
                            for (int ai = 0; ai < user->call.arg_count; ai++) {
                                if (user->call.args[ai] == load->id &&
                                    user->call.args_by_addr[ai]) {
                                    safe = false;
                                    break;
                                }
                            }
                            if (!safe) break;
                        }
                        if (ui > last_use) last_use = ui;
                    }
                }

                if (!safe || !has_use) continue;

                /* Preserve the LOAD snapshot if the slot changes before its
                 * final use. */
                for (int ii = li + 1; ii < last_use; ii++) {
                    IronLIR_Instr *mid = blk->instrs[ii];
                    if (mid->kind == IRON_LIR_STORE &&
                        mid->store.ptr == slot_id) {
                        safe = false;
                        break;
                    }
                }
                if (!safe) continue;

                hmput(repl_map, load->id, slot_id);
                hmput(remove_loads, load->id, true);
            }
        }

        if (hmlen(repl_map) > 0) {
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                for (int ii = 0; ii < blk->instr_count; ii++)
                    apply_replacements(blk->instrs[ii], repl_map);

                int out = 0;
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    IronLIR_Instr *in = blk->instrs[ii];
                    if (in->kind == IRON_LIR_LOAD &&
                        hmgeti(remove_loads, in->id) >= 0) {
                        if ((ptrdiff_t)in->id < arrlen(fn->value_table))
                            fn->value_table[in->id] = NULL;
                        changed = true;
                        continue;
                    }
                    blk->instrs[out++] = in;
                }
                blk->instr_count = out;
            }
        }

        hmfree(repl_map);
        hmfree(remove_loads);
        hmfree(observable_allocas);
    }

    return changed;
}

/* Redundant store/load elimination pass.
 *
 * For each basic block, performs a forward scan tracking the last value stored
 * to each alloca.  When a LOAD of that alloca is encountered, the LOAD result
 * is replaced with the stored value (added to repl_map).  After the block scan,
 * apply_replacements() propagates the substitution to all operands.
 *
 * Invalidation rules (conservative but correct):
 *   STORE to alloca A  -> update last_store[A] = stored_value
 *   SET_INDEX on A     -> delete last_store[A]  (array element mutated)
 *   SET_FIELD on obj O -> delete last_store[O]  (field mutated)
 *   any of these to a place another slot may be a name of
 *                      -> delete that slot too    (lir_write_may_reach)
 *   CALL, and a release that may run a `drop` block
 *                      -> delete escaped allocas from last_store
 *
 * Only intra-block: last_store is reset at the start of each block.
 * Returns true if any replacement was made. */
/* May `in` run code of the program: anything but the release of an object
 * whose glue runs none. */
static bool lir_release_runs_code(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in) {
    if (in->kind != IRON_LIR_RC_RELEASE) return true;
    IronLIR_ValueId v = in->rc_release.target;
    const IronLIR_Instr *def = v != IRON_LIR_VALUE_INVALID && (ptrdiff_t)v < arrlen(fn->value_table)
                               ? fn->value_table[v] : NULL;
    const Iron_Type *t = !def ? NULL : def->kind == IRON_LIR_ALLOCA ? def->alloca.alloc_type : def->type;
    return !t || iron_lir_drop_runs_code(module, t);
}

static bool run_store_load_elim(IronLIR_Module *module) {
    bool changed = false;

    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;

        /* Build the escape map for this function */
        IronLIR_EscapeEntry *escape_set = compute_escape_set(fn);
        LirRecvLoadEntry *recv_loads = lir_collect_receiver_loads(fn);
        LirRecvLoadEntry *addr_slots = lir_collect_addr_of_slots(fn);

        /* Collect replacements across all blocks, then apply in second pass */
        ValueReplEntry *repl_map = NULL;

        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];

            /* Reset per-block last-store tracking */
            IronLIR_StoreTrackEntry *last_store = NULL;

            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];

                /* A write to one name of a place is a write to them all. */
                for (ptrdiff_t ei = hmlen(last_store) - 1; ei >= 0; ei--) {
                    IronLIR_ValueId held = last_store[ei].key;
                    if (lir_write_may_reach(fn, in, held)) hmdel(last_store, held);
                }

                switch ((int)(in->kind)) {
                case IRON_LIR_STORE:
                    /* The parameter ID denotes the caller’s address. Only its
                     * pointee can be used as the loaded value. */
                    if (lir_vid_is_caller_address(fn, in->store.value)) {
                        if (last_store) hmdel(last_store, in->store.ptr);
                        break;
                    }
                    if (in->store.ptr != IRON_LIR_VALUE_INVALID &&
                        (ptrdiff_t)in->store.ptr < arrlen(fn->value_table) &&
                        fn->value_table[in->store.ptr] && lir_store_fills_lent_optional(fn, in)) {
                        if (last_store) hmdel(last_store, in->store.ptr);
                        break;
                    }
                    /* Only track stores to known alloca slots that are not capture
                     * aliases. Capture alias allocas represent env struct fields that
                     * can be modified across invocations — must not be forwarded. */
                    if (in->store.ptr != IRON_LIR_VALUE_INVALID &&
                        (ptrdiff_t)in->store.ptr < arrlen(fn->value_table) &&
                        fn->value_table[in->store.ptr] != NULL &&
                        fn->value_table[in->store.ptr]->kind == IRON_LIR_ALLOCA &&
                        !alloca_is_capture_alias(fn, in->store.ptr) &&
                        !fn->value_table[in->store.ptr]->alloca.holds_moved &&
                        hmgeti(addr_slots, in->store.ptr) < 0) {
                        /* A store that converts its value (an object into an
                         * interface slot, which may box it) must not be
                         * forwarded: a load would repeat the conversion on
                         * the raw value, building a second payload. */
                        Iron_Type *slot_t = fn->value_table[in->store.ptr]->alloca.alloc_type;
                        Iron_Type *val_t = ((ptrdiff_t)in->store.value < arrlen(fn->value_table) &&
                                            fn->value_table[in->store.value])
                            ? fn->value_table[in->store.value]->type : NULL;
                        if (slot_t && val_t && slot_t->kind != val_t->kind) {
                            if (last_store) hmdel(last_store, in->store.ptr);
                            break;
                        }
                        hmput(last_store, in->store.ptr, in->store.value);
                    }
                    break;

                case IRON_LIR_LOAD:
                    /* If we have a tracked value for this alloca, queue a replacement */
                    if (in->id != IRON_LIR_VALUE_INVALID &&
                        in->load.ptr != IRON_LIR_VALUE_INVALID &&
                        hmgeti(recv_loads, in->id) < 0) {
                        ptrdiff_t idx = hmgeti(last_store, in->load.ptr);
                        if (idx >= 0) {
                            IronLIR_ValueId stored_val = last_store[idx].value;
                            if (stored_val != IRON_LIR_VALUE_INVALID) {
                                hmput(repl_map, in->id, stored_val);
                                changed = true;
                            }
                        }
                    }
                    break;

                case IRON_LIR_SET_INDEX:
                    /* SET_INDEX mutates the array element — invalidate that alloca;
                     * for a bounded vector or an interface list the write
                     * lands in the slot at the root of the operand chain, as
                     * a field write does. */
                    if (last_store) {
                        hmdel(last_store, in->index.array);
                        if (lir_set_index_writes_slot(fn, in->index.array)) {
                            IronLIR_ValueId root = lir_storage_chain_root(fn, in->index.array, NULL);
                            if (root != IRON_LIR_VALUE_INVALID) hmdel(last_store, root);
                        }
                    }
                    break;

                case IRON_LIR_SET_FIELD: {
                    /* SET_FIELD mutates a struct field in place. Its object
                     * operand is a LOAD / GET_FIELD chain, so invalidate the
                     * alloca at the chain's root, not the operand id. */
                    if (last_store) {
                        hmdel(last_store, in->field.object);
                        IronLIR_ValueId root = lir_storage_chain_root(fn, in->field.object, NULL);
                        if (root != IRON_LIR_VALUE_INVALID) hmdel(last_store, root);
                    }
                    break;
                }

                /* A spawned thread or a parallel loop body writes the
                 * captured slots it holds (they escape, compute_escape_set),
                 * and `await` is where the parent sees those writes. */
                case IRON_LIR_SPAWN:
                case IRON_LIR_PARALLEL_FOR:
                case IRON_LIR_AWAIT:
                case IRON_LIR_CALL:
                /* The release of the last handle, and a `free`, run the
                 * `drop` blocks of the object: code of the program, which
                 * may assign the place as any callee may (#2804). */
                case IRON_LIR_RC_RELEASE:
                case IRON_LIR_FREE:
                case IRON_LIR_ARENA_POP:
                case IRON_LIR_SCOPE_LEAVE:
                    /* For escaped allocas: their content may be modified by callee */
                    if (!lir_release_runs_code(module, fn, in)) break;
                    {
                        /* Collect keys to delete (cannot delete while iterating) */
                        IronLIR_ValueId *to_delete = NULL;
                        for (ptrdiff_t ei = 0; ei < hmlen(last_store); ei++) {
                            IronLIR_ValueId alloca_id = last_store[ei].key;
                            ptrdiff_t esc_idx = hmgeti(escape_set, alloca_id);
                            if (esc_idx >= 0 && escape_set[esc_idx].value) {
                                arrput(to_delete, alloca_id);
                            }
                        }
                        for (int di = 0; di < (int)arrlen(to_delete); di++) {
                            hmdel(last_store, to_delete[di]);
                        }
                        arrfree(to_delete);
                    }
                    break;

                /* -Wswitch-enum opt-out: store-load forwarding only tracks
                 * STORE / LOAD / CALL opcodes; everything else preserves
                 * the current last_store map unchanged. */
                default:
                    break;
                }
            }

            hmfree(last_store);
        }

        /* Apply all replacements in a second pass */
        if (hmlen(repl_map) > 0) {
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    apply_replacements(blk->instrs[ii], repl_map);
                }
            }
        }

        hmfree(repl_map);
        hmfree(addr_slots);
        hmfree(recv_loads);
        hmfree(escape_set);
    }

    return changed;
}

/* ── Expression inlining analysis (Phase 16) ────────────────────────────── */

/* Returns true if the instruction kind can be emitted as an inline sub-expression.
 * Must be pure AND not require multi-statement emission. */
static bool instr_is_inline_expressible(IronLIR_InstrKind kind) {
    if (!iron_lir_instr_is_pure(kind)) return false;
    /* CALL must not be inlined — emit_expr_to_buf doesn't implement array
     * parameter splitting (pointer+length) or extern string wrapping. */
    if (kind == IRON_LIR_CALL) return false;
    /* LOAD: inlining replaces _vN with the alloca name, minimal benefit;
     * but when the load crosses blocks the inline chain can reference
     * values with suppressed declarations, causing C compilation errors. */
    if (kind == IRON_LIR_LOAD) return false;
    /* Multi-statement emission patterns cannot be inlined as sub-expressions */
    if (kind == IRON_LIR_ARRAY_LIT) return false;
    if (kind == IRON_LIR_INTERP_STRING) return false;
    /* ALLOCA produces an address, not a value expression */
    if (kind == IRON_LIR_ALLOCA) return false;
    /* CONST_STRING emits iron_string_from_literal() which is fine to inline,
     * but string constants are already cheap as named vars — keep separate. */
    if (kind == IRON_LIR_CONST_STRING) return false;
    /* MAKE_CLOSURE emits a multi-statement env struct alloc + capture assignment.
     * emit_expr_to_buf falls back to emit_val for it, so it must not be
     * marked inline-eligible (its result void* would become undeclared). */
    if (kind == IRON_LIR_MAKE_CLOSURE) return false;
    return true;
}

/* Pure builtin function names that are safe to inline (treat as pure calls).
 * These are runtime helpers with no side effects. */
static bool is_pure_builtin(const char *name) {
    if (!name) return false;
    static const char *pure_builtins[] = {
        "abs", "min", "max", "len", "cap",
        "iron_abs", "iron_min", "iron_max",
        "iron_string_concat", "iron_string_eq", "iron_string_cstr",
        "iron_string_len", "iron_string_from_cstr", "iron_string_from_literal",
        NULL
    };
    for (int i = 0; pure_builtins[i]; i++) {
        if (strcmp(name, pure_builtins[i]) == 0) return true;
    }
    return false;
}

/* Phase 1 + 2 function purity analysis.
 * Populates info->func_purity with { func_name -> true } for provably pure functions.
 * Conservative: functions that cannot be proven pure are not added to the map. */
static void compute_func_purity(IronLIR_Module *module, IronLIR_OptimizeInfo *info) {
    if (!module || module->func_count == 0) return;

    /* Phase 1: mark functions with no CALLs and all-pure instructions */
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;

        bool all_pure = true;
        bool has_call = false;
        for (int bi = 0; bi < fn->block_count && all_pure; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count && all_pure; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind == IRON_LIR_CALL) {
                    has_call = true;
                    /* Don't mark impure yet — will check callees in phase 2 */
                } else if (!iron_lir_instr_is_pure(in->kind) &&
                           in->kind != IRON_LIR_RETURN &&
                           in->kind != IRON_LIR_JUMP &&
                           in->kind != IRON_LIR_ALLOCA &&
                           in->kind != IRON_LIR_STORE) {
                    /* Side-effecting non-call instruction (not a structural one) */
                    all_pure = false;
                }
            }
        }
        if (all_pure && !has_call) {
            hmput(info->func_purity, (char*)fn->name, true);
        }
    }

    /* Phase 2: fixpoint — functions with only pure-callee calls */
    bool changed = true;
    while (changed) {
        changed = false;
        for (int fi = 0; fi < module->func_count; fi++) {
            IronLIR_Func *fn = module->funcs[fi];
            if (fn->is_extern || fn->block_count == 0) continue;
            /* Already marked pure — skip */
            if (hmgeti(info->func_purity, (char*)fn->name) >= 0) continue;

            bool all_pure = true;
            for (int bi = 0; bi < fn->block_count && all_pure; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                for (int ii = 0; ii < blk->instr_count && all_pure; ii++) {
                    IronLIR_Instr *in = blk->instrs[ii];
                    if (in->kind == IRON_LIR_CALL) {
                        /* Check if callee is known pure */
                        const char *callee_name = NULL;
                        if (!in->call.func_decl) {
                            IronLIR_ValueId fptr = in->call.func_ptr;
                            if (fptr != IRON_LIR_VALUE_INVALID &&
                                fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                                fn->value_table[fptr] != NULL &&
                                fn->value_table[fptr]->kind == IRON_LIR_FUNC_REF) {
                                callee_name = fn->value_table[fptr]->func_ref.func_name;
                            }
                        } else {
                            callee_name = in->call.func_decl->name;
                        }
                        if (!callee_name) { all_pure = false; break; }
                        bool callee_pure = is_pure_builtin(callee_name) ||
                                          hmgeti(info->func_purity, (char*)callee_name) >= 0;
                        if (!callee_pure) all_pure = false;
                    } else if (!iron_lir_instr_is_pure(in->kind) &&
                               in->kind != IRON_LIR_RETURN &&
                               in->kind != IRON_LIR_JUMP &&
                               in->kind != IRON_LIR_ALLOCA &&
                               in->kind != IRON_LIR_STORE) {
                        all_pure = false;
                    }
                }
            }
            if (all_pure) {
                hmput(info->func_purity, (char*)fn->name, true);
                changed = true;
            }
        }
    }
}

/* The question asked of a place that is about to be written
 * (`$lent_changed`, `$lent_changed_self`, `$lent_changed_whole`, #2420).
 * It names the place by the read the program makes of it and is written
 * from that read's operands (emit_receiver_addr), so it is no use of the
 * read for what follows: a read that had one use keeps it and is written
 * where it is used, as without the question. (Counted, the read was
 * written out as a statement of its own, which changes the C of every
 * such site and does not compile for an element of a captured array of
 * fixed size, #1768.) */
static bool instr_is_place_question(IronLIR_Func *fn, const IronLIR_Instr *in) {
    if (!in || in->kind != IRON_LIR_CALL || in->call.func_decl || in->call.arg_count != 1) return false;
    IronLIR_ValueId fp = in->call.func_ptr;
    if (fp == IRON_LIR_VALUE_INVALID || fp >= (IronLIR_ValueId)arrlen(fn->value_table)) return false;
    const IronLIR_Instr *ref = fn->value_table[fp];
    return ref && ref->kind == IRON_LIR_FUNC_REF && ref->func_ref.func_name &&
           strncmp(ref->func_ref.func_name, "$lent_changed", 13) == 0;
}

/* Compute use-count map for one function.
 * Counts how many times each ValueId is referenced as an operand (including terminators).
 * Populates info->use_counts. */
void iron_lir_compute_use_counts(IronLIR_Func *fn, IronLIR_OptimizeInfo *info) {

    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (instr_is_place_question(fn, in)) continue;
            IronLIR_Operands operands = iron_lir_operands(in);
            IronLIR_ValueId vid;
            while (iron_lir_next_operand(&operands, &vid)) {
                ptrdiff_t idx = hmgeti(info->use_counts, vid);
                if (idx >= 0) {
                    info->use_counts[idx].value++;
                } else {
                    IronLIR_UseCountEntry e; e.key = vid; e.value = 1;
                    hmput(info->use_counts, vid, 1);
                }
            }
        }
    }
    /* A place that only its question names has that one use. */
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (!instr_is_place_question(fn, in)) continue;
            IronLIR_ValueId ops[2] = { in->call.func_ptr, in->call.args[0] };
            for (int k = 0; k < 2; k++)
                if (hmgeti(info->use_counts, ops[k]) < 0) hmput(info->use_counts, ops[k], 1);
        }
    }
}

/* Build value->block map for one function.
 * Maps each defined ValueId to the BlockId of the block that defines it.
 * Populates info->value_block. */
void iron_lir_compute_value_block(IronLIR_Func *fn, IronLIR_OptimizeInfo *info) {
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->id != IRON_LIR_VALUE_INVALID) {
                hmput(info->value_block, in->id, blk->id);
            }
        }
    }
}

/* Build inline-eligible map for one function.
 * An instruction is inline-eligible if:
 *   - its use count is exactly 1
 *   - it is expressible as an inline sub-expression (instr_is_inline_expressible)
 *     OR it is a CALL to a provably-pure function
 *   - it is NOT a stack-array-tracked value
 * Requires use_counts, value_block, and func_purity maps to be populated.
 * Populates info->inline_eligible. */
/* Returns true if instruction kind mutates memory (STORE, SET_INDEX, SET_FIELD,
 * CALL, HEAP_ALLOC, RC_ALLOC, FREE).  Used to detect ordering hazards. */
static bool instr_mutates_memory(IronLIR_InstrKind kind) {
    switch ((int)(kind)) {
    case IRON_LIR_STORE:
    case IRON_LIR_SET_INDEX:
    case IRON_LIR_SET_FIELD:
    case IRON_LIR_CALL:
    case IRON_LIR_HEAP_ALLOC:
    case IRON_LIR_RC_ALLOC:
    /* Phase 28 ARENA-03/04 (Plan 28-04): arena ops bump the arena's
     * bump-pointer / mutate the TLS active-arena stack — treat as
     * memory-mutating so the optimizer never reorders or DCEs them. */
    case IRON_LIR_ARENA_ALLOC:
    case IRON_LIR_ARENA_PUSH:
    case IRON_LIR_ARENA_POP:
    case IRON_LIR_SCOPE_ENTER:
    case IRON_LIR_SCOPE_LEAVE:
    case IRON_LIR_FREE:
    /* PTR_STORE writes through a (fat) pointer — omitting it let the
     * expression inliner move a pure LOAD/GET_FIELD past a store to the
     * same memory (soundness fix): `val a = x; p^ = 2; println(a)` must
     * print the pre-store value. */
    case IRON_LIR_PTR_STORE:
    /* Conservative additions: SPAWN/PARALLEL_FOR/AWAIT run arbitrary code on
     * another thread (or resume after it); RC_RELEASE / WEAK_RC_RELEASE may
     * drop the refcount to zero and run a user destructor that mutates
     * memory. None of these may have a pure load reordered across them. */
    case IRON_LIR_SPAWN:
    case IRON_LIR_PARALLEL_FOR:
    case IRON_LIR_AWAIT:
    case IRON_LIR_RC_RELEASE:
    case IRON_LIR_WEAK_RC_RELEASE:
        return true;
    /* -Wswitch-enum opt-out: predicate is strictly memory-mutating opcodes;
     * every other LIR opcode is intentionally pure from this predicate's
     * perspective. */
    default:
        return false;
    }
}

/* Can evaluating the instruction stop the program: a run-time check of its
 * own (iron_lir_instr_may_trap), a generation check, a slice, or a call,
 * whose callee may have checks of its own even when it is pure. */
static bool instr_may_stop(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (iron_lir_instr_may_trap(fn, in)) return true;
    switch ((int)in->kind) {
    case IRON_LIR_CALL:
    case IRON_LIR_GENCHECK:
    case IRON_LIR_SLICE:
        return true;
    default:
        return false;
    }
}

/* Whether `v` is a slot that the C function has a variable of its own for,
 * holding the value itself. A slot that stands for a captured name has none:
 * it is a field of the environment. The one of a parameter that is passed by
 * reference counts only with `reference_param`. */
static bool slot_is_own_variable(IronLIR_Func *fn, IronLIR_ValueId v, bool reference_param) {
    if (v == IRON_LIR_VALUE_INVALID || v >= (IronLIR_ValueId)arrlen(fn->value_table)) return false;
    IronLIR_Instr *slot = fn->value_table[v];
    return slot && slot->kind == IRON_LIR_ALLOCA && !slot->alloca.global_name && !slot->alloca.is_boxed &&
           (reference_param || !slot->alloca.reference_param) && !iron_lir_slot_capture(fn, slot);
}

/* The subscript that is the only use of `in`, the read of a field that is an
 * array of fixed size or a bounded vector of numbers: `t.kind[i]`, which is
 * read where it lies. NULL for any other instruction. */
static IronLIR_Instr *field_element_read(IronLIR_Func *fn, IronLIR_OptimizeInfo *info, IronLIR_Block *blk,
                                         IronLIR_Instr *in, int *pos) {
    if (in->kind != IRON_LIR_GET_FIELD || !in->type || in->type->kind != IRON_TYPE_ARRAY ||
        !in->type->array.is_bounded || !in->type->array.elem ||
        (!iron_type_is_numeric(in->type->array.elem) && in->type->array.elem->kind != IRON_TYPE_BOOL))
        return NULL;
    ptrdiff_t uc = hmgeti(info->use_counts, in->id);
    if (uc < 0 || info->use_counts[uc].value != 1 || (ptrdiff_t)in->id >= arrlen(fn->value_table) ||
        fn->value_table[in->id] != in)
        return NULL;
    bool after = false;
    for (int i = 0; i < blk->instr_count; i++) {
        IronLIR_Instr *u = blk->instrs[i];
        if (u == in) after = true;
        if (after && u->kind == IRON_LIR_GET_INDEX && u->index.array == in->id) {
            *pos = i;
            return u;
        }
    }
    return NULL;
}

/* Whether every one of the `count` uses of the array value at `ii` is the
 * array of a subscript in the same block: elements are read out of it or
 * stored into it, and nothing asks for the array itself. `last_read` is where
 * the last element is read, or -1 where there are only stores: a store finds
 * the storage from the definition of the value and never reads it. */
static bool only_element_uses(IronLIR_Block *blk, int ii, int count, int *last_read) {
    IronLIR_ValueId v = blk->instrs[ii]->id;
    int found = 0;
    *last_read = -1;
    for (int i = ii + 1; i < blk->instr_count && found < count; i++) {
        IronLIR_Instr *u = blk->instrs[i];
        if ((u->kind != IRON_LIR_GET_INDEX && u->kind != IRON_LIR_SET_INDEX) || u->index.array != v)
            continue;
        found++;
        if (u->kind == IRON_LIR_GET_INDEX) *last_read = i;
    }
    return found == count;
}

/* Whether a load of slot `v`, a value of type `t`, can be written where it is
 * used as the place itself: a local, a global or a captured name. (The slot
 * of a `var` parameter and of a local kept in a cell are read through a
 * macro; they belong to one call.) */
static bool slot_reads_in_place(IronLIR_Func *fn, IronLIR_ValueId v, const Iron_Type *t) {
    if (v == IRON_LIR_VALUE_INVALID || v >= (IronLIR_ValueId)arrlen(fn->value_table)) return false;
    IronLIR_Instr *slot = fn->value_table[v];
    return slot && slot->kind == IRON_LIR_ALLOCA && !slot->alloca.reference_param &&
           !slot->alloca.is_boxed &&
           (!slot->alloca.alloc_type || slot->alloca.alloc_type->kind == t->kind);
}

/* The last instruction of the block that computes the index of an element
 * where C may name that element, or a part of it, by its place. */
typedef struct {
    IronLIR_ValueId key;
    int value;
} PlaceIndexUse;

/* Whether `in` may be written with the place `v` was read from. A number or a
 * Bool is named by its place only where its address is given away; anything else
 * that is done with one is done with the value that was read. */
static bool use_may_name_place(IronLIR_Func *fn, const IronLIR_Instr *in, IronLIR_ValueId v) {
    const IronLIR_Instr *d = v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(fn->value_table)
                             ? fn->value_table[v] : NULL;
    if (!d || !d->type || (!iron_type_is_numeric(d->type) && d->type->kind != IRON_TYPE_BOOL)) return true;
    return in->kind == IRON_LIR_CALL || in->kind == IRON_LIR_ADDR_OF || in->kind == IRON_LIR_SPAWN ||
           in->kind == IRON_LIR_PARALLEL_FOR || in->kind == IRON_LIR_MAKE_CLOSURE;
}

/* Instruction `at` of block `blk` uses `v`. An operation that is given an
 * element by its address (the receiver of a method that changes it, a `var`
 * argument, the pin of a list for a call) is written with the place spelled out
 * again (emit_place_addr), its indexes included: `rows[at[0]].push(f())` names
 * `rows[at[0]]` after `f` has run. The place is where the program names it, so
 * its indexes are the values they had there (manual 7.5.1), and each of them is
 * used here as well (#4083). One that is computed in another block is a value
 * with a name of its own (`excluded`). The place itself is meant to be found
 * here: a list the arguments have made longer is pushed to where it now is. */
static void note_place_indexes(IronLIR_Func *fn, IronLIR_OptimizeInfo *info, IronLIR_BlockId blk, int at,
                               IronLIR_ValueId v, PlaceIndexUse **last_use, IronLIR_InlineEligEntry **excluded) {
    while (v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(fn->value_table)) {
        const IronLIR_Instr *d = fn->value_table[v];
        if (!d) return;
        if (d->kind == IRON_LIR_GET_FIELD) {
            v = d->field.object;
        } else if (d->kind == IRON_LIR_CAST) {
            v = d->cast.value;
        } else if (d->kind == IRON_LIR_GET_INDEX) {
            IronLIR_ValueId index = d->index.index;
            const IronLIR_Instr *id = index < (IronLIR_ValueId)arrlen(fn->value_table)
                                      ? fn->value_table[index] : NULL;
            ptrdiff_t def = id && id->kind != IRON_LIR_CONST_INT ? hmgeti(info->value_block, index) : -1;
            if (def >= 0 && info->value_block[def].value != blk) {
                hmput(*excluded, index, true);
            } else if (def >= 0) {
                ptrdiff_t known = hmgeti(*last_use, index);
                if (known < 0 || (*last_use)[known].value < at) hmput(*last_use, index, at);
            }
            v = d->index.array;
        } else {
            return;
        }
    }
}

void iron_lir_compute_inline_eligible(IronLIR_Func *fn,
                                      IronLIR_OptimizeInfo *info) {
    /* Build exclusion sets for values that must NOT be inlined:
     *   1. Values used by INTERP_STRING parts (referenced by name in format strings)
     *   2. Array-typed values (their companion _len var / .items/.count access needs a named decl)
     *   3. Values used cross-block (def-block != use-block causes undeclared identifiers
     *      because emit_expr_to_buf falls back to emit_val but the declaration was skipped)
     *   4. Values used by MAKE_CLOSURE captures, PARALLEL_FOR range_val/captures, SPAWN
     *      pool_val — emit_instr uses emit_val (template pattern) for these, not
     *      emit_expr_to_buf, so they must retain named variable declarations.
     *   5. Values that have a memory-mutating instruction between their definition and
     *      use site within the same block (ordering hazard: the inlined expression would
     *      read memory after it was modified, producing wrong results).
     *   6. Indexes of a place that is used in another block than the one they are
     *      computed in, or after a memory-mutating instruction (note_place_indexes).
     */

    /* Map: ValueId -> BlockId of (first) use site */
    struct { IronLIR_ValueId key; IronLIR_BlockId value; } *use_site_block = NULL;
    /* Map: ValueId -> instr index of (first) use site within its block */
    struct { IronLIR_ValueId key; int value; }            *use_site_pos  = NULL;
    /* Set of values excluded from inlining */
    IronLIR_InlineEligEntry *excluded = NULL;
    PlaceIndexUse *place_index_use = NULL;

    /* Pass 1: collect exclusions and use-site blocks/positions */
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];

            /* PHI incoming values: emitted as assignments in predecessor blocks.
             * Must not be inline-eligible to ensure declarations exist. */
            if (in->kind == IRON_LIR_PHI) {
                for (int pi = 0; pi < in->phi.count; pi++) {
                    hmput(excluded, in->phi.values[pi], true);
                }
            }

            /* INTERP_STRING parts: referenced by name in format strings */
            if (in->kind == IRON_LIR_INTERP_STRING) {
                for (int pi = 0; pi < in->interp_string.part_count; pi++) {
                    hmput(excluded, in->interp_string.parts[pi], true);
                }
            }

            /* MAKE_CLOSURE captures: emit_instr uses emit_val for these */
            if (in->kind == IRON_LIR_MAKE_CLOSURE) {
                for (int ci = 0; ci < in->make_closure.capture_count; ci++) {
                    hmput(excluded, in->make_closure.captures[ci], true);
                }
            }

            /* PARALLEL_FOR range_val and captures: emit_instr uses emit_val */
            if (in->kind == IRON_LIR_PARALLEL_FOR) {
                if (in->parallel_for.pool_val != IRON_LIR_VALUE_INVALID)
                    hmput(excluded, in->parallel_for.pool_val, true);
                if (in->parallel_for.range_val != IRON_LIR_VALUE_INVALID)
                    hmput(excluded, in->parallel_for.range_val, true);
                for (int ci = 0; ci < in->parallel_for.capture_count; ci++) {
                    hmput(excluded, in->parallel_for.captures[ci], true);
                }
            }

            /* SPAWN pool_val: emit_instr uses emit_val */
            if (in->kind == IRON_LIR_SPAWN) {
                if (in->spawn.pool_val != IRON_LIR_VALUE_INVALID)
                    hmput(excluded, in->spawn.pool_val, true);
            }

            /* rc / weak rc operands are emitted by name, some of them
             * twice (a nullable release reads .has_value and .value). */
            if (in->kind == IRON_LIR_RC_RETAIN)
                hmput(excluded, in->rc_retain.target, true);
            else if (in->kind == IRON_LIR_RC_RELEASE)
                hmput(excluded, in->rc_release.target, true);
            else if (in->kind == IRON_LIR_WEAK_RC_RETAIN)
                hmput(excluded, in->weak_rc_retain.target, true);
            else if (in->kind == IRON_LIR_WEAK_RC_RELEASE)
                hmput(excluded, in->weak_rc_release.target, true);
            else if (in->kind == IRON_LIR_WEAK_RC_DOWNGRADE)
                hmput(excluded, in->weak_rc_downgrade.source, true);
            else if (in->kind == IRON_LIR_WEAK_RC_UPGRADE)
                hmput(excluded, in->weak_rc_upgrade.source, true);

            /* 2026-07 remediation (4.2 boundary_field_pointer): ADDR_OF
             * references its target by NAME (emit_val) in the non-field
             * emit branches; a suppressed (inlined) declaration produced
             * `&_vN` with _vN undeclared — invalid C. GET_FIELD targets
             * are re-emitted in place by the ADDR_OF arm, but exclude ALL
             * targets so every named reference is guaranteed a declaration. */
            if (in->kind == IRON_LIR_ADDR_OF) {
                if (in->addr_of.target != IRON_LIR_VALUE_INVALID)
                    hmput(excluded, in->addr_of.target, true);
            }

            /* ARRAY_LIT elements: C initializer lists require all referenced values
             * to be already declared — exclude from inlining to prevent forward-ref. */
            if (in->kind == IRON_LIR_ARRAY_LIT) {
                for (int i = 0; i < in->array_lit.element_count; i++) {
                    hmput(excluded, in->array_lit.elements[i], true);
                }
                /* Phase 41: Interface array literals become split collections.
                 * Exclude the ARRAY_LIT itself from inlining. */
                if (in->array_lit.elem_type &&
                    in->array_lit.elem_type->kind == IRON_TYPE_INTERFACE) {
                    hmput(excluded, in->id, true);
                }
            }

            /* An element of a view is read by a statement of its own, once.
             * The C of some users names an operand twice (the index of a list
             * element: once in the check, once in the access), and the bytes
             * behind a view may change between two reads: those of a mapped
             * file (#3610), or a buffer that foreign code fills. */
            if (in->kind == IRON_LIR_GET_INDEX && in->id != IRON_LIR_VALUE_INVALID) {
                IronLIR_ValueId from = in->index.array;
                Iron_Type *from_t = NULL;
                if (from < (IronLIR_ValueId)arrlen(fn->value_table) && fn->value_table[from])
                    from_t = fn->value_table[from]->type;
                else if (from >= 1 && from <= (IronLIR_ValueId)fn->param_count)
                    from_t = fn->params[from - 1].type;
                if (from_t && from_t->kind == IRON_TYPE_VIEW) hmput(excluded, in->id, true);
            }

            /* Phase 41: GET_INDEX on interface-typed array → split collection lookup
             * (switch statement, can't be inlined). Exclude the result. */
            if (in->kind == IRON_LIR_GET_INDEX) {
                IronLIR_ValueId arr_vid = in->index.array;
                if (arr_vid != IRON_LIR_VALUE_INVALID &&
                    arr_vid < (IronLIR_ValueId)arrlen(fn->value_table) &&
                    fn->value_table[arr_vid]) {
                    Iron_Type *arr_t = fn->value_table[arr_vid]->type;
                    if (arr_t && arr_t->kind == IRON_TYPE_ARRAY &&
                        arr_t->array.elem &&
                        arr_t->array.elem->kind == IRON_TYPE_INTERFACE) {
                        hmput(excluded, in->id, true);
                    }
                }
            }

            /* STORE to interface-typed alloca: exclude LOAD results from the
             * same alloca from inlining. Interface wrapping happens at the
             * STORE site; inlining the LOAD bypasses the wrapping and produces
             * a concrete type where an interface type is expected. */
            if (in->kind == IRON_LIR_STORE) {
                IronLIR_Instr *ptr_instr = fn->value_table[in->store.ptr];
                if (ptr_instr && ptr_instr->type &&
                    ptr_instr->type->kind == IRON_TYPE_INTERFACE) {
                    /* Exclude the stored value to ensure it goes through alloca */
                    hmput(excluded, in->store.value, true);
                    hmput(excluded, in->store.ptr, true);
                }
            }
            /* LOAD from interface alloca: the LOAD result must not be inlined
             * because it carries the interface type. */
            if (in->kind == IRON_LIR_LOAD) {
                IronLIR_Instr *ptr_instr = fn->value_table[in->load.ptr];
                if (ptr_instr && ptr_instr->type &&
                    ptr_instr->type->kind == IRON_TYPE_INTERFACE) {
                    hmput(excluded, in->id, true);
                }
            }

            /* An argument the callee may take a view of (#2781) is given
             * by the address of the place it was read from. Where that is
             * no place (a value built for the call, the object a field is
             * read out of) the address is of the variable that holds the
             * value, which lives as long as this function runs: written
             * out where it is used it would be a temporary of the call. */
            if (in->kind == IRON_LIR_CALL && in->call.lends_source && in->call.args_by_addr) {
                for (int ai = 0; ai < in->call.arg_count; ai++) {
                    if (!in->call.args_by_addr[ai]) continue;
                    IronLIR_ValueId v = in->call.args[ai];
                    for (int depth = 0; depth < 256; depth++) {
                        IronLIR_Instr *d = v != IRON_LIR_VALUE_INVALID &&
                                           v < (IronLIR_ValueId)arrlen(fn->value_table)
                                           ? fn->value_table[v] : NULL;
                        if (!d) break;
                        if (d->kind == IRON_LIR_GET_FIELD) v = d->field.object;
                        else if (d->kind == IRON_LIR_GET_INDEX) v = d->index.array;
                        else if (d->kind == IRON_LIR_CAST) v = d->cast.value;
                        else {
                            if (d->kind != IRON_LIR_LOAD && d->kind != IRON_LIR_ALLOCA)
                                hmput(excluded, v, true);
                            break;
                        }
                    }
                }
            }

            /* Values captured by a spawn / parallel-for / closure are copied
             * into the task's environment by name (emit_c writes
             * `_env->x = _vN`), never reconstructed inline: a single-use
             * captured value marked inline-eligible lost its declaration and
             * the env store referenced an undeclared `_vN`. */
            if (in->kind == IRON_LIR_SPAWN) {
                for (int ci = 0; ci < in->spawn.capture_count; ci++)
                    hmput(excluded, in->spawn.captures[ci], true);
            } else if (in->kind == IRON_LIR_PARALLEL_FOR) {
                for (int ci = 0; ci < in->parallel_for.capture_count; ci++)
                    hmput(excluded, in->parallel_for.captures[ci], true);
            } else if (in->kind == IRON_LIR_MAKE_CLOSURE) {
                for (int ci = 0; ci < in->make_closure.capture_count; ci++)
                    hmput(excluded, in->make_closure.captures[ci], true);
            }

            /* Record use-site block/position for all operands; mark cross-block uses.
             * (The question asked of a place is the use site of a value
             * only where the value has no other, below.) */
            IronLIR_Operands named = iron_lir_operands(in);
            IronLIR_ValueId op;
            while (iron_lir_next_operand(&named, &op))
                if (use_may_name_place(fn, in, op))
                    note_place_indexes(fn, info, blk->id, ii, op, &place_index_use, &excluded);
            if (instr_is_place_question(fn, in)) continue;
            IronLIR_Operands operands = iron_lir_operands(in);
            while (iron_lir_next_operand(&operands, &op)) {
                ptrdiff_t ub_idx = hmgeti(use_site_block, op);
                if (ub_idx < 0) {
                    /* First use: record block and position */
                    hmput(use_site_block, op, blk->id);
                    hmput(use_site_pos,   op, ii);
                } else {
                    /* Subsequent use: if in different block, exclude */
                    if ((IronLIR_BlockId)use_site_block[ub_idx].value != blk->id) {
                        hmput(excluded, op, true);
                    }
                    /* Multiple uses in same block → not single-use, already caught
                     * by use_count check in Pass 2 */
                }
            }
        }
    }

    /* The reads that only a question names (the place read a second
     * time, after an assignment that replaced it). */
    IronLIR_ValueId *asked_only = NULL;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (!instr_is_place_question(fn, in)) continue;
            IronLIR_ValueId ops[2] = { in->call.func_ptr, in->call.args[0] };
            for (int k = 0; k < 2; k++) {
                if (hmgeti(use_site_block, ops[k]) >= 0) continue;
                hmput(use_site_block, ops[k], blk->id);
                hmput(use_site_pos, ops[k], ii);
                if (k == 1) arrput(asked_only, ops[k]);
            }
        }
    }

    /* Those reads and the ones below them that have no other use: they are
     * never written where they stand (below). */
    struct { IronLIR_ValueId key; bool value; } *asked_reads = NULL;
    for (ptrdiff_t ai = 0; ai < arrlen(asked_only); ai++) {
        IronLIR_ValueId v = asked_only[ai];
        for (int depth = 0; depth < 64 && v != IRON_LIR_VALUE_INVALID &&
                            v < (IronLIR_ValueId)arrlen(fn->value_table); depth++) {
            IronLIR_Instr *d = fn->value_table[v];
            ptrdiff_t uc = hmgeti(info->use_counts, v);
            if (!d || uc < 0 || info->use_counts[uc].value != 1) break;
            if (d->kind != IRON_LIR_GET_FIELD && d->kind != IRON_LIR_GET_INDEX) break;
            hmput(asked_reads, v, true);
            v = d->kind == IRON_LIR_GET_FIELD ? d->field.object : d->index.array;
        }
    }
    arrfree(asked_only);

    /* Values whose evaluation can stop the program, counting the operands
     * folded into them: an inlined value is evaluated where it is used, so
     * it carries its operands' checks there. Filled in program order, so an
     * operand is decided before its user. */
    struct { IronLIR_ValueId key; bool value; } *stops = NULL;
    /* The ones among them that carry the bounds check of an element read,
     * their own or one of an operand folded into them. */
    struct { IronLIR_ValueId key; bool value; } *checks_index = NULL;
    /* The ones among them that carry a check of a place read where it lies
     * (place_read below), which would otherwise stand where the place was
     * copied: the place itself and every value it is folded into. */
    struct { IronLIR_ValueId key; bool value; } *carries_place = NULL;

    /* Pass 2: mark eligible instructions */
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->id == IRON_LIR_VALUE_INVALID) continue;
            bool may_stop = instr_may_stop(fn, in);
            bool has_index_check = in->kind == IRON_LIR_GET_INDEX && !in->index.bounds_elide &&
                                   !in->index.bounds_unchecked;
            bool moves_place = false;   /* a place read where it lies is folded into it */
            {
                IronLIR_Operands ops = iron_lir_operands(in);
                IronLIR_ValueId op;
                while (iron_lir_next_operand(&ops, &op)) {
                    if (hmgeti(info->inline_eligible, op) < 0) continue;
                    if (hmgeti(stops, op) >= 0) may_stop = true;
                    if (hmgeti(checks_index, op) >= 0) has_index_check = true;
                    if (hmgeti(carries_place, op) >= 0) moves_place = true;
                }
            }
            if (may_stop) hmput(stops, in->id, true);
            if (has_index_check) hmput(checks_index, in->id, true);

            /* Must have exactly one use, unless it is an array whose
             * elements alone are used. */
            int read_pos = -1;      /* of the last subscript that reads the value where it lies */
            ptrdiff_t uc_idx = hmgeti(info->use_counts, in->id);
            if (uc_idx < 0) continue;
            bool inline_array = in->type && in->type->kind == IRON_TYPE_ARRAY && in->type->array.is_bounded &&
                                (in->kind == IRON_LIR_LOAD || in->kind == IRON_LIR_GET_FIELD) &&
                                (ptrdiff_t)in->id < arrlen(fn->value_table) &&
                                fn->value_table[in->id] == in &&
                                info->use_counts[uc_idx].value > 0 &&
                                only_element_uses(blk, ii, info->use_counts[uc_idx].value, &read_pos);
            if (info->use_counts[uc_idx].value != 1 && !inline_array) continue;

            /* Skip stack-array-tracked values */
            if (info->stack_array_ids &&
                hmgeti(info->stack_array_ids, in->id) >= 0) continue;

            /* Skip explicitly excluded values */
            if (hmgeti(excluded, in->id) >= 0) continue;

            /* An unused instruction that may trap is emitted where it is
             * (it has no use to be folded into). */
            if (hmgeti(use_site_block, in->id) < 0 && iron_lir_instr_may_trap(fn, in))
                continue;

            /* Skip cross-block: use site must be same block as definition */
            {
                ptrdiff_t ub_idx = hmgeti(use_site_block, in->id);
                if (ub_idx >= 0 &&
                    (IronLIR_BlockId)use_site_block[ub_idx].value != blk->id) {
                    continue;
                }
            }

            /* Most array representations have a named length or backing store.
             * A fixed array or bounded vector stores its length and elements
             * together, and so does an object or a tuple that keeps one in a
             * field. A value of such a type that is only looked into (the
             * array an element is read from or stored into, the object a
             * field is read from) stands for the place it was read from: it
             * is not copied out first. A copy reads every element, also the
             * ones other turns of a parallel `for` are writing (#2418). */
            bool indexed_bvec_load = false;
            bool place_read = false;    /* looked into where it lies */
            bool place_unread = false;  /* only names where a store goes */
            int field_pos = -1;
            if (field_element_read(fn, info, blk, in, &field_pos)) {
                indexed_bvec_load = true;
                read_pos = field_pos;
            } else if (in->kind == IRON_LIR_LOAD && in->type &&
                       (in->type->kind == IRON_TYPE_OBJECT || in->type->kind == IRON_TYPE_TUPLE) &&
                       (ptrdiff_t)in->id < arrlen(fn->value_table) && fn->value_table[in->id] == in) {
                /* So is the object the field is in: nothing else of it is
                 * asked for. */
                ptrdiff_t use = hmgeti(use_site_pos, in->id);
                IronLIR_Instr *user = use >= 0 ? blk->instrs[use_site_pos[use].value] : NULL;
                if (user && user->kind == IRON_LIR_GET_FIELD && user->field.object == in->id) {
                    if (slot_is_own_variable(fn, in->load.ptr, true) &&
                        field_element_read(fn, info, blk, user, &read_pos))
                        indexed_bvec_load = true;
                    else if (iron_type_stores_inline_array(in->type) &&
                             slot_reads_in_place(fn, in->load.ptr, in->type))
                        place_read = true;
                }
            }
            if (!indexed_bvec_load && in->type && in->type->kind == IRON_TYPE_ARRAY) {
                /* (SSA may point this ID at an alias of the actual load,
                 * whose phi slot can be gone by the time C is emitted:
                 * `inline_array` asks for the definition itself.) */
                if (!inline_array) continue;
                if (in->kind == IRON_LIR_LOAD && !slot_reads_in_place(fn, in->load.ptr, in->type)) continue;
                if (read_pos >= 0) place_read = true;
                else place_unread = true;
            }

            /* Skip ordering hazard: if any memory-mutating instruction exists
             * between this value's definition (ii) and its use site within the
             * same block, inlining would read memory after mutation. A value
             * that can stop the program is not moved past another one that
             * can either: which check fires first is observable (manual
             * 7.5), so `val q = a / z; val v = xs[i]; f(v + q)` must report
             * the division, not the index. Nor is a bounds check moved past
             * a read whose own check was left out because an earlier one
             * covers it: that may be this one, and the read would run
             * before it, or beside it in one C expression, whose operands
             * C evaluates in any order (#2958). */
            {
                ptrdiff_t up_idx = hmgeti(use_site_pos, in->id);
                if (up_idx >= 0) {
                    int use_pos = read_pos >= 0 ? read_pos : use_site_pos[up_idx].value;
                    /* (the store that uses it may be covered too:
                     * `xs[i] = xs[i] + 1`) */
                    IronLIR_Instr *user = blk->instrs[use_pos];
                    bool hazard = has_index_check && user->kind == IRON_LIR_SET_INDEX &&
                                  user->index.bounds_elide && !user->index.bounds_in_range;
                    ptrdiff_t placed = hmgeti(place_index_use, in->id);
                    if (placed >= 0 && place_index_use[placed].value > use_pos) {
                        use_pos = place_index_use[placed].value;
                        user = blk->instrs[use_pos];
                        hazard = hazard || (has_index_check && user->kind == IRON_LIR_SET_INDEX &&
                                            user->index.bounds_elide && !user->index.bounds_in_range);
                    }
                    for (int ki = ii + 1; ki < use_pos && !hazard && !place_unread; ki++) {
                        IronLIR_Instr *k = blk->instrs[ki];
                        if (has_index_check && k->kind == IRON_LIR_GET_INDEX && k->index.bounds_elide &&
                            !k->index.bounds_in_range) {
                            hazard = true;
                            break;
                        }
                        /* (it writes nothing, and where it stops the
                         * program the value is not read) */
                        if (instr_is_place_question(fn, k)) continue;
                        if (k->id != IRON_LIR_VALUE_INVALID && hmgeti(asked_reads, k->id) >= 0) continue;
                        if (instr_mutates_memory(k->kind)) {
                            hazard = true;
                        } else if (may_stop && (place_read || moves_place) && k->kind == IRON_LIR_GET_INDEX &&
                                   k->index.bounds_elide && !k->index.bounds_unchecked) {
                            /* A read whose check was left out because a
                             * check before it covers it: that check may be
                             * one this place carries, which must come first
                             * (`shelves[i].xs[shelves[i].k] = v`). The same
                             * for what the place is folded into: the element
                             * and its field take the check with them. */
                            hazard = true;
                        } else if (may_stop &&
                                   (instr_may_stop(fn, k) ||
                                    (k->id != IRON_LIR_VALUE_INVALID && hmgeti(stops, k->id) >= 0))) {
                            hazard = true;
                        }
                    }
                    if (hazard) continue;
                }
            }

            bool eligible = false;
            if (indexed_bvec_load || place_read || place_unread || instr_is_inline_expressible(in->kind)) {
                eligible = true;
                /* GET_INDEX/GET_FIELD: if the object/array operand is a function
                 * parameter (not in value_table), emit_expr_to_buf's inline path
                 * cannot determine the type and falls back to emit_val(_vN) without
                 * ever emitting a declaration.  Mark such operands NOT inline-eligible
                 * so the emitter emits a proper named variable declaration. */
                if (in->kind == IRON_LIR_GET_INDEX) {
                    IronLIR_ValueId arr = in->index.array;
                    if (arr == IRON_LIR_VALUE_INVALID ||
                        (ptrdiff_t)arr >= arrlen(fn->value_table) ||
                        fn->value_table[arr] == NULL) {
                        eligible = false;
                    }
                }
                if (in->kind == IRON_LIR_GET_FIELD && !indexed_bvec_load) {
                    IronLIR_ValueId obj = in->field.object;
                    if (obj == IRON_LIR_VALUE_INVALID ||
                        (ptrdiff_t)obj >= arrlen(fn->value_table) ||
                        fn->value_table[obj] == NULL) {
                        eligible = false;
                    }
                }
                /* CONSTRUCT with boxed payload fields cannot be inlined:
                 * the statement emitter needs to pre-emit malloc statements. */
                if (eligible && in->kind == IRON_LIR_CONSTRUCT &&
                    in->construct.type &&
                    in->construct.type->kind == IRON_TYPE_ENUM &&
                    in->construct.type->enu.payload_is_boxed) {
                    Iron_EnumDecl *ced = in->construct.type->enu.decl;
                    if (ced) {
                        for (int vi = 0; vi < ced->variant_count && eligible; vi++) {
                            /* PROT-03 row 33 (AUDIT-01 M-severity): loop-bound
                             * + non-NULL assert before the Iron_EnumVariant
                             * cast in the inline-eligibility CONSTRUCT scan. */
                            assert(vi >= 0 && vi < ced->variant_count);
                            assert(ced->variants[vi] != NULL);
                            Iron_EnumVariant *cev = (Iron_EnumVariant *)ced->variants[vi];
                            if (in->construct.type->enu.payload_is_boxed[vi]) {
                                for (int pk = 0; pk < cev->payload_count && eligible; pk++) {
                                    if (in->construct.type->enu.payload_is_boxed[vi][pk]) {
                                        eligible = false;
                                    }
                                }
                            }
                        }
                    }
                }
            } else if (in->kind == IRON_LIR_CALL) {
                /* Check if callee is pure */
                const char *callee_name = NULL;
                if (!in->call.func_decl) {
                    IronLIR_ValueId fptr = in->call.func_ptr;
                    if (fptr != IRON_LIR_VALUE_INVALID &&
                        fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                        fn->value_table[fptr] != NULL &&
                        fn->value_table[fptr]->kind == IRON_LIR_FUNC_REF) {
                        callee_name = fn->value_table[fptr]->func_ref.func_name;
                    }
                } else {
                    callee_name = in->call.func_decl->name;
                }
                if (callee_name) {
                    eligible = is_pure_builtin(callee_name) ||
                               (info->func_purity &&
                                hmgeti(info->func_purity, (char*)callee_name) >= 0);
                }
            }

            if (eligible) {
                hmput(info->inline_eligible, in->id, true);
                if (may_stop && (place_read || moves_place)) hmput(carries_place, in->id, true);
            }
        }
    }
    /* A read that only a question names is never written as a value: the
     * question writes the address of the place from the operands of the
     * read (emit_receiver_addr). So the read is no statement of its own,
     * whatever its type, and neither are the reads below it that have no
     * other use: a statement would copy the value out for nothing, and
     * for a part of a captured array of fixed size it does not compile
     * (#1768). */
    for (ptrdiff_t ai = 0; ai < hmlen(asked_reads); ai++)
        hmput(info->inline_eligible, asked_reads[ai].key, true);
    hmfree(asked_reads);
    hmfree(use_site_block);
    hmfree(use_site_pos);
    hmfree(place_index_use);
    hmfree(excluded);
    hmfree(stops);
    hmfree(checks_index);
    hmfree(carries_place);
}

/* ── Strength reduction pass (Phase 17-02) ───────────────────────────────── */

/* Rebuild the preds/succs arrays for all blocks in the function by scanning
 * terminator instructions (JUMP, BRANCH, SWITCH).
 * This is required before domtree/loop analysis since the IR constructors do
 * not auto-populate these edges. */
static void rebuild_cfg_edges(IronLIR_Func *fn) {
    /* Clear existing edges */
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        arrfree(blk->succs);
        arrfree(blk->preds);
        blk->succs = NULL;
        blk->preds = NULL;
    }

    /* Scan terminators and build edge lists */
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *instr = blk->instrs[ii];
            switch ((int)(instr->kind)) {
            case IRON_LIR_JUMP: {
                IronLIR_BlockId target = instr->jump.target;
                arrput(blk->succs, target);
                IronLIR_Block *tblk = find_block(fn, target);
                if (tblk) arrput(tblk->preds, blk->id);
                break;
            }
            case IRON_LIR_BRANCH: {
                IronLIR_BlockId then_id = instr->branch.then_block;
                IronLIR_BlockId else_id = instr->branch.else_block;
                arrput(blk->succs, then_id);
                arrput(blk->succs, else_id);
                IronLIR_Block *tb = find_block(fn, then_id);
                IronLIR_Block *eb = find_block(fn, else_id);
                if (tb) arrput(tb->preds, blk->id);
                if (eb) arrput(eb->preds, blk->id);
                break;
            }
            case IRON_LIR_SWITCH: {
                IronLIR_BlockId def_id = instr->sw.default_block;
                arrput(blk->succs, def_id);
                IronLIR_Block *db = find_block(fn, def_id);
                if (db) arrput(db->preds, blk->id);
                for (int ci = 0; ci < instr->sw.case_count; ci++) {
                    IronLIR_BlockId cid = instr->sw.case_blocks[ci];
                    arrput(blk->succs, cid);
                    IronLIR_Block *cb = find_block(fn, cid);
                    if (cb) arrput(cb->preds, blk->id);
                }
                break;
            }
            /* -Wswitch-enum opt-out: post-optimization CFG rebuild only
             * cares about terminator opcodes; non-terminators add no edges. */
            default:
                break;
            }
        }
    }
}

void iron_lir_rebuild_cfg_edges(IronLIR_Func *fn) { rebuild_cfg_edges(fn); }

/* Build reverse post-order (RPO) of blocks by DFS from entry (fn->blocks[0]).
 * Returns a stb_ds array of BlockIds in RPO order. Caller must arrfree(). */
static IronLIR_BlockId *build_rpo(IronLIR_Func *fn) {
    if (fn->block_count == 0) return NULL;

    /* Visited set: BlockId -> bool */
    struct { IronLIR_BlockId key; bool value; } *visited = NULL;
    /* Post-order accumulator (we'll reverse it) */
    IronLIR_BlockId *postorder = NULL;

    /* Iterative DFS using an explicit stack */
    /* Stack entry: block_id and successor index (for iterative post-order) */
    typedef struct { IronLIR_BlockId bid; int succ_idx; } StackFrame;
    StackFrame *stack = NULL;

    IronLIR_BlockId entry_id = fn->blocks[0]->id;
    StackFrame sf; sf.bid = entry_id; sf.succ_idx = 0;
    arrput(stack, sf);
    hmput(visited, entry_id, true);

    while (arrlen(stack) > 0) {
        StackFrame *top = &stack[arrlen(stack) - 1];
        IronLIR_Block *blk = find_block(fn, top->bid);
        if (!blk || top->succ_idx >= (int)arrlen(blk->succs)) {
            /* All successors visited — emit this block to post-order */
            arrput(postorder, top->bid);
            arrpop(stack);
        } else {
            IronLIR_BlockId succ_id = blk->succs[top->succ_idx++];
            if (hmgeti(visited, succ_id) < 0) {
                hmput(visited, succ_id, true);
                StackFrame nsf; nsf.bid = succ_id; nsf.succ_idx = 0;
                arrput(stack, nsf);
            }
        }
    }

    /* Reverse post-order = reverse of postorder array */
    IronLIR_BlockId *rpo = NULL;
    for (int i = (int)arrlen(postorder) - 1; i >= 0; i--) {
        arrput(rpo, postorder[i]);
    }

    hmfree(visited);
    arrfree(postorder);
    arrfree(stack);
    return rpo;
}

/* Build dominator tree using the iterative algorithm.
 * Returns a stb_ds hashmap: BlockId -> idom BlockId.
 * Caller must hmfree() the result. */
static IronLIR_DomEntry *build_domtree(IronLIR_Func *fn) {
    if (fn->block_count == 0) return NULL;

    IronLIR_DomEntry *idom = NULL;
    IronLIR_BlockId entry_id = fn->blocks[0]->id;

    /* Build RPO for traversal order */
    IronLIR_BlockId *rpo = build_rpo(fn);
    int rpo_len = (int)arrlen(rpo);
    if (rpo_len == 0) { arrfree(rpo); return NULL; }

    /* Build RPO index map: BlockId -> position in RPO (for intersection walk) */
    struct { IronLIR_BlockId key; int value; } *rpo_idx = NULL;
    for (int i = 0; i < rpo_len; i++) {
        hmput(rpo_idx, rpo[i], i);
    }

    /* Initialize: idom[entry] = entry, all others undefined */
    hmput(idom, entry_id, entry_id);

    bool changed = true;
    while (changed) {
        changed = false;
        /* Process blocks in RPO order (skip entry) */
        for (int ri = 1; ri < rpo_len; ri++) {
            IronLIR_BlockId bid = rpo[ri];
            IronLIR_Block *blk  = find_block(fn, bid);
            if (!blk) continue;

            /* Find first processed predecessor */
            IronLIR_BlockId new_idom = 0;
            bool found_first = false;

            for (int pi = 0; pi < (int)arrlen(blk->preds); pi++) {
                IronLIR_BlockId pred = blk->preds[pi];
                if (hmgeti(idom, pred) >= 0) {
                    /* This predecessor has been processed */
                    if (!found_first) {
                        new_idom = pred;
                        found_first = true;
                    } else {
                        /* Intersection: walk up from both until they meet */
                        IronLIR_BlockId a = new_idom;
                        IronLIR_BlockId b = pred;
                        while (a != b) {
                            /* Walk the one with higher RPO index (further from entry) up */
                            ptrdiff_t ai = hmgeti(rpo_idx, a);
                            ptrdiff_t bi = hmgeti(rpo_idx, b);
                            int a_pos = (ai >= 0) ? rpo_idx[ai].value : rpo_len;
                            int b_pos = (bi >= 0) ? rpo_idx[bi].value : rpo_len;
                            while (a_pos > b_pos) {
                                ptrdiff_t idom_idx = hmgeti(idom, a);
                                if (idom_idx < 0) break;
                                a = idom[idom_idx].value;
                                ptrdiff_t ai2 = hmgeti(rpo_idx, a);
                                a_pos = (ai2 >= 0) ? rpo_idx[ai2].value : rpo_len;
                            }
                            while (b_pos > a_pos) {
                                ptrdiff_t idom_idx = hmgeti(idom, b);
                                if (idom_idx < 0) break;
                                b = idom[idom_idx].value;
                                ptrdiff_t bi2 = hmgeti(rpo_idx, b);
                                b_pos = (bi2 >= 0) ? rpo_idx[bi2].value : rpo_len;
                            }
                        }
                        new_idom = a;
                    }
                }
            }

            if (found_first) {
                ptrdiff_t cur_idx = hmgeti(idom, bid);
                if (cur_idx < 0 || idom[cur_idx].value != new_idom) {
                    hmput(idom, bid, new_idom);
                    changed = true;
                }
            }
        }
    }

    hmfree(rpo_idx);
    arrfree(rpo);
    return idom;
}

/* Returns true if block 'a' dominates block 'b' in the given idom tree. */
static bool dominates(IronLIR_DomEntry *idom, IronLIR_BlockId a, IronLIR_BlockId b) {
    IronLIR_BlockId cur = b;
    int limit = 1000; /* cycle guard */
    while (limit-- > 0) {
        if (cur == a) return true;
        ptrdiff_t idx = hmgeti(idom, cur);
        if (idx < 0) return false;
        IronLIR_BlockId parent = idom[idx].value;
        if (parent == cur) return (cur == a); /* reached root */
        cur = parent;
    }
    return false;
}

/* Detect loop induction variable in latch block.
 * Looks for STORE to alloca where stored value traces to ADD(LOAD(same_alloca), CONST_INT).
 * Returns the alloca ID, or IRON_LIR_VALUE_INVALID if not found. */
static IronLIR_ValueId detect_indvar(IronLIR_Func *fn, IronLIR_Block *latch) {
    for (int ii = 0; ii < latch->instr_count; ii++) {
        IronLIR_Instr *instr = latch->instrs[ii];
        if (instr->kind != IRON_LIR_STORE) continue;

        IronLIR_ValueId ptr   = instr->store.ptr;
        IronLIR_ValueId val   = instr->store.value;

        /* ptr must be an ALLOCA */
        if ((ptrdiff_t)ptr >= arrlen(fn->value_table) || !fn->value_table[ptr]) continue;
        if (fn->value_table[ptr]->kind != IRON_LIR_ALLOCA) continue;
        /* A counter other code can write (a global, a `var` parameter) does
         * not count by the step alone (#4027). */
        if (lir_slot_is_shared(fn, ptr)) continue;

        /* val must be ADD(LOAD(ptr), CONST_INT) or ADD(CONST_INT, LOAD(ptr)) */
        if ((ptrdiff_t)val >= arrlen(fn->value_table) || !fn->value_table[val]) continue;
        IronLIR_Instr *val_instr = fn->value_table[val];
        if (val_instr->kind != IRON_LIR_ADD) continue;

        IronLIR_ValueId left  = val_instr->binop.left;
        IronLIR_ValueId right = val_instr->binop.right;

        /* Check if left is LOAD(ptr) and right is CONST_INT, or vice versa */
        bool left_is_load_ptr = false;
        bool right_is_load_ptr = false;
        bool right_is_const = false;
        bool left_is_const = false;

        if ((ptrdiff_t)left < arrlen(fn->value_table) && fn->value_table[left]) {
            IronLIR_Instr *li = fn->value_table[left];
            if (li->kind == IRON_LIR_LOAD && li->load.ptr == ptr) left_is_load_ptr = true;
            if (li->kind == IRON_LIR_CONST_INT) left_is_const = true;
        }
        if ((ptrdiff_t)right < arrlen(fn->value_table) && fn->value_table[right]) {
            IronLIR_Instr *ri = fn->value_table[right];
            if (ri->kind == IRON_LIR_LOAD && ri->load.ptr == ptr) right_is_load_ptr = true;
            if (ri->kind == IRON_LIR_CONST_INT) right_is_const = true;
        }

        if ((left_is_load_ptr && right_is_const) ||
            (right_is_load_ptr && left_is_const)) {
            return ptr;
        }
    }
    return IRON_LIR_VALUE_INVALID;
}

/* Build loop info for all natural loops in a function.
 * Returns a stb_ds array of IronLIR_LoopInfo structs.
 * Caller must free: for each loop, hmfree(loop.body_blocks); then arrfree(loops). */
static IronLIR_LoopInfo *build_loop_info(IronLIR_Func *fn, IronLIR_DomEntry *idom,
                                         int *loop_count_out) {
    IronLIR_LoopInfo *loops = NULL;
    *loop_count_out = 0;
    if (!idom || fn->block_count == 0) return NULL;

    /* Find all back edges: b -> s where s dominates b */
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int si = 0; si < (int)arrlen(blk->succs); si++) {
            IronLIR_BlockId succ_id = blk->succs[si];
            /* Check if succ dominates blk -> back edge */
            if (!dominates(idom, succ_id, blk->id)) continue;

            /* Found back edge: blk is latch, succ_id is header */
            IronLIR_LoopInfo loop;
            memset(&loop, 0, sizeof(loop));
            loop.header    = succ_id;
            loop.latch     = blk->id;
            loop.preheader = 0;
            loop.body_blocks = NULL;
            loop.indvar_alloca = IRON_LIR_VALUE_INVALID;
            loop.indvar_step   = IRON_LIR_VALUE_INVALID;
            loop.indvar_init   = IRON_LIR_VALUE_INVALID;
            loop.parent = NULL;

            /* Collect loop body: all blocks from which latch is reachable
             * without going through the header. Start from latch, walk preds. */
            hmput(loop.body_blocks, succ_id, true);   /* header is in the loop */
            hmput(loop.body_blocks, blk->id, true);   /* latch is in the loop */

            /* Worklist: blocks to process */
            IronLIR_BlockId *worklist = NULL;
            arrput(worklist, blk->id);

            while (arrlen(worklist) > 0) {
                IronLIR_BlockId cur = worklist[arrlen(worklist) - 1];
                arrpop(worklist);
                IronLIR_Block *cur_blk = find_block(fn, cur);
                if (!cur_blk) continue;

                for (int pi = 0; pi < (int)arrlen(cur_blk->preds); pi++) {
                    IronLIR_BlockId pred_id = cur_blk->preds[pi];
                    if (hmgeti(loop.body_blocks, pred_id) < 0) {
                        hmput(loop.body_blocks, pred_id, true);
                        if (pred_id != succ_id) { /* don't go above header */
                            arrput(worklist, pred_id);
                        }
                    }
                }
            }
            arrfree(worklist);

            /* Identify preheader: a predecessor of header NOT in the loop body,
             * with header as its only successor */
            IronLIR_Block *header_blk = find_block(fn, succ_id);
            if (header_blk) {
                int non_loop_pred_count = 0;
                IronLIR_BlockId candidate_preheader = 0;
                for (int pi = 0; pi < (int)arrlen(header_blk->preds); pi++) {
                    IronLIR_BlockId pred_id = header_blk->preds[pi];
                    if (hmgeti(loop.body_blocks, pred_id) < 0) {
                        /* This predecessor is outside the loop */
                        non_loop_pred_count++;
                        candidate_preheader = pred_id;
                    }
                }
                if (non_loop_pred_count == 1) {
                    /* Check that the candidate preheader's only successor is the header */
                    IronLIR_Block *pre_blk = find_block(fn, candidate_preheader);
                    if (pre_blk && arrlen(pre_blk->succs) == 1 &&
                        pre_blk->succs[0] == succ_id) {
                        loop.preheader = candidate_preheader;
                    }
                }
            }

            /* Detect induction variable from latch block */
            IronLIR_Block *latch_blk = find_block(fn, blk->id);
            if (latch_blk) {
                loop.indvar_alloca = detect_indvar(fn, latch_blk);
            }

            /* Find initial value: look for STORE to indvar_alloca in preheader or entry */
            if (loop.indvar_alloca != IRON_LIR_VALUE_INVALID) {
                /* Check preheader first, then entry block */
                IronLIR_BlockId search_blocks[2];
                int n_search = 0;
                if (loop.preheader) search_blocks[n_search++] = loop.preheader;
                if (fn->blocks[0]->id != loop.header &&
                    fn->blocks[0]->id != loop.preheader) {
                    search_blocks[n_search++] = fn->blocks[0]->id;
                }

                for (int sb = 0; sb < n_search && loop.indvar_init == IRON_LIR_VALUE_INVALID; sb++) {
                    IronLIR_Block *search_blk = find_block(fn, search_blocks[sb]);
                    if (!search_blk) continue;
                    for (int ii = 0; ii < search_blk->instr_count; ii++) {
                        IronLIR_Instr *si = search_blk->instrs[ii];
                        if (si->kind == IRON_LIR_STORE &&
                            si->store.ptr == loop.indvar_alloca) {
                            loop.indvar_init = si->store.value;
                            break;
                        }
                    }
                }
            }

            arrput(loops, loop);
            (*loop_count_out)++;
        }
    }

    /* Build nested loop tree: if header H1 of loop L1 is in body of loop L2,
     * then L1.parent = &L2 */
    for (int i = 0; i < *loop_count_out; i++) {
        for (int j = 0; j < *loop_count_out; j++) {
            if (i == j) continue;
            /* Is loops[i].header in loops[j].body_blocks? */
            if (hmgeti(loops[j].body_blocks, loops[i].header) >= 0 &&
                loops[i].header != loops[j].header) {
                /* loops[i] is nested inside loops[j] */
                if (!loops[i].parent) {
                    loops[i].parent = &loops[j];
                }
            }
        }
    }

    return loops;
}

/* Returns true if the value 'val' is loop-invariant with respect to 'loop'.
 * A value is invariant if its defining instruction is not inside the loop body,
 * or if it is a constant.
 * Special case: LOAD from an alloca that has NO stores in the loop body is invariant. */
static bool is_loop_invariant(IronLIR_Func *fn, IronLIR_LoopInfo *loop, IronLIR_ValueId val) {
    if (val == IRON_LIR_VALUE_INVALID) return false;
    if ((ptrdiff_t)val >= arrlen(fn->value_table)) return false;
    IronLIR_Instr *def = fn->value_table[val];
    if (!def) return false;

    /* Constants are always invariant */
    switch ((int)(def->kind)) {
    case IRON_LIR_CONST_INT:
    case IRON_LIR_CONST_FLOAT:
    case IRON_LIR_CONST_BOOL:
    case IRON_LIR_CONST_STRING:
    case IRON_LIR_CONST_NULL:
        return true;
    /* -Wswitch-enum opt-out: fast-path handles compile-time constants; all
     * other opcodes fall through to the full loop-invariant analysis below. */
    default:
        break;
    }

    /* Find which block defines this value */
    IronLIR_BlockId def_block = 0;
    bool found = false;
    for (int bi = 0; bi < fn->block_count && !found; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            if (blk->instrs[ii] == def) {
                def_block = blk->id;
                found = true;
                break;
            }
        }
    }
    if (!found) return false;

    /* If defining block is NOT in the loop body, it's invariant */
    if (hmgeti(loop->body_blocks, def_block) < 0) return true;

    /* Special case: LOAD from an alloca with no stores inside the loop body */
    if (def->kind == IRON_LIR_LOAD) {
        IronLIR_ValueId ptr = def->load.ptr;
        if ((ptrdiff_t)ptr < arrlen(fn->value_table) && fn->value_table[ptr] &&
            fn->value_table[ptr]->kind == IRON_LIR_ALLOCA) {
            /* Count stores to this alloca inside the loop body */
            int store_count = 0;
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                if (hmgeti(loop->body_blocks, blk->id) < 0) continue;
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    IronLIR_Instr *instr = blk->instrs[ii];
                    if (instr->kind == IRON_LIR_STORE && instr->store.ptr == ptr) {
                        store_count++;
                    }
                }
            }
            if (store_count == 0) return true;
        }
    }

    return false;
}

/* Check if instr is a MUL where one operand traces to the loop induction variable
 * (via LOAD of indvar_alloca) and the other is loop-invariant.
 * If so, sets *out_invariant to the invariant operand ID and returns true. */
static bool detect_affine_mul(IronLIR_Func *fn, IronLIR_LoopInfo *loop,
                               IronLIR_Instr *instr, IronLIR_ValueId *out_invariant) {
    /* A checked product stops in the round it overflows in: a sum carried
     * from round to round would overflow one round early. */
    if (instr->kind != IRON_LIR_MUL || instr->overflow_checked) return false;
    if (loop->indvar_alloca == IRON_LIR_VALUE_INVALID) return false;

    IronLIR_ValueId left  = instr->binop.left;
    IronLIR_ValueId right = instr->binop.right;

    /* Trace through LOADs: check if an operand loads from indvar_alloca */
    bool left_is_indvar = false;
    bool right_is_indvar = false;

    if ((ptrdiff_t)left < arrlen(fn->value_table) && fn->value_table[left]) {
        IronLIR_Instr *li = fn->value_table[left];
        if (li->kind == IRON_LIR_LOAD && li->load.ptr == loop->indvar_alloca) {
            left_is_indvar = true;
        }
    }
    if ((ptrdiff_t)right < arrlen(fn->value_table) && fn->value_table[right]) {
        IronLIR_Instr *ri = fn->value_table[right];
        if (ri->kind == IRON_LIR_LOAD && ri->load.ptr == loop->indvar_alloca) {
            right_is_indvar = true;
        }
    }

    if (left_is_indvar && is_loop_invariant(fn, loop, right)) {
        *out_invariant = right;
        return true;
    }
    if (right_is_indvar && is_loop_invariant(fn, loop, left)) {
        *out_invariant = left;
        return true;
    }
    return false;
}

/* Create a new binop instruction (without appending to any block).
 * Assigns a new value ID and grows value_table. */
static IronLIR_Instr *make_binop_instr(IronLIR_Func *fn, IronLIR_InstrKind kind,
                                       IronLIR_ValueId left, IronLIR_ValueId right,
                                       Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *instr = iron_lir_instr_new(fn);
    if (!instr) iron_oom_abort("lir_optimize.c:make_binop_instr");
    memset(instr, 0, sizeof(*instr));
    instr->kind         = kind;
    instr->type         = type;
    instr->span         = span;
    instr->binop.left   = left;
    instr->binop.right  = right;
    instr->id           = fn->next_value_id++;
    while (arrlen(fn->value_table) <= (ptrdiff_t)instr->id) {
        arrput(fn->value_table, NULL);
    }
    fn->value_table[instr->id] = instr;
    return instr;
}

/* Create a new LOAD instruction (without appending to any block). */
static IronLIR_Instr *make_load_instr(IronLIR_Func *fn, IronLIR_ValueId ptr,
                                      Iron_Type *type, Iron_Span span) {
    IronLIR_Instr *instr = iron_lir_instr_new(fn);
    if (!instr) iron_oom_abort("lir_optimize.c:make_load_instr");
    memset(instr, 0, sizeof(*instr));
    instr->kind     = IRON_LIR_LOAD;
    instr->type     = type;
    instr->span     = span;
    instr->load.ptr = ptr;
    instr->id       = fn->next_value_id++;
    while (arrlen(fn->value_table) <= (ptrdiff_t)instr->id) {
        arrput(fn->value_table, NULL);
    }
    fn->value_table[instr->id] = instr;
    return instr;
}

/* Insert a pre-built instruction at the START of a block (after existing ALLOCAs). */
static void insert_alloca_into_entry(IronLIR_Block *block, IronLIR_Instr *alloca_instr) {
    /* Find insertion point: after the last ALLOCA */
    int insert_idx = 0;
    for (int i = 0; i < block->instr_count; i++) {
        if (block->instrs[i]->kind == IRON_LIR_ALLOCA) {
            insert_idx = i + 1;
        } else {
            break;
        }
    }

    /* Shift instructions to make room */
    arrput(block->instrs, NULL);
    block->instr_count++;
    for (int i = block->instr_count - 1; i > insert_idx; i--) {
        block->instrs[i] = block->instrs[i - 1];
    }
    block->instrs[insert_idx] = alloca_instr;
}

/* Dedup key for strength reduction: (invariant_val, loop_header) */
typedef struct { IronLIR_ValueId inv_val; IronLIR_BlockId loop_header; } SRDedupKey;
typedef struct { SRDedupKey key; IronLIR_ValueId value; } SRDedupEntry;

static bool sr_dedup_key_eq(SRDedupKey a, SRDedupKey b) {
    return a.inv_val == b.inv_val && a.loop_header == b.loop_header;
}

/* Run strength reduction pass on the module.
 * For each natural loop with a valid preheader and induction variable:
 * - Scan body blocks for MUL(indvar_load, invariant)
 * - Replace with a new induction variable ALLOCA:
 *     preheader: store iv_alloca, init_val * invariant
 *     latch:     iv = iv + invariant (before terminator)
 *     body:      replace MUL result with LOAD iv_alloca
 * Returns true if any changes were made. */
static bool run_strength_reduction(IronLIR_Module *module) {
    bool any_changed = false;

    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;

        /* Rebuild CFG edges (preds/succs) by scanning terminators.
         * The IR constructors do not auto-populate these arrays. */
        rebuild_cfg_edges(fn);

        /* Build dominator tree */
        IronLIR_DomEntry *idom = build_domtree(fn);
        if (!idom) continue;

        /* Build loop info */
        int loop_count = 0;
        IronLIR_LoopInfo *loops = build_loop_info(fn, idom, &loop_count);

        bool fn_changed = false;

        for (int li = 0; li < loop_count; li++) {
            IronLIR_LoopInfo *loop = &loops[li];

            /* Skip loops without preheader or induction variable */
            if (!loop->preheader) continue;
            if (loop->indvar_alloca == IRON_LIR_VALUE_INVALID) continue;
            if (loop->indvar_init == IRON_LIR_VALUE_INVALID) continue;

            /* Get int type from indvar alloca */
            IronLIR_Instr *iv_alloca_instr = fn->value_table[loop->indvar_alloca];
            if (!iv_alloca_instr) continue;
            Iron_Type *int_type = iv_alloca_instr->alloca.alloc_type;
            Iron_Span span      = iv_alloca_instr->span;

            /* Collect all MUL instructions in loop body blocks that match the pattern */
            /* Dedup: same (invariant_val, loop_header) -> same new IV alloca */
            SRDedupEntry *dedup_map = NULL;  /* (inv_val, header) -> iv_alloca_id */
            ValueReplEntry *repl_map = NULL; /* MUL_result_id -> LOAD_of_iv_id */

            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                /* Only process blocks in the loop body (not the latch itself for MULs) */
                if (hmgeti(loop->body_blocks, blk->id) < 0) continue;
                if (blk->id == loop->latch) continue; /* skip latch for MUL search */

                for (int ii = 0; ii < blk->instr_count; ii++) {
                    IronLIR_Instr *instr = blk->instrs[ii];
                    IronLIR_ValueId inv_val = IRON_LIR_VALUE_INVALID;

                    if (!detect_affine_mul(fn, loop, instr, &inv_val)) continue;

                    /* Check dedup: has this (inv_val, loop->header) been created? */
                    SRDedupKey dk; dk.inv_val = inv_val; dk.loop_header = loop->header;

                    IronLIR_ValueId new_iv_alloca = IRON_LIR_VALUE_INVALID;
                    bool found_dedup = false;

                    for (int di = 0; di < (int)arrlen(dedup_map); di++) {
                        if (sr_dedup_key_eq(dedup_map[di].key, dk)) {
                            new_iv_alloca = dedup_map[di].value;
                            found_dedup = true;
                            break;
                        }
                    }

                    if (!found_dedup) {
                        /* Create new ALLOCA for the derived induction variable */
                        IronLIR_Instr *new_alloca = make_alloca_instr(fn, int_type, span);
                        new_iv_alloca = new_alloca->id;

                        /* Create a step alloca to hold the loop-invariant step value.
                         * This ensures the step value (inv_val, which may be defined in
                         * a body block) is hoisted to a location visible from the latch. */
                        IronLIR_Instr *step_alloca = make_alloca_instr(fn, int_type, span);
                        IronLIR_ValueId step_alloca_id = step_alloca->id;

                        /* Insert both ALLOCAs into entry block after existing ALLOCAs */
                        IronLIR_Block *entry_blk = fn->blocks[0];
                        insert_alloca_into_entry(entry_blk, new_alloca);
                        insert_alloca_into_entry(entry_blk, step_alloca);

                        /* In the preheader block (before its terminator):
                         *   - store step_alloca, inv_val         (hoist step to entry scope)
                         *   - init_mul = MUL indvar_init, inv_val
                         *   - store new_iv_alloca, init_mul
                         * We must use inv_val for the step_store here since inv_val IS
                         * in scope in the preheader (the preheader dominates the loop body
                         * where inv_val is defined — no, wait, inv_val might be defined
                         * in the body block which comes AFTER the preheader).
                         * Safe approach: if inv_val's defining block is in the loop body,
                         * we need to find the value in the preheader.
                         * For CONST_INT/CONST_BOOL/CONST_FLOAT: create a new const in preheader.
                         * For other loop-invariant values: copy from their alloca. */
                        IronLIR_Block *preheader_blk = find_block(fn, loop->preheader);
                        IronLIR_Block *latch_blk     = find_block(fn, loop->latch);

                        /* Determine the safe step value to use in preheader and latch.
                         * inv_val may be defined in the body block; hoist it by copying
                         * to step_alloca in the preheader if it's a constant, or by
                         * finding its alloca source if it's a LOAD from an invariant alloca. */
                        IronLIR_ValueId safe_step_val = inv_val; /* default: use directly */

                        /* Check if inv_val's defining instruction is in a loop body block */
                        bool inv_in_body = false;
                        if ((ptrdiff_t)inv_val < arrlen(fn->value_table) && fn->value_table[inv_val]) {
                            IronLIR_Instr *inv_def = fn->value_table[inv_val];
                            for (int xbi = 0; xbi < fn->block_count; xbi++) {
                                IronLIR_Block *xblk = fn->blocks[xbi];
                                if (hmgeti(loop->body_blocks, xblk->id) < 0) continue;
                                for (int xii = 0; xii < xblk->instr_count; xii++) {
                                    if (xblk->instrs[xii] == inv_def) {
                                        inv_in_body = true;
                                        break;
                                    }
                                }
                                if (inv_in_body) break;
                            }
                        }

                        if (inv_in_body) {
                            /* inv_val is defined inside the loop body. We need a preheader-safe
                             * copy of the step value. For CONST_INT, create a new const in entry. */
                            IronLIR_Instr *inv_def = fn->value_table[inv_val];
                            if (inv_def && inv_def->kind == IRON_LIR_CONST_INT) {
                                /* Create a fresh CONST_INT in entry block for the step */
                                IronLIR_Instr *step_const = iron_lir_instr_new(fn);
                                if (!step_const) iron_oom_abort("lir_optimize.c:run_strength_reduction step_const");
                                memset(step_const, 0, sizeof(*step_const));
                                step_const->kind = IRON_LIR_CONST_INT;
                                step_const->type = int_type;
                                step_const->span = span;
                                step_const->const_int.value = inv_def->const_int.value;
                                step_const->id = fn->next_value_id++;
                                while (arrlen(fn->value_table) <= (ptrdiff_t)step_const->id) {
                                    arrput(fn->value_table, NULL);
                                }
                                fn->value_table[step_const->id] = step_const;
                                /* Insert into entry block at start (after ALLOCAs) */
                                IronLIR_Instr *step_store_pre = make_store_instr(fn, step_alloca_id,
                                                                                  step_const->id, span);
                                insert_store_before_terminator_instr(preheader_blk, step_const);
                                insert_store_before_terminator_instr(preheader_blk, step_store_pre);
                                safe_step_val = step_const->id;
                            } else {
                                /* For other invariant types (LOAD from invariant alloca, etc.):
                                 * store inv_val to step_alloca in the body block's predecessor.
                                 * Since we can't safely use inv_val in the preheader,
                                 * skip this transformation. */
                                /* Free the allocated ALLOCAs by nulling them (DCE will clean up) */
                                fn->value_table[new_iv_alloca] = NULL;
                                fn->value_table[step_alloca_id] = NULL;
                                continue;
                            }
                        } else {
                            /* inv_val is defined outside the loop body (safe to reference). */
                            IronLIR_Instr *step_store_pre = make_store_instr(fn, step_alloca_id,
                                                                              inv_val, span);
                            insert_store_before_terminator_instr(preheader_blk, step_store_pre);
                        }

                        /* In preheader: init_mul = MUL(indvar_init, safe_step_val),
                         *               store new_iv_alloca, init_mul */
                        IronLIR_Instr *init_mul = make_binop_instr(fn, IRON_LIR_MUL,
                                                                    loop->indvar_init,
                                                                    safe_step_val, int_type, span);
                        IronLIR_Instr *init_store = make_store_instr(fn, new_iv_alloca,
                                                                      init_mul->id, span);
                        insert_store_before_terminator_instr(preheader_blk, init_mul);
                        insert_store_before_terminator_instr(preheader_blk, init_store);

                        /* In the latch block, before its terminator:
                         *   load_iv   = LOAD new_iv_alloca
                         *   load_step = LOAD step_alloca
                         *   stepped   = ADD load_iv, load_step
                         *   STORE new_iv_alloca, stepped */
                        IronLIR_Instr *load_iv   = make_load_instr(fn, new_iv_alloca,
                                                                    int_type, span);
                        IronLIR_Instr *load_step = make_load_instr(fn, step_alloca_id,
                                                                    int_type, span);
                        IronLIR_Instr *stepped   = make_binop_instr(fn, IRON_LIR_ADD,
                                                                     load_iv->id, load_step->id,
                                                                     int_type, span);
                        IronLIR_Instr *store_iv  = make_store_instr(fn, new_iv_alloca,
                                                                     stepped->id, span);

                        insert_store_before_terminator_instr(latch_blk, load_iv);
                        insert_store_before_terminator_instr(latch_blk, load_step);
                        insert_store_before_terminator_instr(latch_blk, stepped);
                        insert_store_before_terminator_instr(latch_blk, store_iv);

                        /* Record in dedup map */
                        SRDedupEntry de; de.key = dk; de.value = new_iv_alloca;
                        arrput(dedup_map, de);
                    }

                    /* Rewrite the MUL instruction in-place to a LOAD of the new IV alloca.
                     * The MUL's value ID stays the same so all existing uses remain valid.
                     * Note: load.ptr overlaps with binop.left in the union — set kind
                     * BEFORE writing load.ptr to avoid the union alias issue. */
                    instr->kind     = IRON_LIR_LOAD;
                    instr->load.ptr = new_iv_alloca;
                    /* binop.right is not aliased by any load field; clear it for cleanliness.
                     * binop.left is the same as load.ptr — do NOT clear it after setting ptr. */
                    instr->binop.right = IRON_LIR_VALUE_INVALID;
                    (void)repl_map; /* no external replacements needed — rewrite in place */

                    fn_changed = true;
                }
            }

            /* Free dedup map (it's a plain array, not a stb_ds hashmap) */
            arrfree(dedup_map);
            hmfree(repl_map);
        }

        /* Free loop info */
        for (int li = 0; li < loop_count; li++) {
            hmfree(loops[li].body_blocks);
        }
        arrfree(loops);
        hmfree(idom);

        if (fn_changed) any_changed = true;
    }

    return any_changed;
}

/* ── Public API ───────────────────────────────────────────────────────────── */

bool iron_lir_instr_is_pure(IronLIR_InstrKind kind) {
    switch ((int)(kind)) {
    /* Pure — no side effects */
    case IRON_LIR_CONST_INT: case IRON_LIR_CONST_FLOAT:
    case IRON_LIR_CONST_BOOL: case IRON_LIR_CONST_STRING:
    case IRON_LIR_CONST_NULL:
    case IRON_LIR_ADD: case IRON_LIR_SUB: case IRON_LIR_MUL:
    case IRON_LIR_DIV: case IRON_LIR_MOD:
    case IRON_LIR_EQ: case IRON_LIR_NEQ: case IRON_LIR_LT:
    case IRON_LIR_LTE: case IRON_LIR_GT: case IRON_LIR_GTE:
    case IRON_LIR_AND: case IRON_LIR_OR:
    case IRON_LIR_SHL: case IRON_LIR_SHR:
    case IRON_LIR_BAND: case IRON_LIR_BOR: case IRON_LIR_BXOR:
    case IRON_LIR_NEG: case IRON_LIR_NOT: case IRON_LIR_BNOT:
    case IRON_LIR_LOAD: case IRON_LIR_CAST:
    case IRON_LIR_GET_FIELD: case IRON_LIR_GET_INDEX:
    case IRON_LIR_CONSTRUCT: case IRON_LIR_ARRAY_LIT:
    case IRON_LIR_IS_NULL: case IRON_LIR_IS_NOT_NULL:
    case IRON_LIR_SLICE:
    case IRON_LIR_MAKE_CLOSURE: case IRON_LIR_FUNC_REF:
        return true;
    /* Side-effecting — everything else */
    /* Phase 30 OPT-03 (Plan 30-01): a gencheck "may trap" → NOT pure (it must
     * not be reordered/eliminated by generic DCE; only the dedicated elision
     * pass deletes it after proving redundancy). Explicit for clarity even
     * though the default below would also classify it side-effecting. */
    case IRON_LIR_GENCHECK:
        return false;
    /* -Wswitch-enum opt-out: predicate lists every side-effect-free opcode;
     * all remaining opcodes (STORE, SET_*, CALL, HEAP_ALLOC, RC_ALLOC, FREE,
     * SPAWN, PARALLEL_FOR, AWAIT, terminators, PHI, POISON, sentinel) are
     * intentionally treated as side-effecting. */
    default:
        return false;
    }
}

/* ── Phase 29 OPT-01: atomic refcount elision (deletion-only pair elim) ─────── */

/* Find the index of `instr` within `blk->instrs`, or -1 if not present. */
static int rcpe_instr_index(IronLIR_Block *blk, IronLIR_Instr *instr) {
    for (int i = 0; i < blk->instr_count; i++) {
        if (blk->instrs[i] == instr) return i;
    }
    return -1;
}

/* Classify a single instruction as a barrier for the elision of a pair on
 * `target`. A barrier is any instruction across which deleting the matched
 * retain/release would be unsound (CONTEXT GA2 (b)+(c)):
 *   - SPAWN / PARALLEL_FOR  — spawned thread may observe post-retain refcount
 *   - WEAK_RC_UPGRADE whose source == target — observes the strong refcount
 *   - HEAP_ALLOC / RC_ALLOC / ARENA_ALLOC / ARENA_PUSH / ARENA_POP — allocation
 *     may re-enter the runtime / move ownership (Pitfall 5)
 *   - CALL — extern / indirect-unresolved / may_spawn / may_free (per summary),
 *     OR the target ValueId flows into the call's arg list (escape; Pitfall 3)
 * Everything else is non-barrier. The switch is exhaustive over
 * IronLIR_InstrKind so -Werror=switch-enum stays clean. */
static bool rcpe_instr_is_barrier(IronLIR_Func *fn, IronLIR_Instr *in,
                                  IronLIR_ValueId target,
                                  IronLIR_FuncSummaryEntry *summaries) {
    switch (in->kind) {
        case IRON_LIR_SPAWN:
        case IRON_LIR_PARALLEL_FOR:
            return true;

        case IRON_LIR_WEAK_RC_UPGRADE:
            return in->weak_rc_upgrade.source == target;

        case IRON_LIR_HEAP_ALLOC:
        case IRON_LIR_RC_ALLOC:
        case IRON_LIR_ARENA_ALLOC:
        case IRON_LIR_ARENA_PUSH:
        case IRON_LIR_ARENA_POP:
    case IRON_LIR_SCOPE_ENTER:
    case IRON_LIR_SCOPE_LEAVE:
            return true;

        case IRON_LIR_CALL: {
            /* Escape: the rc target flows into the callee as an argument. */
            for (int ai = 0; ai < in->call.arg_count; ai++) {
                if (in->call.args[ai] == target) return true;
            }
            /* Opaque/extern/indirect callee → pessimistic full barrier. */
            const char *callee = NULL;
            if (in->call.func_decl) {
                if (in->call.func_decl->is_extern) return true; /* FFI barrier */
                callee = in->call.func_decl->name;
            } else {
                IronLIR_ValueId fptr = in->call.func_ptr;
                if (fptr != IRON_LIR_VALUE_INVALID &&
                    fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                    fn->value_table[fptr] != NULL &&
                    fn->value_table[fptr]->kind == IRON_LIR_FUNC_REF) {
                    callee = fn->value_table[fptr]->func_ref.func_name;
                }
            }
            if (!callee) return true; /* indirect-unresolved → pessimistic */
            IronLIR_FuncSummary s = iron_lir_func_summary_lookup(summaries, callee);
            return s.may_spawn || s.may_free;
        }

        /* HARD barriers on the tracked value (soundness fix): another rc op on
         * the SAME target between the matched pair changes the refcount the
         * deletion reasons about; a FREE of the target ends its lifetime; a
         * RETURN of the target hands ownership out of the function. Deleting a
         * retain/release pair across any of these can drop the count to zero
         * early (premature free) or release a dead header. */
        case IRON_LIR_RC_RETAIN:
            return in->rc_retain.target == target;
        case IRON_LIR_RC_RELEASE:
            /* The release of any handle: another value may refer to the
             * same object (a handle read from a global that the code
             * between replaces, #2007), and the pair is what keeps the
             * object when that reference goes. */
            return true;
        case IRON_LIR_FREE:
            return in->free_instr.value == target;
        case IRON_LIR_RETURN:
            return !in->ret.is_void && in->ret.value == target;

        /* Non-barriers: every other opcode is either pure or has no bearing on
         * an rc pair's soundness in v1 (deletion-only; we never reorder). */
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
        case IRON_LIR_STORE:
        case IRON_LIR_GET_FIELD:
        case IRON_LIR_SET_FIELD:
        case IRON_LIR_GET_INDEX:
        case IRON_LIR_SET_INDEX:
        case IRON_LIR_JUMP:
        case IRON_LIR_BRANCH:
        case IRON_LIR_SWITCH:
        case IRON_LIR_CAST:
        case IRON_LIR_CONSTRUCT:
        case IRON_LIR_ARRAY_LIT:
        case IRON_LIR_SLICE:
        case IRON_LIR_IS_NULL:
        case IRON_LIR_IS_NOT_NULL:
        case IRON_LIR_INTERP_STRING:
        case IRON_LIR_WEAK_RC_RETAIN:
        case IRON_LIR_WEAK_RC_RELEASE:
        case IRON_LIR_WEAK_RC_DOWNGRADE:
        case IRON_LIR_MAKE_CLOSURE:
        case IRON_LIR_FUNC_REF:
        case IRON_LIR_AWAIT:
        case IRON_LIR_PHI:
        case IRON_LIR_POISON:
        case IRON_LIR_ADDR_OF:
        case IRON_LIR_PTR_LOAD:
        case IRON_LIR_PTR_STORE:
        case IRON_LIR_PTR_OFFSET:
        case IRON_LIR_PTR_DIFF:
        /* Phase 30 OPT-03 (Plan 30-01): a gencheck is not an rc barrier — it
         * may trap but never frees / spawns / mutates an rc target. */
        case IRON_LIR_GENCHECK:
        case IRON_LIR_INSTR_COUNT:
            return false;
    }
    return false;
}

/* Is `blk` on a CFG cycle, i.e. reachable from itself via successor edges?
 * Used by the region scans below: when the LATER endpoint of a scanned region
 * sits on a cycle, the instructions AFTER it in its own block are also on a
 * path back to it (tail → back edge → head), so they belong to the region. */
static bool block_on_cycle(IronLIR_Func *fn, IronLIR_Block *blk) {
    struct { IronLIR_BlockId key; bool value; } *seen = NULL;
    IronLIR_BlockId *worklist = NULL;
    for (int si = 0; si < (int)arrlen(blk->succs); si++) {
        arrput(worklist, blk->succs[si]);
    }
    bool cyc = false;
    for (int wi = 0; wi < (int)arrlen(worklist) && !cyc; wi++) {
        IronLIR_BlockId bid = worklist[wi];
        if (bid == blk->id) { cyc = true; break; }
        if (hmgeti(seen, bid) >= 0) continue;
        hmput(seen, bid, true);
        IronLIR_Block *b = find_block(fn, bid);
        if (!b) continue;
        for (int si = 0; si < (int)arrlen(b->succs); si++) {
            arrput(worklist, b->succs[si]);
        }
    }
    hmfree(seen);
    arrfree(worklist);
    return cyc;
}

/* Conservative may-execute-region barrier scan between a matched retain `r`
 * (in block `r_blk`) and release `rel` (in block `rel_blk`) on `target`.
 *
 * Same block: scan instructions strictly between r and rel.
 * Cross block (r_blk strictly dominates rel_blk): scan the tail of r_blk after
 * r, the head of rel_blk before rel, and EVERY instruction of EVERY other block
 * that lies on a forward path from r_blk to rel_blk (collected via a succs walk
 * intersected with blocks that can reach rel_blk). Any barrier instruction in
 * the region rejects the candidate. Deletion-only — nothing is reordered. */
static bool region_between_has_barrier(IronLIR_Func *fn,
                                       IronLIR_Block *r_blk, IronLIR_Instr *r,
                                       IronLIR_Block *rel_blk, IronLIR_Instr *rel,
                                       IronLIR_ValueId target,
                                       IronLIR_FuncSummaryEntry *summaries) {
    int r_idx   = rcpe_instr_index(r_blk, r);
    int rel_idx = rcpe_instr_index(rel_blk, rel);
    if (r_idx < 0 || rel_idx < 0) return true; /* defensive: treat as barrier */

    if (r_blk == rel_blk) {
        for (int i = r_idx + 1; i < rel_idx; i++) {
            if (rcpe_instr_is_barrier(fn, r_blk->instrs[i], target, summaries)) {
                return true;
            }
        }
        return false;
    }

    /* Tail of r_blk after the retain. */
    for (int i = r_idx + 1; i < r_blk->instr_count; i++) {
        if (rcpe_instr_is_barrier(fn, r_blk->instrs[i], target, summaries)) return true;
    }
    /* Head of rel_blk before the release. */
    for (int i = 0; i < rel_idx; i++) {
        if (rcpe_instr_is_barrier(fn, rel_blk->instrs[i], target, summaries)) return true;
    }
    /* Back-edge soundness: when rel_blk is on a cycle, the path
     * rel → (tail of rel_blk) → back edge → (head of rel_blk) → rel exists, so
     * the tail AFTER the release is also part of the may-execute region. */
    bool rel_on_cycle = block_on_cycle(fn, rel_blk);
    if (rel_on_cycle) {
        for (int i = rel_idx + 1; i < rel_blk->instr_count; i++) {
            if (rcpe_instr_is_barrier(fn, rel_blk->instrs[i], target, summaries)) return true;
        }
    }

    /* Intermediate blocks: forward-reachable from r_blk (excluding r_blk and
     * rel_blk) via succs. Conservative — scans every such block fully. When
     * rel_blk is on a cycle, blocks reachable only THROUGH rel_blk lie on the
     * back-edge path rel → … → rel, so traversal continues through it. */
    struct { IronLIR_BlockId key; bool value; } *seen = NULL;
    IronLIR_BlockId *worklist = NULL;
    for (int si = 0; si < (int)arrlen(r_blk->succs); si++) {
        arrput(worklist, r_blk->succs[si]);
    }
    bool barrier = false;
    for (int wi = 0; wi < (int)arrlen(worklist) && !barrier; wi++) {
        IronLIR_BlockId bid = worklist[wi];
        if (hmgeti(seen, bid) >= 0) continue;
        hmput(seen, bid, true);
        IronLIR_Block *blk = find_block(fn, bid);
        if (!blk) continue;
        if (bid == rel_blk->id) {
            /* rel_blk's body handled above (head + tail-on-cycle); traverse
             * THROUGH it only when a back edge can return to it. */
            if (rel_on_cycle) {
                for (int si = 0; si < (int)arrlen(blk->succs); si++) {
                    arrput(worklist, blk->succs[si]);
                }
            }
            continue;
        }
        if (bid == r_blk->id) continue; /* tail scanned; head precedes r */
        for (int i = 0; i < blk->instr_count; i++) {
            if (rcpe_instr_is_barrier(fn, blk->instrs[i], target, summaries)) {
                barrier = true;
                break;
            }
        }
        for (int si = 0; si < (int)arrlen(blk->succs); si++) {
            arrput(worklist, blk->succs[si]);
        }
    }
    hmfree(seen);
    arrfree(worklist);
    return barrier;
}

/* ── Phase 30 OPT-03 (Plan 30-02): GENCHECK lowering ─────────────────────────
 *
 * lower_genchecks() moves generation-check generation from inline-at-C-emit to
 * a first-class IRON_LIR_GENCHECK instruction inserted immediately before every
 * checked deref site. This makes checks visible to the optimizer (Plan 30-03's
 * 4-tier elision pass) WITHOUT changing emitted output when nothing is elided:
 * emit_c's GENCHECK arm expands a surviving check to the byte-identical 3-way
 * iron_check_{heap,stack,arena}_pointer_gen(...) string the inline path emits.
 *
 * Runs UNCONDITIONALLY (even at -O0) so the intrinsics always exist for emit_c
 * to expand — emit_c no longer inlines the checks. */

/* canonicalize_root(fn, ptr_value): trace the SSA producer chain back to the
 * outermost allocation, following derived-pointer producers
 * (ADDR_OF / GET_FIELD / GET_INDEX / LOAD / PTR_OFFSET) until we reach the root
 * allocation (HEAP_ALLOC / RC_ALLOC / ARENA_ALLOC / ALLOCA), which we return.
 *
 * Root-allocation identity (CONTEXT GA2 / OQ-08): &world.terrain and
 * &world.spawn share the root `world` allocation, so the elision relation keys
 * on the root, not on pointer identity.
 *
 * Defensive: if a producer can't be found (invalid id, NULL slot) we return the
 * input value unchanged — conservatively keeping each pointer its own root,
 * which only ever PREVENTS elision (never unsound). A bounded iteration guard
 * (against a malformed cyclic SSA graph) also returns the current value. */
static IronLIR_ValueId canonicalize_root(IronLIR_Func *fn,
                                         IronLIR_ValueId ptr_value) {
    IronLIR_ValueId cur = ptr_value;
    /* SSA is acyclic; the bound is a belt-and-suspenders guard. */
    for (int guard = 0; guard < 4096; guard++) {
        if (cur == IRON_LIR_VALUE_INVALID) return ptr_value;
        if (cur >= (IronLIR_ValueId)arrlen(fn->value_table)) return cur;
        IronLIR_Instr *prod = fn->value_table[cur];
        if (!prod) return cur;

        switch ((int)(prod->kind)) {
        case IRON_LIR_ADDR_OF:
            cur = prod->addr_of.target;
            break;
        case IRON_LIR_GET_FIELD:
        case IRON_LIR_GET_INDEX:
            /* A checked pointer read out of a field or a list element is a
             * value of its own, not an address derived from the container:
             * `v.p` and `v.q` (or `ps[0]` and `ps[1]`) point at unrelated
             * storage, and a callee writing through `&v` can repoint `v.p`
             * between two reads (#539). Only the address of a field or
             * element (`&w.terrain`, reached through ADDR_OF) keys to the
             * container's root. */
            if (!prod->type || prod->type->kind != IRON_TYPE_PTR) {
                cur = (prod->kind == IRON_LIR_GET_FIELD) ? prod->field.object
                                                         : prod->index.array;
                break;
            }
            return cur;
        case IRON_LIR_LOAD:
            /* A pointer read out of a pointer variable is its own value: the
             * variable can be reassigned between two reads (storing a
             * pointer is not a may-free barrier). */
            if (prod->type && prod->type->kind == IRON_TYPE_PTR) return cur;
            cur = prod->load.ptr;
            break;
        case IRON_LIR_PTR_OFFSET:
            cur = prod->ptr_offset.ptr;
            break;

        /* Roots: stop here. */
        case IRON_LIR_HEAP_ALLOC:
        case IRON_LIR_RC_ALLOC:
        case IRON_LIR_ARENA_ALLOC:
        case IRON_LIR_ALLOCA:
            return cur;

        /* Any other producer is treated as a root (conservative: cur is its
         * own root — prevents elision but is always sound). */
        default:
            return cur;
        }
    }
    return cur;
}

/* Does the CHECKED deref instruction `in` require a GENCHECK?  Replicates the
 * EXACT three emit_c conditions under which the inline check fires today:
 *   - PTR_LOAD  with a CHECKED (not is_unchecked) fat pointer
 *   - PTR_STORE with a CHECKED (not is_unchecked) fat pointer
 *   - GET_FIELD whose object producer is an IRON_LIR_ADDR_OF (the fat-ptr
 *     field-access case; HEAP_ALLOC/ARENA_ALLOC objects are owners → no check)
 * On a match, *out_ptr / *out_gen are filled with the checked fat-ptr value and
 * its gen_source (copied from the deref instr / its ADDR_OF object), so the
 * inserted GENCHECK and the late emit expansion are byte-identical. */
/* Whether `slot` is the slot of a heap or arena binding: typed as a checked
 * pointer, while its loads have the type of the value (`load_type`). It
 * holds the handle (emit_slot_is_heap_handle). */
static bool gencheck_slot_is_handle(IronLIR_Func *fn, IronLIR_ValueId slot, const Iron_Type *load_type) {
    if (slot == IRON_LIR_VALUE_INVALID || (ptrdiff_t)slot >= arrlen(fn->value_table)) return false;
    IronLIR_Instr *a = fn->value_table[slot];
    if (!a || a->kind != IRON_LIR_ALLOCA) return false;
    Iron_Type *at = a->alloca.alloc_type;
    return at && at->kind == IRON_TYPE_PTR && !at->ptr.is_unchecked && at->ptr.pointee &&
           load_type && load_type->kind != IRON_TYPE_PTR && iron_type_equals(at->ptr.pointee, load_type);
}

/* A `heap T(...)` handle: the HEAP_ALLOC value itself, or a load of a
 * binding slot (typed as a checked pointer, loaded as the value type) whose
 * every store is a HEAP_ALLOC. Field access through it reads the heap
 * block, which `free` releases. */
static bool gencheck_is_heap_handle(IronLIR_Func *fn, IronLIR_ValueId v) {
    if (v == IRON_LIR_VALUE_INVALID || (ptrdiff_t)v >= arrlen(fn->value_table)) return false;
    IronLIR_Instr *d = fn->value_table[v];
    if (!d) return false;
    if (d->kind == IRON_LIR_HEAP_ALLOC) return true;
    if (d->kind != IRON_LIR_LOAD) return false;
    if (d->type && d->type->kind == IRON_TYPE_PTR) return false;
    IronLIR_ValueId slot = d->load.ptr;
    if (slot == IRON_LIR_VALUE_INVALID || (ptrdiff_t)slot >= arrlen(fn->value_table)) return false;
    IronLIR_Instr *a = fn->value_table[slot];
    if (!a || a->kind != IRON_LIR_ALLOCA || !a->alloca.alloc_type ||
        a->alloca.alloc_type->kind != IRON_TYPE_PTR || a->alloca.alloc_type->ptr.is_unchecked)
        return false;
    bool any = false;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *st = blk->instrs[ii];
            if (!st || st->kind != IRON_LIR_STORE || st->store.ptr != slot) continue;
            IronLIR_ValueId sv = st->store.value;
            IronLIR_Instr *sd = (sv != IRON_LIR_VALUE_INVALID &&
                                 (ptrdiff_t)sv < arrlen(fn->value_table))
                                ? fn->value_table[sv] : NULL;
            if (!sd || sd->kind != IRON_LIR_HEAP_ALLOC) return false;
            any = true;
        }
    }
    return any;
}

/* An arena handle (`heap(in: a) T(...)`, or `heap T(...)` inside `in a`):
 * the ARENA_ALLOC value itself, or a load of a `var` binding's slot whose
 * every store is an ARENA_ALLOC. */
static bool gencheck_is_arena_handle(IronLIR_Func *fn, IronLIR_ValueId v) {
    if (v == IRON_LIR_VALUE_INVALID || (ptrdiff_t)v >= arrlen(fn->value_table)) return false;
    IronLIR_Instr *d = fn->value_table[v];
    if (!d) return false;
    if (d->kind == IRON_LIR_ARENA_ALLOC) return true;
    if (d->kind != IRON_LIR_LOAD) return false;
    IronLIR_ValueId slot = d->load.ptr;
    /* (A slot of the object's or an interface's type holds the value copied
     * out of the cell, not the handle.) */
    if (!gencheck_slot_is_handle(fn, slot, d->type)) return false;
    bool any = false;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *st = blk->instrs[ii];
            if (!st || st->kind != IRON_LIR_STORE || st->store.ptr != slot) continue;
            IronLIR_ValueId sv = st->store.value;
            IronLIR_Instr *sd = (sv != IRON_LIR_VALUE_INVALID &&
                                 (ptrdiff_t)sv < arrlen(fn->value_table))
                                ? fn->value_table[sv] : NULL;
            if (!sd || sd->kind != IRON_LIR_ARENA_ALLOC) return false;
            any = true;
        }
    }
    return any;
}

/* Whether `v` is the handle of a heap or arena binding, and what its check
 * asks. A slot that is given both a heap and an arena cell
 * (`var k = heap T(); k = heap(in: a) T()`) says neither, and the check
 * reads it off the generation. */
static bool gencheck_handle_source(IronLIR_Func *fn, IronLIR_ValueId v, IronLIR_GenSource *out) {
    if (gencheck_is_heap_handle(fn, v)) { *out = IRON_LIR_GEN_HEAP; return true; }
    if (gencheck_is_arena_handle(fn, v)) { *out = IRON_LIR_GEN_ARENA; return true; }
    if (v == IRON_LIR_VALUE_INVALID || (ptrdiff_t)v >= arrlen(fn->value_table)) return false;
    IronLIR_Instr *d = fn->value_table[v];
    if (!d || d->kind != IRON_LIR_LOAD || !gencheck_slot_is_handle(fn, d->load.ptr, d->type)) return false;
    *out = IRON_LIR_GEN_ANY;
    return true;
}

/* Whether `in` only passes the handle `v` on, or checks it itself; every
 * other instruction given a handle reads the cell. */
static bool gencheck_keeps_handle(IronLIR_Func *fn, const IronLIR_Instr *in, IronLIR_ValueId v) {
    switch ((int)in->kind) {
    case IRON_LIR_FREE:            /* iron_heap_free_check, iron_heap_free_dbg */
    case IRON_LIR_GENCHECK:
    case IRON_LIR_ADDR_OF:         /* the pointer has the generation of the cell */
    case IRON_LIR_MAKE_CLOSURE:    /* captured as the handle */
    case IRON_LIR_SPAWN:
    case IRON_LIR_PARALLEL_FOR:
    case IRON_LIR_PHI:
    case IRON_LIR_CALL:            /* by parameter, lower_genchecks */
    case IRON_LIR_PTR_LOAD:        /* gencheck_deref_needs_check */
    case IRON_LIR_PTR_STORE:
        return true;
    case IRON_LIR_STORE:
        return v == in->store.ptr || gencheck_slot_is_handle(fn, in->store.ptr, fn->value_table[v]->type);
    case IRON_LIR_GET_FIELD:
        return true;
    case IRON_LIR_SET_FIELD:
        return v == in->field.object;
    default:
        return false;
    }
}

/* The type of value `v` in fn: its producer's type, or a parameter's. */
static Iron_Type *gencheck_value_type(IronLIR_Func *fn, IronLIR_ValueId v) {
    if (v == IRON_LIR_VALUE_INVALID) return NULL;
    IronLIR_Instr *d = (v < (IronLIR_ValueId)arrlen(fn->value_table)) ? fn->value_table[v] : NULL;
    if (d) return d->type;
    if (v >= 1 && v <= (IronLIR_ValueId)fn->param_count) return fn->params[v - 1].type;
    return NULL;
}

static bool gencheck_is_checked_ptr(Iron_Type *t) {
    return t && t->kind == IRON_TYPE_PTR && !t->ptr.is_unchecked;
}

/* The regime of checked pointer `v` as far as its producer tells: an `&x`
 * says where x lives (its ADDR_OF tag); anything else (a field, a list
 * element, a parameter, a call result, a capture, a phi) is GEN_ANY and
 * the check reads the regime off the generation (#539). */
static IronLIR_GenSource gencheck_source_of(IronLIR_Func *fn, IronLIR_ValueId v) {
    IronLIR_Instr *d = (v != IRON_LIR_VALUE_INVALID &&
                        v < (IronLIR_ValueId)arrlen(fn->value_table)) ? fn->value_table[v] : NULL;
    if (d && d->kind == IRON_LIR_ADDR_OF) return d->addr_of.gen_source;
    return IRON_LIR_GEN_ANY;
}

/* Does instruction `in` dereference a checked pointer? Every such
 * dereference is checked, whatever produced the pointer (manual 6.4: every
 * dereference verifies the generation). Fills the pointer and its regime.
 *   - a field read or write through a heap or arena handle
 *   - a field read or write through a checked pointer
 *   - a load or store through a checked pointer */
static bool gencheck_deref_needs_check(IronLIR_Func *fn, IronLIR_Instr *in,
                                       IronLIR_ValueId *out_ptr,
                                       IronLIR_GenSource *out_gen) {
    /* Field access through a heap or arena handle: after `free h`, h.f
     * reads freed memory, and after `a.reset()` (or a restore to a mark
     * taken before the allocation) reclaimed arena memory (manual 6.6). */
    if ((in->kind == IRON_LIR_GET_FIELD || in->kind == IRON_LIR_SET_FIELD) &&
        gencheck_handle_source(fn, in->field.object, out_gen)) {
        *out_ptr = in->field.object;
        return true;
    }
    switch ((int)(in->kind)) {
    case IRON_LIR_PTR_LOAD:
    case IRON_LIR_PTR_STORE: {
        /* Every load or store through a pointer except an unchecked one. */
        IronLIR_ValueId fp = in->kind == IRON_LIR_PTR_LOAD ? in->ptr_load.fp : in->ptr_store.fp;
        /* (checked as it is emitted, with the check of `free`, #2978) */
        if (in->kind == IRON_LIR_PTR_LOAD && in->ptr_load.for_free) return false;
        Iron_Type *ft = gencheck_value_type(fn, fp);
        if (ft && ft->kind == IRON_TYPE_PTR && ft->ptr.is_unchecked) return false;
        /* The object behind a `shared` handle (#2419): the count keeps it. */
        if (ft && ft->kind == IRON_TYPE_RC) return false;
        *out_ptr = fp;
        *out_gen = gencheck_source_of(fn, fp);
        if (*out_gen == IRON_LIR_GEN_ANY) {
            /* The deref's own tag when nothing better is known (it is the
             * HIR's view of the pointer's root binding). */
            IronLIR_GenSource dg = in->kind == IRON_LIR_PTR_LOAD ? in->ptr_load.gen_source
                                                                : in->ptr_store.gen_source;
            if (dg == IRON_LIR_GEN_ARENA) *out_gen = dg;
        }
        return true;
    }
    case IRON_LIR_GET_FIELD:
    case IRON_LIR_SET_FIELD: {
        IronLIR_ValueId obj = in->field.object;
        IronLIR_Instr *od = (obj != IRON_LIR_VALUE_INVALID &&
                             obj < (IronLIR_ValueId)arrlen(fn->value_table)) ? fn->value_table[obj] : NULL;
        if (!(od && od->kind == IRON_LIR_ADDR_OF) &&
            !gencheck_is_checked_ptr(gencheck_value_type(fn, obj)))
            return false;
        *out_ptr = obj;
        *out_gen = gencheck_source_of(fn, obj);
        return true;
    }
    default:
        return false;
    }
}

static IronLIR_Instr *gencheck_new(IronLIR_Func *fn, IronLIR_Instr *at,
                                   IronLIR_ValueId ptr, IronLIR_GenSource gen) {
    IronLIR_Instr *gc = iron_lir_instr_new(fn);
    if (!gc) iron_oom_abort("lir_optimize.c:lower_genchecks");
    memset(gc, 0, sizeof(*gc));
    gc->kind                = IRON_LIR_GENCHECK;
    gc->type                = NULL;
    gc->id                  = IRON_LIR_VALUE_INVALID;
    gc->span                = at->span;
    gc->gencheck.ptr        = ptr;
    gc->gencheck.root_alloc = canonicalize_root(fn, ptr);
    gc->gencheck.gen_source = gen;
    return gc;
}

static IronLIR_Func *gencheck_find_func(IronLIR_Module *module, const char *name) {
    return iron_lir_module_find_func(module, name);
}

void lower_genchecks(IronLIR_Module *module) {
    if (!module) return;

    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;

        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];

            /* Single forward pass: rebuild the block's instr stream, inserting a
             * GENCHECK immediately before each checked deref site. We splice
             * into a fresh stb_ds array rather than using the appending
             * iron_lir_gencheck() constructor (which would push to the block
             * tail), then swap it in. */
            IronLIR_Instr **rebuilt = NULL;
            bool inserted_any = false;

            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];

                /* A checked pointer handed to a parameter that is not a
                 * pointer is dereferenced at the call: a method called
                 * through it (`v.p.get()`, `v.p.bump()`) or a by-value
                 * receiver reached through it (#539). A pointer passed to a
                 * pointer parameter is the callee's to check where it
                 * dereferences it (the callee can free or reset the target
                 * during the call, so a check here would prove nothing). */
                if (in->kind == IRON_LIR_CALL) {
                    const char *cname = NULL;
                    if (in->call.func_decl) {
                        cname = in->call.func_decl->name;
                    } else {
                        IronLIR_ValueId fptr = in->call.func_ptr;
                        if (fptr != IRON_LIR_VALUE_INVALID &&
                            fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                            fn->value_table[fptr] &&
                            fn->value_table[fptr]->kind == IRON_LIR_FUNC_REF)
                            cname = fn->value_table[fptr]->func_ref.func_name;
                    }
                    IronLIR_Func *callee = gencheck_find_func(module, cname);
                    for (int ai = 0; ai < in->call.arg_count; ai++) {
                        IronLIR_ValueId av = in->call.args[ai];
                        IronLIR_GenSource src;
                        if (callee && ai < callee->param_count) {
                            Iron_Type *pt = callee->params[ai].type;
                            if (!pt || pt->kind == IRON_TYPE_PTR) continue;
                            if (gencheck_is_checked_ptr(gencheck_value_type(fn, av)))
                                src = gencheck_source_of(fn, av);
                            else if (!gencheck_handle_source(fn, av, &src)) /* `h.bump()` after `free h` */
                                continue;
                        } else if (!gencheck_handle_source(fn, av, &src)) {
                            /* (a method of a list, a map or a set and an
                             * interface dispatcher are no LIR functions, and
                             * read the cell all the same: `h.len()`, #2979) */
                            continue;
                        }
                        arrput(rebuilt, gencheck_new(fn, in, av, src));
                        inserted_any = true;
                    }
                    /* A callee that is not a LIR function (an interface
                     * dispatcher, a runtime method) and takes its receiver
                     * by address reads it during the call: a receiver
                     * reached through a checked pointer is checked here. */
                    IronLIR_ValueId rv = in->call.arg_count > 0 ? in->call.args[0]
                                                                : IRON_LIR_VALUE_INVALID;
                    IronLIR_Instr *rd = (rv != IRON_LIR_VALUE_INVALID &&
                                         rv < (IronLIR_ValueId)arrlen(fn->value_table))
                                        ? fn->value_table[rv] : NULL;
                    /* (a slot passed by address is the binding, not a pointer value) */
                    if (!callee && cname && in->call.self_by_addr &&
                        !(rd && rd->kind == IRON_LIR_ALLOCA) &&
                        gencheck_is_checked_ptr(gencheck_value_type(fn, rv))) {
                        arrput(rebuilt, gencheck_new(fn, in, in->call.args[0],
                                                     gencheck_source_of(fn, in->call.args[0])));
                        inserted_any = true;
                    }
                }

                IronLIR_ValueId ptr = IRON_LIR_VALUE_INVALID;
                IronLIR_GenSource gen = IRON_LIR_GEN_HEAP;
                if (gencheck_deref_needs_check(fn, in, &ptr, &gen)) {
                    arrput(rebuilt, gencheck_new(fn, in, ptr, gen));
                    inserted_any = true;
                }

                /* A handle used as its value anywhere else: the object is
                 * copied out of the cell into a slot, a field, an element or
                 * another cell, and `heap(in: h)` and `in h { }` read the
                 * arena out of it. */
                IronLIR_Operands ops = iron_lir_operands(in);
                IronLIR_ValueId ov, checked = IRON_LIR_VALUE_INVALID;
                while (iron_lir_next_operand(&ops, &ov)) {
                    if (ov == checked || !gencheck_handle_source(fn, ov, &gen) ||
                        gencheck_keeps_handle(fn, in, ov)) continue;
                    arrput(rebuilt, gencheck_new(fn, in, ov, gen));
                    inserted_any = true;
                    checked = ov;
                }

                arrput(rebuilt, in);
            }

            if (inserted_any) {
                arrfree(blk->instrs);
                blk->instrs      = rebuilt;
                blk->instr_count = (int)arrlen(rebuilt);
            } else {
                arrfree(rebuilt);
            }
        }
    }
}

bool run_rc_pair_elimination(IronLIR_Module *module, IronLIR_ElisionStat *stat) {
    if (stat) stat->pairs_eliminated = 0;
    if (!module) return false;

    IronLIR_FuncSummaryEntry *summaries = iron_lir_compute_func_summaries(module);
    bool any_deleted = false;

    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;

        IronLIR_DomEntry *idom = build_domtree(fn);

        /* Track instructions selected for deletion (by pointer identity) and the
         * releases already matched, so each retain pairs with at most one
         * release and vice versa. */
        struct { IronLIR_Instr *key; bool value; } *deleted = NULL;

        for (int rbi = 0; rbi < fn->block_count; rbi++) {
            IronLIR_Block *r_blk = fn->blocks[rbi];
            for (int rii = 0; rii < r_blk->instr_count; rii++) {
                IronLIR_Instr *r = r_blk->instrs[rii];
                if (r->kind != IRON_LIR_RC_RETAIN) continue;
                if (hmgeti(deleted, r) >= 0) continue;
                IronLIR_ValueId target = r->rc_retain.target;

                bool matched = false;
                for (int sbi = 0; sbi < fn->block_count && !matched; sbi++) {
                    IronLIR_Block *rel_blk = fn->blocks[sbi];
                    for (int sii = 0; sii < rel_blk->instr_count; sii++) {
                        IronLIR_Instr *rel = rel_blk->instrs[sii];
                        if (rel->kind != IRON_LIR_RC_RELEASE) continue;
                        if (rel->rc_release.target != target) continue;
                        if (hmgeti(deleted, rel) >= 0) continue;

                        /* (a) POST-DOMINANCE (v1 conservative): the release
                         * must sit in the SAME block, after the retain.
                         * Plain dominance is NOT enough — a release that is
                         * merely dominated may lie on only ONE of the paths
                         * leaving the retain (e.g. `if c { return }; use b`),
                         * and deleting the pair would prematurely free the
                         * value on the fall-through path. Within a single
                         * block the release executes whenever the retain does
                         * (post-dominates it), so deletion is sound provided
                         * the strict-between region has no barrier — and the
                         * barrier set now makes same-target rc ops / FREE and
                         * a RETURN of the target hard barriers. */
                        if (r_blk != rel_blk) continue;
                        if (sii <= rii) continue; /* release before/at retain */

                        /* (b)+(c) NON-ESCAPE + NO-BARRIER between the pair. */
                        if (region_between_has_barrier(fn, r_blk, r, rel_blk, rel,
                                                       target, summaries)) {
                            continue;
                        }

                        /* All three obligations hold — delete the pair. */
                        hmput(deleted, r, true);
                        hmput(deleted, rel, true);
                        if (stat) stat->pairs_eliminated++;
                        any_deleted = true;
                        matched = true;
                        break;
                    }
                }
            }
        }

        /* Compact each block, dropping the matched retain/release instrs. They
         * are void-result (id == INVALID), so no value_table fixup is needed. */
        if (hmlen(deleted) > 0) {
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                int new_count = 0;
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    IronLIR_Instr *in = blk->instrs[ii];
                    if (hmgeti(deleted, in) >= 0) continue; /* drop */
                    blk->instrs[new_count++] = in;
                }
                blk->instr_count = new_count;
            }
        }

        hmfree(deleted);
        hmfree(idom);
    }

    iron_lir_func_summaries_free(summaries);
    return any_deleted;
}

/* ── Phase 30 OPT-03/04/05/06/07: pointer (generation) check elision ─────────
 *
 * run_pointer_check_elimination() is the 4-tier optimizer that deletes
 * provably-redundant IRON_LIR_GENCHECK intrinsics (inserted by lower_genchecks,
 * Plan 30-02). It mirrors run_rc_pair_elimination's structure: per-function
 * domtree, scan, prove via dominance + a may-free barrier-region walk, delete in
 * place, increment a per-tier stat. The shared proof primitive is
 * gencheck_region_has_may_free — a clone of region_between_has_barrier whose
 * barrier classifier is the MAY-FREE set (Tier 4 woven in: a CALL is a barrier
 * ONLY if its func_summary.may_free is true / extern / indirect).
 *
 *   Tier 1 (by_tier[0]) — dominator redundant-check: a GENCHECK dominated by an
 *     earlier same-(root_alloc,gen_source) GENCHECK with no may-free between is
 *     deleted (the earlier check proved the root live; nothing freed it since).
 *   Tier 2 (by_tier[1]) — escape: a GENCHECK on a non-escaping STACK-sourced
 *     local root is deleted (frame storage cannot be freed while the frame is
 *     live; Task 2).
 *   Tier 3 (by_tier[2]) — LICM: a loop-invariant GENCHECK in a provably-entered
 *     loop with no may-free body is hoisted to the preheader (Task 2).
 *   Tier 4 (by_tier[3]) — reserved; the func-summary refinement is woven into
 *     the barrier classifier consumed by Tiers 1 & 3, not a separate deletion.
 *
 * Every soundness trap (concurrent mutation, stale-after-grow, drop-on-
 * assignment, defer/panic, polymorphic dispatch) maps onto a may-free barrier
 * that PREVENTS elision — the headline correctness invariant. */

/* Classify a single instruction as a MAY-FREE barrier for gen-check elision on
 * the root allocation `root_alloc`. A barrier is any instruction across which
 * the root MAY be freed / reallocated / concurrently mutated, so a prior
 * successful check no longer proves the pointer live (CONTEXT GA2 may-free set,
 * RESEARCH §Tier 4 + §OQ-08):
 *   - CALL — barrier IFF callee extern / indirect-unresolved / summary.may_free
 *     (Tier 4: a clean call with summary.may_free==false is NOT a barrier), OR
 *     the root flows into the call as an arg (escape — callee may free it).
 *   - FREE / RC_RELEASE / WEAK_RC_RELEASE — explicit deallocation / drop.
 *   - HEAP_ALLOC / RC_ALLOC / ARENA_ALLOC — container-grow / stale-after-grow
 *     (a realloc may move the backing store; conservative v1).
 *   - ARENA_PUSH / ARENA_POP — arena generation reset (SAFE-05).
 *   - STORE / SET_FIELD / SET_INDEX — drop-on-assignment (overwriting an owning
 *     slot drops the prior value; RESEARCH Open Q2 conservative v1).
 *   - SPAWN / PARALLEL_FOR — concurrent free by another thread.
 * GENCHECK itself, pure ops, and the deref ops are NOT barriers. Exhaustive
 * over IronLIR_InstrKind for -Werror=switch-enum. */
/* A value whose overwriting drops nothing: a number, a Bool, a pointer
 * (checked or not) or an optional of those. Writing one into a slot, a
 * field or an element cannot free, reset or end anything a pointer may
 * point into, so it is not a may-free barrier. */
static bool gencheck_type_owns_nothing(Iron_Type *t) {
    if (!t) return false;
    if (t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t) return false;
    if (iron_type_is_integer(t) || iron_type_is_float(t)) return true;
    return t->kind == IRON_TYPE_BOOL || t->kind == IRON_TYPE_PTR;
}

static Iron_Type *gencheck_value_type(IronLIR_Func *fn, IronLIR_ValueId v);

static bool gencheck_instr_is_may_free(IronLIR_Func *fn, IronLIR_Instr *in,
                                       IronLIR_ValueId root_alloc,
                                       IronLIR_FuncSummaryEntry *summaries) {
    switch (in->kind) {
        case IRON_LIR_SPAWN:
        case IRON_LIR_PARALLEL_FOR:
            return true;

        case IRON_LIR_FREE:
        case IRON_LIR_RC_RELEASE:
        case IRON_LIR_WEAK_RC_RELEASE:
            return true;

        case IRON_LIR_HEAP_ALLOC:
        case IRON_LIR_RC_ALLOC:
        case IRON_LIR_ARENA_ALLOC:
        case IRON_LIR_ARENA_PUSH:
        case IRON_LIR_ARENA_POP:
    case IRON_LIR_SCOPE_ENTER:
    case IRON_LIR_SCOPE_LEAVE:
            return true;

        /* Drop-on-assignment: writing an owning slot drops the prior occupant.
         * Conservative v1 — treat every STORE / SET_FIELD / SET_INDEX as a
         * may-free barrier regardless of the destination (loses some T1 wins,
         * stays sound; Trap-3 fixture pins correctness). An optional of a
         * number releases nothing, and one left null ends the pointers into
         * its value (#2995). */
        case IRON_LIR_STORE:
            return iron_lir_store_replaces_emptied(fn, in) ||
                   !gencheck_type_owns_nothing(gencheck_value_type(fn, in->store.value));
        case IRON_LIR_SET_FIELD:
            return iron_lir_store_replaces_emptied(fn, in) ||
                   !gencheck_type_owns_nothing(gencheck_value_type(fn, in->field.value));
        case IRON_LIR_SET_INDEX:
            return iron_lir_store_replaces_emptied(fn, in) ||
                   !gencheck_type_owns_nothing(gencheck_value_type(fn, in->index.value));

        case IRON_LIR_CALL: {
            /* Escape: the root flows into the callee as an argument — the
             * callee may free it. */
            for (int ai = 0; ai < in->call.arg_count; ai++) {
                if (in->call.args[ai] == root_alloc) return true;
            }
            /* Tier 4: opaque/extern/indirect callee → pessimistic barrier;
             * otherwise consult the func summary's may_free bit. */
            const char *callee = NULL;
            if (in->call.func_decl) {
                if (in->call.func_decl->is_extern) return true; /* FFI barrier */
                callee = in->call.func_decl->name;
            } else {
                IronLIR_ValueId fptr = in->call.func_ptr;
                if (fptr != IRON_LIR_VALUE_INVALID &&
                    fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                    fn->value_table[fptr] != NULL &&
                    fn->value_table[fptr]->kind == IRON_LIR_FUNC_REF) {
                    callee = fn->value_table[fptr]->func_ref.func_name;
                }
            }
            if (!callee) return true; /* indirect-unresolved → pessimistic */
            IronLIR_FuncSummary s = iron_lir_func_summary_lookup(summaries, callee);
            /* A callee that replaces an interface value ends the pointers
             * made into its payload, also when it frees nothing (#2105). */
            return s.may_free || s.ends_payload;
        }

        /* Non-barriers: pure ops, derefs, the gencheck itself, terminators,
         * rc retains, weak rc up/downgrade — none can free the root. */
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
        case IRON_LIR_SLICE:
        case IRON_LIR_IS_NULL:
        case IRON_LIR_IS_NOT_NULL:
        case IRON_LIR_INTERP_STRING:
        case IRON_LIR_RC_RETAIN:
        case IRON_LIR_WEAK_RC_RETAIN:
        case IRON_LIR_WEAK_RC_DOWNGRADE:
        case IRON_LIR_WEAK_RC_UPGRADE:
        case IRON_LIR_MAKE_CLOSURE:
        case IRON_LIR_FUNC_REF:
        case IRON_LIR_AWAIT:
        case IRON_LIR_PHI:
        case IRON_LIR_POISON:
        /* A bounded vector written through a pointer may be shorter than
         * the one it replaces: the pointers made to its elements end
         * (#2848). */
        case IRON_LIR_PTR_STORE:
            return iron_lir_store_replaces_emptied(fn, in);

        case IRON_LIR_ADDR_OF:
        case IRON_LIR_PTR_LOAD:
        case IRON_LIR_PTR_OFFSET:
        case IRON_LIR_PTR_DIFF:
        case IRON_LIR_GENCHECK:
        case IRON_LIR_INSTR_COUNT:
            return false;
    }
    return false;
}

/* Conservative may-free-region scan between an earlier GENCHECK `from` (in block
 * `from_blk`) and a later GENCHECK `to` (in block `to_blk`) on the same
 * `root_alloc`. Clones region_between_has_barrier exactly: same-block strict-
 * between; cross-block tail/head + forward-reachable intermediate-block full
 * scan; defensive treat-as-barrier on index-not-found. Any may-free op in the
 * region rejects the candidate (the earlier check no longer proves the root
 * live). Deletion-only — nothing is reordered. */
static bool gencheck_region_has_may_free(IronLIR_Func *fn,
                                         IronLIR_Block *from_blk, IronLIR_Instr *from,
                                         IronLIR_Block *to_blk, IronLIR_Instr *to,
                                         IronLIR_ValueId root_alloc,
                                         IronLIR_FuncSummaryEntry *summaries) {
    int from_idx = rcpe_instr_index(from_blk, from);
    int to_idx   = rcpe_instr_index(to_blk, to);
    if (from_idx < 0 || to_idx < 0) return true; /* defensive: treat as barrier */

    if (from_blk == to_blk) {
        for (int i = from_idx + 1; i < to_idx; i++) {
            if (gencheck_instr_is_may_free(fn, from_blk->instrs[i], root_alloc, summaries)) {
                return true;
            }
        }
        return false;
    }

    /* Tail of from_blk after the earlier check. */
    for (int i = from_idx + 1; i < from_blk->instr_count; i++) {
        if (gencheck_instr_is_may_free(fn, from_blk->instrs[i], root_alloc, summaries)) return true;
    }
    /* Head of to_blk before the later check. */
    for (int i = 0; i < to_idx; i++) {
        if (gencheck_instr_is_may_free(fn, to_blk->instrs[i], root_alloc, summaries)) return true;
    }
    /* Back-edge soundness (fix): when to_blk lies on a CFG cycle, control can
     * run g2 → (tail of to_blk, AFTER g2) → back edge → (head of to_blk) → g2.
     * A may-free op in that tail frees the root between two executions of g2,
     * so the tail is part of the region — the old skip at the worklist below
     * (`bid == to_blk->id`) made this path invisible and let a check at the
     * top of a loop block be deleted although the block's bottom frees. */
    bool to_on_cycle = block_on_cycle(fn, to_blk);
    if (to_on_cycle) {
        for (int i = to_idx + 1; i < to_blk->instr_count; i++) {
            if (gencheck_instr_is_may_free(fn, to_blk->instrs[i], root_alloc, summaries)) return true;
        }
    }

    /* Intermediate blocks: forward-reachable from from_blk (excluding from_blk
     * and to_blk) via succs. Conservative — scans every such block fully. When
     * to_blk is on a cycle, blocks reachable only THROUGH to_blk lie on the
     * back-edge path g2 → … → g2, so traversal continues through it (the old
     * `continue` cut them off, hiding a may-free deeper in the loop body). */
    struct { IronLIR_BlockId key; bool value; } *seen = NULL;
    IronLIR_BlockId *worklist = NULL;
    for (int si = 0; si < (int)arrlen(from_blk->succs); si++) {
        arrput(worklist, from_blk->succs[si]);
    }
    bool barrier = false;
    for (int wi = 0; wi < (int)arrlen(worklist) && !barrier; wi++) {
        IronLIR_BlockId bid = worklist[wi];
        if (hmgeti(seen, bid) >= 0) continue;
        hmput(seen, bid, true);
        IronLIR_Block *blk = find_block(fn, bid);
        if (!blk) continue;
        if (bid == to_blk->id) {
            /* to_blk's body handled above (head + tail-on-cycle); traverse
             * THROUGH it only when a back edge can return to it. */
            if (to_on_cycle) {
                for (int si = 0; si < (int)arrlen(blk->succs); si++) {
                    arrput(worklist, blk->succs[si]);
                }
            }
            continue;
        }
        if (bid == from_blk->id) continue; /* tail scanned; head precedes g1 */
        for (int i = 0; i < blk->instr_count; i++) {
            if (gencheck_instr_is_may_free(fn, blk->instrs[i], root_alloc, summaries)) {
                barrier = true;
                break;
            }
        }
        for (int si = 0; si < (int)arrlen(blk->succs); si++) {
            arrput(worklist, blk->succs[si]);
        }
    }
    hmfree(seen);
    arrfree(worklist);
    return barrier;
}

bool iron_lir_may_free_between(IronLIR_Func *fn, IronLIR_Instr *from, IronLIR_Instr *to,
                               IronLIR_FuncSummaryEntry *summaries) {
    IronLIR_Block *from_blk = NULL, *to_blk = NULL;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in == from) from_blk = blk;
            if (in == to) to_blk = blk;
            /* What another thread releases is not seen in the region. */
            if (in->kind == IRON_LIR_SPAWN || in->kind == IRON_LIR_PARALLEL_FOR || in->kind == IRON_LIR_AWAIT)
                return true;
        }
    }
    return !from_blk || !to_blk ||
           gencheck_region_has_may_free(fn, from_blk, from, to_blk, to, IRON_LIR_VALUE_INVALID, summaries);
}

/* Does block `bid` lie in loop `L`'s body? */
static bool gencheck_block_in_loop(IronLIR_LoopInfo *L, IronLIR_BlockId bid) {
    return hmgeti(L->body_blocks, bid) >= 0;
}

/* Is `root_alloc` loop-invariant w.r.t. loop `L`? It is invariant when its
 * defining instruction lives OUTSIDE the loop body (so re-entering the loop
 * never redefines it). Uses the existing body_blocks membership hashmap. */
static bool gencheck_root_is_loop_invariant(IronLIR_Func *fn, IronLIR_LoopInfo *L,
                                            IronLIR_ValueId root_alloc) {
    if (root_alloc == IRON_LIR_VALUE_INVALID) return false;
    if (root_alloc >= (IronLIR_ValueId)arrlen(fn->value_table)) return false;
    IronLIR_Instr *def = fn->value_table[root_alloc];
    if (!def) return false;
    /* Find the block that contains `def`. */
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            if (blk->instrs[ii] == def) {
                return !gencheck_block_in_loop(L, blk->id);
            }
        }
    }
    /* Def not found in any block (e.g. a synthetic param id) → treat as
     * defined-outside / invariant (params live across the whole function). */
    return true;
}

/* ── Tier 3 soundness helpers (LICM gen-check hoisting) ───────────────────── */

/* Non-trapping, non-diverging, pure instruction kinds: execution provably
 * continues past them to the next instruction in the block, and they neither
 * free memory nor observe mutable state the loop could change. Used to prove a
 * header-resident GENCHECK is reached whenever the header is entered.
 * Deliberately conservative: DIV/MOD (divide-by-zero), CALL/AWAIT (may
 * diverge/panic), GET_INDEX (bounds check), GENCHECK (may trap), and all
 * side-effecting ops are excluded, and so is arithmetic whose overflow is
 * checked. */
static bool t3_instr_is_nontrapping_pure(const IronLIR_Instr *in) {
    if (in->overflow_checked) return false;
    switch ((int)(in->kind)) {
    case IRON_LIR_CONST_INT: case IRON_LIR_CONST_FLOAT: case IRON_LIR_CONST_BOOL:
    case IRON_LIR_CONST_STRING: case IRON_LIR_CONST_NULL:
    case IRON_LIR_ADD: case IRON_LIR_SUB: case IRON_LIR_MUL:
    case IRON_LIR_EQ: case IRON_LIR_NEQ: case IRON_LIR_LT: case IRON_LIR_LTE:
    case IRON_LIR_GT: case IRON_LIR_GTE:
    case IRON_LIR_AND: case IRON_LIR_OR:
    case IRON_LIR_SHL: case IRON_LIR_SHR:
    case IRON_LIR_BAND: case IRON_LIR_BOR: case IRON_LIR_BXOR:
    case IRON_LIR_NEG: case IRON_LIR_NOT: case IRON_LIR_BNOT:
    case IRON_LIR_ALLOCA: case IRON_LIR_LOAD: case IRON_LIR_ADDR_OF:
    case IRON_LIR_PTR_OFFSET: case IRON_LIR_PTR_DIFF: case IRON_LIR_CAST:
    case IRON_LIR_IS_NULL: case IRON_LIR_IS_NOT_NULL: case IRON_LIR_FUNC_REF:
        return true;
    default:
        return false;
    }
}

/* Find the block that contains instruction `def`, or NULL. */
static IronLIR_Block *t3_find_instr_block(IronLIR_Func *fn, IronLIR_Instr *def) {
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            if (blk->instrs[ii] == def) return blk;
        }
    }
    return NULL;
}

/* Availability of a hoisted GENCHECK's `ptr` operand at the preheader.
 * Returns true when `v` is defined OUTSIDE loop `L`, or when its in-loop
 * producer chain consists only of pure, movable address computations
 * (ADDR_OF / PTR_OFFSET / CAST / consts) whose leaves are defined outside the
 * loop. In-loop chain members are appended to *chain leaf-first (dependencies
 * before dependents) so the caller can hoist them to the preheader ahead of
 * the check — otherwise the emitted C would reference a variable declared
 * later (inside the loop). Returns false on anything memory-reading, impure,
 * or too deep — the caller must then NOT hoist the check. */
static bool t3_collect_hoistable_ptr_chain(IronLIR_Func *fn, IronLIR_LoopInfo *L,
                                           IronLIR_ValueId v,
                                           IronLIR_Instr ***chain, int depth) {
    if (depth > 32) return false;
    if (v == IRON_LIR_VALUE_INVALID) return false;
    if (v >= (IronLIR_ValueId)arrlen(fn->value_table)) return false;
    IronLIR_Instr *def = fn->value_table[v];
    if (!def) return true; /* synthetic param — live across the whole function */
    IronLIR_Block *db = t3_find_instr_block(fn, def);
    if (!db) return true;  /* not in any block (param-like) → defined outside */
    if (!gencheck_block_in_loop(L, db->id)) return true; /* outside the loop */

    switch ((int)(def->kind)) {
    case IRON_LIR_CONST_INT: case IRON_LIR_CONST_FLOAT: case IRON_LIR_CONST_BOOL:
    case IRON_LIR_CONST_STRING: case IRON_LIR_CONST_NULL:
        break; /* leaf: no operands */
    case IRON_LIR_ADDR_OF:
        if (!t3_collect_hoistable_ptr_chain(fn, L, def->addr_of.target, chain, depth + 1))
            return false;
        break;
    case IRON_LIR_PTR_OFFSET:
        if (!t3_collect_hoistable_ptr_chain(fn, L, def->ptr_offset.ptr, chain, depth + 1))
            return false;
        if (!t3_collect_hoistable_ptr_chain(fn, L, def->ptr_offset.offset, chain, depth + 1))
            return false;
        break;
    case IRON_LIR_CAST:
        if (!t3_collect_hoistable_ptr_chain(fn, L, def->cast.value, chain, depth + 1))
            return false;
        break;
    default:
        return false; /* LOAD / GET_FIELD / anything else: not movable */
    }

    for (int i = 0; i < (int)arrlen(*chain); i++) {
        if ((*chain)[i] == def) return true; /* already collected */
    }
    arrput(*chain, def);
    return true;
}

/* Remove `g` from whichever block currently holds it and re-insert it at the
 * end of preheader `pre`, before pre's terminator. */
static void t3_move_instr_to_preheader(IronLIR_Func *fn, IronLIR_Block *pre,
                                       IronLIR_Instr *g) {
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        int new_count = 0;
        bool found = false;
        for (int ii = 0; ii < blk->instr_count; ii++) {
            if (blk->instrs[ii] == g) { found = true; continue; }
            blk->instrs[new_count++] = blk->instrs[ii];
        }
        blk->instr_count = new_count;
        if (found) break;
    }
    /* Insert just before the preheader's terminator so block structure stays
     * valid. Manual splice into a fresh array (avoids the stb_ds arrins macro,
     * which trips -Werror=sign-compare in this build). */
    int insert_at = pre->instr_count;
    if (insert_at > 0) {
        IronLIR_InstrKind tk = pre->instrs[insert_at - 1]->kind;
        if (tk == IRON_LIR_JUMP || tk == IRON_LIR_BRANCH ||
            tk == IRON_LIR_SWITCH || tk == IRON_LIR_RETURN) {
            insert_at--;
        }
    }
    IronLIR_Instr **spliced = NULL;
    for (int ii = 0; ii < pre->instr_count; ii++) {
        if (ii == insert_at) arrput(spliced, g);
        arrput(spliced, pre->instrs[ii]);
    }
    if (insert_at == pre->instr_count) arrput(spliced, g);
    arrfree(pre->instrs);
    pre->instrs      = spliced;
    pre->instr_count = (int)arrlen(spliced);
}

/* Whether place `v` is storage of this function's own frame scope or a
 * global: a local binding's slot (not one holding a pointer or handle, not
 * a capture alias reaching another frame's storage, not a local of an
 * inner block with a scope of its own), a field of such a value, or an
 * element of such a fixed-size array. */
static bool gencheck_place_is_frame_local(IronLIR_Func *fn, IronLIR_ValueId v, int depth) {
    if (depth > 32 || v == IRON_LIR_VALUE_INVALID ||
        v >= (IronLIR_ValueId)arrlen(fn->value_table)) return false;
    IronLIR_Instr *d = fn->value_table[v];
    if (!d) return false;
    switch ((int)d->kind) {
    case IRON_LIR_ALLOCA: {
        if (d->alloca.global_name || d->alloca.reference_param) return true;
        Iron_Type *at = d->alloca.alloc_type;
        if (!at || at->kind == IRON_TYPE_PTR || at->kind == IRON_TYPE_RC ||
            at->kind == IRON_TYPE_WEAK_RC) return false;
        if (fn->capture_count > 0 && alloca_is_capture_alias(fn, v)) return false;
        /* an inner block's local (a scope opened in the function's own
         * body after a local with a destructor ends with the function) */
        if (d->alloca.scope_id != 0 && hmgeti(fn->flat_scopes, d->alloca.scope_id) < 0)
            return false;
        return true;
    }
    case IRON_LIR_LOAD:
        return gencheck_place_is_frame_local(fn, d->load.ptr, depth + 1);
    case IRON_LIR_GET_FIELD: {
        Iron_Type *ot = gencheck_value_type(fn, d->field.object);
        if (!ot || ot->kind == IRON_TYPE_PTR || ot->kind == IRON_TYPE_RC) return false;
        return gencheck_place_is_frame_local(fn, d->field.object, depth + 1);
    }
    case IRON_LIR_GET_INDEX: {
        Iron_Type *at = gencheck_value_type(fn, d->index.array);
        if (!at || at->kind != IRON_TYPE_ARRAY || at->array.size < 0) return false;
        /* An element of a bounded vector ends before its storage does:
         * `pop()`, `remove(i)`, `clear()` and a vector written over this
         * one end the pointers made to it (#2848). */
        if (at->array.is_bounded) return false;
        return gencheck_place_is_frame_local(fn, d->index.array, depth + 1);
    }
    default:
        return false;
    }
}

static bool gencheck_ptr_is_own_local(IronLIR_Func *fn, IronLIR_ValueId v) {
    if (v == IRON_LIR_VALUE_INVALID || v >= (IronLIR_ValueId)arrlen(fn->value_table)) return false;
    IronLIR_Instr *d = fn->value_table[v];
    if (!d || d->kind != IRON_LIR_ADDR_OF) return false;
    if (d->addr_of.gen_source == IRON_LIR_GEN_HEAP || d->addr_of.gen_source == IRON_LIR_GEN_ARENA)
        return false;
    return gencheck_place_is_frame_local(fn, d->addr_of.target, 0);
}

bool run_pointer_check_elimination(IronLIR_Module *module,
                                   IronLIR_GenCheckElisionStat *stat) {
    if (stat) memset(stat, 0, sizeof(*stat));
    if (!module) return false;

    IronLIR_FuncSummaryEntry *summaries = iron_lir_compute_func_summaries(module);
    bool any_changed = false;

    /* checks_total = GENCHECKs present at entry (= checked deref sites). */
    if (stat) {
        for (int fi = 0; fi < module->func_count; fi++) {
            IronLIR_Func *fn = module->funcs[fi];
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    if (blk->instrs[ii]->kind == IRON_LIR_GENCHECK) stat->checks_total++;
                }
            }
        }
    }

    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;

        /* The IR constructors do not auto-populate preds/succs; rebuild the CFG
         * edges before domtree / loop analysis (mirror the strength-reduction
         * driver). Required because this pass is also a direct test seam. */
        rebuild_cfg_edges(fn);
        IronLIR_DomEntry *idom = build_domtree(fn);

        /* GENCHECKs selected for deletion (by pointer identity). */
        struct { IronLIR_Instr *key; bool value; } *deleted = NULL;

        /* ── Tier 2: own-frame address ──────────────────────────────────────
         * A check of `&x` (or of an address inside x) computed in this very
         * function, where x is a local of the function's own scope or a
         * global, cannot fail: the scope outlives every instruction of the
         * function. Escapes do not matter here; wherever the pointer goes,
         * it is checked where it is dereferenced. A pointer read back from
         * a binding, a field or a list is not covered (it may hold any
         * pointer), nor is a local of an inner block (#537). */
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *g = blk->instrs[ii];
                if (g->kind != IRON_LIR_GENCHECK) continue;
                if (hmgeti(deleted, g) >= 0) continue;
                if (!gencheck_ptr_is_own_local(fn, g->gencheck.ptr)) continue;
                hmput(deleted, g, true);
                if (stat) { stat->by_tier[1]++; stat->checks_elided++; }
                any_changed = true;
            }
        }

        /* ── Tier 1: dominator redundant-check ─────────────────────────────── */
        for (int g2bi = 0; g2bi < fn->block_count; g2bi++) {
            IronLIR_Block *g2_blk = fn->blocks[g2bi];
            for (int g2ii = 0; g2ii < g2_blk->instr_count; g2ii++) {
                IronLIR_Instr *g2 = g2_blk->instrs[g2ii];
                if (g2->kind != IRON_LIR_GENCHECK) continue;
                if (hmgeti(deleted, g2) >= 0) continue;
                IronLIR_ValueId root = g2->gencheck.root_alloc;
                IronLIR_GenSource gen = g2->gencheck.gen_source;

                bool matched = false;
                for (int g1bi = 0; g1bi < fn->block_count && !matched; g1bi++) {
                    IronLIR_Block *g1_blk = fn->blocks[g1bi];
                    for (int g1ii = 0; g1ii < g1_blk->instr_count; g1ii++) {
                        IronLIR_Instr *g1 = g1_blk->instrs[g1ii];
                        if (g1 == g2) continue;
                        if (g1->kind != IRON_LIR_GENCHECK) continue;
                        if (hmgeti(deleted, g1) >= 0) continue;
                        if (g1->gencheck.root_alloc != root) continue;
                        if (g1->gencheck.gen_source != gen) continue;

                        /* (a) DOMINANCE: g1 dominates g2; same-block g1 must
                         * precede g2 in instr order. */
                        if (g1_blk == g2_blk) {
                            if (g1ii >= g2ii) continue; /* g1 at/after g2 */
                        } else if (!dominates(idom, g1_blk->id, g2_blk->id)) {
                            continue;
                        }

                        /* (b) NO may-free between the two checks. */
                        if (gencheck_region_has_may_free(fn, g1_blk, g1, g2_blk, g2,
                                                         root, summaries)) {
                            continue;
                        }

                        /* Redundant — delete the later check g2. */
                        hmput(deleted, g2, true);
                        if (stat) { stat->by_tier[0]++; stat->checks_elided++; }
                        any_changed = true;
                        matched = true;
                        break;
                    }
                }
            }
        }

        /* Compact each block, dropping the deleted GENCHECKs. GENCHECK is
         * void-result (id == INVALID), so no value_table fixup is needed
         * (mirror run_rc_pair_elimination :3520-3533). */
        if (hmlen(deleted) > 0) {
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                int new_count = 0;
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    IronLIR_Instr *in = blk->instrs[ii];
                    if (hmgeti(deleted, in) >= 0) continue; /* drop */
                    blk->instrs[new_count++] = in;
                }
                blk->instr_count = new_count;
            }
        }

        /* ── Tier 3: LICM check hoisting ───────────────────────────────────
         * For each natural loop with a real preheader that PROVABLY dominates
         * the header (zero-trip loops are never hoisted into — Anti-Pattern),
         * hoist a GENCHECK whose root is loop-invariant and whose loop body
         * contains no may-free op to the END of the preheader. The check then
         * runs once per loop entry instead of once per iteration. */
        int loop_count = 0;
        IronLIR_LoopInfo *loops = build_loop_info(fn, idom, &loop_count);
        for (int li = 0; li < loop_count; li++) {
            IronLIR_LoopInfo *L = &loops[li];
            if (L->preheader == 0) continue;                       /* no preheader */
            if (!dominates(idom, L->preheader, L->header)) continue; /* zero-trip */

            IronLIR_Block *pre = find_block(fn, L->preheader);
            if (!pre) continue;

            /* Does the loop body contain any may-free op?  If so, never hoist
             * (the root may be freed mid-iteration). Scanned once per loop;
             * root_alloc passed as INVALID so escape-into-call isn't double
             * counted — the classifier's escape arm keys on root which we
             * don't have a single value for here, so use INVALID (never an
             * arg) and rely on the opcode set. */
            bool body_may_free = false;
            for (int bi = 0; bi < fn->block_count && !body_may_free; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                if (!gencheck_block_in_loop(L, blk->id)) continue;
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    if (gencheck_instr_is_may_free(fn, blk->instrs[ii],
                                                   IRON_LIR_VALUE_INVALID, summaries)) {
                        body_may_free = true;
                        break;
                    }
                }
            }
            if (body_may_free) continue;

            /* Provably-entered + operand-availability (soundness fix). Only
             * hoist a GENCHECK that:
             *   (1) lives in the loop HEADER. The preheader's single successor
             *       is the header, so reaching the preheader guarantees the
             *       header — and thus the check — executes (guarded-do shape).
             *       A check in a conditional body block can execute on NO
             *       iteration even though the loop runs, and hoisting it would
             *       panic a correct program that never dereferences. The old
             *       `dominates(preheader, header)` guard was vacuously true
             *       and proved nothing about the CHECK executing.
             *   (2) is preceded in the header only by non-trapping pure
             *       instructions (or earlier checks hoisted with it, in
             *       order), so no earlier trap/divergence could keep the
             *       original check from being reached once the loop entered.
             *   (3) has a `ptr` operand available at the preheader: defined
             *       outside the loop, or produced by a pure address chain
             *       (ADDR_OF / PTR_OFFSET / CAST / consts) rooted outside the
             *       loop. The in-loop chain is hoisted WITH the check —
             *       otherwise the emitted C would reference a variable that is
             *       declared later, inside the loop.
             * Anything not provably in this shape stays where it is
             * (correctness over the optimization). */
            IronLIR_Block *hdr_blk = find_block(fn, L->header);
            if (!hdr_blk) continue;
            if ((int)arrlen(pre->succs) != 1 || pre->succs[0] != L->header)
                continue; /* defensive: preheader must fall through to header */

            /* Collect movable instrs (address chains + checks) in dependency
             * order; stop at the first header instr that could trap, diverge,
             * or that we cannot move. */
            IronLIR_Instr **to_move = NULL;
            for (int ii = 0; ii < hdr_blk->instr_count; ii++) {
                IronLIR_Instr *g = hdr_blk->instrs[ii];
                if (g->kind != IRON_LIR_GENCHECK) {
                    if (t3_instr_is_nontrapping_pure(g)) continue;
                    break; /* trapping/impure — later checks not provably reached */
                }
                if (!gencheck_root_is_loop_invariant(fn, L, g->gencheck.root_alloc))
                    break; /* check stays in the header and may trap → stop */
                IronLIR_Instr **chain = NULL;
                if (!t3_collect_hoistable_ptr_chain(fn, L, g->gencheck.ptr,
                                                    &chain, 0)) {
                    arrfree(chain);
                    break; /* check stays in the header and may trap → stop */
                }
                for (int ci = 0; ci < (int)arrlen(chain); ci++) {
                    bool dup = false;
                    for (int mi = 0; mi < (int)arrlen(to_move) && !dup; mi++) {
                        if (to_move[mi] == chain[ci]) dup = true;
                    }
                    if (!dup) arrput(to_move, chain[ci]);
                }
                arrfree(chain);
                arrput(to_move, g);
            }

            for (int mi = 0; mi < (int)arrlen(to_move); mi++) {
                IronLIR_Instr *m = to_move[mi];
                t3_move_instr_to_preheader(fn, pre, m);
                if (m->kind == IRON_LIR_GENCHECK) {
                    if (stat) { stat->by_tier[2]++; stat->checks_elided++; }
                    any_changed = true;
                }
            }
            arrfree(to_move);
        }
        for (int li = 0; li < loop_count; li++) {
            hmfree(loops[li].body_blocks);
        }
        arrfree(loops);

        hmfree(deleted);
        hmfree(idom);
    }

    iron_lir_func_summaries_free(summaries);
    return any_changed;
}

/* ══ 2026-07 remediation: LIST-01 bounds-check elision ═══════════════════════
 *
 * run_bounds_check_elimination() wires the emit-level array/List bounds checks
 * (task #12) into the LIR check-elision framework. Unlike GENCHECK the check
 * is NOT a separate instruction: files outside this remediation's ownership
 * (verify.c / print.c / func_summary.c) switch exhaustively over
 * IronLIR_InstrKind under -Werror=switch-enum, so the check site is the
 * GET_INDEX/SET_INDEX itself and elision sets index.bounds_elide — emit_c
 * then emits the raw access while every un-elided site keeps the exact #12
 * guard. The pass is deletion-of-guards only from the program's perspective;
 * the sole IR it ADDS is the Tier-3 preheader clone (a fresh, unused checked
 * GET_INDEX = the hoisted check).
 *
 *   Tier 1 — dominator-redundant: an access of (arr, idx) dominated by an
 *     earlier STILL-CHECKED access of an equivalent (arr, idx), with no
 *     bounds barrier in the region between, is proven in-bounds → elide.
 *   Tier 3 — LICM: a checked GET_INDEX resident in a loop HEADER (preceded
 *     only by non-trapping pure instrs — mirrors the gencheck Tier-3
 *     header-resident restriction) whose operands are loop-invariant, in a
 *     loop whose body contains no bounds barrier, has its check cloned to
 *     the preheader (runs once per loop entry) and the in-loop original
 *     elided. GET_INDEX only — cloning a SET_INDEX would replay its store.
 *
 * Operand equivalence: SSA id equality, or two LOADs from the same alloca
 * ("the same local read twice") — the latter valid only because every writer
 * to an alloca is covered by the barrier set: STORE to that alloca (watched),
 * PTR_STORE, CALL taking its address, SPAWN/PARALLEL_FOR/AWAIT.
 *
 * Barrier set (anything that can change a container's count, free/move its
 * backing store, or write a watched local):
 *   - CALL / SPAWN / PARALLEL_FOR / AWAIT (unknown effects; list push/pop/
 *     grow/insert/clear are all receiver-pointer CALLs)
 *   - PTR_STORE (may write the list struct or a watched local via pointer)
 *   - FREE / RC_RELEASE / WEAK_RC_RELEASE (may free the backing store)
 *   - HEAP_ALLOC / RC_ALLOC / ARENA_ALLOC / ARENA_PUSH / ARENA_POP
 *     (allocator traffic; ARENA_POP frees arena-backed stores wholesale)
 *   - SET_FIELD (conservative: a list held in an object field)
 *   - STORE to a watched alloca (breaks load-equivalence), or a STORE or
 *     SET_INDEX to a place the alloca may be another name of
 *     (lir_write_may_reach: a `var` parameter that is a global or an element)
 *   - POISON (malformed IR — never elide across it)
 * SET_INDEX / GET_INDEX are otherwise NOT barriers: an element write can
 * change neither any list's count nor its items pointer (growth is only ever
 * a method CALL), and SSA index values are immutable. The runtime
 * Iron_List_*_get/_set/_pop macro guards (fallback call path, iron_runtime.h)
 * are untouched — the last line of defense for sites the emitter cannot
 * type. Pass is gated on elision_enabled: at -O0/--no-optimize/--debug every
 * bounds_elide stays false and emission is byte-identical to #12. */

typedef struct {
    int checks_total;   /* checked-shape accesses at entry */
    int elided_t1;      /* Tier-1 dominator-redundant elisions */
    int elided_t2;      /* Guarded view and loop range elisions */
    int hoisted_t3;     /* Tier-3 preheader-hoisted checks */
    int before_t4;      /* Tier-4 checks a question before the loop answers */
} BoundsElisionStat;

/* Value type with param fallback (mirror emit_get_value_type — the emitter's
 * authority on which GET_INDEX/SET_INDEX shapes carry an inline guard). */
static Iron_Type *bce_value_type(IronLIR_Func *fn, IronLIR_ValueId vid) {
    if (vid == IRON_LIR_VALUE_INVALID) return NULL;
    if (vid < (IronLIR_ValueId)arrlen(fn->value_table) && fn->value_table[vid])
        return fn->value_table[vid]->type;
    if (vid >= 1 && vid <= (IronLIR_ValueId)fn->param_count)
        return fn->params[vid - 1].type;
    return NULL;
}

/* Canonical, block-resident definition of `vid`: scan the instruction stream
 * for id equality. Returns the instr and (optionally) its containing block,
 * or NULL when no block-resident def exists (params / synthetic ids / stale
 * table entries). Callers must treat NULL conservatively. */
static IronLIR_Instr *bce_find_def(IronLIR_Func *fn, IronLIR_ValueId vid,
                                   IronLIR_Block **out_blk) {
    if (out_blk) *out_blk = NULL;
    if (vid == IRON_LIR_VALUE_INVALID) return NULL;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            if (blk->instrs[ii]->id == vid) {
                if (out_blk) *out_blk = blk;
                return blk->instrs[ii];
            }
        }
    }
    return NULL;
}

/* Is `vid` a synthetic parameter id (no defining instruction by design)? */
static bool bce_is_param_value(IronLIR_Func *fn, IronLIR_ValueId vid) {
    if (vid == IRON_LIR_VALUE_INVALID) return false;
    if (vid < (IronLIR_ValueId)arrlen(fn->value_table) && fn->value_table[vid])
        return false;
    return vid >= 1 && vid <= (IronLIR_ValueId)fn->param_count;
}

/* Is `in` an index access the emitter guards inline? All three checked paths
 * (stack-repr array, bounded vector, dynamic List direct) require the array
 * operand's type to be visible as IRON_TYPE_ARRAY; the fallback
 * Iron_List_*_get/_set call path (type not visible) keeps its runtime-macro
 * guard and is never a candidate. Interface-element arrays are EXCLUDED:
 * they lower through the split-collection switch machinery, which emits no
 * inline guard — such an access must neither be used as a dominating check
 * nor cloned as a hoisted one. */
static bool bce_checked_shape(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (in->kind != IRON_LIR_GET_INDEX && in->kind != IRON_LIR_SET_INDEX)
        return false;
    /* UNCHK-IDX: an author-declared unchecked site carries NO guard in a
     * normal build — it is not a check. It must never serve as a dominating
     * check for another access, never be cloned as a hoisted preheader check,
     * and needs no elision itself (already raw). */
    if (in->index.bounds_unchecked) return false;
    if (in->index.gone) return false;       /* asks and does not stop (#2361) */
    Iron_Type *at = bce_value_type(fn, in->index.array);
    if (at && at->kind == IRON_TYPE_VIEW) return true;   /* v.ptr[i] checked against v.len */
    if (!at || at->kind != IRON_TYPE_ARRAY) return false;
    if (at->array.elem && at->array.elem->kind == IRON_TYPE_INTERFACE)
        return false;
    return true;
}

/* Operand equivalence for the elision relation. Same SSA id, or both LOADs
 * from the same alloca pointer (BLOCK-RESIDENT defs only — the value table
 * can be stale, see bce_find_def). On load-equivalence the shared alloca id
 * is appended to watched[] (max 4: array + index each side) so the region
 * scan treats STOREs to it as barriers. Returns false on anything else. */
static bool bce_values_equiv(IronLIR_Func *fn,
                             IronLIR_ValueId a, IronLIR_ValueId b,
                             IronLIR_ValueId *watched, int *watched_count) {
    if (a == b) {
        /* A variable used directly as the operand is its current value: the
         * two uses are equal only while nothing is stored to it. */
        if (*watched_count < 4) watched[(*watched_count)++] = a;
        return a != IRON_LIR_VALUE_INVALID;
    }
    IronLIR_Instr *pa = bce_find_def(fn, a, NULL);
    IronLIR_Instr *pb = bce_find_def(fn, b, NULL);
    if (pa && pb && pa->kind == IRON_LIR_LOAD && pb->kind == IRON_LIR_LOAD &&
        pa->load.ptr != IRON_LIR_VALUE_INVALID &&
        pa->load.ptr == pb->load.ptr) {
        if (*watched_count < 4) watched[(*watched_count)++] = pa->load.ptr;
        return true;
    }
    return false;
}

/* MAY-CHANGE-BOUND / MAY-FREE-BACKING classifier (see the barrier-set block
 * comment above). (int) cast opts out of -Werror=switch-enum: the barrier
 * cases are exhaustive by construction; everything else is a non-barrier. */
static bool bce_instr_is_barrier(IronLIR_Func *fn, IronLIR_Instr *in,
                                 const IronLIR_ValueId *watched,
                                 int watched_count) {
    switch ((int)(in->kind)) {
    case IRON_LIR_CALL:
    case IRON_LIR_SPAWN:
    case IRON_LIR_PARALLEL_FOR:
    case IRON_LIR_AWAIT:
    case IRON_LIR_PTR_STORE:
    case IRON_LIR_FREE:
    case IRON_LIR_RC_RELEASE:
    case IRON_LIR_WEAK_RC_RELEASE:
    case IRON_LIR_HEAP_ALLOC:
    case IRON_LIR_RC_ALLOC:
    case IRON_LIR_ARENA_ALLOC:
    case IRON_LIR_ARENA_PUSH:
    case IRON_LIR_ARENA_POP:
    case IRON_LIR_SCOPE_ENTER:
    case IRON_LIR_SCOPE_LEAVE:
    case IRON_LIR_SET_FIELD:
    case IRON_LIR_POISON:
        return true;
    case IRON_LIR_STORE:
    case IRON_LIR_SET_INDEX:
        for (int i = 0; i < watched_count; i++) {
            if (in->kind == IRON_LIR_STORE && in->store.ptr == watched[i]) return true;
            if (lir_write_may_reach(fn, in, watched[i])) return true;
        }
        return false;
    default:
        return false;
    }
}

/* Region scan between an earlier check `from` and a later check `to` —
 * structural clone of gencheck_region_has_may_free (same-block strict-
 * between; cross-block tail/head; cycle-aware to_blk tail + traversal
 * THROUGH to_blk on a back edge; conservative full scan of forward-reachable
 * intermediate blocks; defensive treat-as-barrier on index-not-found). */
static bool bce_region_has_barrier(IronLIR_Func *fn,
                                   IronLIR_Block *from_blk, IronLIR_Instr *from,
                                   IronLIR_Block *to_blk, IronLIR_Instr *to,
                                   const IronLIR_ValueId *watched,
                                   int watched_count) {
    int from_idx = rcpe_instr_index(from_blk, from);
    int to_idx   = rcpe_instr_index(to_blk, to);
    if (from_idx < 0 || to_idx < 0) return true;

    if (from_blk == to_blk) {
        /* Straight-line: a basic block has a single entry, so every dynamic
         * execution of `to` is immediately preceded by the same-pass
         * execution of `from` — the dynamic region IS the static
         * strict-between code, even on a CFG cycle (a back edge re-enters
         * the block at its top and re-executes `from` first). Mirrors the
         * gencheck same-block arm. */
        for (int i = from_idx + 1; i < to_idx; i++) {
            if (bce_instr_is_barrier(fn, from_blk->instrs[i], watched, watched_count))
                return true;
        }
        return false;
    }

    for (int i = from_idx + 1; i < from_blk->instr_count; i++) {
        if (bce_instr_is_barrier(fn, from_blk->instrs[i], watched, watched_count))
            return true;
    }
    for (int i = 0; i < to_idx; i++) {
        if (bce_instr_is_barrier(fn, to_blk->instrs[i], watched, watched_count))
            return true;
    }

    /* Back-edge soundness (mirror gencheck_region_has_may_free): when to_blk
     * lies on a CFG cycle, control can run to → (tail of to_blk) → back edge
     * → (head of to_blk) → to without re-executing `from`, so the tail and
     * the blocks reachable through to_blk are part of the region. */
    bool to_on_cycle = block_on_cycle(fn, to_blk);
    if (to_on_cycle) {
        for (int i = to_idx + 1; i < to_blk->instr_count; i++) {
            if (bce_instr_is_barrier(fn, to_blk->instrs[i], watched, watched_count))
                return true;
        }
    }

    struct { IronLIR_BlockId key; bool value; } *seen = NULL;
    IronLIR_BlockId *worklist = NULL;
    for (int si = 0; si < (int)arrlen(from_blk->succs); si++) {
        arrput(worklist, from_blk->succs[si]);
    }
    bool barrier = false;
    for (int wi = 0; wi < (int)arrlen(worklist) && !barrier; wi++) {
        IronLIR_BlockId bid = worklist[wi];
        if (hmgeti(seen, bid) >= 0) continue;
        hmput(seen, bid, true);
        IronLIR_Block *blk = find_block(fn, bid);
        if (!blk) continue;
        if (bid == to_blk->id) {
            if (to_on_cycle) {
                for (int si = 0; si < (int)arrlen(blk->succs); si++) {
                    arrput(worklist, blk->succs[si]);
                }
            }
            continue;
        }
        if (bid == from_blk->id) continue; /* handled above */
        for (int i = 0; i < blk->instr_count; i++) {
            if (bce_instr_is_barrier(fn, blk->instrs[i], watched, watched_count)) {
                barrier = true;
                break;
            }
        }
        for (int si = 0; si < (int)arrlen(blk->succs); si++) {
            arrput(worklist, blk->succs[si]);
        }
    }
    hmfree(seen);
    arrfree(worklist);
    return barrier;
}

/* Tier-3 operand availability at the preheader.
 *   BCE_AVAIL_OUTSIDE — defined outside loop L (or a param / synthetic id):
 *     referenced from the preheader as-is. A variable (alloca) used directly
 *     counts only when no block of L stores to it.
 *   BCE_AVAIL_CLONE_LOAD — a LOAD (inside L) from an alloca with no STORE to
 *     that alloca anywhere in L's body: value is loop-invariant because the
 *     Tier-3 loop precondition already rejected every other writer (CALL /
 *     PTR_STORE / SPAWN / … are loop-body barriers). The load itself is
 *     cloned into the preheader ahead of the hoisted check.
 *   BCE_AVAIL_NO — anything else: do not hoist. */
typedef enum { BCE_AVAIL_NO, BCE_AVAIL_OUTSIDE, BCE_AVAIL_CLONE_LOAD } BceAvail;

static bool bce_loop_stores_to_alloca(IronLIR_Func *fn, IronLIR_LoopInfo *L,
                                      IronLIR_ValueId alloca_vid) {
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        if (hmgeti(L->body_blocks, blk->id) < 0) continue;
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind == IRON_LIR_STORE && in->store.ptr == alloca_vid)
                return true;
            if (lir_write_may_reach(fn, in, alloca_vid)) return true;
        }
    }
    return false;
}

static BceAvail bce_operand_avail(IronLIR_Func *fn, IronLIR_LoopInfo *L,
                                  IronLIR_ValueId vid) {
    if (vid == IRON_LIR_VALUE_INVALID) return BCE_AVAIL_NO;
    /* A variable declared outside the loop and used directly as the operand
     * is its current value, which a store in the loop changes. */
    if (bce_loop_stores_to_alloca(fn, L, vid)) return BCE_AVAIL_NO;
    IronLIR_Block *db = NULL;
    IronLIR_Instr *def = bce_find_def(fn, vid, &db);
    if (!def) {
        /* No block-resident def. A synthetic param id is live across the
         * whole function → available at the preheader. Anything else (stale
         * value-table entry, special emission machinery) is NOT provably
         * available/invariant → refuse (observed: a value-table slot pointing
         * at a dead copy of a header LOAD made a loop-varying index look
         * loop-invariant). */
        return bce_is_param_value(fn, vid) ? BCE_AVAIL_OUTSIDE : BCE_AVAIL_NO;
    }
    if (hmgeti(L->body_blocks, db->id) < 0) return BCE_AVAIL_OUTSIDE;
    if (def->kind == IRON_LIR_LOAD &&
        def->load.ptr != IRON_LIR_VALUE_INVALID &&
        !bce_loop_stores_to_alloca(fn, L, def->load.ptr)) {
        /* The alloca operand itself must be available outside the loop. */
        IronLIR_Block *ab = NULL;
        IronLIR_Instr *adef = bce_find_def(fn, def->load.ptr, &ab);
        if (adef && ab && hmgeti(L->body_blocks, ab->id) >= 0) return BCE_AVAIL_NO;
        if (!adef && !bce_is_param_value(fn, def->load.ptr)) return BCE_AVAIL_NO;
        return BCE_AVAIL_CLONE_LOAD;
    }
    return BCE_AVAIL_NO;
}

/* Allocate a fresh-value clone of `src` registered in the value table (the
 * alloc_instr protocol, minus the block append — the caller splices it into
 * the preheader). */
static IronLIR_Instr *bce_clone_valued_instr(IronLIR_Func *fn, IronLIR_Instr *src) {
    IronLIR_Instr *c = iron_lir_instr_new(fn);
    if (!c) iron_oom_abort("lir_optimize.c:bce_clone_valued_instr");
    memcpy(c, src, sizeof(*c));
    c->id = fn->next_value_id++;
    while (arrlen(fn->value_table) <= (ptrdiff_t)c->id) {
        arrput(fn->value_table, NULL);
    }
    fn->value_table[c->id] = c;
    return c;
}

/* Insert `g` at the end of preheader `pre`, before its terminator. */
static void bce_insert_before_terminator(IronLIR_Block *pre, IronLIR_Instr *g) {
    int insert_at = pre->instr_count;
    if (insert_at > 0) {
        IronLIR_InstrKind tk = pre->instrs[insert_at - 1]->kind;
        if (tk == IRON_LIR_JUMP || tk == IRON_LIR_BRANCH ||
            tk == IRON_LIR_SWITCH || tk == IRON_LIR_RETURN) {
            insert_at--;
        }
    }
    IronLIR_Instr **spliced = NULL;
    for (int ii = 0; ii < pre->instr_count; ii++) {
        if (ii == insert_at) arrput(spliced, g);
        arrput(spliced, pre->instrs[ii]);
    }
    if (insert_at == pre->instr_count) arrput(spliced, g);
    arrfree(pre->instrs);
    pre->instrs      = spliced;
    pre->instr_count = (int)arrlen(spliced);
}

/* ── Tier 2: loop range rule ──────────────────────────────────────────────
 * In a loop whose header exits unless `i < n` (or `i + K <= n`), where n is
 * the length (`.len` of a view, `.count` of a list) of an array value and
 * i is a variable that only ever holds a constant >= 0 or `i + c` with
 * c >= 0, an access `a[i]` (or `a[i + c]` with 0 <= c < K) of the same
 * array in a block the loop body's entry dominates, with no write to i
 * between the header and the access, is in range: its check is removed.
 * A view's length cannot change; a list's can, so a list needs the length
 * read in the header (with no barrier between it and the access) or a
 * barrier-free loop. This covers `for x in v`, `while i < v.len()` and the
 * blocked `while i + 64 <= n` loops of parsers. */

static IronLIR_Instr *t2_def(IronLIR_Func *fn, IronLIR_ValueId vid) {
    if (vid == IRON_LIR_VALUE_INVALID || (ptrdiff_t)vid >= arrlen(fn->value_table)) return NULL;
    return fn->value_table[vid];
}

static bool t2_const(IronLIR_Func *fn, IronLIR_ValueId vid, int64_t *out) {
    IronLIR_Instr *d = t2_def(fn, vid);
    if (!d || d->kind != IRON_LIR_CONST_INT) return false;
    *out = d->const_int.value;
    return true;
}

/* `var` alloca used as a value (the variable's current value). */
static bool t2_is_var(IronLIR_Func *fn, IronLIR_ValueId vid) {
    IronLIR_Instr *d = t2_def(fn, vid);
    return d && d->kind == IRON_LIR_ALLOCA && !d->alloca.global_name && !d->alloca.reference_param && !d->alloca.is_boxed;
}

/* The induction variable starts at a nonnegative constant that cannot make
 * the guard addition wrap, and stores in the loop only advance it by at
 * most the guarded range K. Arbitrary constant assignments in the loop are
 * not induction steps: accepting one let `i = INT64_MAX` make `i + K` wrap
 * on the next guard and made an elided access unsafe (#711). */
static bool t2_var_induction(IronLIR_Func *fn, IronLIR_LoopInfo *L,
                             IronLIR_ValueId v, int64_t K) {
    bool initialized = false;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        bool in_loop = hmgeti(L->body_blocks, blk->id) >= 0;
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind == IRON_LIR_ADDR_OF && in->addr_of.target == v) return false;
            /* Passed by address (a var parameter, a pointer receiver) or
             * captured: something else may write it. */
            if (in->kind == IRON_LIR_CALL)
                for (int a = 0; a < in->call.arg_count; a++)
                    if (in->call.args[a] == v) return false;
            if (in->kind == IRON_LIR_MAKE_CLOSURE)
                for (int a = 0; a < in->make_closure.capture_count; a++)
                    if (in->make_closure.captures[a] == v) return false;
            if (in->kind == IRON_LIR_SPAWN)
                for (int a = 0; a < in->spawn.capture_count; a++)
                    if (in->spawn.captures[a] == v) return false;
            if (in->kind == IRON_LIR_PARALLEL_FOR)
                for (int a = 0; a < in->parallel_for.capture_count; a++)
                    if (in->parallel_for.captures[a] == v) return false;
            if (in->kind != IRON_LIR_STORE || in->store.ptr != v) continue;
            int64_t c;
            if (t2_const(fn, in->store.value, &c)) {
                if (in_loop || c < 0 || c > INT64_MAX - K) return false;
                initialized = true;
                continue;
            }
            IronLIR_Instr *d = t2_def(fn, in->store.value);
            if (in_loop && d && d->kind == IRON_LIR_ADD) {
                if (d->binop.left == v && t2_const(fn, d->binop.right, &c) && c > 0 && c <= K)
                    continue;
                if (d->binop.right == v && t2_const(fn, d->binop.left, &c) && c > 0 && c <= K)
                    continue;
            }
            return false;
        }
    }
    return initialized;
}

/* idx is `v` (offset 0) or `v + c` (offset c). */
static bool t2_index_offset(IronLIR_Func *fn, IronLIR_ValueId idx, IronLIR_ValueId v, int64_t *off) {
    if (idx == v) { *off = 0; return true; }
    IronLIR_Instr *d = t2_def(fn, idx);
    if (!d || d->kind != IRON_LIR_ADD) return false;
    if (d->binop.left == v && t2_const(fn, d->binop.right, off)) return true;
    if (d->binop.right == v && t2_const(fn, d->binop.left, off)) return true;
    return false;
}

/* Can control get from block `from` (after instruction index `after`, or
 * from its start when after < 0) to block `to` (before index `before`)
 * inside loop L without passing through the header? */
static bool t2_path_avoiding_header(IronLIR_Func *fn, IronLIR_LoopInfo *L,
                                    IronLIR_Block *from, IronLIR_Block *to) {
    if (from == to) return false;   /* same-block order is checked by the caller */
    struct { IronLIR_BlockId key; bool value; } *seen = NULL;
    IronLIR_BlockId *work = NULL;
    for (int si = 0; si < (int)arrlen(from->succs); si++) arrput(work, from->succs[si]);
    bool hit = false;
    for (int wi = 0; wi < (int)arrlen(work) && !hit; wi++) {
        IronLIR_BlockId b = work[wi];
        if (b == L->header || hmgeti(seen, b) >= 0) continue;
        if (hmgeti(L->body_blocks, b) < 0) continue;
        hmput(seen, b, true);
        if (b == to->id) { hit = true; break; }
        IronLIR_Block *blk = find_block(fn, b);
        if (!blk) continue;
        for (int si = 0; si < (int)arrlen(blk->succs); si++) arrput(work, blk->succs[si]);
    }
    hmfree(seen);
    arrfree(work);
    return hit;
}

static int t2_elide_loop(IronLIR_Func *fn, IronLIR_DomEntry *idom, IronLIR_LoopInfo *L) {
    IronLIR_Block *hdr = find_block(fn, L->header);
    if (!hdr || hdr->instr_count == 0) return 0;
    IronLIR_Instr *br = hdr->instrs[hdr->instr_count - 1];
    if (br->kind != IRON_LIR_BRANCH) return 0;
    IronLIR_BlockId body_id = br->branch.then_block;
    if (hmgeti(L->body_blocks, body_id) < 0) return 0;
    IronLIR_Block *body = find_block(fn, body_id);
    if (!body || (int)arrlen(body->preds) != 1 || body->preds[0] != hdr->id) return 0;

    /* The guard: i < n, or i + K <= n. */
    /* Every value of it is computed in the header, so that it is about the i
     * of this round: `val go = i < n` before the loop says nothing of a later
     * i. */
    IronLIR_Block *in = NULL;
    IronLIR_Instr *cmp = bce_find_def(fn, br->branch.cond, &in);
    if (!cmp || in != hdr) return 0;
    IronLIR_ValueId ivar = IRON_LIR_VALUE_INVALID, nval = IRON_LIR_VALUE_INVALID;
    int64_t K = 0;
    if (cmp->kind == IRON_LIR_LT) {
        ivar = cmp->binop.left; nval = cmp->binop.right; K = 1;
    } else if (cmp->kind == IRON_LIR_LTE) {
        IronLIR_Instr *a = bce_find_def(fn, cmp->binop.left, &in);
        int64_t k;
        if (!a || in != hdr || a->kind != IRON_LIR_ADD) return 0;
        if (t2_const(fn, a->binop.right, &k)) ivar = a->binop.left;
        else if (t2_const(fn, a->binop.left, &k)) ivar = a->binop.right;
        else return 0;
        if (k < 1) return 0;
        K = k; nval = cmp->binop.right;
    } else {
        return 0;
    }
    if (!t2_is_var(fn, ivar) || !t2_var_induction(fn, L, ivar, K)) return 0;
    for (int ii = 0; ii < hdr->instr_count; ii++)
        if (hdr->instrs[ii]->kind == IRON_LIR_STORE && hdr->instrs[ii]->store.ptr == ivar) return 0;

    /* n: the length of an array value. */
    IronLIR_Instr *nd = t2_def(fn, nval);
    if (!nd || nd->kind != IRON_LIR_GET_FIELD || !nd->field.field) return 0;
    IronLIR_ValueId arr = nd->field.object;
    Iron_Type *at = bce_value_type(fn, arr);
    if (!at) return 0;
    bool is_view = at->kind == IRON_TYPE_VIEW;
    bool is_list = at->kind == IRON_TYPE_ARRAY && at->array.size < 0 && !at->array.is_bounded &&
                   !(at->array.elem && at->array.elem->kind == IRON_TYPE_INTERFACE);
    if (is_view ? strcmp(nd->field.field, "len") != 0
                : !(is_list && strcmp(nd->field.field, "count") == 0)) return 0;
    /* The array value must not change inside the loop. */
    if (t2_is_var(fn, arr)) {
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            if (hmgeti(L->body_blocks, blk->id) < 0) continue;
            for (int ii = 0; ii < blk->instr_count; ii++)
                if (blk->instrs[ii]->kind == IRON_LIR_STORE && blk->instrs[ii]->store.ptr == arr)
                    return 0;
        }
    }
    IronLIR_Block *nblk = NULL;
    (void)bce_find_def(fn, nval, &nblk);
    bool n_in_header = nblk == hdr;
    bool loop_barrier_free = true;
    /* The slot the list was read from: a write to it, or to another name of
     * it, may leave a shorter list. */
    IronLIR_Instr *ad = is_list ? t2_def(fn, arr) : NULL;
    IronLIR_ValueId from = ad && ad->kind == IRON_LIR_LOAD ? ad->load.ptr : arr;
    if (is_list) {
        for (int bi = 0; bi < fn->block_count && loop_barrier_free; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            if (hmgeti(L->body_blocks, blk->id) < 0) continue;
            for (int ii = 0; ii < blk->instr_count; ii++)
                if (bce_instr_is_barrier(fn, blk->instrs[ii], &from, 1)) { loop_barrier_free = false; break; }
        }
        if (!n_in_header && !loop_barrier_free) return 0;
    }

    int elided = 0;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *A = fn->blocks[bi];
        if (hmgeti(L->body_blocks, A->id) < 0) continue;
        if (A != body && !dominates(idom, body_id, A->id)) continue;
        for (int ii = 0; ii < A->instr_count; ii++) {
            IronLIR_Instr *g = A->instrs[ii];
            if (!bce_checked_shape(fn, g) || g->index.bounds_elide) continue;
            if (g->index.array != arr) continue;
            int64_t off;
            if (!t2_index_offset(fn, g->index.index, ivar, &off) || off < 0 || off >= K) continue;
            /* `i + c` computed before the loop is of an earlier i. */
            if (g->index.index != ivar) {
                IronLIR_Block *ib = NULL;
                if (!bce_find_def(fn, g->index.index, &ib) || hmgeti(L->body_blocks, ib->id) < 0) continue;
            }
            /* No write to i between the header and the access. */
            bool written = false;
            for (int k = 0; k < ii && !written; k++)
                if (A->instrs[k]->kind == IRON_LIR_STORE && A->instrs[k]->store.ptr == ivar)
                    written = true;
            for (int sbi = 0; sbi < fn->block_count && !written; sbi++) {
                IronLIR_Block *S = fn->blocks[sbi];
                if (S == A || hmgeti(L->body_blocks, S->id) < 0 || S == hdr) continue;
                bool stores = false;
                for (int k = 0; k < S->instr_count; k++)
                    if (S->instrs[k]->kind == IRON_LIR_STORE && S->instrs[k]->store.ptr == ivar)
                        stores = true;
                if (stores && t2_path_avoiding_header(fn, L, S, A)) written = true;
            }
            if (written) continue;
            /* A list's length read in the header must still hold here. */
            if (is_list && !loop_barrier_free &&
                bce_region_has_barrier(fn, hdr, br, A, g, &from, 1)) continue;
            g->index.bounds_elide = true;
            g->index.bounds_in_range = true;
            elided++;
        }
    }
    return elided;
}

/* ── Tier 4: one check before the loop (#3479) ────────────────────────────
 * `while i < n { ... a[i + c] ... }` where n has nothing to do with the
 * length of a, so that Tier 2 cannot remove the check. Before the loop the
 * preheader computes one Bool, `ok`: every index of every round is in range.
 * The access keeps its check, asked only when `ok` is false: the C compiler
 * then makes two loops of it, and the one without checks can be vectorized.
 * A program that stops does so at the same element as before.
 *
 * Why `ok` implies the check. Let len be the length of a.
 *  - Neither len nor n changes in the loop: no instruction of it is a barrier
 *    (a call, a task, a store through a pointer or into a field, a free, see
 *    bce_instr_is_barrier), no store in it is to the variable that holds a or
 *    n, and no pointer, closure or task has been given those variables.
 *  - i only changes by `i = i + s` with a constant 0 < s <= K, and the header
 *    found i + K <= n (K is 1 for `i < n`) in this round before the access,
 *    with no store to i in between: i <= n - K. `ok` has asked n <= len, so i
 *    stays far from where it, or i + K, would wrap.
 *  - i is never negative: it starts at a constant >= 0, or `ok` has asked
 *    whether the i the loop starts with is >= 0.
 *  - the index is i + c with a constant c >= 0, so 0 <= i + c <= n - K + c,
 *    and `ok` has asked n <= len - d with d = max(0, c - K + 1), which gives
 *    i + c < len. len >= 0 and d is small, so len - d does not wrap.
 *
 * Only innermost loops, short ones (the loop is written twice), that end in
 * the header alone and where this answers everything that can stop: with a
 * `break`, a return or another check left the C compiler does not vectorize
 * the second loop either, and the questions before it are a loss. */
#define BCE_BEFORE_LOOP_MAX_INSTRS 40
#define BCE_BEFORE_LOOP_MAX_ACCESSES 8

/* Has the address of variable `v` been taken, or has a closure or task got it? */
static bool bce_var_is_shared(IronLIR_Func *fn, IronLIR_ValueId v) {
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            const IronLIR_ValueId *given = NULL;
            int count = 0;
            if (in->kind == IRON_LIR_ADDR_OF && in->addr_of.target == v) return true;
            if (in->kind == IRON_LIR_MAKE_CLOSURE) {
                given = in->make_closure.captures; count = in->make_closure.capture_count;
            } else if (in->kind == IRON_LIR_SPAWN) {
                given = in->spawn.captures; count = in->spawn.capture_count;
            } else if (in->kind == IRON_LIR_PARALLEL_FOR) {
                given = in->parallel_for.captures; count = in->parallel_for.capture_count;
            }
            for (int k = 0; k < count; k++)
                if (given[k] == v) return true;
        }
    }
    return false;
}

/* The steps of i in L: every store is `i = i + s`, 0 < s <= K. `*from_const`:
 * the stores outside L are constants >= 0. */
static bool bce_loop_counts_up(IronLIR_Func *fn, IronLIR_LoopInfo *L, IronLIR_ValueId v,
                               int64_t K, bool *from_const) {
    if (bce_var_is_shared(fn, v)) return false;
    *from_const = true;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        bool in_loop = hmgeti(L->body_blocks, blk->id) >= 0;
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind == IRON_LIR_CALL)
                for (int a = 0; a < in->call.arg_count; a++)
                    if (in->call.args[a] == v) return false;
            if (in->kind != IRON_LIR_STORE || in->store.ptr != v) continue;
            int64_t c;
            if (!in_loop) {
                if (!t2_const(fn, in->store.value, &c) || c < 0 || c > INT64_MAX - K) *from_const = false;
                continue;
            }
            IronLIR_Block *db = NULL;
            IronLIR_Instr *d = bce_find_def(fn, in->store.value, &db);
            if (!d || d->kind != IRON_LIR_ADD || hmgeti(L->body_blocks, db->id) < 0) return false;
            if (!(d->binop.left == v && t2_const(fn, d->binop.right, &c)) &&
                !(d->binop.right == v && t2_const(fn, d->binop.left, &c))) return false;
            if (c <= 0 || c > K) return false;
        }
    }
    return true;
}

/* No store to v between the header of L and instruction `at` of block A. */
static bool bce_same_since_header(IronLIR_Func *fn, IronLIR_LoopInfo *L, IronLIR_Block *A,
                                  int at, IronLIR_ValueId v) {
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *S = fn->blocks[bi];
        if (hmgeti(L->body_blocks, S->id) < 0) continue;
        for (int k = 0; k < S->instr_count; k++) {
            if (S->instrs[k]->kind != IRON_LIR_STORE || S->instrs[k]->store.ptr != v) continue;
            if (S->id == L->header) return false;
            if (S == A ? k < at : t2_path_avoiding_header(fn, L, S, A)) return false;
        }
    }
    return true;
}

/* `vid` as a value the preheader can use, or IRON_LIR_VALUE_INVALID. */
static IronLIR_ValueId bce_at_preheader(IronLIR_Func *fn, IronLIR_LoopInfo *L, IronLIR_Block *pre,
                                        IronLIR_ValueId vid, bool insert) {
    BceAvail av = bce_operand_avail(fn, L, vid);
    if (av == BCE_AVAIL_NO) return IRON_LIR_VALUE_INVALID;
    IronLIR_Instr *def = bce_find_def(fn, vid, NULL);
    if (def && def->kind == IRON_LIR_ALLOCA && bce_var_is_shared(fn, vid)) return IRON_LIR_VALUE_INVALID;
    if (def && def->kind == IRON_LIR_LOAD && bce_var_is_shared(fn, def->load.ptr))
        return IRON_LIR_VALUE_INVALID;
    if (av == BCE_AVAIL_OUTSIDE || !insert) return vid;
    IronLIR_Instr *c = bce_clone_valued_instr(fn, def);
    bce_insert_before_terminator(pre, c);
    return c->id;
}

static IronLIR_ValueId bce_question(IronLIR_Func *fn, IronLIR_Block *pre, IronLIR_InstrKind kind,
                                    IronLIR_ValueId left, IronLIR_ValueId right,
                                    Iron_Type *type, Iron_Span span) {
    IronLIR_Instr src;
    memset(&src, 0, sizeof(src));
    src.kind = kind;
    src.type = type;
    src.span = span;
    src.binop.left = left;
    src.binop.right = right;
    IronLIR_Instr *in = bce_clone_valued_instr(fn, &src);
    bce_insert_before_terminator(pre, in);
    return in->id;
}

static IronLIR_ValueId bce_const_before(IronLIR_Func *fn, IronLIR_Block *pre, int64_t value, Iron_Span span) {
    IronLIR_Instr src;
    memset(&src, 0, sizeof(src));
    src.kind = IRON_LIR_CONST_INT;
    src.type = iron_type_make_primitive(IRON_TYPE_INT);
    src.span = span;
    src.const_int.value = value;
    IronLIR_Instr *in = bce_clone_valued_instr(fn, &src);
    bce_insert_before_terminator(pre, in);
    return in->id;
}

static int bce_ask_before_loop(IronLIR_Func *fn, IronLIR_DomEntry *idom,
                               IronLIR_LoopInfo *loops, int loop_count, IronLIR_LoopInfo *L) {
    IronLIR_Block *hdr = find_block(fn, L->header);
    IronLIR_Block *pre = L->preheader ? find_block(fn, L->preheader) : NULL;
    if (!hdr || !pre || hdr->instr_count == 0 || !dominates(idom, L->preheader, L->header) ||
        (int)arrlen(pre->succs) != 1 || pre->succs[0] != L->header) return 0;
    for (int li = 0; li < loop_count; li++)
        if (&loops[li] != L && hmgeti(L->body_blocks, loops[li].header) >= 0) return 0;

    /* The guard: i < n, or i + K <= n, computed in the header. */
    IronLIR_Instr *br = hdr->instrs[hdr->instr_count - 1];
    if (br->kind != IRON_LIR_BRANCH) return 0;
    IronLIR_Block *body = find_block(fn, br->branch.then_block);
    if (!body || hmgeti(L->body_blocks, body->id) < 0 || (int)arrlen(body->preds) != 1 ||
        body->preds[0] != hdr->id) return 0;
    IronLIR_Block *in = NULL;
    IronLIR_Instr *cmp = bce_find_def(fn, br->branch.cond, &in);
    if (!cmp || in != hdr || (cmp->kind != IRON_LIR_LT && cmp->kind != IRON_LIR_LTE)) return 0;
    IronLIR_ValueId ivar = cmp->binop.left, n = cmp->binop.right;
    int64_t K = 1;
    if (cmp->kind == IRON_LIR_LTE) {
        IronLIR_Instr *a = bce_find_def(fn, cmp->binop.left, &in);
        if (!a || in != hdr || a->kind != IRON_LIR_ADD) return 0;
        if (t2_const(fn, a->binop.right, &K)) ivar = a->binop.left;
        else if (t2_const(fn, a->binop.left, &K)) ivar = a->binop.right;
        else return 0;
        if (K < 1 || K > INT32_MAX) return 0;
    }
    IronLIR_Instr *var = t2_def(fn, ivar);
    if (!t2_is_var(fn, ivar) || !var->alloca.alloc_type || var->alloca.alloc_type->kind != IRON_TYPE_INT) return 0;
    Iron_Type *nt = bce_value_type(fn, n);
    IronLIR_Instr *nvar = t2_def(fn, n);
    if (nvar && nvar->kind == IRON_LIR_ALLOCA) nt = nvar->alloca.alloc_type;
    if (!nt || nt->kind != IRON_TYPE_INT) return 0;
    bool from_const = false;
    if (!bce_loop_counts_up(fn, L, ivar, K, &from_const)) return 0;
    /* `i + K` of the first round could wrap with an i that is not known. */
    if (!from_const && cmp->kind == IRON_LIR_LTE) return 0;
    if (bce_at_preheader(fn, L, pre, n, false) == IRON_LIR_VALUE_INVALID) return 0;

    IronLIR_Instr *access[BCE_BEFORE_LOOP_MAX_ACCESSES];
    int64_t less[BCE_BEFORE_LOOP_MAX_ACCESSES];
    int count = 0, size = 0;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *A = fn->blocks[bi];
        if (hmgeti(L->body_blocks, A->id) < 0) continue;
        if (A != hdr && arrlen(A->succs) == 0) return 0;
        for (int si = 0; A != hdr && si < (int)arrlen(A->succs); si++)
            if (hmgeti(L->body_blocks, A->succs[si]) < 0) return 0;
        for (int ii = 0; ii < A->instr_count; ii++) {
            IronLIR_Instr *g = A->instrs[ii];
            if (g->kind != IRON_LIR_GET_INDEX && iron_lir_instr_may_trap(fn, g)) return 0;
            if (++size > BCE_BEFORE_LOOP_MAX_INSTRS || bce_instr_is_barrier(fn, g, NULL, 0)) return 0;
            if ((g->kind != IRON_LIR_GET_INDEX && g->kind != IRON_LIR_SET_INDEX) ||
                g->index.bounds_elide || g->index.bounds_unchecked || g->index.gone) continue;
            if (count == BCE_BEFORE_LOOP_MAX_ACCESSES || !bce_checked_shape(fn, g)) return 0;
            if (A != body && !dominates(idom, body->id, A->id)) return 0;
            Iron_Type *at = bce_value_type(fn, g->index.array);
            if (at->kind != IRON_TYPE_VIEW && (at->array.size >= 0 || at->array.is_bounded)) return 0;
            /* The list itself: a parameter, a variable, or the load of one. */
            IronLIR_Instr *ad = bce_find_def(fn, g->index.array, NULL);
            if (ad ? ad->kind != IRON_LIR_ALLOCA && ad->kind != IRON_LIR_LOAD && ad->kind != IRON_LIR_ARRAY_LIT &&
                     ad->kind != IRON_LIR_CALL
                   : !bce_is_param_value(fn, g->index.array)) return 0;
            if (bce_at_preheader(fn, L, pre, g->index.array, false) == IRON_LIR_VALUE_INVALID) return 0;
            int64_t c;
            if (!t2_index_offset(fn, g->index.index, ivar, &c) || c < 0 || c > INT32_MAX) return 0;
            if (g->index.index != ivar) {
                IronLIR_Block *ib = NULL;
                if (!bce_find_def(fn, g->index.index, &ib) || hmgeti(L->body_blocks, ib->id) < 0) return 0;
            }
            if (!bce_same_since_header(fn, L, A, ii, ivar)) return 0;
            access[count] = g;
            less[count++] = c - K + 1 > 0 ? c - K + 1 : 0;
        }
    }
    if (count == 0) return 0;

    /* ok = i >= 0 and, for each list, n <= length - d. */
    Iron_Type *int_t = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *bool_t = iron_type_make_primitive(IRON_TYPE_BOOL);
    Iron_Span span = br->span;
    IronLIR_ValueId limit = bce_at_preheader(fn, L, pre, n, true);
    IronLIR_ValueId ok = IRON_LIR_VALUE_INVALID;
    if (!from_const)
        ok = bce_question(fn, pre, IRON_LIR_GTE, ivar, bce_const_before(fn, pre, 0, span), bool_t, span);
    for (int k = 0; k < count; k++) {
        /* The same list again: the largest d answers for all of them. */
        bool asked = false;
        int64_t d = less[k];
        for (int j = 0; j < count; j++) {
            if (access[j]->index.array != access[k]->index.array) continue;
            if (j < k) asked = true;
            if (less[j] > d) d = less[j];
        }
        if (asked) continue;
        IronLIR_ValueId list = bce_at_preheader(fn, L, pre, access[k]->index.array, true);
        IronLIR_Instr src;
        memset(&src, 0, sizeof(src));
        src.kind = IRON_LIR_GET_FIELD;
        src.type = int_t;
        src.span = span;
        src.field.object = list;
        src.field.field = bce_value_type(fn, access[k]->index.array)->kind == IRON_TYPE_VIEW ? "len" : "count";
        IronLIR_Instr *length = bce_clone_valued_instr(fn, &src);
        bce_insert_before_terminator(pre, length);
        IronLIR_ValueId most = length->id;
        if (d > 0) most = bce_question(fn, pre, IRON_LIR_SUB, most, bce_const_before(fn, pre, d, span), int_t, span);
        IronLIR_ValueId fits = bce_question(fn, pre, IRON_LIR_LTE, limit, most, bool_t, span);
        ok = ok == IRON_LIR_VALUE_INVALID ? fits : bce_question(fn, pre, IRON_LIR_AND, ok, fits, bool_t, span);
    }
    for (int k = 0; k < count; k++) access[k]->index.bounds_ok = ok;
    return count;
}

/* Constant and masked 64-bit indices have a nonnegative upper bound. Only
 * equal-width signed/unsigned casts preserve it here; a narrowing conversion
 * could turn a positive value into a negative subscript. */
static bool bce_mask_upper_bound(IronLIR_Func *fn, IronLIR_ValueId id, int64_t *upper) {
    IronLIR_Instr *d = t2_def(fn, id);
    while (d && d->type && (d->type->kind == IRON_TYPE_INT || d->type->kind == IRON_TYPE_UINT64)) {
        if (d->kind != IRON_LIR_CAST) break;
        d = t2_def(fn, d->cast.value);
    }
    if (!d || !d->type || (d->type->kind != IRON_TYPE_INT && d->type->kind != IRON_TYPE_UINT64))
        return false;
    if (d->kind == IRON_LIR_CONST_INT) {
        *upper = d->const_int.value;
        return *upper >= 0;
    }
    if (d->kind != IRON_LIR_BAND) return false;
    if (!t2_const(fn, d->binop.right, upper) && !t2_const(fn, d->binop.left, upper)) return false;
    return *upper >= 0;
}

/* A materialized view is a pointer/length pair with an immutable length.
 * Once one branch established that length, an in-range masked subscript in
 * its dominated region needs no second check. A direct index < length guard
 * also suffices when that same SSA index is known to be nonnegative. */
static int bce_elide_guarded_views(IronLIR_Func *fn, IronLIR_DomEntry *idom) {
    int elided = 0;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *head = fn->blocks[bi];
        IronLIR_Instr *branch = head->instr_count ? head->instrs[head->instr_count - 1] : NULL;
        if (!branch || branch->kind != IRON_LIR_BRANCH) continue;
        IronLIR_Instr *test = t2_def(fn, branch->branch.cond);
        if (!test) continue;
        bool exact = test->kind == IRON_LIR_EQ || test->kind == IRON_LIR_NEQ;
        if (!exact && test->kind != IRON_LIR_LT && test->kind != IRON_LIR_GTE) continue;
        IronLIR_ValueId len = exact ? test->binop.left : test->binop.right;
        int64_t length = 0;
        if (exact && !t2_const(fn, test->binop.right, &length)) {
            if (!t2_const(fn, test->binop.left, &length)) continue;
            len = test->binop.right;
        }
        if (exact && length <= 0) continue;
        IronLIR_Instr *field = t2_def(fn, len);
        if (!field || field->kind != IRON_LIR_GET_FIELD || !field->field.field ||
            strcmp(field->field.field, "len") != 0) continue;
        IronLIR_ValueId view = field->field.object;
        Iron_Type *type = bce_value_type(fn, view);
        if (!type || type->kind != IRON_TYPE_VIEW) continue;
        IronLIR_Instr *origin = t2_def(fn, view);
        if (origin ? origin->kind != IRON_LIR_CALL
                   : !bce_is_param_value(fn, view) || (fn->param_is_var && fn->param_is_var[view - 1]))
            continue;
        bool true_edge = test->kind == IRON_LIR_EQ || test->kind == IRON_LIR_LT;
        IronLIR_BlockId next = true_edge ? branch->branch.then_block : branch->branch.else_block;
        IronLIR_Block *guarded = find_block(fn, next);
        if (!guarded || guarded == fn->blocks[0] || arrlen(guarded->preds) != 1 ||
            branch->branch.then_block == branch->branch.else_block)
            continue;
        for (int ai = 0; ai < fn->block_count; ai++) {
            IronLIR_Block *block = fn->blocks[ai];
            if (block != guarded && !dominates(idom, next, block->id)) continue;
            for (int j = 0; j < block->instr_count; j++) {
                IronLIR_Instr *access = block->instrs[j];
                if ((access->kind != IRON_LIR_GET_INDEX && access->kind != IRON_LIR_SET_INDEX) ||
                    access->index.bounds_elide || access->index.bounds_unchecked || access->index.gone ||
                    access->index.array != view)
                    continue;
                int64_t upper;
                if (!bce_mask_upper_bound(fn, access->index.index, &upper)) continue;
                if (exact ? upper >= length : access->index.index != test->binop.left) continue;
                access->index.bounds_elide = true;
                access->index.bounds_in_range = true;
                elided++;
            }
        }
    }
    return elided;
}

static bool run_bounds_check_elimination(IronLIR_Module *module,
                                         BoundsElisionStat *stat) {
    if (stat) memset(stat, 0, sizeof(*stat));
    if (!module) return false;
    bool any_changed = false;

    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;

        rebuild_cfg_edges(fn);
        IronLIR_DomEntry *idom = build_domtree(fn);

        if (stat) {
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    if (bce_checked_shape(fn, blk->instrs[ii])) stat->checks_total++;
                }
            }
        }

        int guarded_views = bce_elide_guarded_views(fn, idom);
        if (guarded_views) {
            any_changed = true;
            if (stat) stat->elided_t2 += guarded_views;
        }

        /* ── Tier 1: dominator-redundant checks ──────────────────────────── */
        for (int g2bi = 0; g2bi < fn->block_count; g2bi++) {
            IronLIR_Block *g2_blk = fn->blocks[g2bi];
            for (int g2ii = 0; g2ii < g2_blk->instr_count; g2ii++) {
                IronLIR_Instr *g2 = g2_blk->instrs[g2ii];
                if (!bce_checked_shape(fn, g2)) continue;
                if (g2->index.bounds_elide) continue;

                bool matched = false;
                for (int g1bi = 0; g1bi < fn->block_count && !matched; g1bi++) {
                    IronLIR_Block *g1_blk = fn->blocks[g1bi];
                    for (int g1ii = 0; g1ii < g1_blk->instr_count; g1ii++) {
                        IronLIR_Instr *g1 = g1_blk->instrs[g1ii];
                        if (g1 == g2) continue;
                        if (!bce_checked_shape(fn, g1)) continue;
                        /* g1 must still CARRY its check (an elided g1 only
                         * covers g2 transitively through ITS dominator, and
                         * region-cleanliness does not compose across an
                         * arbitrary CFG — require the executable check). */
                        if (g1->index.bounds_elide) continue;

                        IronLIR_ValueId watched[4];
                        int watched_count = 0;
                        if (!bce_values_equiv(fn, g1->index.array, g2->index.array,
                                              watched, &watched_count)) continue;
                        if (!bce_values_equiv(fn, g1->index.index, g2->index.index,
                                              watched, &watched_count)) continue;

                        /* Dominance: same-block order, else domtree. */
                        if (g1_blk == g2_blk) {
                            if (g1ii >= g2ii) continue;
                        } else if (!dominates(idom, g1_blk->id, g2_blk->id)) {
                            continue;
                        }

                        if (bce_region_has_barrier(fn, g1_blk, g1, g2_blk, g2,
                                                   watched, watched_count)) {
                            continue;
                        }

                        g2->index.bounds_elide = true;
                        if (stat) stat->elided_t1++;
                        any_changed = true;
                        matched = true;
                        break;
                    }
                }
            }
        }

        /* ── Tier 1b: loop-scoped dominator rule ───────────────────────────
         * The pairwise region scan above over-approximates: from a check g1
         * in a loop HEADER, every forward-reachable block is scanned —
         * including the loop-EXIT continuation (e.g. the outer loop's
         * increment), whose stores reject the pair although they can only
         * run after the header re-executes g1. Loop-scoped argument: in a
         * reducible CFG a natural loop is entered only through its header,
         * so between the LAST execution of a header-resident g1 and any
         * execution of a body-resident g2 of the same loop, control stays
         * inside the loop. Hence: g1 in L's header block, g2 in L's body,
         * equivalent operands, and NO barrier w.r.t. the watched allocas in
         * ANY block of L → g2's check is redundant. (If Tier 3 later hoists
         * g1 to the preheader, coverage still holds: the hoist preconditions
         * — barrier-free body + no in-loop stores to the operand allocas —
         * make the once-per-entry check valid for every iteration.) */
        int loop_count = 0;
        IronLIR_LoopInfo *loops = build_loop_info(fn, idom, &loop_count);
        for (int li = 0; li < loop_count; li++) {
            IronLIR_LoopInfo *L = &loops[li];
            IronLIR_Block *hdr = find_block(fn, L->header);
            if (!hdr) continue;

            for (int g2bi = 0; g2bi < fn->block_count; g2bi++) {
                IronLIR_Block *g2_blk = fn->blocks[g2bi];
                if (g2_blk == hdr) continue; /* same-block pairs: Tier 1 */
                if (hmgeti(L->body_blocks, g2_blk->id) < 0) continue;
                for (int g2ii = 0; g2ii < g2_blk->instr_count; g2ii++) {
                    IronLIR_Instr *g2 = g2_blk->instrs[g2ii];
                    if (!bce_checked_shape(fn, g2)) continue;
                    if (g2->index.bounds_elide) continue;

                    for (int g1ii = 0; g1ii < hdr->instr_count; g1ii++) {
                        IronLIR_Instr *g1 = hdr->instrs[g1ii];
                        if (g1 == g2) continue;
                        if (!bce_checked_shape(fn, g1)) continue;
                        if (g1->index.bounds_elide) continue;

                        IronLIR_ValueId watched[4];
                        int watched_count = 0;
                        if (!bce_values_equiv(fn, g1->index.array, g2->index.array,
                                              watched, &watched_count)) continue;
                        if (!bce_values_equiv(fn, g1->index.index, g2->index.index,
                                              watched, &watched_count)) continue;

                        /* No barrier in any block of L (header included). */
                        bool loop_barrier = false;
                        for (int bi = 0; bi < fn->block_count && !loop_barrier; bi++) {
                            IronLIR_Block *blk = fn->blocks[bi];
                            if (hmgeti(L->body_blocks, blk->id) < 0) continue;
                            for (int ii = 0; ii < blk->instr_count; ii++) {
                                if (bce_instr_is_barrier(fn, blk->instrs[ii],
                                                         watched, watched_count)) {
                                    loop_barrier = true;
                                    break;
                                }
                            }
                        }
                        if (loop_barrier) continue;

                        g2->index.bounds_elide = true;
                        if (stat) stat->elided_t1++;
                        any_changed = true;
                        break;
                    }
                }
            }
        }

        /* ── Tier 2: loop range rule (see t2_elide_loop) ─────────────────── */
        for (int li = 0; li < loop_count; li++) {
            int n = t2_elide_loop(fn, idom, &loops[li]);
            if (n > 0) {
                any_changed = true;
                if (stat) stat->elided_t2 += n;
            }
        }

        /* ── Tier 3: LICM check hoisting (header-resident GET_INDEX only) ── */
        for (int li = 0; li < loop_count; li++) {
            IronLIR_LoopInfo *L = &loops[li];
            if (L->preheader == 0) continue;
            if (!dominates(idom, L->preheader, L->header)) continue;
            IronLIR_Block *pre = find_block(fn, L->preheader);
            IronLIR_Block *hdr = find_block(fn, L->header);
            if (!pre || !hdr) continue;
            if ((int)arrlen(pre->succs) != 1 || pre->succs[0] != L->header)
                continue;

            /* Loop body must be bounds-barrier-free (empty watched set: the
             * opcode barriers; per-candidate STOREs are re-checked by
             * bce_operand_avail). */
            bool body_barrier = false;
            for (int bi = 0; bi < fn->block_count && !body_barrier; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                if (hmgeti(L->body_blocks, blk->id) < 0) continue;
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    if (bce_instr_is_barrier(fn, blk->instrs[ii], NULL, 0)) {
                        body_barrier = true;
                        break;
                    }
                }
            }
            if (body_barrier) continue;

            /* Walk the header prefix: pure instrs skip; the first
             * non-hoistable trapping instr stops the walk (later checks are
             * then not provably reached before it — mirror gencheck T3). */
            for (int ii = 0; ii < hdr->instr_count; ii++) {
                IronLIR_Instr *g = hdr->instrs[ii];
                if (g->kind != IRON_LIR_GET_INDEX) {
                    if (t3_instr_is_nontrapping_pure(g)) continue;
                    break;
                }
                if (g->index.bounds_elide) {
                    /* Already-elided access: guard removed because a
                     * dominating check proved the index in — the raw load
                     * cannot trap, safe to walk past. */
                    continue;
                }
                if (!bce_checked_shape(fn, g)) {
                    /* Fallback-path access (array type not visible): the
                     * emitter lowers it to an Iron_List_*_get CALL whose
                     * macro guard can panic — later checks are not provably
                     * reached before it. Stop the walk (mirror gencheck). */
                    break;
                }
                BceAvail arr_av = bce_operand_avail(fn, L, g->index.array);
                BceAvail idx_av = bce_operand_avail(fn, L, g->index.index);
                if (arr_av == BCE_AVAIL_NO || idx_av == BCE_AVAIL_NO) break;

                /* Build the preheader check: clone invariant LOAD operands
                 * first (from the BLOCK-RESIDENT def — the value table can be
                 * stale), then the checked GET_INDEX clone itself (fresh,
                 * unused value → use_count 0 → never inline-suppressed). */
                IronLIR_ValueId arr_vid = g->index.array;
                IronLIR_ValueId idx_vid = g->index.index;
                if (arr_av == BCE_AVAIL_CLONE_LOAD) {
                    IronLIR_Instr *lc =
                        bce_clone_valued_instr(fn, bce_find_def(fn, arr_vid, NULL));
                    bce_insert_before_terminator(pre, lc);
                    arr_vid = lc->id;
                }
                if (idx_av == BCE_AVAIL_CLONE_LOAD) {
                    IronLIR_Instr *lc =
                        bce_clone_valued_instr(fn, bce_find_def(fn, idx_vid, NULL));
                    bce_insert_before_terminator(pre, lc);
                    idx_vid = lc->id;
                }
                IronLIR_Instr *gc = bce_clone_valued_instr(fn, g);
                gc->index.array        = arr_vid;
                gc->index.index        = idx_vid;
                gc->index.value        = IRON_LIR_VALUE_INVALID;
                gc->index.bounds_elide = false;
                bce_insert_before_terminator(pre, gc);

                g->index.bounds_elide = true;
                g->index.bounds_in_range = true;
                if (stat) stat->hoisted_t3++;
                any_changed = true;
            }
        }
        /* ── Tier 4: one check before the loop (see bce_ask_before_loop) ─── */
        for (int li = 0; li < loop_count; li++) {
            int n = bce_ask_before_loop(fn, idom, loops, loop_count, &loops[li]);
            if (n > 0) {
                any_changed = true;
                if (stat) stat->before_t4 += n;
            }
        }
        for (int li = 0; li < loop_count; li++) {
            hmfree(loops[li].body_blocks);
        }
        arrfree(loops);
        hmfree(idom);
    }

    return any_changed;
}

/* ── Function inlining pass ───────────────────────────────────────────────── */

/* Count total instructions in a function (for size threshold). */
static int count_func_instructions(IronLIR_Func *fn) {
    int count = 0;
    for (int bi = 0; bi < fn->block_count; bi++)
        count += fn->blocks[bi]->instr_count;
    return count;
}

/* Check whether a function directly calls itself (recursion guard). */
static bool func_has_self_call(IronLIR_Func *fn) {
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *instr = blk->instrs[ii];
            if (instr->kind != IRON_LIR_CALL) continue;
            const char *callee_name = NULL;
            if (instr->call.func_decl) {
                callee_name = instr->call.func_decl->name;
            } else if (instr->call.func_ptr != IRON_LIR_VALUE_INVALID) {
                IronLIR_ValueId fptr = instr->call.func_ptr;
                if (fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                    fn->value_table[fptr] &&
                    fn->value_table[fptr]->kind == IRON_LIR_FUNC_REF) {
                    callee_name = fn->value_table[fptr]->func_ref.func_name;
                }
            }
            if (callee_name && strcmp(callee_name, fn->name) == 0) return true;
        }
    }
    return false;
}

/* Inline a single CALL instruction into its containing function.
 *
 * call_block     — the block containing the CALL
 * call_idx       — index of the CALL instruction in call_block->instrs
 * call_instr     — the CALL instruction itself
 * callee         — the function to inline
 *
 * Algorithm overview:
 *   1. Pre-populate id_remap with callee param synthetic IDs -> call arg IDs.
 *   2. Insert result ALLOCA into call_block BEFORE call_idx (so it's declared
 *      before the cloned body in C emission order).
 *   3. Clone callee blocks; assign fresh caller IDs; build id_remap.
 *   4. Apply id_remap to all cloned instructions.
 *   5. Apply block_remap to cloned terminators.
 *   6. Create merge block (LOAD from result alloca).
 *   7. Replace RETURN in cloned blocks with STORE+JUMP to merge.
 *   8. Split call_block at CALL site; wire JUMP edges.
 *   9. Propagate load_result_id -> call_id replacement to continuation.
 */
/* The rc, weak rc and pointer operands of `instr`, `from` replaced by `to`.
 * apply_replacements() leaves these operands alone (see the note there),
 * but the result of an inlined call must be renamed in them too. The
 * release of an `rc T?` temporary (`count(none())`) named the removed
 * call, and so did a read through a pointer an inlined function returned
 * (`val q = pass(&p.x)`, then `"{q}"`): the C did not compile. */
static void replace_rc_operand(IronLIR_Instr *instr, IronLIR_ValueId from,
                               IronLIR_ValueId to) {
    IronLIR_ValueId *ops[2] = { NULL, NULL };
    switch ((int)instr->kind) {
    case IRON_LIR_RC_RETAIN:         ops[0] = &instr->rc_retain.target; break;
    case IRON_LIR_RC_RELEASE:        ops[0] = &instr->rc_release.target; break;
    case IRON_LIR_WEAK_RC_RETAIN:    ops[0] = &instr->weak_rc_retain.target; break;
    case IRON_LIR_WEAK_RC_RELEASE:   ops[0] = &instr->weak_rc_release.target; break;
    case IRON_LIR_WEAK_RC_DOWNGRADE: ops[0] = &instr->weak_rc_downgrade.source; break;
    case IRON_LIR_WEAK_RC_UPGRADE:   ops[0] = &instr->weak_rc_upgrade.source; break;
    case IRON_LIR_ADDR_OF:           ops[0] = &instr->addr_of.target; break;
    case IRON_LIR_PTR_LOAD:          ops[0] = &instr->ptr_load.fp; break;
    case IRON_LIR_PTR_STORE:
        ops[0] = &instr->ptr_store.fp;
        ops[1] = &instr->ptr_store.value;
        break;
    case IRON_LIR_PTR_OFFSET:
        ops[0] = &instr->ptr_offset.ptr;
        ops[1] = &instr->ptr_offset.offset;
        break;
    case IRON_LIR_PTR_DIFF:
        ops[0] = &instr->ptr_diff.a;
        ops[1] = &instr->ptr_diff.b;
        break;
    case IRON_LIR_GENCHECK:
        ops[0] = &instr->gencheck.ptr;
        ops[1] = &instr->gencheck.root_alloc;
        break;
    default: break;
    }
    for (int i = 0; i < 2; i++)
        if (ops[i] && *ops[i] == from) *ops[i] = to;
}

static void inline_call_site(IronLIR_Func *fn,
                              IronLIR_Block *call_block,
                              int call_idx,
                              IronLIR_Instr *call_instr,
                              IronLIR_Func *callee) {
    /* ── Remap tables ──────────────────────────────────────────────────── */
    ValueReplEntry *id_remap    = NULL;
    BlockIdRemap   *block_remap = NULL;

    /* ── Step 1: Pre-populate param synthetic IDs ──────────────────────── */
    /*
     * In the callee, parameters occupy synthetic ValueIds 1..param_count.
     * These IDs have no backing instruction (value_table[id] = NULL) and are
     * never seen as the "id" field of any instruction.  We must map them to
     * the corresponding call arguments NOW, before cloning, so that
     * apply_replacements can rewrite param-uses in the cloned body.
     *
     * We discover the param-value IDs by scanning STORE instructions in the
     * callee entry block: each `store alloca_id, param_val_id` reveals a
     * param_val_id.  We collect them in declaration order and map each to
     * the matching call argument.
     */
    if (callee->param_count > 0 && call_instr->call.arg_count == callee->param_count) {
        IronLIR_Block *entry_blk = callee->block_count > 0 ? callee->blocks[0] : NULL;
        if (entry_blk) {
            int found = 0;
            for (int ii = 0; ii < entry_blk->instr_count && found < callee->param_count; ii++) {
                IronLIR_Instr *instr = entry_blk->instrs[ii];
                if (instr->kind == IRON_LIR_STORE) {
                    /* store alloca_id, param_val_id */
                    IronLIR_ValueId pval = instr->store.value;
                    /* Verify pval is a synthetic param ID (value_table[pval] == NULL
                     * and pval is in range 1..param_count) */
                    if (pval >= 1 && pval <= (IronLIR_ValueId)callee->param_count &&
                        (ptrdiff_t)pval < arrlen(callee->value_table) &&
                        callee->value_table[pval] == NULL) {
                        hmput(id_remap, pval, call_instr->call.args[found]);
                        found++;
                    }
                }
            }
        }
    }

    /* ── Step 2: Create result ALLOCA in call_block before call_idx ─────── */
    /*
     * The result alloca MUST be declared before the cloned callee blocks in
     * C emission order, because cloned RETURN->STORE instructions reference
     * it.  We insert it into call_block at position call_idx (shifting the
     * CALL instruction one slot right), which keeps it in call_block (before
     * the JUMP to cloned entry after the split).
     */
    bool non_void = (callee->return_type != NULL) &&
                    (call_instr->id != IRON_LIR_VALUE_INVALID);

    IronLIR_ValueId result_alloca_id = IRON_LIR_VALUE_INVALID;
    IronLIR_ValueId load_result_id   = IRON_LIR_VALUE_INVALID;

    if (non_void) {
        IronLIR_Instr *result_alloca = iron_lir_instr_new(fn);
        if (!result_alloca) iron_oom_abort("lir_optimize.c:inline_call_site result_alloca");
        memset(result_alloca, 0, sizeof(*result_alloca));
        result_alloca->kind              = IRON_LIR_ALLOCA;
        result_alloca->type              = callee->return_type;
        result_alloca->span              = call_instr->span;
        result_alloca->alloca.alloc_type = callee->return_type;
        result_alloca->alloca.name_hint  = NULL;
        /* Pin analysis ran before inlining. Only the cloned returns
         * store here and the merge loads the value. No code receives
         * the address of this slot, so no call can pin it (#3405). */
        result_alloca->alloca.opt_private = iron_type_stores_optional(callee->return_type);
        result_alloca->id = fn->next_value_id++;
        while (arrlen(fn->value_table) <= (ptrdiff_t)result_alloca->id)
            arrput(fn->value_table, NULL);
        fn->value_table[result_alloca->id] = result_alloca;
        result_alloca_id = result_alloca->id;

        /* Insert at call_idx: shift CALL and everything after it right by 1 */
        arrput(call_block->instrs, NULL);
        call_block->instr_count++;
        for (int k = call_block->instr_count - 1; k > call_idx; k--)
            call_block->instrs[k] = call_block->instrs[k - 1];
        call_block->instrs[call_idx] = result_alloca;
        call_idx++;  /* CALL is now at call_idx (after the alloca) */
    }

    /* ── Step 3: Clone callee blocks into caller ────────────────────────── */
    IronLIR_BlockId cloned_entry_id  = IRON_LIR_BLOCK_INVALID;
    int cloned_block_start = fn->block_count;  /* index where cloned blocks start */

    for (int bi = 0; bi < callee->block_count; bi++) {
        IronLIR_Block *src_blk = callee->blocks[bi];

        IronLIR_Block *new_blk = ARENA_ALLOC(fn->arena, IronLIR_Block);
        if (!new_blk) iron_oom_abort("lir_optimize.c:inline_call_site new_blk");
        memset(new_blk, 0, sizeof(*new_blk));
        new_blk->id    = fn->next_block_id++;
        new_blk->label = src_blk->label ? src_blk->label : "inline_body";

        hmput(block_remap, src_blk->id, new_blk->id);
        if (bi == 0) cloned_entry_id = new_blk->id;

        for (int ii = 0; ii < src_blk->instr_count; ii++) {
            IronLIR_Instr *src    = src_blk->instrs[ii];
            IronLIR_Instr *cloned = iron_lir_instr_new(fn);
            if (!cloned) iron_oom_abort("lir_optimize.c:inline_call_site cloned_instr");
            memcpy(cloned, src, sizeof(*src));
            /* No slot of the callee is a capture of this function, whatever
             * its name (#3149). */
            if (src->kind == IRON_LIR_ALLOCA) cloned->alloca.capture = 0;
            /* The store of a parameter has no position of its own: here it is
             * the argument of this call, and the check of a heap cell given
             * to it names the call (#2978). */
            if (src->kind == IRON_LIR_STORE && !src->span.filename &&
                hmgeti(id_remap, src->store.value) >= 0)
                cloned->span = call_instr->span;

            /* The arrays of an instruction are its own: the copy gets copies. */
            if (src->kind == IRON_LIR_CALL) {
                cloned->call.args = NULL;
                for (int k = 0; src->call.args && k < src->call.arg_count; k++)
                    arrput(cloned->call.args, src->call.args[k]);
            }
            if (src->kind == IRON_LIR_CONSTRUCT) {
                cloned->construct.field_vals = NULL;
                for (int k = 0; src->construct.field_vals && k < src->construct.field_count; k++)
                    arrput(cloned->construct.field_vals, src->construct.field_vals[k]);
            }
            if (src->kind == IRON_LIR_ARRAY_LIT) {
                cloned->array_lit.elements = NULL;
                for (int k = 0; src->array_lit.elements && k < src->array_lit.element_count; k++)
                    arrput(cloned->array_lit.elements, src->array_lit.elements[k]);
            }
            if (src->kind == IRON_LIR_INTERP_STRING) {
                cloned->interp_string.parts = NULL;
                for (int k = 0; src->interp_string.parts && k < src->interp_string.part_count; k++)
                    arrput(cloned->interp_string.parts, src->interp_string.parts[k]);
            }
            if (src->kind == IRON_LIR_MAKE_CLOSURE) {
                cloned->make_closure.captures = NULL;
                for (int k = 0; src->make_closure.captures && k < src->make_closure.capture_count; k++)
                    arrput(cloned->make_closure.captures, src->make_closure.captures[k]);
            }
            if (src->kind == IRON_LIR_PARALLEL_FOR) {
                cloned->parallel_for.captures = NULL;
                for (int k = 0; src->parallel_for.captures && k < src->parallel_for.capture_count; k++)
                    arrput(cloned->parallel_for.captures, src->parallel_for.captures[k]);
            }
            if (src->kind == IRON_LIR_SPAWN) {
                cloned->spawn.captures = NULL;
                for (int k = 0; src->spawn.captures && k < src->spawn.capture_count; k++)
                    arrput(cloned->spawn.captures, src->spawn.captures[k]);
            }
            if (src->kind == IRON_LIR_SWITCH) {
                cloned->sw.case_values = NULL;
                cloned->sw.case_blocks = NULL;
                for (int k = 0; k < src->sw.case_count; k++) {
                    arrput(cloned->sw.case_values, src->sw.case_values[k]);
                    arrput(cloned->sw.case_blocks, src->sw.case_blocks[k]);
                }
            }
            if (src->kind == IRON_LIR_PHI) {
                cloned->phi.values = NULL;
                cloned->phi.pred_blocks = NULL;
                for (int k = 0; k < src->phi.count; k++) {
                    arrput(cloned->phi.values, src->phi.values[k]);
                    arrput(cloned->phi.pred_blocks, src->phi.pred_blocks[k]);
                }
            }

            /* Assign fresh value ID (Pitfall 1: ID must not collide with caller). */
            if (src->id != IRON_LIR_VALUE_INVALID) {
                IronLIR_ValueId old_id = src->id;
                cloned->id = fn->next_value_id++;
                while (arrlen(fn->value_table) <= (ptrdiff_t)cloned->id)
                    arrput(fn->value_table, NULL);
                fn->value_table[cloned->id] = cloned;
                hmput(id_remap, old_id, cloned->id);
            } else {
                cloned->id = IRON_LIR_VALUE_INVALID;
            }

            arrput(new_blk->instrs, cloned);
            new_blk->instr_count++;
        }

        arrput(fn->blocks, new_blk);
        fn->block_count++;
    }

    /* ── Step 4: Apply value ID remap to all cloned instructions ─────────── */
    for (int bi = cloned_block_start; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            apply_replacements(blk->instrs[ii], id_remap);
        }
    }

    /* ── Step 5: Apply block ID remap to terminators in cloned blocks ─────── */
    for (int bi = cloned_block_start; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *instr = blk->instrs[ii];
            if (instr->kind == IRON_LIR_JUMP) {
                ptrdiff_t idx = hmgeti(block_remap, instr->jump.target);
                if (idx >= 0) instr->jump.target = block_remap[idx].value;
            } else if (instr->kind == IRON_LIR_BRANCH) {
                ptrdiff_t idx;
                idx = hmgeti(block_remap, instr->branch.then_block);
                if (idx >= 0) instr->branch.then_block = block_remap[idx].value;
                idx = hmgeti(block_remap, instr->branch.else_block);
                if (idx >= 0) instr->branch.else_block = block_remap[idx].value;
            } else if (instr->kind == IRON_LIR_SWITCH) {
                ptrdiff_t idx;
                idx = hmgeti(block_remap, instr->sw.default_block);
                if (idx >= 0) instr->sw.default_block = block_remap[idx].value;
                for (int ci2 = 0; ci2 < instr->sw.case_count; ci2++) {
                    idx = hmgeti(block_remap, instr->sw.case_blocks[ci2]);
                    if (idx >= 0) instr->sw.case_blocks[ci2] = block_remap[idx].value;
                }
            }
        }
    }

    /* ── Step 6: Create merge block ───────────────────────────────────────── */
    /*
     * The merge block receives control flow from each cloned RETURN site.
     * If non-void: it contains only a LOAD from result_alloca and a JUMP to
     * the continuation block (the LOAD is added here; JUMP added in step 8).
     */
    IronLIR_Block *merge = ARENA_ALLOC(fn->arena, IronLIR_Block);
    if (!merge) iron_oom_abort("lir_optimize.c:inline_call_site merge_blk");
    memset(merge, 0, sizeof(*merge));
    merge->id    = fn->next_block_id++;
    merge->label = "inline_merge";

    if (non_void) {
        IronLIR_Instr *load_result = iron_lir_instr_new(fn);
        if (!load_result) iron_oom_abort("lir_optimize.c:inline_call_site load_result");
        memset(load_result, 0, sizeof(*load_result));
        load_result->kind     = IRON_LIR_LOAD;
        load_result->type     = callee->return_type;
        load_result->span     = call_instr->span;
        load_result->load.ptr = result_alloca_id;
        load_result->id = fn->next_value_id++;
        while (arrlen(fn->value_table) <= (ptrdiff_t)load_result->id)
            arrput(fn->value_table, NULL);
        fn->value_table[load_result->id] = load_result;
        load_result_id = load_result->id;

        arrput(merge->instrs, load_result);
        merge->instr_count++;
    }

    arrput(fn->blocks, merge);
    fn->block_count++;

    /* ── Step 7: Replace RETURN in cloned blocks with STORE + JUMP ─────────── */
    /*
     * By this point, apply_replacements has already run on cloned instrs, so
     * ret.value is in caller ID space.
     */
    for (int bi = cloned_block_start; bi < fn->block_count - 1; bi++) {  /* -1 to skip merge */
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *instr = blk->instrs[ii];
            if (instr->kind != IRON_LIR_RETURN) continue;

            IronLIR_Instr *jump_to_merge = iron_lir_instr_new(fn);
            if (!jump_to_merge) iron_oom_abort("lir_optimize.c:inline_call_site jump_to_merge");
            memset(jump_to_merge, 0, sizeof(*jump_to_merge));
            jump_to_merge->kind        = IRON_LIR_JUMP;
            jump_to_merge->id          = IRON_LIR_VALUE_INVALID;
            jump_to_merge->jump.target = merge->id;
            jump_to_merge->span        = instr->span;

            if (non_void && !instr->ret.is_void) {
                IronLIR_Instr *store_ret = iron_lir_instr_new(fn);
                if (!store_ret) iron_oom_abort("lir_optimize.c:inline_call_site store_ret");
                memset(store_ret, 0, sizeof(*store_ret));
                store_ret->kind        = IRON_LIR_STORE;
                store_ret->id          = IRON_LIR_VALUE_INVALID;
                store_ret->span        = instr->span;
                store_ret->store.ptr   = result_alloca_id;
                store_ret->store.value = instr->ret.value;

                blk->instrs[ii] = store_ret;
                /* Insert JUMP immediately after STORE */
                arrput(blk->instrs, NULL);
                blk->instr_count++;
                for (int k = blk->instr_count - 1; k > ii + 1; k--)
                    blk->instrs[k] = blk->instrs[k - 1];
                blk->instrs[ii + 1] = jump_to_merge;
            } else {
                blk->instrs[ii] = jump_to_merge;
            }
            break;  /* only one terminator per block */
        }
    }

    /* ── Step 8: Split caller block at the CALL site ─────────────────────── */
    /*
     * call_block layout at this point (call_idx adjusted above if non_void):
     *   [0 .. call_idx-1]           — pre-call instrs (+ result alloca if non_void)
     *   [call_idx]                  — the CALL instr  (to be removed)
     *   [call_idx+1 .. end]         — post-call instrs -> go to cont block
     */
    IronLIR_Block *cont = ARENA_ALLOC(fn->arena, IronLIR_Block);
    if (!cont) iron_oom_abort("lir_optimize.c:inline_call_site cont_blk");
    memset(cont, 0, sizeof(*cont));
    cont->id    = fn->next_block_id++;
    cont->label = "inline_cont";

    for (int k = call_idx + 1; k < call_block->instr_count; k++) {
        arrput(cont->instrs, call_block->instrs[k]);
        cont->instr_count++;
    }

    /* Truncate call_block to pre-call instructions (dropping CALL) */
    call_block->instr_count = call_idx;
    arrsetlen(call_block->instrs, (ptrdiff_t)call_idx);

    /* JUMP from call_block to cloned callee entry */
    IronLIR_Instr *jump_to_entry = iron_lir_instr_new(fn);
    if (!jump_to_entry) iron_oom_abort("lir_optimize.c:inline_call_site jump_to_entry");
    memset(jump_to_entry, 0, sizeof(*jump_to_entry));
    jump_to_entry->kind        = IRON_LIR_JUMP;
    jump_to_entry->id          = IRON_LIR_VALUE_INVALID;
    jump_to_entry->jump.target = cloned_entry_id;
    jump_to_entry->span        = call_instr->span;
    arrput(call_block->instrs, jump_to_entry);
    call_block->instr_count++;

    /* JUMP from merge to continuation */
    IronLIR_Instr *jump_to_cont = iron_lir_instr_new(fn);
    if (!jump_to_cont) iron_oom_abort("lir_optimize.c:inline_call_site jump_to_cont");
    memset(jump_to_cont, 0, sizeof(*jump_to_cont));
    jump_to_cont->kind        = IRON_LIR_JUMP;
    jump_to_cont->id          = IRON_LIR_VALUE_INVALID;
    jump_to_cont->jump.target = cont->id;
    jump_to_cont->span        = call_instr->span;
    arrput(merge->instrs, jump_to_cont);
    merge->instr_count++;

    /* Append continuation block at the end of the function's block array.
     *
     * The continuation block may contain ALLOCA instructions (loop variables,
     * etc.) that were split from the original call_block.  These allocas may be
     * referenced by while-loop blocks that appear at lower block-array indices.
     * The C emitter's backward-reference hoisting mechanism (emit_c.c) is
     * responsible for pre-declaring such allocas at function entry.
     */
    arrput(fn->blocks, cont);
    fn->block_count++;

    /* ── Step 9: Propagate inline result throughout the caller function ─── */
    /*
     * The CALL's result ID (call_instr->id) may be used in any block of the
     * caller function, not just the immediately-following continuation block.
     * For example, if the CALL result is used in a branch target block that
     * was already in fn->blocks before splitting, those references must be
     * updated to load_result_id.
     *
     * CRITICAL: Use a fresh, minimal remap containing ONLY the mapping
     * call_instr->id -> load_result_id.  The id_remap table built during
     * cloning maps callee IDs to new caller IDs; applying it here would
     * wrongly replace existing caller-space operands that happen to share
     * integer values with callee IDs.
     *
     * We apply to ALL blocks EXCEPT the cloned callee blocks (cloned_block_start
     * to fn->block_count - 2, exclusive) and the merge block — those have
     * already been handled.  Practically: apply to all original caller blocks
     * (0..cloned_block_start) and the cont block.
     */
    if (non_void && call_instr->id != IRON_LIR_VALUE_INVALID) {
        ValueReplEntry *result_remap = NULL;
        hmput(result_remap, call_instr->id, load_result_id);
        /* Apply to all original caller blocks (indices 0..cloned_block_start-1)
         * and the continuation block. Skip call_block itself (call was removed)
         * and the cloned/merge blocks (don't exist yet in caller ID space). */
        for (int bi2 = 0; bi2 < cloned_block_start; bi2++) {
            if (fn->blocks[bi2] == call_block) continue;  /* call removed, skip */
            IronLIR_Block *blk = fn->blocks[bi2];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                apply_replacements(blk->instrs[ii], result_remap);
                replace_rc_operand(blk->instrs[ii], call_instr->id, load_result_id);
            }
        }
        /* Also apply to continuation block */
        for (int ii = 0; ii < cont->instr_count; ii++) {
            apply_replacements(cont->instrs[ii], result_remap);
            replace_rc_operand(cont->instrs[ii], call_instr->id, load_result_id);
        }
        hmfree(result_remap);
    }

    /* ── Step 10: Lay the inlined blocks out right after the call block ── */
    /*
     * The cloned blocks, merge and continuation were appended at the end of
     * fn->blocks.  The emitter prints blocks in array order, so leaving them
     * there puts the continuation (which holds the rest of the caller's
     * block, including its allocas) textually after the caller's later
     * blocks that use those values.  Moving the slice to follow call_block
     * restores dominator-compatible textual order.
     */
    {
        int call_pos = -1;
        for (int bi2 = 0; bi2 < cloned_block_start; bi2++) {
            if (fn->blocks[bi2] == call_block) { call_pos = bi2; break; }
        }
        int tail_len = fn->block_count - cloned_block_start;
        if (call_pos >= 0 && call_pos + 1 < cloned_block_start && tail_len > 0) {
            IronLIR_Block **tail = (IronLIR_Block **)malloc(
                (size_t)tail_len * sizeof(IronLIR_Block *));
            if (!tail) iron_oom_abort("lir_optimize.c:inline_call_site layout");
            memcpy(tail, &fn->blocks[cloned_block_start],
                   (size_t)tail_len * sizeof(IronLIR_Block *));
            memmove(&fn->blocks[call_pos + 1 + tail_len], &fn->blocks[call_pos + 1],
                    (size_t)(cloned_block_start - call_pos - 1) * sizeof(IronLIR_Block *));
            memcpy(&fn->blocks[call_pos + 1], tail,
                   (size_t)tail_len * sizeof(IronLIR_Block *));
            free(tail);
        }
    }

    hmfree(id_remap);
    hmfree(block_remap);
}

/* Run function inlining pass over the entire module.
 *
 * Inlines small (<= 20 instructions), non-recursive, pure functions.
 * Runs between optimize_array_repr and the copy-prop/DCE fixpoint loop.
 */
/* `ironc build --debug` (#312): every function keeps its own frame, so a
 * breakpoint in it is hit and the stack shows the Iron call chain. */
static bool g_function_inlining = true;

void iron_lir_set_function_inlining(bool on) {
    g_function_inlining = on;
}

/* Whether a value of this type can have a checked pointer in it. A function
 * value and an interface value count: a closure captures a pointer, an
 * implementor has one in a field. A type that is not looked into counts. */
static bool inline_type_keeps_pointer(const Iron_Type *t, int depth) {
    if (!t || depth > 16) return true;
    if (t->kind == IRON_TYPE_VOID || t->kind == IRON_TYPE_BOOL || t->kind == IRON_TYPE_STRING ||
        iron_type_is_numeric(t))
        return false;
    if (t->kind == IRON_TYPE_NULLABLE) return inline_type_keeps_pointer(t->nullable.inner, depth + 1);
    if (t->kind == IRON_TYPE_ARRAY) return inline_type_keeps_pointer(t->array.elem, depth + 1);
    if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (inline_type_keeps_pointer(t->tuple.elem_types[i], depth + 1)) return true;
        return false;
    }
    if (t->kind == IRON_TYPE_ENUM) return !t->enu.decl || t->enu.decl->has_payloads;
    if (t->kind == IRON_TYPE_OBJECT) {
        Iron_ObjectDecl *od = t->object.decl;
        if (!od) return true;
        for (int i = 0; i < od->field_count; i++) {
            Iron_Field *f = (Iron_Field *)od->fields[i];
            Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
            if (inline_type_keeps_pointer(ft, depth + 1)) return true;
        }
        return false;
    }
    return true;
}

/* Whether the callee can leave a pointer it was given where it is still
 * found once the callee has returned: in its result, or in what it stores
 * outside its own locals. */
static bool inline_callee_keeps_pointer(IronLIR_Func *callee) {
    if (inline_type_keeps_pointer(callee->return_type, 0)) return true;
    for (int bi = 0; bi < callee->block_count; bi++) {
        IronLIR_Block *blk = callee->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind != IRON_LIR_STORE) continue;
            IronLIR_ValueId to = in->store.ptr;
            IronLIR_Instr *slot = to != IRON_LIR_VALUE_INVALID &&
                                  to < (IronLIR_ValueId)arrlen(callee->value_table)
                                      ? callee->value_table[to] : NULL;
            if (slot && slot->kind == IRON_LIR_ALLOCA && !slot->alloca.global_name &&
                !slot->alloca.reference_param && !slot->alloca.is_boxed)
                continue;
            Iron_Type *vt = NULL;
            IronLIR_ValueId v = in->store.value;
            if (v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(callee->value_table) &&
                callee->value_table[v])
                vt = callee->value_table[v]->type;
            else if ((int)v >= 1 && (int)v <= callee->param_count)
                vt = callee->params[v - 1].type;
            if (inline_type_keeps_pointer(vt, 0)) return true;
        }
    }
    return false;
}

/* Whether the place `v` is one whose address is lent for one call (manual
 * 6.4): inside an element of a growable list, or behind a narrowing, which
 * the emitter may find to be one of a binding that can change. The call
 * emission pins the list and gives the pointer the generation of the pin,
 * so that a copy the callee keeps is stale once the call has returned
 * (emit_c.c, "List element borrows"). */
static bool inline_place_is_lent(IronLIR_Func *fn, IronLIR_ValueId v, int depth) {
    if (depth > 32 || v == IRON_LIR_VALUE_INVALID || v >= (IronLIR_ValueId)arrlen(fn->value_table))
        return false;
    IronLIR_Instr *d = fn->value_table[v];
    if (!d) return false;
    if (d->kind == IRON_LIR_GET_INDEX) {
        Iron_Type *at = d->index.array < (IronLIR_ValueId)arrlen(fn->value_table) &&
                        fn->value_table[d->index.array]
                            ? fn->value_table[d->index.array]->type : NULL;
        if (!at || at->kind != IRON_TYPE_ARRAY) return true;
        if (at->array.size < 0 && !at->array.is_bounded) return true;
        return inline_place_is_lent(fn, d->index.array, depth + 1);
    }
    if (d->kind == IRON_LIR_GET_FIELD) return inline_place_is_lent(fn, d->field.object, depth + 1);
    if (d->kind == IRON_LIR_CAST) return true;
    return false;
}

/* A call that lends such a place to a callee that can keep the pointer is
 * not inlined: with the body in the caller the pointer is an address of the
 * caller, valid for as long as the caller runs, and what the callee kept
 * is read after the list moved (#2754). */
static bool inline_loses_lent_pointer(IronLIR_Func *fn, IronLIR_Instr *call, IronLIR_Func *callee) {
    bool lent = false;
    for (int ai = 0; ai < call->call.arg_count && !lent; ai++) {
        IronLIR_ValueId av = call->call.args[ai];
        if (av == IRON_LIR_VALUE_INVALID || av >= (IronLIR_ValueId)arrlen(fn->value_table)) continue;
        IronLIR_Instr *ad = fn->value_table[av];
        /* The optional built around the address for a `?*T` parameter is
         * lent in the same way (#2766). */
        if (ad && ad->kind == IRON_LIR_CAST && ad->cast.value != IRON_LIR_VALUE_INVALID &&
            ad->cast.value < (IronLIR_ValueId)arrlen(fn->value_table))
            ad = fn->value_table[ad->cast.value];
        if (!ad || ad->kind != IRON_LIR_ADDR_OF) continue;
        lent = inline_place_is_lent(fn, ad->addr_of.target, 0);
    }
    return lent && inline_callee_keeps_pointer(callee);
}

static IronLIR_ValueId opt_pointer_arg_place(IronLIR_Func *fn, IronLIR_Instr *call, IronLIR_ValueId v);
static bool opt_place_in_bounded(IronLIR_Func *fn, IronLIR_ValueId place);

/* A call that is given a pointer made from an element of a bounded vector,
 * or from a place inside one, is not inlined either (#2483): the call
 * emission checks the index again, since an operand that ran after the
 * pointer was made may have shortened the vector, and pins the element
 * for the callee (emit_c.c, "Optional pins"). With the body in the caller
 * there is no call to do either. */
static bool inline_loses_bounded_pin(IronLIR_Func *fn, IronLIR_Instr *call) {
    for (int ai = 0; ai < call->call.arg_count; ai++) {
        IronLIR_ValueId place = opt_pointer_arg_place(fn, call, call->call.args[ai]);
        if (place != IRON_LIR_VALUE_INVALID && opt_place_in_bounded(fn, place)) return true;
    }
    return false;
}

static void run_function_inlining(IronLIR_Module *module,
                                   IronLIR_OptimizeInfo *info,
                                   Iron_Arena *arena) {
    (void)info;   /* local purity map used instead of info->func_purity */
    (void)arena;  /* reserved for future use */

    if (!module || module->func_count == 0 || !g_function_inlining) return;

    /* Step 1: Local purity scan (Phase-1 logic; leaf-only; no info mutation). */
    struct { char *key; bool value; } *local_purity = NULL;

    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;

        bool all_pure = true;
        bool has_call = false;
        for (int bi = 0; bi < fn->block_count && all_pure; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count && all_pure; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind == IRON_LIR_CALL) {
                    has_call = true;
                } else if (!iron_lir_instr_is_pure(in->kind) &&
                           in->kind != IRON_LIR_RETURN &&
                           in->kind != IRON_LIR_JUMP &&
                           in->kind != IRON_LIR_ALLOCA &&
                           in->kind != IRON_LIR_STORE &&
                           in->kind != IRON_LIR_BRANCH) {
                    all_pure = false;
                }
            }
        }
        if (all_pure && !has_call) {
            shput(local_purity, (char*)fn->name, true);
        }
    }

    /* Step 2: Build inline candidate set (name -> IronLIR_Func*). */
    struct { char *key; IronLIR_Func *value; } *candidates = NULL;

    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;
        /* `//iron:noinline` / `//iron:cold`: keep the call. */
        if (fn->target_features || fn->multiversion) continue;
        if (fn->hints & (IRON_HINT_NOINLINE | IRON_HINT_COLD)) continue;
        /* Skip lifted functions — their void *_env calling convention
         * is incompatible with the inliner's parameter remapping. */
        if (strncmp(fn->name, "__lambda_", 9) == 0 ||
            strncmp(fn->name, "__spawn_",  8) == 0 ||
            strncmp(fn->name, "__pfor_",   7) == 0) continue;
        /* The pointer-receiver ABI also depends on the callee's self
         * parameter identity. Substituting the caller's global slot for
         * self turns a field read into dot access on a C pointer. */
        if (fn->is_mut_receiver_method || fn->param_is_lent) continue;
        /* A parameter that is given the caller's place (#2781) reads it
         * through a slot keyed to this function's parameter. */
        if (fn->param_lends_source) continue;
        /* PARM-02: skip var-param callees — their by-ref ABI (caller passes
         * &binding, callee derefs through the synthetic param id) relies on
         * emit-side special cases keyed to THIS function's param ids; the
         * inliner's id remap would silently drop the reference semantics. */
        {
            bool has_var_param = false;
            for (int pi = 0; pi < fn->param_count; pi++) {
                if (fn->param_is_var && fn->param_is_var[pi]) { has_var_param = true; break; }
            }
            if (has_var_param) continue;
        }
        /* The view of a type match arm is a reference slot too, on a
         * pointer that is a value of the function (#2019). */
        if (fn->has_type_view) continue;
        if (count_func_instructions(fn) > 30) continue;  /* threshold: 30 (phi-eliminate adds ~9 instrs for param allocas) */
        if (shgeti(local_purity, (char*)fn->name) < 0) continue;
        if (func_has_self_call(fn)) continue;
        shput(candidates, (char*)fn->name, fn);
    }

    if (shlen(candidates) == 0) {
        shfree(local_purity);
        shfree(candidates);
        return;
    }

    /* Step 3: For each function (caller), inline calls to candidates.
     *
     * Snapshot block_count to avoid iterating newly-cloned blocks.
     * One call site inlined per block per pass (break after each inline). */
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;
        /* (It calls the method and keeps what the call needs, #2986.) */
        if (fn->dispatch_of) continue;

        int orig_block_count = fn->block_count;  /* Snapshot before mutations */
        bool inlined_any = false;

        for (int bi = 0; bi < orig_block_count; bi++) {
            /* Re-fetch block pointer every iteration (stb_ds may realloc) */
            IronLIR_Block *blk = fn->blocks[bi];
            int orig_instr_count = blk->instr_count;

            for (int ii = 0; ii < orig_instr_count; ii++) {
                IronLIR_Instr *instr = blk->instrs[ii];
                if (instr->kind != IRON_LIR_CALL) continue;

                /* Resolve callee name */
                const char *callee_name = NULL;
                if (instr->call.func_decl) {
                    callee_name = instr->call.func_decl->name;
                } else if (instr->call.func_ptr != IRON_LIR_VALUE_INVALID) {
                    IronLIR_ValueId fptr = instr->call.func_ptr;
                    if (fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                        fn->value_table[fptr] &&
                        fn->value_table[fptr]->kind == IRON_LIR_FUNC_REF) {
                        callee_name = fn->value_table[fptr]->func_ref.func_name;
                    }
                }
                if (!callee_name) continue;

                /* Don't inline into itself */
                if (strcmp(fn->name, callee_name) == 0) continue;

                /* Check if callee is an inline candidate */
                ptrdiff_t ci = shgeti(candidates, (char*)callee_name);
                if (ci < 0) continue;
                IronLIR_Func *callee = candidates[ci].value;

                /* Inlining substitutes each argument for its parameter; an
                 * argument of a different representation (a pointer passed
                 * for a by-value receiver, `p.m()` with p: *T) is adapted
                 * by the call emission only, so keep the call. */
                {
                    bool arg_mismatch = false;
                    for (int ai = 0; ai < instr->call.arg_count &&
                                     ai < callee->param_count; ai++) {
                        IronLIR_ValueId av = instr->call.args[ai];
                        Iron_Type *at = NULL;
                        if (av != IRON_LIR_VALUE_INVALID &&
                            (ptrdiff_t)av < arrlen(fn->value_table) && fn->value_table[av])
                            at = fn->value_table[av]->type;
                        else if ((int)av >= 1 && (int)av <= fn->param_count)
                            at = fn->params[av - 1].type;
                        Iron_Type *pt = callee->params[ai].type;
                        if (at && pt && at->kind == IRON_TYPE_PTR && pt->kind != IRON_TYPE_PTR)
                            arg_mismatch = true;
                        /* (An rc handle for a by-value receiver, `r.m()` or
                         * `rs[0].m()` with r: rc T, is a T * in C.) */
                        if (at && pt && at->kind == IRON_TYPE_RC && pt->kind == IRON_TYPE_OBJECT)
                            arg_mismatch = true;
                    }
                    if (arg_mismatch) continue;
                }

                if (inline_loses_lent_pointer(fn, instr, callee)) continue;
                if (inline_loses_bounded_pin(fn, instr)) continue;

                /* Re-fetch block pointer (safe since no arrput happened yet) */
                IronLIR_Block *call_block = fn->blocks[bi];

                /* Inline this call site.  The inlined blocks are laid out
                 * right after call_block, shifting the remaining original
                 * blocks; skip over them so this round still visits exactly
                 * the original blocks. */
                int before_count = fn->block_count;
                inline_call_site(fn, call_block, ii, instr, callee);
                inlined_any = true;
                int inserted = fn->block_count - before_count;
                bi += inserted;
                orig_block_count += inserted;

                /* Block is now split — stop iterating its instructions */
                break;
            }
        }

        /* 2026-07 remediation (--no-optimize closure hang): inline_call_site
         * splits blocks and rewires terminators but leaves the preds/succs
         * arrays stale. At default optimization the fixpoint passes rebuild
         * them (run_strength_reduction calls rebuild_cfg_edges), but at
         * -O0/--no-optimize NOTHING after the inliner does — and emit_c's
         * reachability BFS walks succs, so every cloned/split block appeared
         * unreachable and was emitted as `__builtin_unreachable()`. Control
         * then fell through UB into garbage (observed: infinite loop on any
         * program where a call got inlined). Rebuild the edges at the source
         * of the mutation so the CFG metadata is never stale. */
        if (inlined_any) rebuild_cfg_edges(fn);
    }

    /* Cleanup */
    shfree(local_purity);
    shfree(candidates);
}

void iron_lir_compute_inline_info(IronLIR_Module *module, IronLIR_OptimizeInfo *info) {
    if (!module || !info) return;
    /* Compute module-wide function purity analysis (only once per module) */
    compute_func_purity(module, info);
}

/* Per-pass verification gate (soundness fix): run the LIR verifier and, if it
 * reports MORE errors than the module had when it ENTERED the pipeline
 * (baseline_errors), print the diagnostics and abort compilation with a clear
 * internal-error message. Previously the verifier result was computed and then
 * silently discarded, so a pass that corrupted the IR sailed straight into C
 * emission and miscompiled the program. Aborting is deliberate: there is no
 * cheap module snapshot to revert to, and emitting code from IR a pass just
 * invalidated is never acceptable.
 *
 * The baseline exists because hand-built test-seam modules (e.g. synthetic
 * param value ids with no defining instruction) may enter the pipeline already
 * failing verification; those pre-existing errors are not a pass's fault, and
 * error counts on such modules can legitimately shift as passes rewrite
 * operands, so gating is skipped entirely for them (the pre-fix behavior).
 * Real ironc-built modules verify clean at entry (baseline 0), so the gate is
 * strict exactly where it matters: any post-pass error there is corruption. */
static void optimize_verify_or_die(IronLIR_Module *module, Iron_Arena *arena,
                                   const char *pass_name, int baseline_errors) {
    if (baseline_errors > 0) return; /* pre-invalid test-seam module */
    Iron_DiagList diags = iron_diaglist_create();
    iron_lir_verify(module, &diags, arena);
    if (diags.error_count > baseline_errors) {
        iron_diag_print_all(&diags, NULL);
        fprintf(stderr,
                "iron: internal compiler error: LIR verification failed after "
                "optimization pass '%s' (%d error%s, %d at pipeline entry). "
                "The optimizer produced invalid IR; aborting before emission "
                "to avoid miscompiling the program. Please report this bug.\n",
                pass_name, diags.error_count,
                diags.error_count == 1 ? "" : "s", baseline_errors);
        fflush(stderr);
        exit(1);
    }
    iron_diaglist_free(&diags);
}

/* Count of verifier errors currently present on the module. */
static int optimize_verify_error_count(IronLIR_Module *module, Iron_Arena *arena) {
    Iron_DiagList diags = iron_diaglist_create();
    iron_lir_verify(module, &diags, arena);
    int n = diags.error_count;
    iron_diaglist_free(&diags);
    return n;
}

/* ── Stack scopes (#537) ──────────────────────────────────────────────────
 * hir_to_lir gives every inner block a scope (SCOPE_ENTER at entry,
 * SCOPE_LEAVE on every exit edge) and tags each slot with the scope that
 * owns it. Only blocks one of whose locals has its address taken need a
 * runtime scope; the others lose their markers here, before anything moves
 * or copies instructions. A function with any `&` gets its own scope
 * (takes_local_addr). */

/* The slot of the subject a type match arm's view starts at (#2019), when
 * `slot` is such a view: a reference slot whose pointer is the value of a
 * `$match_view` call, not a parameter. INVALID otherwise. */
static IronLIR_ValueId lir_type_view_subject(IronLIR_Func *fn, IronLIR_Instr *slot) {
    if (!slot || slot->kind != IRON_LIR_ALLOCA || !slot->alloca.reference_param ||
        slot->alloca.reference_param >= (IronLIR_ValueId)arrlen(fn->value_table))
        return IRON_LIR_VALUE_INVALID;
    IronLIR_Instr *c = fn->value_table[slot->alloca.reference_param];
    if (!c || c->kind != IRON_LIR_CALL || (c->call.arg_count != 1 && c->call.arg_count != 2))
        return IRON_LIR_VALUE_INVALID;
    return c->call.args[0];
}

/* The local slot place `v` lives in, or INVALID when the place is not a
 * local's storage (a global, a heap/arena/rc allocation, memory reached
 * through a pointer, a list element, the receiver of a pointer method). */
static IronLIR_ValueId scope_place_root(IronLIR_Func *fn, IronLIR_ValueId v, int depth) {
    if (depth > 32 || v == IRON_LIR_VALUE_INVALID ||
        v >= (IronLIR_ValueId)arrlen(fn->value_table)) return IRON_LIR_VALUE_INVALID;
    IronLIR_Instr *d = fn->value_table[v];
    if (!d) return IRON_LIR_VALUE_INVALID;
    switch ((int)d->kind) {
    case IRON_LIR_ALLOCA:
        /* The view of a type match arm (#2019) is a local of the arm: once
         * the subject was replaced, what it reads lives until the arm
         * ends. */
        if (lir_type_view_subject(fn, d) != IRON_LIR_VALUE_INVALID) return v;
        return (d->alloca.global_name || d->alloca.reference_param) ? IRON_LIR_VALUE_INVALID : v;
    case IRON_LIR_LOAD: {
        IronLIR_Instr *a = (d->load.ptr < (IronLIR_ValueId)arrlen(fn->value_table))
                           ? fn->value_table[d->load.ptr] : NULL;
        if (!a || a->kind != IRON_LIR_ALLOCA) return IRON_LIR_VALUE_INVALID;
        Iron_Type *at = a->alloca.alloc_type;
        /* A heap or arena binding's slot holds the handle; the place is
         * the allocation. */
        if (at && at->kind == IRON_TYPE_PTR && d->type && d->type->kind != IRON_TYPE_PTR)
            return IRON_LIR_VALUE_INVALID;
        return scope_place_root(fn, d->load.ptr, depth + 1);
    }
    case IRON_LIR_GET_FIELD: {
        if (fn->is_mut_receiver_method && d->field.object == 1) return IRON_LIR_VALUE_INVALID;
        Iron_Type *ot = gencheck_value_type(fn, d->field.object);
        if (!ot || ot->kind == IRON_TYPE_PTR || ot->kind == IRON_TYPE_RC) return IRON_LIR_VALUE_INVALID;
        IronLIR_Instr *od = (d->field.object < (IronLIR_ValueId)arrlen(fn->value_table))
                            ? fn->value_table[d->field.object] : NULL;
        if (od && (od->kind == IRON_LIR_HEAP_ALLOC || od->kind == IRON_LIR_ARENA_ALLOC))
            return IRON_LIR_VALUE_INVALID;
        return scope_place_root(fn, d->field.object, depth + 1);
    }
    case IRON_LIR_GET_INDEX: {
        Iron_Type *at = gencheck_value_type(fn, d->index.array);
        if (!at || at->kind != IRON_TYPE_ARRAY || (at->array.size < 0 && !at->array.is_bounded))
            return IRON_LIR_VALUE_INVALID;
        return scope_place_root(fn, d->index.array, depth + 1);
    }
    case IRON_LIR_CAST: {
        Iron_Type *st = gencheck_value_type(fn, d->cast.value);
        if (st && (st->kind == IRON_TYPE_NULLABLE || st->kind == IRON_TYPE_INTERFACE))
            return scope_place_root(fn, d->cast.value, depth + 1);
        return IRON_LIR_VALUE_INVALID;
    }
    default:
        return IRON_LIR_VALUE_INVALID;
    }
}

/* The one value the slot `slot` is ever given, or INVALID: it is assigned
 * again, or used in a way that may assign it. */
static IronLIR_ValueId slot_only_value(IronLIR_Func *fn, IronLIR_ValueId slot) {
    IronLIR_ValueId stored = IRON_LIR_VALUE_INVALID;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind == IRON_LIR_LOAD && in->load.ptr == slot) continue;
            if (in->kind == IRON_LIR_STORE && in->store.ptr == slot && in->store.value != slot) {
                if (stored != IRON_LIR_VALUE_INVALID) return IRON_LIR_VALUE_INVALID;
                stored = in->store.value;
                continue;
            }
            IronLIR_Operands ops = iron_lir_operands(in);
            IronLIR_ValueId o;
            while (iron_lir_next_operand(&ops, &o))
                if (o == slot) return IRON_LIR_VALUE_INVALID;
        }
    }
    return stored;
}

IronLIR_ValueId iron_lir_view_inline_source(IronLIR_Func *fn, IronLIR_ValueId view, bool *sliced) {
    IronLIR_ValueId source = IRON_LIR_VALUE_INVALID;
    if (sliced) *sliced = false;
    for (int depth = 0; depth < 16; depth++) {
        IronLIR_Instr *d = view != IRON_LIR_VALUE_INVALID && view < (IronLIR_ValueId)arrlen(fn->value_table)
                           ? fn->value_table[view] : NULL;
        if (!d) return IRON_LIR_VALUE_INVALID;
        if (d->kind == IRON_LIR_LOAD) {
            /* `var v = xs.view_mut()`: the one value the variable is given. */
            IronLIR_ValueId slot = d->load.ptr;
            IronLIR_Instr *a = slot != IRON_LIR_VALUE_INVALID && slot < (IronLIR_ValueId)arrlen(fn->value_table)
                               ? fn->value_table[slot] : NULL;
            if (!a || a->kind != IRON_LIR_ALLOCA || a->alloca.global_name || a->alloca.is_boxed ||
                a->alloca.reference_param)
                return IRON_LIR_VALUE_INVALID;
            view = slot_only_value(fn, slot);
            continue;
        }
        if (d->kind != IRON_LIR_CALL || d->call.arg_count < 1) return IRON_LIR_VALUE_INVALID;
        IronLIR_ValueId rv = d->call.func_ptr;
        IronLIR_Instr *ref = rv != IRON_LIR_VALUE_INVALID && rv < (IronLIR_ValueId)arrlen(fn->value_table)
                             ? fn->value_table[rv] : NULL;
        const char *name = ref && ref->kind == IRON_LIR_FUNC_REF ? ref->func_ref.func_name : NULL;
        if (!name) return IRON_LIR_VALUE_INVALID;
        if (strcmp(name, "iron_view_as_read") == 0 || strcmp(name, "iron_view_slice") == 0) {
            if (sliced && strcmp(name, "iron_view_slice") == 0) *sliced = true;
            view = d->call.args[0];
            continue;
        }
        if (strcmp(name, "iron_t_bvec_view") != 0) return IRON_LIR_VALUE_INVALID;
        source = d->call.args[0];
        break;
    }
    const Iron_Type *bt = gencheck_value_type(fn, source);
    if (!bt || bt->kind != IRON_TYPE_ARRAY || (bt->array.size < 0 && !bt->array.is_bounded))
        return IRON_LIR_VALUE_INVALID;
    IronLIR_ValueId at = source;
    for (int depth = 0; depth < 32 && at != IRON_LIR_VALUE_INVALID &&
                        at < (IronLIR_ValueId)arrlen(fn->value_table); depth++) {
        if (fn->is_mut_receiver_method && at == 1) return source;
        IronLIR_Instr *d = fn->value_table[at];
        if (!d) return IRON_LIR_VALUE_INVALID;
        if (d->kind == IRON_LIR_LOAD) {
            at = d->load.ptr;
        } else if (d->kind == IRON_LIR_ALLOCA) {
            const Iron_Type *t = d->alloca.alloc_type;
            if (!t || (t->kind != IRON_TYPE_OBJECT && t->kind != IRON_TYPE_TUPLE &&
                                   t->kind != IRON_TYPE_ARRAY))
                return IRON_LIR_VALUE_INVALID;
            if (t->kind == IRON_TYPE_ARRAY && t->array.size < 0 && !t->array.is_bounded)
                return IRON_LIR_VALUE_INVALID;
            /* (The view a match arm has of its subject is no variable: a
             * slot whose reference is a value of this function.) */
            IronLIR_ValueId rp = d->alloca.reference_param;
            if (rp && rp < (IronLIR_ValueId)arrlen(fn->value_table) && fn->value_table[rp])
                return IRON_LIR_VALUE_INVALID;
            return source;
        } else if (d->kind == IRON_LIR_GET_FIELD) {
            const Iron_Type *ot = gencheck_value_type(fn, d->field.object);
            if (!(fn->is_mut_receiver_method && d->field.object == 1) &&
                (!ot || (ot->kind != IRON_TYPE_OBJECT && ot->kind != IRON_TYPE_TUPLE)))
                return IRON_LIR_VALUE_INVALID;
            at = d->field.object;
        } else if (d->kind == IRON_LIR_GET_INDEX) {
            /* (An element of an outer array at an index the program
             * computed is not looked for again by that index.) */
            const Iron_Type *it = gencheck_value_type(fn, d->index.array);
            IronLIR_ValueId iv = d->index.index;
            if (!it || it->kind != IRON_TYPE_ARRAY || (it->array.size < 0 && !it->array.is_bounded) ||
                iv == IRON_LIR_VALUE_INVALID || iv >= (IronLIR_ValueId)arrlen(fn->value_table) ||
                !fn->value_table[iv] || fn->value_table[iv]->kind != IRON_LIR_CONST_INT)
                return IRON_LIR_VALUE_INVALID;
            at = d->index.array;
        } else {
            return IRON_LIR_VALUE_INVALID;
        }
    }
    return IRON_LIR_VALUE_INVALID;
}

/* The scope of the local a place belongs to: its slot's, or for a `val`
 * (no slot) the scope that declared it; 0 when the place is no local's. */
static int scope_of_place(IronLIR_Func *fn, IronLIR_ValueId v) {
    IronLIR_ValueId root = scope_place_root(fn, v, 0);
    if (root != IRON_LIR_VALUE_INVALID) return fn->value_table[root]->alloca.scope_id;
    /* Walk value projections down to the base value. */
    for (int depth = 0; depth < 32 && v != IRON_LIR_VALUE_INVALID &&
                        v < (IronLIR_ValueId)arrlen(fn->value_table); depth++) {
        ptrdiff_t si = hmgeti(fn->val_scopes, v);
        if (si >= 0) return fn->val_scopes[si].value;
        IronLIR_Instr *d = fn->value_table[v];
        if (!d) return 0;
        if (d->kind == IRON_LIR_GET_FIELD) {
            Iron_Type *ot = gencheck_value_type(fn, d->field.object);
            if (!ot || ot->kind == IRON_TYPE_PTR || ot->kind == IRON_TYPE_RC) return 0;
            v = d->field.object;
        } else if (d->kind == IRON_LIR_GET_INDEX) {
            Iron_Type *at = gencheck_value_type(fn, d->index.array);
            if (at && at->kind == IRON_TYPE_VIEW) {
                /* An element of an array of this function reached through a
                 * view lives as long as the array does (#2998). */
                IronLIR_ValueId src = iron_lir_view_inline_source(fn, d->index.array, NULL);
                return src != IRON_LIR_VALUE_INVALID ? scope_of_place(fn, src) : 0;
            }
            if (!at || at->kind != IRON_TYPE_ARRAY || (at->array.size < 0 && !at->array.is_bounded))
                return 0;
            v = d->index.array;
        } else if (d->kind == IRON_LIR_CAST) {
            v = d->cast.value;
        } else {
            return 0;
        }
    }
    return 0;
}

bool iron_lir_is_self_slot(const IronLIR_Func *fn, IronLIR_ValueId v) {
    if (!fn->is_mut_receiver_method || fn->param_count < 1 ||
        v != (IronLIR_ValueId)(fn->param_count + 1) || v >= (IronLIR_ValueId)arrlen(fn->value_table)) return false;
    const IronLIR_Instr *slot = fn->value_table[v];
    if (!slot || slot->kind != IRON_LIR_ALLOCA || slot->alloca.reference_param || slot->alloca.global_name)
        return false;
    /* (Another value stored there makes it a variable of the method.) */
    int stores = 0;
    for (int bi = 0; bi < fn->block_count; bi++) {
        const IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            const IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind != IRON_LIR_STORE || in->store.ptr != v) continue;
            if (in->store.value != 1) return false;
            stores++;
        }
    }
    return stores == 1;
}

/* Whether place `v` is (a field or inline element of) the receiver of the
 * pointer-receiver method fn. */
static bool place_from_self(IronLIR_Func *fn, IronLIR_ValueId v, int depth) {
    if (!fn->is_mut_receiver_method || depth > 32) return false;
    if (v == 1) return true;
    if (v == IRON_LIR_VALUE_INVALID || v >= (IronLIR_ValueId)arrlen(fn->value_table)) return false;
    if (iron_lir_is_self_slot(fn, v)) return true;
    IronLIR_Instr *d = fn->value_table[v];
    if (!d) return false;
    if (d->kind == IRON_LIR_LOAD) return iron_lir_is_self_slot(fn, d->load.ptr);
    if (d->kind == IRON_LIR_GET_FIELD) {
        Iron_Type *ot = gencheck_value_type(fn, d->field.object);
        if (d->field.object != 1 && (!ot || ot->kind == IRON_TYPE_PTR || ot->kind == IRON_TYPE_RC))
            return false;
        return place_from_self(fn, d->field.object, depth + 1);
    }
    if (d->kind == IRON_LIR_GET_INDEX) {
        Iron_Type *at = gencheck_value_type(fn, d->index.array);
        if (at && at->kind == IRON_TYPE_VIEW)
            return place_from_self(fn, iron_lir_view_inline_source(fn, d->index.array, NULL), depth + 1);
        if (!at || at->kind != IRON_TYPE_ARRAY || (at->array.size < 0 && !at->array.is_bounded))
            return false;
        return place_from_self(fn, d->index.array, depth + 1);
    }
    if (d->kind == IRON_LIR_CAST) return place_from_self(fn, d->cast.value, depth + 1);
    return false;
}

static const char *call_callee_name(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (in->call.func_decl) return in->call.func_decl->name;
    IronLIR_ValueId fptr = in->call.func_ptr;
    if (fptr != IRON_LIR_VALUE_INVALID && fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
        fn->value_table[fptr] && fn->value_table[fptr]->kind == IRON_LIR_FUNC_REF)
        return fn->value_table[fptr]->func_ref.func_name;
    return NULL;
}

/* An interface dispatcher (iron_lir_dispatcher_name, emitted with the C, not
 * a LIR function) whose implementors may need the receiver's generation:
 * some method `<type>_<method>` of the module does. A spurious match only
 * hands over a generation nobody reads (the dispatcher clears it before an
 * implementor that does not need it). */
static bool self_gen_dispatch_target(IronLIR_Module *module, const char *name) {
    size_t iface_len = iron_lir_dispatcher_iface_len(name);
    if (iface_len == 0) return false;
    const char *mname = name + iface_len + 1;
    size_t ml = strlen(mname);
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *f = module->funcs[fi];
        if (!f->needs_self_gen || !f->name) continue;
        const char *method = f->dispatch_of ? f->dispatch_of : f->name;
        size_t fl = strlen(method);
        if (fl > ml && method[fl - ml - 1] == '_' && strcmp(method + fl - ml, mname) == 0)
            return true;
    }
    return false;
}

/* Whether place `v` is (a field or inline element of) an element of a
 * growable list. */
static bool place_in_list_elem(IronLIR_Func *fn, IronLIR_ValueId v, int depth) {
    if (depth > 32 || v == IRON_LIR_VALUE_INVALID || v >= (IronLIR_ValueId)arrlen(fn->value_table))
        return false;
    IronLIR_Instr *d = fn->value_table[v];
    if (!d) return false;
    if (d->kind == IRON_LIR_GET_INDEX) {
        Iron_Type *at = gencheck_value_type(fn, d->index.array);
        if (!at || at->kind != IRON_TYPE_ARRAY) return false;
        if (at->array.size < 0 && !at->array.is_bounded) return true;
        return place_in_list_elem(fn, d->index.array, depth + 1);
    }
    if (d->kind == IRON_LIR_GET_FIELD) {
        Iron_Type *ot = gencheck_value_type(fn, d->field.object);
        if (!ot || ot->kind == IRON_TYPE_PTR || ot->kind == IRON_TYPE_RC) return false;
        return place_in_list_elem(fn, d->field.object, depth + 1);
    }
    if (d->kind == IRON_LIR_CAST) return place_in_list_elem(fn, d->cast.value, depth + 1);
    return false;
}

/* The objects of the growable list whose buffer place `v` lies in, when `v` is
 * an element of it that is an object, or an object held in place in one. NULL
 * otherwise: an element behind a handle or a pointer, or an interface value. */
static const Iron_ObjectDecl *place_rows(IronLIR_Func *fn, IronLIR_ValueId v) {
    for (int depth = 0; depth <= 32 && v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(fn->value_table);
         depth++) {
        IronLIR_Instr *d = fn->value_table[v];
        const Iron_Type *t = gencheck_value_type(fn, v);
        if (!d || !t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name) return NULL;
        if (d->kind == IRON_LIR_GET_FIELD) {
            v = d->field.object;
            continue;
        }
        if (d->kind != IRON_LIR_GET_INDEX) return NULL;
        const Iron_Type *at = gencheck_value_type(fn, d->index.array);
        if (!at || at->kind != IRON_TYPE_ARRAY || at->array.size >= 0 || at->array.is_bounded) return NULL;
        return t->object.decl;
    }
    return NULL;
}

/* One table of iron_lir_rows_change_compute for each object asked about. */
typedef struct { const Iron_ObjectDecl *rows; IronLIR_SharedChangeEntry *changes; } RowsTable;

/* Whether the function `name` leaves every growable list of `rows` as it is. */
static bool rows_stay(IronLIR_Module *module, RowsTable **tables, const Iron_ObjectDecl *rows, const char *name) {
    if (!rows || !name) return false;
    for (ptrdiff_t i = 0; i < arrlen(*tables); i++)
        if (strcmp((*tables)[i].rows->name, rows->name) == 0)
            return !iron_lir_shared_change_lookup((*tables)[i].changes, name);
    RowsTable made = { rows, iron_lir_rows_change_compute(module, rows) };
    arrput(*tables, made);
    return !iron_lir_shared_change_lookup(made.changes, name);
}

/* List element borrows (#543): a method called on a list element, and a call
 * that is given one for a `var` parameter, pins the list unless the callee
 * provably changes no list (no allocation or free, no unknown or indirect call)
 * or none of these elements (#3648), and keeps no pointer to the element. */
static bool esc_private_slot(IronLIR_Func *fn, IronLIR_ValueId slot);

static void mark_pinned_receivers(IronLIR_Module *module) {
    IronLIR_FuncSummaryEntry *summaries = NULL;
    RowsTable *tables = NULL;
    bool have = false;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind != IRON_LIR_CALL) continue;
                const char *cname = call_callee_name(fn, in);
                IronLIR_Func *cf = gencheck_find_func(module, cname);
                bool body = cf && !cf->is_extern && cf->block_count > 0;
                in->call.var_list_stays_mask = 0;
                for (int i = 0; body && in->call.var_scopes && i < in->call.arg_count && i < 64; i++) {
                    if (in->call.var_scopes[i] >= 0 && !(i == 0 && in->call.self_by_addr) &&
                        rows_stay(module, &tables, place_rows(fn, in->call.args[i]), cname))
                        in->call.var_list_stays_mask |= 1ULL << i;
                }
                if (!in->call.self_by_addr || in->call.arg_count < 1) continue;
                bool may = true;
                if (cf && !cf->is_extern) {
                    if (!have) { summaries = iron_lir_compute_func_summaries(module); have = true; }
                    IronLIR_FuncSummary sm = iron_lir_func_summary_lookup(summaries, cname);
                    may = sm.may_free || sm.may_spawn;
                }
                in->call.pin_gen_recv = may;
                {
                    Iron_Type *rt = gencheck_value_type(fn, in->call.args[0]);
                    if (rt && rt->kind == IRON_TYPE_INTERFACE && may) {
                        IronLIR_ValueId root = scope_place_root(fn, in->call.args[0], 0);
                        bool private_local = root != IRON_LIR_VALUE_INVALID &&
                                             esc_private_slot(fn, root);
                        in->call.pin_iface_recv = !private_local;
                    }
                }
                if (!place_in_list_elem(fn, in->call.args[0], 0)) continue;
                in->call.pin_recv = may || (cf && cf->needs_self_gen);
                if (may && body && !cf->needs_self_gen &&
                    rows_stay(module, &tables, place_rows(fn, in->call.args[0]), cname)) {
                    /* (The receiver is in the buffer: nothing else holds it.) */
                    in->call.pin_recv = false;
                    in->call.pin_gen_recv = false;
                }
            }
        }
    }
    if (have) iron_lir_func_summaries_free(summaries);
    for (ptrdiff_t i = 0; i < arrlen(tables); i++) iron_lir_shared_change_free(tables[i].changes);
    arrfree(tables);
}

/* Optional pins (#2336): a call given the address of the value of an
 * optional place, or of an element of a bounded vector (#2483;
 * iron_lir_pinned_place_below), that other code can reach pins the place,
 * unless the callee leaves no place null and shortens no bounded vector
 * (iron_lir_null_change_compute). A place in a local slot nothing else
 * reaches is never pinned, and such a slot is marked so that a store to it
 * looks at no pin (IronLIR_Instr.alloca.opt_private). */

/* Whether value `v` is a by-value parameter that is lent: the C parameter
 * is a pointer to the caller's place. */
static bool lent_param_value(IronLIR_Func *fn, IronLIR_ValueId v) {
    return v != IRON_LIR_VALUE_INVALID && v <= (IronLIR_ValueId)fn->param_count &&
           fn->param_is_lent && fn->param_is_lent[v - 1];
}

/* The slot a by-value parameter that is lent was stored in names the
 * caller's place, which the emitter reads through the parameter. */
static bool slot_of_lent_param(IronLIR_Func *fn, IronLIR_ValueId slot) {
    if (!fn->param_is_lent || fn->block_count == 0) return false;
    IronLIR_Block *entry = fn->blocks[0];
    for (int ii = 0; ii < entry->instr_count; ii++) {
        IronLIR_Instr *in = entry->instrs[ii];
        if (in->kind == IRON_LIR_STORE && in->store.ptr == slot && lent_param_value(fn, in->store.value))
            return true;
    }
    return false;
}

/* A local slot that no code but this function's own can write while one
 * of its calls runs. */
static bool opt_slot_private(IronLIR_Func *fn, IronLIR_ValueId slot) {
    if (slot == IRON_LIR_VALUE_INVALID || slot >= (IronLIR_ValueId)arrlen(fn->value_table)) return false;
    IronLIR_Instr *a = fn->value_table[slot];
    /* Not a global, a `var` parameter, the view of a match arm (a
     * reference slot), a cell a closure shares, or a slot that holds a
     * pointer or a view to the place. */
    if (!a || a->kind != IRON_LIR_ALLOCA || a->alloca.global_name || a->alloca.reference_param ||
        a->alloca.is_boxed || !a->alloca.alloc_type || a->alloca.alloc_type->kind == IRON_TYPE_PTR ||
        a->alloca.alloc_type->kind == IRON_TYPE_VIEW)
        return false;
    if (fn->capture_count > 0 && alloca_is_capture_alias(fn, slot)) return false;
    /* A slot given to a call by address is lent for that call only, and
     * the function does nothing else while the call runs; a slot whose
     * address is taken (`&x`) can be reached at any time. */
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind == IRON_LIR_ADDR_OF && scope_place_root(fn, in->addr_of.target, 0) == slot)
                return false;
            /* A call that is given the slot by address and returns a
             * pointer or a view may return one to the slot (`Ptr.of(x)`,
             * a function with a `var` parameter that returns its
             * address). */
            if (in->kind != IRON_LIR_CALL) continue;
            Iron_Type *rt = in->type;
            if (rt && rt->kind == IRON_TYPE_NULLABLE) rt = rt->nullable.inner;
            if (!rt || (rt->kind != IRON_TYPE_PTR && rt->kind != IRON_TYPE_VIEW)) continue;
            for (int ai = 0; ai < in->call.arg_count; ai++) {
                bool by_addr = (in->call.self_by_addr && ai == 0) ||
                               (in->call.args_by_addr && in->call.args_by_addr[ai]);
                if (by_addr && scope_place_root(fn, in->call.args[ai], 0) == slot) return false;
            }
        }
    }
    return true;
}

/* Whether `call` is given the slot `root`, or a place in it, by address in
 * an operand other than `skip`: the callee then has the place under
 * another name (`d.q.go(d)` with a `var` parameter). */
static bool opt_slot_lent_twice(IronLIR_Func *fn, IronLIR_Instr *call, int skip, IronLIR_ValueId root) {
    for (int ai = 0; ai < call->call.arg_count; ai++) {
        if (ai == skip) continue;
        bool by_addr = (call->call.self_by_addr && ai == 0) ||
                       (call->call.args_by_addr && call->call.args_by_addr[ai]);
        if (by_addr && scope_place_root(fn, call->call.args[ai], 0) == root) return true;
    }
    return false;
}

/* The place a pointer argument was made from where the argument is
 * written: the ADDR_OF behind the pointer, or behind the optional built
 * around it for a `?*T` parameter. */
static IronLIR_ValueId opt_pointer_arg_place(IronLIR_Func *fn, IronLIR_Instr *call, IronLIR_ValueId v) {
    for (int step = 0; step < 2; step++) {
        IronLIR_Instr *d = v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(fn->value_table)
                           ? fn->value_table[v] : NULL;
        if (!d) return IRON_LIR_VALUE_INVALID;
        /* (A pointer made before the call and kept is a value, not a
         * place of the call, #2848.) */
        if (d->kind == IRON_LIR_ADDR_OF)
            return iron_lir_addr_made_for_call(d, call) ? d->addr_of.target : IRON_LIR_VALUE_INVALID;
        if (d->kind != IRON_LIR_CAST) return IRON_LIR_VALUE_INVALID;
        v = d->cast.value;
    }
    return IRON_LIR_VALUE_INVALID;
}

/* What the way of `place` to its storage goes through: bit 0 the value of
 * an optional, bit 1 an element of a bounded vector, bit 2 the implementor
 * of an interface value that an `is` test narrowed (#2849). */
enum { OPT_WAY_OPTIONAL = 1, OPT_WAY_ELEMENT = 2, OPT_WAY_NARROWED = 4 };
static int opt_place_way(IronLIR_Func *fn, IronLIR_ValueId place) {
    int way = 0;
    for (int depth = 0; depth < 64 && place != IRON_LIR_VALUE_INVALID; depth++) {
        IronLIR_ValueId element = IRON_LIR_VALUE_INVALID;
        place = iron_lir_pinned_place_below(fn, place, &element);
        if (place == IRON_LIR_VALUE_INVALID) break;
        IronLIR_Instr *ed = element != IRON_LIR_VALUE_INVALID &&
                            element < (IronLIR_ValueId)arrlen(fn->value_table)
                            ? fn->value_table[element] : NULL;
        if (!ed) {
            way |= OPT_WAY_OPTIONAL;
        } else if (ed->kind == IRON_LIR_CAST) {
            way |= OPT_WAY_NARROWED;
            /* (`I?` read as an implementor is the value of an optional
             * too.) */
            Iron_Type *st = gencheck_value_type(fn, ed->cast.value);
            if (st && st->kind == IRON_TYPE_NULLABLE) way |= OPT_WAY_OPTIONAL;
        } else {
            way |= OPT_WAY_ELEMENT;
        }
    }
    return way;
}

/* Whether the way of `place` to its storage goes through an element of a
 * bounded vector. */
static bool opt_place_in_bounded(IronLIR_Func *fn, IronLIR_ValueId place) {
    return (opt_place_way(fn, place) & OPT_WAY_ELEMENT) != 0;
}

/* Whether CAST `in` reads the value of an optional that a null check
 * narrowed and that lies where the caller of `fn` keeps it: a by-value
 * parameter that is lent (a `nocopy` object, a lock, a channel, a file,
 * or a value that holds one), a part in its bytes, or such a parameter
 * captured by a lambda, which borrows it (#3068). The null check lasts
 * for as long as the parameter does, since the function does not assign
 * it; the place it names may be written under another name. `*captured`:
 * a body reads what the function around it tested, and what runs between
 * the two (the callee the lambda was given to, the code before a task) is
 * not in `fn`. */
static bool cast_reads_lent_value(IronLIR_Func *fn, IronLIR_Instr *in, bool *captured) {
    if (captured) *captured = false;
    Iron_Type *dst = in->cast.target_type;
    if (!dst || dst->kind == IRON_TYPE_NULLABLE || !iron_type_lent_part(dst)) return false;
    Iron_Type *st = gencheck_value_type(fn, in->cast.value);
    if (!st || st->kind != IRON_TYPE_NULLABLE || !st->nullable.inner ||
        st->nullable.inner->kind == IRON_TYPE_INTERFACE)
        return false;
    IronLIR_ValueId v = in->cast.value;
    for (int depth = 0; depth < 64; depth++) {
        if (lent_param_value(fn, v)) return true;
        IronLIR_Instr *d = v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(fn->value_table)
                           ? fn->value_table[v] : NULL;
        if (!d) return false;
        if (d->kind == IRON_LIR_GET_FIELD) {
            Iron_Type *ot = gencheck_value_type(fn, d->field.object);
            if (!ot || (ot->kind != IRON_TYPE_OBJECT && ot->kind != IRON_TYPE_TUPLE)) return false;
            v = d->field.object;
        } else if (d->kind == IRON_LIR_CAST) {
            Iron_Type *ot = gencheck_value_type(fn, d->cast.value);
            if (!ot || ot->kind != IRON_TYPE_NULLABLE) return false;
            v = d->cast.value;
        } else if (d->kind == IRON_LIR_LOAD) {
            IronLIR_Instr *a = d->load.ptr < (IronLIR_ValueId)arrlen(fn->value_table)
                               ? fn->value_table[d->load.ptr] : NULL;
            if (!a || a->kind != IRON_LIR_ALLOCA) return false;
            if (slot_of_lent_param(fn, a->id)) return true;
            const Iron_CaptureEntry *cap = iron_lir_slot_capture(fn, a);
            if (cap && cap->is_borrowed) {
                if (captured) *captured = true;
                return true;
            }
            return false;
        } else {
            return false;
        }
    }
    return false;
}

/* Whether an instruction of `fn` reads value `v`. */
static bool value_is_read(IronLIR_Func *fn, IronLIR_ValueId v) {
    for (int bi = 0; bi < fn->block_count; bi++) {
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            if (in && instr_uses_value(in, v)) return true;
        }
    }
    return false;
}

/* Whether argument `arg` of the call at `at` in `blk`, given by address,
 * lies in the value of an optional that cast_reads_lent_value names, and
 * another call runs after the value was read: a later operand of the call
 * (`f(v, g())`), which may leave the place null. */
static bool lent_value_waits(IronLIR_Func *fn, IronLIR_Block *blk, int at, IronLIR_ValueId arg) {
    IronLIR_ValueId v = arg;
    for (int depth = 0; depth < 64; depth++) {
        IronLIR_Instr *d = v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(fn->value_table)
                           ? fn->value_table[v] : NULL;
        if (!d) return false;
        if (d->kind == IRON_LIR_CAST) {
            if (cast_reads_lent_value(fn, d, NULL)) {
                for (int i = at - 1; i >= 0; i--) {
                    if (blk->instrs[i] == d) return false;
                    if (blk->instrs[i]->kind == IRON_LIR_CALL) return true;
                }
                return true;   /* read in another block */
            }
            v = d->cast.value;
        } else if (d->kind == IRON_LIR_GET_FIELD) {
            v = d->field.object;
        } else if (d->kind == IRON_LIR_GET_INDEX) {
            v = d->index.array;
        } else {
            return false;
        }
    }
    return false;
}

static void mark_optional_pins(IronLIR_Module *module) {
    IronLIR_SharedChangeEntry *nulls = NULL;
    IronLIR_FuncSummaryEntry *summaries = NULL;
    bool have = false, have_summaries = false;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind == IRON_LIR_ALLOCA) {
                    in->alloca.opt_private = in->id != IRON_LIR_VALUE_INVALID &&
                                             iron_type_stores_optional(in->alloca.alloc_type) &&
                                             opt_slot_private(fn, in->id);
                    continue;
                }
                if (in->kind == IRON_LIR_CAST) {
                    in->cast.lent_value = false;
                    bool captured = false;
                    /* (one that nothing reads is left where a parameter
                     * was given the optional itself) */
                    if (!cast_reads_lent_value(fn, in, &captured) || !value_is_read(fn, in->id)) continue;
                    if (!captured && !have) { nulls = iron_lir_null_change_compute(module); have = true; }
                    in->cast.lent_value = captured || iron_lir_shared_change_lookup(nulls, fn->name);
                    continue;
                }
                if (in->kind != IRON_LIR_CALL) continue;
                in->call.pin_opt_mask = 0;
                in->call.pin_narrow_mask = 0;
                in->call.check_opt_mask = 0;
                for (int ai = 0; ai < in->call.arg_count && ai < 64; ai++) {
                    bool by_addr = (in->call.self_by_addr && ai == 0) ||
                                   (in->call.args_by_addr && in->call.args_by_addr[ai]);
                    IronLIR_ValueId place = in->call.args[ai];
                    int way;
                    if (!by_addr) {
                        /* A pointer made from a place for this argument
                         * (`*T`, `?*T`): what counts on its way is an
                         * element of a bounded vector (#2483) and a
                         * narrowed interface value (#2849). */
                        place = opt_pointer_arg_place(fn, in, place);
                        if (place == IRON_LIR_VALUE_INVALID) continue;
                        way = opt_place_way(fn, place) & (OPT_WAY_ELEMENT | OPT_WAY_NARROWED);
                    } else {
                        IronLIR_ValueId element = IRON_LIR_VALUE_INVALID;
                        IronLIR_ValueId below = iron_lir_argument_pinned_below(fn, in, ai, &element);
                        way = opt_place_way(fn, place);
                        if (!way && below != IRON_LIR_VALUE_INVALID)
                            way = OPT_WAY_OPTIONAL | opt_place_way(fn, below);
                    }
                    if (!way) continue;
                    if (by_addr && lent_value_waits(fn, blk, ii, place)) {
                        if (!have) { nulls = iron_lir_null_change_compute(module); have = true; }
                        if (iron_lir_shared_change_lookup(nulls, fn->name))
                            in->call.check_opt_mask |= (uint64_t)1 << ai;
                    }
                    /* A receiver that is a handle: the method is given the
                     * handle, which the call retains, and no address in the
                     * place the handle was read from. (A `var` argument of
                     * handle type is the address of the place.) */
                    if (ai == 0 && in->call.self_by_addr &&
                        !(in->call.args_by_addr && in->call.args_by_addr[0])) {
                        IronLIR_ValueId rv = in->call.args[0];
                        Iron_Type *rt = rv < (IronLIR_ValueId)arrlen(fn->value_table) &&
                                        fn->value_table[rv] ? fn->value_table[rv]->type : NULL;
                        if (rt && (rt->kind == IRON_TYPE_RC || rt->kind == IRON_TYPE_WEAK_RC)) continue;
                    }
                    IronLIR_ValueId root = scope_place_root(fn, place, 0);
                    if (root != IRON_LIR_VALUE_INVALID && opt_slot_private(fn, root) &&
                        !slot_of_lent_param(fn, root) && !opt_slot_lent_twice(fn, in, ai, root))
                        continue;
                    const char *cname = call_callee_name(fn, in);
                    IronLIR_Func *cf = gencheck_find_func(module, cname);
                    bool may = true, replaces = true;
                    if (cf && !cf->is_extern && cf->block_count > 0) {
                        if (way & (OPT_WAY_OPTIONAL | OPT_WAY_ELEMENT)) {
                            if (!have) { nulls = iron_lir_null_change_compute(module); have = true; }
                            may = iron_lir_shared_change_lookup(nulls, cname);
                        }
                        if (way & OPT_WAY_NARROWED) {
                            /* What replaces an interface value: a store of
                             * one (ends_payload), the release of what the
                             * old one owned, a task (the facts by which a
                             * method pins its interface receiver, #650). */
                            if (!have_summaries) {
                                summaries = iron_lir_compute_func_summaries(module);
                                have_summaries = true;
                            }
                            IronLIR_FuncSummary sm = iron_lir_func_summary_lookup(summaries, cname);
                            replaces = sm.may_free || sm.may_spawn || sm.ends_payload;
                        }
                    } else if (iron_lir_list_call_runs_no_code(module, fn, in)) {
                        /* `place.items.push(v)` on a list of plain values:
                         * the runtime writes that list alone. */
                        may = false;
                        replaces = false;
                    } else if (!cf && cname && in->call.arg_count == 1 &&
                               strcmp(cname, "iron_string_bytes") == 0) {
                        /* `place.bytes()`: the address and the length of the
                         * characters are read, and nothing else runs. */
                        may = false;
                        replaces = false;
                    }
                    if (may && (way & (OPT_WAY_OPTIONAL | OPT_WAY_ELEMENT)))
                        in->call.pin_opt_mask |= (uint64_t)1 << ai;
                    if (replaces && (way & OPT_WAY_NARROWED))
                        in->call.pin_narrow_mask |= (uint64_t)1 << ai;
                }
            }
        }
    }
    if (have) iron_lir_shared_change_free(nulls);
    if (have_summaries) iron_lir_func_summaries_free(summaries);
}

/* ── Pointer escape (#537 scope cost) ─────────────────────────────────────
 * A scope can only have a dereference after it ends if a pointer to one of
 * its locals leaves it. A pointer escapes when it, or a value derived from
 * it (a cast, a phi, a load of a private local slot it was stored in),
 * reaches: a field or element store, a store into memory other than a
 * private local slot, a return, a closure, spawn or parallel-for capture,
 * an object or list being built, a call whose parameter may escape (or an
 * unknown, indirect or external callee), or any use not listed here.
 * Dereferences, comparisons and checks are not escapes, but a pointer made
 * from a place reached through the pointer (`&p.field`, `&p.arr[i]`)
 * carries the same generation and is followed like the pointer itself, and
 * a pointer-receiver method that takes `&self...` and is called on the
 * pointee (or on a place inside it) may keep such a pointer anywhere, which
 * counts as an escape. Per-function parameter summaries (pointer and
 * nullable pointer parameters) are computed to a fixpoint (optimistic
 * start, so the least fixpoint: an escape needs a finite chain of steps to
 * a sink). */
typedef struct { char *key; bool *value; } EscSummary;

/* A parameter type that receives the pointer itself (`*T`, `?*T`); any
 * other parameter type means the callee is handed the pointee. */
static bool esc_type_carries_ptr(Iron_Type *t) {
    if (!t) return true;
    if (t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return !t || t->kind == IRON_TYPE_PTR;
}

static IronLIR_Func *esc_callee(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *call) {
    return gencheck_find_func(module, call_callee_name(fn, call));
}

/* A local slot nothing else can reach: not a global, not a closure cell or
 * capture alias, never addressed, never handed out by address. */
static bool esc_private_slot(IronLIR_Func *fn, IronLIR_ValueId slot) {
    if (slot == IRON_LIR_VALUE_INVALID || slot >= (IronLIR_ValueId)arrlen(fn->value_table)) return false;
    IronLIR_Instr *a = fn->value_table[slot];
    if (!a || a->kind != IRON_LIR_ALLOCA || a->alloca.global_name || a->alloca.reference_param || a->alloca.is_boxed ||
        a->alloca.addr_taken)
        return false;
    if (fn->capture_count > 0 && alloca_is_capture_alias(fn, slot)) return false;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind == IRON_LIR_ADDR_OF && in->addr_of.target == slot) return false;
            if (in->kind == IRON_LIR_GET_INDEX && in->index.gone == slot) return false;
            if (in->kind == IRON_LIR_CALL) {
                for (int ai = 0; ai < in->call.arg_count; ai++) {
                    if (in->call.args[ai] != slot) continue;
                    if ((in->call.args_by_addr && in->call.args_by_addr[ai]) ||
                        (in->call.self_by_addr && ai == 0))
                        return false;
                }
            }
        }
    }
    return true;
}

/* Whether value `root` of fn may escape, given the parameter summaries.
 * block: the pointer is to a local of an inner block, which it also leaves
 * by being stored in any slot or merged by a phi (a slot or merge may
 * outlive the block; staying conservative keeps the block's scope). */
static bool esc_value_escapes_in(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_ValueId root,
                                 EscSummary *sums, bool block) {
    IronLIR_ValueId *work = NULL;
    /* seen: true for a pointer value, false for a place reached through one
     * (a field or inline element of the pointee). */
    struct { IronLIR_ValueId key; bool value; } *seen = NULL;
    arrput(work, root);
    hmput(seen, root, true);
    bool esc = false;
    while (arrlen(work) > 0 && !esc) {
        IronLIR_ValueId d = arrpop(work);
        bool d_is_place = !hmget(seen, d);
        for (int bi = 0; bi < fn->block_count && !esc; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count && !esc; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (!instr_uses_value(in, d)) continue;
#define ESC_FOLLOW(v) do { IronLIR_ValueId _f = (v); \
                if (_f != IRON_LIR_VALUE_INVALID && hmgeti(seen, _f) < 0) { \
                    hmput(seen, _f, true); arrput(work, _f); } } while (0)
#define ESC_PLACE(v) do { IronLIR_ValueId _f = (v); \
                if (_f != IRON_LIR_VALUE_INVALID && hmgeti(seen, _f) < 0) { \
                    hmput(seen, _f, false); arrput(work, _f); } } while (0)
                if (d_is_place) {
                    /* A place inside the pointee: reading it is harmless;
                     * its address is a pointer with the same generation, and
                     * so is the receiver of a method that takes &self. */
                    switch ((int)in->kind) {
                    case IRON_LIR_GET_FIELD:
                        if (in->field.object == d) ESC_PLACE(in->id);
                        break;
                    case IRON_LIR_GET_INDEX:
                        if (in->index.array == d) ESC_PLACE(in->id);
                        break;
                    case IRON_LIR_CAST:
                        ESC_PLACE(in->id);
                        break;
                    case IRON_LIR_ADDR_OF:
                        ESC_FOLLOW(in->id);
                        break;
                    case IRON_LIR_CALL:
                        if (in->call.pass_self_gen && in->call.arg_count > 0 &&
                            in->call.args[0] == d)
                            esc = true;
                        for (int ai = 0; ai < in->call.arg_count && !esc; ai++)
                            if (in->call.args[ai] == d && in->call.args_by_addr &&
                                in->call.args_by_addr[ai])
                                esc = true;      /* a var parameter: by address */
                        break;
                    default:
                        break;
                    }
                    continue;
                }
                switch ((int)in->kind) {
                case IRON_LIR_PHI:
                    if (block) { esc = true; break; }
                    ESC_FOLLOW(in->id);
                    break;
                case IRON_LIR_CAST:
                    ESC_FOLLOW(in->id);
                    break;
                case IRON_LIR_GENCHECK:
                case IRON_LIR_EQ:
                case IRON_LIR_NEQ:
                case IRON_LIR_IS_NULL:
                case IRON_LIR_IS_NOT_NULL:
                case IRON_LIR_INTERP_STRING:
                case IRON_LIR_PTR_LOAD:
                case IRON_LIR_BRANCH:
                case IRON_LIR_SWITCH:
                    break;
                case IRON_LIR_GET_FIELD:
                    if (in->field.object != d) esc = true;
                    else ESC_PLACE(in->id);
                    break;
                case IRON_LIR_SET_FIELD:
                    if (in->field.value == d) esc = true;
                    break;
                case IRON_LIR_PTR_STORE:
                    if (in->ptr_store.value == d) esc = true;
                    break;
                case IRON_LIR_STORE:
                    if (in->store.value == d) {
                        if (block || !esc_private_slot(fn, in->store.ptr)) { esc = true; break; }
                        /* every load of the slot carries the pointer */
                        for (int bj = 0; bj < fn->block_count; bj++) {
                            IronLIR_Block *b2 = fn->blocks[bj];
                            for (int ij = 0; ij < b2->instr_count; ij++) {
                                IronLIR_Instr *l = b2->instrs[ij];
                                if (l->kind == IRON_LIR_LOAD && l->load.ptr == in->store.ptr)
                                    ESC_FOLLOW(l->id);
                            }
                        }
                    }
                    break;
                case IRON_LIR_CALL: {
                    if (in->call.func_ptr == d) { esc = true; break; }
                    IronLIR_Func *cf = esc_callee(module, fn, in);
                    if (!cf || cf->is_extern || cf->block_count == 0) { esc = true; break; }
                    ptrdiff_t si = shgeti(sums, cf->name);
                    for (int ai = 0; ai < in->call.arg_count && !esc; ai++) {
                        if (in->call.args[ai] != d) continue;
                        if (ai >= cf->param_count) { esc = true; break; }
                        /* The receiver of a method that takes &self: the
                         * method can keep a pointer with this generation. */
                        if (ai == 0 && in->call.pass_self_gen) { esc = true; break; }
                        if (in->call.args_by_addr && in->call.args_by_addr[ai]) { esc = true; break; }
                        Iron_Type *pt = cf->params[ai].type;
                        if (!esc_type_carries_ptr(pt)) continue;   /* the callee derefs it */
                        if (si < 0 || sums[si].value[ai]) esc = true;
                    }
                    break;
                }
                default:
                    esc = true;   /* a return, a capture, a construct, anything else */
                    break;
                }
#undef ESC_FOLLOW
#undef ESC_PLACE
            }
        }
    }
    arrfree(work);
    hmfree(seen);
    return esc;
}

static bool esc_value_escapes(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_ValueId root,
                              EscSummary *sums) {
    return esc_value_escapes_in(module, fn, root, sums, false);
}

static EscSummary *esc_param_summaries(IronLIR_Module *module) {
    EscSummary *sums = NULL;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0 || !fn->name) continue;
        bool *v = (bool *)calloc((size_t)(fn->param_count > 0 ? fn->param_count : 1), sizeof(bool));
        if (!v) iron_oom_abort("lir_optimize.c:esc_param_summaries");
        shput(sums, (char *)fn->name, v);
    }
    for (bool changed = true; changed; ) {
        changed = false;
        for (int fi = 0; fi < module->func_count; fi++) {
            IronLIR_Func *fn = module->funcs[fi];
            if (fn->is_extern || fn->block_count == 0 || !fn->name) continue;
            bool *v = shget(sums, (char *)fn->name);
            for (int pi = 0; pi < fn->param_count; pi++) {
                if (v[pi]) continue;
                Iron_Type *pt = fn->params[pi].type;
                if (!pt || !esc_type_carries_ptr(pt)) continue;
                if (esc_value_escapes(module, fn, (IronLIR_ValueId)(pi + 1), sums)) {
                    v[pi] = true;
                    changed = true;
                }
            }
        }
    }
    return sums;
}

static void esc_summaries_free(EscSummary *sums) {
    for (ptrdiff_t i = 0; i < shlen(sums); i++) free(sums[i].value);
    shfree(sums);
}

/* ── For loop pins (#734) ─────────────────────────────────────────────────
 * hir_to_lir pins the list of every `for x in xs` loop (`$iter_pin` before
 * the loop, `$iter_unpin` on every way out). A loop whose body cannot
 * change a list needs none: nothing between the pin and its unpins frees,
 * releases, spawns, or calls a function that is not known to do none of
 * these. Those pins are removed here, before any pass moves code.
 * The pin of a list lent to an operation while its later operands run
 * (`$hold_pin` / `$hold_unpin`, #1522) is the same pin over a shorter
 * region and is removed by the same fact. So is the keep of what a lent
 * value owns (`$lent_pin` / `$lent_unpin` on the slot of its bytes, #2027):
 * its retains and pins answer a change of the place the value was read
 * from, and it lets go exactly what it took. */
static const char *iter_pin_glue(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (in->kind != IRON_LIR_CALL || in->call.func_decl) return NULL;
    /* `$lent_pin(slot, value)` yields the value the operation is given
     * (#2088, iron_lir_hold_yields). */
    const char *n = call_callee_name(fn, in);
    /* The guard on the bytes a lent value lies in, `$lent_guard(place,
     * key[, round])`, and its end, `$lent_unguard(key)` (#2390): it takes and gives
     * back nothing, and is removed where nothing in between changes a
     * place that is not the function's own. */
    if (n && (in->call.arg_count == 2 || in->call.arg_count == 3) && !in->type &&
        strcmp(n, "$lent_guard") == 0)
        return n;
    if (n && in->call.arg_count == 1 && strcmp(n, "$lent_unguard") == 0) return n;
    /* The question asked before a place in an object declared `nocopy` is
     * handed out to be written (#2420): it takes, releases and writes
     * nothing. */
    if (n && in->call.arg_count == 1 && strncmp(n, "$lent_changed", 13) == 0) return n;
    /* (The pin of a list for an element given where it is has the index of
     * the element too, #3153.) */
    if (in->call.arg_count != 1 && !in->call.pin_row && !iron_lir_hold_yields(fn, in)) return NULL;
    if (n && (strcmp(n, "$iter_pin") == 0 || strcmp(n, "$iter_unpin") == 0 ||
              strcmp(n, "$hold_pin") == 0 || strcmp(n, "$hold_unpin") == 0 ||
              strcmp(n, "$lent_pin") == 0 || strcmp(n, "$lent_unpin") == 0 ||
              strcmp(n, "$lent_pin_round") == 0 || strcmp(n, "$lent_unpin_round") == 0))
        return n;
    return NULL;
}

/* The call that pins a map (`__hash.pin`) or lets its token go
 * (`iron_list_iter_unpin`). */
static bool hash_pin_call(IronLIR_Func *fn, IronLIR_Instr *in, const char *name) {
    if (in->kind != IRON_LIR_CALL || in->call.func_decl || in->call.arg_count != 1) return false;
    const char *n = call_callee_name(fn, in);
    return n && strcmp(n, name) == 0;
}

/* The hold of an element of a bounded vector given by address while the
 * later operands of its call run (`$hold_elem(vector, index)`, #3000),
 * which yields a token as the pin of a map does, and its end
 * (`$hold_elem_end(token)`). */
static bool elem_hold_call(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (in->kind != IRON_LIR_CALL || in->call.func_decl || in->call.arg_count != 2) return false;
    const char *n = call_callee_name(fn, in);
    return n && strcmp(n, "$hold_elem") == 0;
}

/* A stage of a list pipeline (`map`, `filter`, `reduce`, `forEach`, `sum`)
 * changes no list itself: only the function it is given could. True when
 * every function it is given is made or named right here and its summary
 * shows no free and no spawn. */
static bool list_stage_is_quiet(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                const char *cname, IronLIR_FuncSummaryEntry *summaries) {
    if (!cname || strncmp(cname, "Iron_List_", 10) != 0) return false;
    const char *suffix = strrchr(cname, '_');
    if (!suffix || (strcmp(suffix, "_map") != 0 && strcmp(suffix, "_filter") != 0 &&
                    strcmp(suffix, "_reduce") != 0 && strcmp(suffix, "_forEach") != 0 &&
                    strcmp(suffix, "_sum") != 0))
        return false;
    for (int k = 1; k < in->call.arg_count; k++) {
        IronLIR_ValueId a = in->call.args[k];
        IronLIR_Instr *def = a != IRON_LIR_VALUE_INVALID && a < (IronLIR_ValueId)arrlen(fn->value_table)
                             ? fn->value_table[a] : NULL;
        if (!def) return false;
        const char *given = NULL;
        if (def->kind == IRON_LIR_MAKE_CLOSURE) given = def->make_closure.lifted_func_name;
        else if (def->kind == IRON_LIR_FUNC_REF) given = def->func_ref.func_name;
        else if (def->type && def->type->kind != IRON_TYPE_FUNC &&
                 !(def->type->kind == IRON_TYPE_NULLABLE && def->type->nullable.inner &&
                   def->type->nullable.inner->kind == IRON_TYPE_FUNC))
            continue;                       /* the start value of a reduce */
        else
            return false;                   /* a function value from elsewhere */
        IronLIR_Func *gf = gencheck_find_func(module, given);
        if (!gf || gf->is_extern || gf->block_count == 0) return false;
        IronLIR_FuncSummary sm = iron_lir_func_summary_lookup(summaries, given);
        if (sm.may_free || sm.may_spawn) return false;
    }
    return true;
}

/* The slot or the parameter a place is read out of: `v` followed back
 * through loads and reads of fields and elements. */
static IronLIR_ValueId lent_place_root(IronLIR_Func *fn, IronLIR_ValueId v) {
    for (int guard = 0; guard < 64; guard++) {
        IronLIR_Instr *d = v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(fn->value_table)
                           ? fn->value_table[v] : NULL;
        if (!d) return v;
        if (d->kind == IRON_LIR_LOAD) v = d->load.ptr;
        else if (d->kind == IRON_LIR_GET_FIELD) v = d->field.object;
        else if (d->kind == IRON_LIR_GET_INDEX) v = d->index.array;
        /* Read through a handle or a pointer (#2419): the object is no
         * slot of this function, and any store may be a write of it. */
        else if (d->kind == IRON_LIR_PTR_LOAD) return IRON_LIR_VALUE_INVALID;
        else return v;
    }
    return IRON_LIR_VALUE_INVALID;
}

/* Between the keep of a value that owns a `Box` and its end (#2319): the
 * operation is given the kept bytes so that it reads the value as it was
 * when the operand was evaluated, and the keep is only removed where
 * nothing in between writes a place the value may lie in. A write of a
 * number counts, which no pin asks about. `root` is where the value was
 * read from (lent_place_root): a store to another slot of this function
 * is no write of it. */
static bool lent_writes(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                        IronLIR_SharedChangeEntry *writes, bool own_locals, bool bytes) {
    return bytes ? iron_lir_instr_writes_shared_bytes(module, fn, in, writes, own_locals)
                 : iron_lir_instr_writes_shared(module, fn, in, writes, own_locals);
}

/* `bytes`: the table and the question are those of memory a lent value
 * shares (iron_lir_shared_bytes_compute), where a number stored in the
 * variable the value was read from is no write. */
static bool lent_copy_may_be_written(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                     IronLIR_SharedChangeEntry *writes, IronLIR_ValueId root,
                                     bool bytes) {
    IronLIR_ValueId target = IRON_LIR_VALUE_INVALID;
    switch ((int)in->kind) {
    case IRON_LIR_STORE:     target = in->store.ptr; break;
    case IRON_LIR_SET_FIELD: target = in->field.object; break;
    case IRON_LIR_SET_INDEX: target = in->index.array; break;
    case IRON_LIR_PTR_STORE: return true;
    case IRON_LIR_CALL: {
        if (iter_pin_glue(fn, in)) return false;
        const char *cname = call_callee_name(fn, in);
        /* A call of a function value this function made right here (the
         * call a list stage is lowered to, #2266) runs the body of that
         * lambda and nothing else, and a store of that body to a variable
         * it shares with this function counts in the lambda's own entry
         * (iter_instr_may_change_list reads the pins the same way). */
        if (!cname && !in->call.func_decl) {
            IronLIR_ValueId fp = in->call.func_ptr;
            IronLIR_Instr *fd = fp != IRON_LIR_VALUE_INVALID && fp < (IronLIR_ValueId)arrlen(fn->value_table)
                                ? fn->value_table[fp] : NULL;
            if (fd && fd->kind == IRON_LIR_MAKE_CLOSURE) cname = fd->make_closure.lifted_func_name;
        }
        IronLIR_Func *cf = gencheck_find_func(module, cname);
        if (!cf || cf->is_extern || cf->block_count == 0)
            return lent_writes(module, fn, in, writes, false, bytes);
        if (iron_lir_shared_change_lookup(writes, cname)) return true;
        return bytes && iron_lir_call_hands_shared_place(module, fn, in);
    }
    default:
        return lent_writes(module, fn, in, writes, false, bytes);
    }
    IronLIR_ValueId troot = lent_place_root(fn, target);
    if (troot == IRON_LIR_VALUE_INVALID || root == IRON_LIR_VALUE_INVALID || troot == root)
        return !bytes || lent_writes(module, fn, in, writes, false, true);
    return lent_writes(module, fn, in, writes, true, bytes);
}

static bool iter_instr_may_change_list(IronLIR_Module *module, IronLIR_Func *fn,
                                       IronLIR_Instr *in, IronLIR_FuncSummaryEntry *summaries,
                                       IronLIR_SharedChangeEntry *shared, bool held) {
    switch ((int)in->kind) {
    case IRON_LIR_FREE:
    case IRON_LIR_RC_RELEASE:
    case IRON_LIR_WEAK_RC_RELEASE:
    case IRON_LIR_SPAWN:
    case IRON_LIR_PARALLEL_FOR:
    case IRON_LIR_AWAIT:
    case IRON_LIR_ARENA_POP:
        return true;
    case IRON_LIR_CALL: {
        if (iter_pin_glue(fn, in) || elem_hold_call(fn, in) ||
            hash_pin_call(fn, in, "$hold_elem_end")) return false;
        const char *cname = call_callee_name(fn, in);
        /* A call of a function value that this function made right here
         * (`val f = func(...) { ... }` and `f(x)`, and the call a list
         * stage is lowered to, #2266) runs the body of that lambda and
         * nothing else: it changes what that body changes. What the body
         * does to a variable it shares with this function counts in its
         * own entry, as a store to a place that is not its own. */
        if (!cname && !in->call.func_decl) {
            IronLIR_ValueId fp = in->call.func_ptr;
            IronLIR_Instr *fd = fp != IRON_LIR_VALUE_INVALID && fp < (IronLIR_ValueId)arrlen(fn->value_table)
                                ? fn->value_table[fp] : NULL;
            if (fd && fd->kind == IRON_LIR_MAKE_CLOSURE) cname = fd->make_closure.lifted_func_name;
        }
        /* A view that holds nothing and its end (prune_match_views). */
        if (cname && !in->call.func_decl &&
            (strcmp(cname, "$match_alias") == 0 || strcmp(cname, "$match_unalias") == 0))
            return false;
        /* The hold of a round of a `for` loop and its end (#2218). The end
         * releases a value only when it was parked, and a value is parked
         * by an assignment of the held element while the round runs: that
         * assignment is an instruction of the region or of what it calls,
         * and is what may change a list. */
        if (cname && !in->call.func_decl &&
            (strcmp(cname, "$round_hold") == 0 || strcmp(cname, "$round_unhold") == 0 ||
             strcmp(cname, "$round_done") == 0))
            return false;
        /* The guard a round has on its element, and its end (#2382): a
         * note of an address, taken back. */
        if (cname && !in->call.func_decl &&
            (strcmp(cname, "$round_guard") == 0 || strcmp(cname, "$round_unguard") == 0))
            return false;
        /* The keep of what a view of a part of a `for` variable points
         * into, and its end (#2505): a count and a pin, given back. */
        if (cname && !in->call.func_decl &&
            (strcmp(cname, "$view_keep") == 0 || strcmp(cname, "$view_unkeep") == 0 ||
             strcmp(cname, "$view_pin") == 0 || strcmp(cname, "$view_unpin") == 0))
            return false;
        /* As for `$round_guard`, for the guard of a loop over an array of
         * fixed size or a bounded vector and of its rounds (#2398). */
        if (cname && !in->call.func_decl && strncmp(cname, "$loop_guard", 11) == 0) return false;
        if (cname && !in->call.func_decl && strcmp(cname, "$loop_unguard") == 0) return false;
        IronLIR_Func *cf = gencheck_find_func(module, cname);
        if (!cf || cf->is_extern || cf->block_count == 0) {
            /* Printing changes no list; every other runtime function, glue
             * call or indirect call might. Between the pin and the unpin of
             * a list held for a call (#1522) the call is often a pipeline
             * stage given a lambda that does nothing of the kind, and the
             * pin would keep the stages from being fused. */
            if (held && list_stage_is_quiet(module, fn, in, cname, summaries)) return false;
            /* For an operand's pin: a runtime function that reads the
             * values it is given, and the drop of a String temporary of
             * the call, change no list either (shared_change.h). */
            if (held) return iron_lir_instr_changes_shared(module, fn, in, shared, false);
            return !(cname && (strcmp(cname, "println") == 0 || strcmp(cname, "print") == 0));
        }
        /* A list lent to a call is pinned because the callee may be the
         * one that changes it (#2007): a callee that changes no place but
         * its own locals, itself or through what it calls, cannot. That it
         * frees a temporary of its own is no reason to keep the pin. */
        if (held) return iron_lir_shared_change_lookup(shared, cname);
        IronLIR_FuncSummary sm = iron_lir_func_summary_lookup(summaries, cname);
        return sm.may_free || sm.may_spawn;
    }
    case IRON_LIR_SET_INDEX: {
        /* Assigning an element of a list of interface values appends to
         * the array of the new value's implementor, which may grow (#1562).
         * In any other list the element is written where it is. */
        Iron_Type *at = NULL;
        IronLIR_ValueId a = in->index.array;
        if (a != IRON_LIR_VALUE_INVALID && a < (IronLIR_ValueId)arrlen(fn->value_table) &&
            fn->value_table[a])
            at = fn->value_table[a]->type;
        else if (a >= 1 && a <= (IronLIR_ValueId)fn->param_count)
            at = fn->params[a - 1].type;
        if (at && at->kind == IRON_TYPE_PTR) at = at->ptr.pointee;
        return !at || at->kind != IRON_TYPE_ARRAY ||
               (at->array.elem && at->array.elem->kind == IRON_TYPE_INTERFACE);
    }
    default:
        return false;
    }
}

/* May `in` write into the bytes of an implementor (#2490)? A call of a
 * function value this function made right here (a list stage) runs the body
 * of that lambda and nothing else. */
static bool lent_implementor_may_be_written(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                            IronLIR_SharedChangeEntry *written) {
    if (in->kind == IRON_LIR_CALL && !in->call.func_decl && !call_callee_name(fn, in)) {
        IronLIR_ValueId fp = in->call.func_ptr;
        IronLIR_Instr *fd = fp != IRON_LIR_VALUE_INVALID && fp < (IronLIR_ValueId)arrlen(fn->value_table)
                            ? fn->value_table[fp] : NULL;
        const char *name = fd && fd->kind == IRON_LIR_MAKE_CLOSURE ? fd->make_closure.lifted_func_name : NULL;
        IronLIR_Func *lf = name ? gencheck_find_func(module, name) : NULL;
        if (lf && !lf->is_extern && lf->block_count > 0) return iron_lir_shared_change_lookup(written, name);
    }
    return iron_lir_instr_writes_implementor(module, fn, in, written);
}

/* ── A lent value copied where a write may come first unseen (#3098) ──────
 * What an operation is lent by value shares its blocks with the place the
 * caller keeps it in: the elements of a list, the cell of a `Box`, the
 * table of a map. Where the operation, or an operand evaluated after this
 * one, may take a lock or load an atomic, a write another task made there
 * may be ordered before what the operation reads next, and nothing tells
 * the operation of it (iron_lir_order_compute). The keep then gives the
 * operation a copy of every such block instead of a pin and a record: the
 * operation reads the value as it was when the operand was evaluated, and
 * the other task writes freely.
 *
 * The keeps are `$lent_pin` and the hold of an interface value
 * (`$match_hold` that is not the subject of a match). A list, a map or a set
 * that is given on its own is not read by value: the callee is lent the
 * caller's (manual 6.4) and sees what is written in it, and its pin
 * (`$hold_pin`, `__hash.pin`) stays.
 *
 * An operation that returns a pointer or a view, or leaves one in a `var`
 * argument, may give back a place inside what it was lent: that has to be
 * the caller's, so such an operation keeps sharing. */
static bool lent_result_points(const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, lent_result_points(t, &start));
    if (!t || !iron_type_enter(seen, t)) return false;
    switch ((int)t->kind) {
    case IRON_TYPE_PTR:
    case IRON_TYPE_VIEW:
        return true;
    case IRON_TYPE_NULLABLE:
        return lent_result_points(t->nullable.inner, seen);
    case IRON_TYPE_RC:
        return lent_result_points(t->rc.inner, seen);
    case IRON_TYPE_WEAK_RC:
        return lent_result_points(t->weak_rc.inner, seen);
    case IRON_TYPE_ARRAY:
        return lent_result_points(t->array.elem, seen);
    case IRON_TYPE_TUPLE:
        for (int i = 0; t->tuple.elem_types && i < t->tuple.elem_count; i++)
            if (lent_result_points(t->tuple.elem_types[i], seen)) return true;
        return false;
    case IRON_TYPE_ENUM:
        for (int v = 0; t->enu.decl && t->enu.variant_payload_types && v < t->enu.decl->variant_count; v++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
            for (int k = 0; ev && t->enu.variant_payload_types[v] && k < ev->payload_count; k++) {
                /* (a payload in a cell is the enum itself or reaches it) */
                if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[v] && t->enu.payload_is_boxed[v][k])
                    continue;
                if (lent_result_points(t->enu.variant_payload_types[v][k], seen)) return true;
            }
        }
        return false;
    case IRON_TYPE_OBJECT: {
        const Iron_ObjectDecl *od = t->object.decl;
        if (t->object.elem && lent_result_points(t->object.elem, seen)) return true;
        if (t->object.elem2 && lent_result_points(t->object.elem2, seen)) return true;
        for (int i = 0; od && i < od->field_count; i++) {
            const Iron_Field *f = (const Iron_Field *)od->fields[i];
            const Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
            if (lent_result_points(ft, seen)) return true;
        }
        return false;
    }
    default:
        return false;
    }
}

typedef struct {
    IronLIR_Instr **ends;    /* the calls that end the keep */
    IronLIR_Instr **uses;    /* what reads the value the keep was made of */
    bool order;              /* something between may be ordered after another task */
    bool ok;                 /* the walk read every path up to an end */
} LentRegion;

/* Everything reachable from `start` up to a call `end_name(key)`. `value`
 * is the value the operand had, or IRON_LIR_VALUE_INVALID. */
static LentRegion lent_region(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Block *blk, int at,
                              const char *end_name, IronLIR_ValueId key, IronLIR_ValueId value,
                              const IronLIR_OrderTable *table) {
    LentRegion r = { NULL, NULL, false, true };
    IronLIR_Instr *start = blk->instrs[at];
    struct { IronLIR_BlockId key; bool value; } *seen = NULL;
    struct { IronLIR_Block *blk; int from; } *work = NULL, item = { blk, at + 1 };
    arrput(work, item);
    while (arrlen(work) > 0 && r.ok) {
        item = arrpop(work);
        bool ended = false;
        for (int ii = item.from; ii < item.blk->instr_count && r.ok && !ended; ii++) {
            IronLIR_Instr *in = item.blk->instrs[ii];
            if (in == start) { ended = true; break; }
            const char *n = in->kind == IRON_LIR_CALL && !in->call.func_decl ? call_callee_name(fn, in) : NULL;
            if (n && strcmp(n, end_name) == 0 && in->call.arg_count >= 1 && in->call.args[0] == key) {
                arrput(r.ends, in);
                ended = true;
                break;
            }
            if (iron_lir_instr_may_order(module, fn, in, table)) r.order = true;
            if (value != IRON_LIR_VALUE_INVALID && !(n && n[0] == '$') && instr_uses_value(in, value))
                arrput(r.uses, in);
            if (!iron_lir_is_terminator(in->kind)) continue;
            ended = true;
            /* A way out that lets nothing go is not read. */
            int ns = in->kind == IRON_LIR_JUMP ? 1 : in->kind == IRON_LIR_BRANCH ? 2
                   : in->kind == IRON_LIR_SWITCH ? in->sw.case_count + 1 : 0;
            if (ns == 0) r.ok = false;
            for (int k = 0; k < ns; k++) {
                IronLIR_BlockId to = in->kind == IRON_LIR_JUMP ? in->jump.target
                                   : in->kind == IRON_LIR_BRANCH
                                     ? (k == 0 ? in->branch.then_block : in->branch.else_block)
                                   : k == 0 ? in->sw.default_block : in->sw.case_blocks[k - 1];
                if (hmgeti(seen, to) >= 0) continue;
                hmput(seen, to, true);
                IronLIR_Block *nb = find_block(fn, to);
                if (!nb) { r.ok = false; break; }
                item.blk = nb;
                item.from = 0;
                arrput(work, item);
            }
        }
        if (!ended) r.ok = false;
    }
    if (arrlen(r.ends) == 0) r.ok = false;
    /* (An end the walk did not meet would let go what was not copied.) */
    for (int bi = 0; bi < fn->block_count && r.ok; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count && r.ok; ii++) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            const char *n = in->kind == IRON_LIR_CALL && !in->call.func_decl && in->call.arg_count >= 1 &&
                            in->call.args[0] == key ? call_callee_name(fn, in) : NULL;
            if (!n || strcmp(n, end_name) != 0) continue;
            bool met = false;
            for (ptrdiff_t e = 0; e < arrlen(r.ends) && !met; e++) met = r.ends[e] == in;
            r.ok = met;
        }
    arrfree(work);
    hmfree(seen);
    return r;
}

static void lent_region_free(LentRegion *r) {
    arrfree(r->ends);
    arrfree(r->uses);
}

/* Whether operation `in`, which reads the lent value, may give back a
 * place inside it. */
static bool lent_use_points(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (in->kind != IRON_LIR_CALL) return in->kind == IRON_LIR_SLICE || lent_result_points(in->type, NULL);
    if (lent_result_points(in->type, NULL)) return true;
    for (int i = 0; in->call.args_by_addr && i < in->call.arg_count; i++) {
        IronLIR_Instr *d = in->call.args_by_addr[i] ? fn->value_table[in->call.args[i]] : NULL;
        const Iron_Type *t = d ? (d->kind == IRON_LIR_ALLOCA ? d->alloca.alloc_type : d->type) : NULL;
        /* (a value that owns a `Box` is given by address as well, and is
         * no way out for a pointer unless its type holds one) */
        if (lent_result_points(t, NULL)) return true;
    }
    return false;
}

/* The keep yields the bytes in its slot, and everything in `uses` reads
 * them. */
static void lent_yield_slot(IronLIR_Func *fn, IronLIR_Instr *keep, IronLIR_ValueId value, Iron_Type *t,
                            IronLIR_Instr **uses) {
    if (!iron_lir_hold_yields(fn, keep)) {
        arrsetlen(keep->call.args, 1);
        arrput(keep->call.args, value);
        keep->call.arg_count = 2;
        keep->type = t;
    }
    ValueReplEntry *repl = NULL;
    hmput(repl, value, keep->id);
    for (ptrdiff_t i = 0; i < arrlen(uses); i++) apply_replacements(uses[i], repl);
    hmfree(repl);
}

/* The pin of the map a getter lent the value out of (`__hash.pin`, which
 * names the call of the getter), when everything that was given the value
 * is now given the copy in `slot`: the pin and its ends go to `gone`.
 * `value` is what the slot was given. */
static void lent_map_pin_ends(IronLIR_Func *fn, IronLIR_ValueId value, IronLIR_ValueId slot,
                              IronLIR_Instr ***gone) {
    /* Down to the call, through reads of parts of what it returned. */
    IronLIR_ValueId chain[16];
    int n = 0;
    IronLIR_Instr *d = NULL;
    for (IronLIR_ValueId v = value; n < 16;) {
        d = v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(fn->value_table) ? fn->value_table[v] : NULL;
        if (!d) return;
        chain[n++] = v;
        if (d->kind == IRON_LIR_LOAD) v = d->load.ptr;
        else if (d->kind == IRON_LIR_GET_FIELD) v = d->field.object;
        else if (d->kind == IRON_LIR_CAST) v = d->cast.value;
        else if (d->kind == IRON_LIR_GET_INDEX) v = d->index.array;
        else break;
    }
    if (!d || d->kind != IRON_LIR_CALL) return;
    IronLIR_Instr *pin = NULL;
    IronLIR_Instr **ends = NULL;
    bool ok = true;
    for (int bi = 0; bi < fn->block_count && !pin; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count && !pin; ii++) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            if (hash_pin_call(fn, in, "__hash.pin") && in->call.pin_for_key == d->id) pin = in;
        }
    for (int bi = 0; pin && bi < fn->block_count && ok; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count && ok; ii++) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            if (instr_uses_value(in, pin->id)) {
                if (hash_pin_call(fn, in, "iron_list_iter_unpin")) arrput(ends, in);
                else ok = false;
            }
            for (int c = 0; c < n && ok; c++) {
                if (!instr_uses_value(in, chain[c])) continue;
                bool own = in->kind == IRON_LIR_STORE && in->store.ptr == slot;
                if (in->kind == IRON_LIR_CALL && !in->call.func_decl) {
                    const char *g = call_callee_name(fn, in);
                    own = g && (strcmp(g, "$lent_pin") == 0 || strcmp(g, "$match_hold") == 0 ||
                                strcmp(g, "$lent_guard") == 0) &&
                          ((in->call.arg_count > 0 && in->call.args[0] == slot) ||
                           (in->call.arg_count > 1 && in->call.args[1] == slot));
                    /* (the pins of the lists on the way go as well) */
                    if (in->call.pin_for_key == slot) own = true;
                }
                for (int k = 0; k < c && !own; k++) own = in->id == chain[k];
                ok = own;
            }
        }
    if (pin && ok && arrlen(ends) > 0) {
        arrput(*gone, pin);
        for (ptrdiff_t e = 0; e < arrlen(ends); e++) arrput(*gone, ends[e]);
    }
    arrfree(ends);
}

static void copy_lent_where_ordered(IronLIR_Module *module) {
    IronLIR_OrderTable table = { NULL, NULL, NULL, false, false, false, false, false };
    bool computed = false;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;
        struct { IronLIR_Instr *key; bool value; } *dead = NULL;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *keep = blk->instrs[ii];
                if (keep->kind != IRON_LIR_CALL || keep->call.func_decl || hmgeti(dead, keep) >= 0) continue;
                const char *n = call_callee_name(fn, keep);
                if (!n) continue;
                bool lent = strcmp(n, "$lent_pin") == 0;
                bool hold = strcmp(n, "$match_hold") == 0 && !keep->call.subject_hold;
                if (!lent && !hold) continue;
                if (!computed) {
                    table = iron_lir_order_compute(module);
                    computed = true;
                }
                if (!table.any) { hmfree(dead); iron_lir_order_free(&table); return; }
                bool yields = iron_lir_hold_yields(fn, keep);
                IronLIR_ValueId slot = lent ? keep->call.args[0]
                                     : hold && keep->call.arg_count >= 2 ? keep->call.args[1]
                                     : IRON_LIR_VALUE_INVALID;
                IronLIR_ValueId value = keep->call.args[0];
                IronLIR_Instr *sd = slot != IRON_LIR_VALUE_INVALID &&
                                    slot < (IronLIR_ValueId)arrlen(fn->value_table)
                                    ? fn->value_table[slot] : NULL;
                if (!sd || sd->kind != IRON_LIR_ALLOCA) continue;
                Iron_Type *t = sd->alloca.alloc_type;
                /* (An enum that is held by its place is changed only by an
                 * assignment of the whole, which the hold parks whichever
                 * task makes it.) */
                if (hold && !iron_lir_type_holds_iface(t, 0)) continue;
                if (hold && t->kind == IRON_TYPE_ENUM) continue;
                if (lent) {
                    /* What the slot was given is what the operation reads. */
                    value = IRON_LIR_VALUE_INVALID;
                    for (int k = ii - 1; k >= 0 && value == IRON_LIR_VALUE_INVALID; k--)
                        if (blk->instrs[k]->kind == IRON_LIR_STORE && blk->instrs[k]->store.ptr == slot)
                            value = blk->instrs[k]->store.value;
                    if (value == IRON_LIR_VALUE_INVALID) continue;
                } else if (hold) {
                    value = IRON_LIR_VALUE_INVALID;
                }
                /* (what was read of the place, which a hold is given last) */
                IronLIR_ValueId was = lent ? value : keep->call.args[keep->call.arg_count - 1];
                IronLIR_ValueId read = yields ? keep->id : value;
                IronLIR_ValueId end_key = slot;
                const char *end_name = lent ? "$lent_unpin" : "$match_unhold";
                LentRegion r = lent_region(module, fn, blk, ii, end_name, end_key, read, &table);
                bool copies = r.ok && r.order;
                for (ptrdiff_t u = 0; copies && u < arrlen(r.uses); u++)
                    if (lent_use_points(fn, r.uses[u])) copies = false;
                /* (An operand that is given by its address, a value that lies
                 * in a table with an interface value and a `Box`, reads what
                 * the slot was given although the keep yields the slot.) */
                LentRegion given = { NULL, NULL, false, true };
                if (lent && yields && copies) {
                    given = lent_region(module, fn, blk, ii, end_name, end_key, value, &table);
                    for (ptrdiff_t u = 0; copies && u < arrlen(given.uses); u++)
                        if (lent_use_points(fn, given.uses[u])) copies = false;
                }
                if (hold && !yields) {
                    /* The hold of an element of a list of interface values:
                     * the operation loads the key. A hold that yields
                     * nothing otherwise leaves the operation the place. */
                    if (keep->call.arg_count != 3) copies = false;
                    LentRegion kr = lent_region(module, fn, blk, ii, end_name, end_key, slot, &table);
                    for (ptrdiff_t u = 0; copies && u < arrlen(kr.uses); u++) {
                        if (kr.uses[u]->kind != IRON_LIR_LOAD) { copies = false; break; }
                        LentRegion lr = lent_region(module, fn, blk, ii, end_name, end_key,
                                                    kr.uses[u]->id, &table);
                        for (ptrdiff_t w = 0; w < arrlen(lr.uses); w++)
                            if (lent_use_points(fn, lr.uses[w])) copies = false;
                        if (copies && iron_lir_lent_written_inside(module, fn, t, lr.uses, &table)) copies = false;
                        lent_region_free(&lr);
                    }
                    lent_region_free(&kr);
                }
                if (copies && (iron_lir_lent_written_inside(module, fn, t, r.uses, &table) ||
                               iron_lir_lent_written_inside(module, fn, t, given.uses, &table)))
                    copies = false;
                if (copies) {
                    if (lent && !yields) lent_yield_slot(fn, keep, value, t, r.uses);
                    if (arrlen(given.uses) > 0) lent_yield_slot(fn, keep, value, t, given.uses);
                    keep->call.lent_copies = true;
                    for (ptrdiff_t e = 0; e < arrlen(r.ends); e++) r.ends[e]->call.lent_copies = true;
                    /* The guard of the place, whose reason was what the
                     * bytes shared with it: the copy answers for all of
                     * it, a lock and a channel included, but for a part
                     * with a `drop` block and one declared `nocopy`. */
                    bool code = iron_lir_type_code_owned(module, t);
                    if (lent)
                        for (int pb = 0; pb < fn->block_count; pb++) {
                            IronLIR_Block *pk = fn->blocks[pb];
                            for (int pi = 0; pi < pk->instr_count; pi++) {
                                IronLIR_Instr *g = pk->instrs[pi];
                                const char *gn = g->kind == IRON_LIR_CALL && !g->call.func_decl
                                                 ? call_callee_name(fn, g) : NULL;
                                if (!gn) continue;
                                bool guards = strcmp(gn, "$lent_guard") == 0;
                                /* (the record of an object converted at
                                 * the call may have a key of its own) */
                                if (guards && g->call.pin_for_key == slot && g->call.args[1] != slot) {
                                    if (code) {
                                        g->call.lent_copies = true;
                                        continue;
                                    }
                                    hmput(dead, g, true);
                                    for (int eb = 0; eb < fn->block_count; eb++)
                                        for (int ei = 0; ei < fn->blocks[eb]->instr_count; ei++) {
                                            IronLIR_Instr *e = fn->blocks[eb]->instrs[ei];
                                            const char *en = e->kind == IRON_LIR_CALL && !e->call.func_decl
                                                             ? call_callee_name(fn, e) : NULL;
                                            if (en && strcmp(en, "$lent_unguard") == 0 &&
                                                e->call.args[0] == g->call.args[1])
                                                hmput(dead, e, true);
                                        }
                                } else if ((guards && g->call.args[1] == slot) ||
                                           (strcmp(gn, "$lent_unguard") == 0 && g->call.args[0] == slot)) {
                                    if (!code) hmput(dead, g, true);
                                    else if (guards) g->call.lent_copies = true;
                                }
                            }
                        }
                    /* The pins of the lists the place was read out of. */
                    for (int pb = 0; (hold || !code) && pb < fn->block_count; pb++) {
                        IronLIR_Block *pk = fn->blocks[pb];
                        for (int pi = 0; pi < pk->instr_count; pi++)
                            if (pk->instrs[pi]->kind == IRON_LIR_CALL &&
                                pk->instrs[pi]->call.pin_for_key == slot)
                                hmput(dead, pk->instrs[pi], true);
                    }
                    if (hold || !code) {
                        IronLIR_Instr **gone = NULL;
                        lent_map_pin_ends(fn, was, slot, &gone);
                        for (ptrdiff_t e = 0; e < arrlen(gone); e++) hmput(dead, gone[e], true);
                        arrfree(gone);
                    }
                }
                lent_region_free(&given);
                lent_region_free(&r);
            }
        }
        for (int bi = 0; hmlen(dead) > 0 && bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            int n = 0;
            for (int ii = 0; ii < blk->instr_count; ii++) {
                if (hmgeti(dead, blk->instrs[ii]) >= 0) continue;
                blk->instrs[n++] = blk->instrs[ii];
            }
            if (n != blk->instr_count) {
                arrsetlen(blk->instrs, n);
                blk->instr_count = n;
            }
        }
        hmfree(dead);
    }
    iron_lir_order_free(&table);
}

static void prune_iter_pins(IronLIR_Module *module) {
    IronLIR_FuncSummaryEntry *summaries = NULL;
    IronLIR_SharedChangeEntry *shared = NULL;
    IronLIR_SharedChangeEntry *nulls = NULL;    /* for the hold of an element of a bounded vector */
    IronLIR_SharedChangeEntry *writes = NULL;   /* for the keep of a value that owns a Box */
    IronLIR_SharedChangeEntry *byte_writes = NULL;   /* for the keep of a value that shares elements */
    IronLIR_SharedChangeEntry *written = NULL;  /* for the keep of a value that holds an interface value */
    IronLIR_SharedChangeEntry *parts = NULL;    /* for a guard */
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;
        struct { IronLIR_Instr *key; bool value; } *dead = NULL;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *pb = fn->blocks[bi];
            for (int pi = 0; pi < pb->instr_count; pi++) {
                IronLIR_Instr *pin = pb->instrs[pi];
                const char *g = iter_pin_glue(fn, pin);
                /* The pin of a map held for an operation (`__hash.pin`,
                 * whose token `iron_list_iter_unpin` lets go) is removed by
                 * the fact that removes the pin of a held list. */
                bool elem_hold = !g && elem_hold_call(fn, pin);
                /* (The hold of an element of a bounded vector is a token
                 * with an end as well. A vector of numbers written over
                 * the vector shortens it, so its table counts that too.) */
                bool map_pin = elem_hold || (!g && hash_pin_call(fn, pin, "__hash.pin"));
                if (!map_pin &&
                    (!g || (strcmp(g, "$iter_pin") != 0 && strcmp(g, "$hold_pin") != 0 &&
                            strcmp(g, "$lent_pin") != 0 && strcmp(g, "$lent_pin_round") != 0 &&
                            strcmp(g, "$lent_guard") != 0))) continue;
                /* (a keep that copies answers for what another task does) */
                if (pin->call.lent_copies) continue;
                bool guard = !map_pin && strcmp(g, "$lent_guard") == 0;
                bool held = map_pin || g[1] != 'i';
                const char *unpin_name = elem_hold ? "$hold_elem_end"
                                         : map_pin ? "iron_list_iter_unpin"
                                         : guard ? "$lent_unguard"
                                         : g[1] == 'i' ? "$iter_unpin"
                                         : g[1] == 'h' ? "$hold_unpin"
                                         : strcmp(g, "$lent_pin") == 0 ? "$lent_unpin" : "$lent_unpin_round";
                if (!summaries) summaries = iron_lir_compute_func_summaries(module);
                if (elem_hold && !nulls) nulls = iron_lir_null_change_compute(module);
                else if (held && !shared) shared = iron_lir_shared_change_compute(module);
                IronLIR_ValueId list = map_pin ? pin->id : pin->call.args[guard ? 1 : 0];
                /* The keep of a value that owns a `Box` yields the bytes
                 * the operation reads (#2319). */
                bool by_copy = false;
                bool by_bytes = false;
                IronLIR_ValueId bytes_root = IRON_LIR_VALUE_INVALID;
                IronLIR_ValueId copy_root = IRON_LIR_VALUE_INVALID;
                if (!map_pin && strcmp(g, "$lent_pin") == 0 && iron_lir_hold_yields(fn, pin) &&
                    (iron_lir_lent_by_copy(module, pin->type) ||
                     iron_lir_lent_by_guarded_copy(module, pin->type))) {
                    by_copy = true;
                    copy_root = lent_place_root(fn, pin->call.args[1]);
                    if (!writes) writes = iron_lir_shared_write_compute(module);
                }
                /* The keep of a value that shares the elements of a
                 * list or the cell of a `Box` with the place it was read
                 * from records them (#2876): a statement that writes
                 * there asks, a write of a number included, so the keep
                 * stays by the table of writes too. A store to another
                 * slot of this function is no such write. */
                if (!map_pin && strcmp(g, "$lent_pin") == 0) {
                    IronLIR_Instr *slot = list != IRON_LIR_VALUE_INVALID &&
                                          list < (IronLIR_ValueId)arrlen(fn->value_table)
                                          ? fn->value_table[list] : NULL;
                    if (slot && slot->kind == IRON_LIR_ALLOCA &&
                        iron_lir_lent_shares_elements(module, slot->alloca.alloc_type)) {
                        by_bytes = true;
                        bytes_root = IRON_LIR_VALUE_INVALID;
                        int stores = 0;
                        for (int sb = 0; sb < fn->block_count; sb++) {
                            IronLIR_Block *sblk = fn->blocks[sb];
                            for (int si = 0; si < sblk->instr_count; si++) {
                                IronLIR_Instr *st = sblk->instrs[si];
                                if (st->kind != IRON_LIR_STORE || st->store.ptr != list) continue;
                                if (stores++ == 0) bytes_root = lent_place_root(fn, st->store.value);
                                else bytes_root = IRON_LIR_VALUE_INVALID;
                            }
                        }
                        if (!byte_writes) byte_writes = iron_lir_shared_bytes_compute(module);
                    }
                }
                /* The keep of an object, a tuple or an optional that holds
                 * an interface value yields a value whose large implementor
                 * is a copy of its cell (#2088). Without it the operation
                 * reads the cell, so a number written into an implementor
                 * keeps it, as it keeps the hold of an interface value
                 * (prune_match_holds, #2490). */
                bool lent_iface = !map_pin && strcmp(g, "$lent_pin") == 0 && iron_lir_hold_yields(fn, pin) &&
                                  iron_lir_type_holds_iface(pin->type, 0);
                if (!map_pin && strcmp(g, "$lent_pin_round") == 0) {
                    IronLIR_Instr *rs = list != IRON_LIR_VALUE_INVALID &&
                                        list < (IronLIR_ValueId)arrlen(fn->value_table)
                                        ? fn->value_table[list] : NULL;
                    lent_iface = rs && iron_lir_type_holds_iface(rs->kind == IRON_LIR_ALLOCA
                                                                 ? rs->alloca.alloc_type : rs->type, 0);
                }
                if (lent_iface && !written) written = iron_lir_implementor_write_compute(module);
                /* The guard beside such a keep also records the objects
                 * declared `nocopy` in the bytes the copy was made from
                 * (#2420, #2391): a method or a store that changes one
                 * where it lies frees nothing, so the guard stays while
                 * the keep stays, by the same table of writes. */
                if (guard) {
                    if (!parts) parts = iron_lir_part_release_compute(module);
                    IronLIR_Instr *keep = NULL;
                    for (int kb = 0; kb < fn->block_count && !keep; kb++) {
                        IronLIR_Block *kblk = fn->blocks[kb];
                        for (int ki = 0; ki < kblk->instr_count; ki++) {
                            IronLIR_Instr *k = kblk->instrs[ki];
                            const char *kg = iter_pin_glue(fn, k);
                            if (kg && strcmp(kg, "$lent_pin") == 0 && k->call.args[0] == list &&
                                iron_lir_hold_yields(fn, k) && hmgeti(dead, k) < 0 &&
                                iron_lir_lent_by_guarded_copy(module, k->type)) {
                                keep = k;
                                break;
                            }
                        }
                    }
                    if (keep) {
                        by_copy = true;
                        copy_root = lent_place_root(fn, keep->call.args[1]);
                        if (!writes) writes = iron_lir_shared_write_compute(module);
                    }
                    /* The guard of an object converted to an interface
                     * at the call (#2572): the callee reads a copy of the
                     * bytes the guard names, so any write of the place
                     * they were read from keeps it. So does a write of the
                     * element for a call that is lent the copy a loop has
                     * of it (#3106). */
                    if (pin->call.converted || pin->call.of_loop_copy || pin->call.of_view) {
                        by_copy = true;
                        /* (What is written is the element the view reads a
                         * copy of, and no slot says where that is, #3688.) */
                        copy_root = pin->call.of_view ? IRON_LIR_VALUE_INVALID
                                                      : lent_place_root(fn, pin->call.args[0]);
                        if (!writes) writes = iron_lir_shared_write_compute(module);
                    }
                }
                /* (A guard, #2390, answers the release of a part whose
                 * release runs code: the drop of a value that is not a
                 * local's, a `drop` block, a take(), a list changed by the
                 * runtime are each a change of a place that is not the
                 * function's own, the fact that removes the pin of a held
                 * list.) */
                /* The region: everything reachable from the pin up to an
                 * unpin of the same list. */
                /* A list that is a parameter, or a local that became a
                 * value, is one value wherever it is named: a loop over it
                 * inside this region (`for x in xs { for y in xs { } ...
                 * }`) pins and unpins the same value, and that unpin is
                 * not the end of this pin (#2881: the walk ended there and
                 * what follows the inner loop was never read, so a list
                 * the rest of the round frees lost its pin). `depth`
                 * counts the pins of the same list that are open on the
                 * way; a block reached with two different counts keeps
                 * the pin. */
                bool may = false;
                IronLIR_Instr **unpins = NULL;
                struct { IronLIR_BlockId key; int value; } *seen = NULL;
                struct { IronLIR_Block *blk; int from; int depth; } *work = NULL, item = { pb, pi + 1, 0 };
                arrput(work, item);
                while (arrlen(work) > 0 && !may) {
                    item = arrpop(work);
                    bool stopped = false;
                    int depth = item.depth;
                    for (int ii = item.from; ii < item.blk->instr_count && !may; ii++) {
                        IronLIR_Instr *in = item.blk->instrs[ii];
                        const char *ug = map_pin ? (hash_pin_call(fn, in, unpin_name) ? unpin_name : NULL)
                                                 : iter_pin_glue(fn, in);
                        /* The pin itself, reached again: what follows is
                         * what this walk reads from its start. */
                        if (in == pin) {
                            if (depth != 0) may = true;   /* not nested as written */
                            stopped = true;
                            break;
                        }
                        if (!map_pin && ug && strcmp(ug, g) == 0 &&
                            in->call.args[guard ? 1 : 0] == list) {
                            depth++;
                            continue;
                        }
                        if (ug && strcmp(ug, unpin_name) == 0 && in->call.args[0] == list) {
                            if (depth > 0) {
                                depth--;
                                continue;
                            }
                            arrput(unpins, in);
                            stopped = true;
                            break;
                        }
                        /* (A guard answers only for a part whose release
                         * runs code or gives a resource back: what changes
                         * nothing of the kind cannot need it, #3478.) */
                        if (iter_instr_may_change_list(module, fn, in, summaries, elem_hold ? nulls : shared, held) &&
                            (!guard || by_copy || iron_lir_instr_releases_part(module, fn, in, parts)))
                            may = true;
                        if (lent_iface && lent_implementor_may_be_written(module, fn, in, written)) may = true;
                        if (by_copy && in != pin &&
                            lent_copy_may_be_written(module, fn, in, writes, copy_root, false))
                            may = true;
                        if (by_bytes && in != pin &&
                            lent_copy_may_be_written(module, fn, in, byte_writes, bytes_root, true))
                            may = true;
                        if (in->kind == IRON_LIR_JUMP || in->kind == IRON_LIR_BRANCH ||
                            in->kind == IRON_LIR_SWITCH) {
                            IronLIR_BlockId succ[64];
                            int ns = 0;
                            if (in->kind == IRON_LIR_JUMP) succ[ns++] = in->jump.target;
                            else if (in->kind == IRON_LIR_BRANCH) {
                                succ[ns++] = in->branch.then_block;
                                succ[ns++] = in->branch.else_block;
                            } else {
                                may = true;      /* not followed: keep the pin */
                            }
                            for (int k = 0; k < ns; k++) {
                                ptrdiff_t at = hmgeti(seen, succ[k]);
                                if (at >= 0) {
                                    if (seen[at].value != depth) may = true;
                                    continue;
                                }
                                hmput(seen, succ[k], depth);
                                IronLIR_Block *nb = find_block(fn, succ[k]);
                                if (!nb) { may = true; break; }
                                item.blk = nb;
                                item.from = 0;
                                item.depth = depth;
                                arrput(work, item);
                            }
                            /* The block ends here. (`item` now names the
                             * successor pushed last: reading on would read
                             * that block from the middle, past the unpin
                             * it starts with, and keep a pin for what
                             * comes after its end, #2881.) */
                            break;
                        }
                    }
                    (void)stopped;
                }
                if (!may && map_pin) {
                    /* The token goes with the pin: every use of it must be
                     * an unpin, and each of those is removed with it. */
                    arrsetlen(unpins, 0);
                    for (int ub = 0; ub < fn->block_count && !may; ub++) {
                        IronLIR_Block *ublk = fn->blocks[ub];
                        for (int ui = 0; ui < ublk->instr_count; ui++) {
                            IronLIR_Instr *use = ublk->instrs[ui];
                            if (use == pin) continue;
                            if (hash_pin_call(fn, use, unpin_name) && use->call.args[0] == list)
                                arrput(unpins, use);
                            else if (instr_uses_value(use, list)) { may = true; break; }
                        }
                    }
                }
                if (!may) {
                    hmput(dead, pin, true);
                    for (ptrdiff_t u = 0; u < arrlen(unpins); u++) hmput(dead, unpins[u], true);
                }
                arrfree(unpins);
                arrfree(work);
                hmfree(seen);
            }
        }
        if (hmlen(dead) > 0) {
            /* A keep that yields the value the operation is given (#2088)
             * is removed with its uses: they read the value again. */
            /* The keep of the object behind a handle or a pointer
             * (#2419): the operation is given the handle or the pointer
             * again, as it was before the object was read, and the read
             * goes with the keep when nothing else uses it. */
            for (ptrdiff_t di = 0, nd = hmlen(dead); di < nd; di++) {
                IronLIR_Instr *pin = dead[di].key;
                if (!iron_lir_hold_yields(fn, pin) || pin->call.arg_count != 2) continue;
                IronLIR_ValueId rv = pin->call.args[1];
                IronLIR_Instr *read = rv != IRON_LIR_VALUE_INVALID &&
                                      rv < (IronLIR_ValueId)arrlen(fn->value_table)
                                      ? fn->value_table[rv] : NULL;
                if (!read || read->kind != IRON_LIR_PTR_LOAD || !read->ptr_load.lent_whole) continue;
                IronLIR_Instr *stored = NULL;
                bool used = false;
                for (int bi = 0; bi < fn->block_count && !used; bi++)
                    for (int ii = 0; ii < fn->blocks[bi]->instr_count && !used; ii++) {
                        IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                        if (!in || in == pin || in == read || !instr_uses_value(in, rv)) continue;
                        if (!stored && in->kind == IRON_LIR_STORE && in->store.value == rv &&
                            in->store.ptr == pin->call.args[0])
                            stored = in;
                        else
                            used = true;
                    }
                if (used) continue;
                IronLIR_ValueId handle = read->ptr_load.fp;
                pin->call.args[1] = handle;
                hmput(dead, read, true);
                if (stored) hmput(dead, stored, true);
                /* The handle was retained until the keep ended: the call
                 * is given the handle again, and the generated code
                 * retains it around the call as before. */
                for (int bi = 0; bi < fn->block_count; bi++)
                    for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                        IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                        if (!in) continue;
                        /* (the pair of this keep, not one of another call
                         * on the same handle value) */
                        if ((in->kind == IRON_LIR_RC_RETAIN && in->rc_retain.for_kept_receiver &&
                             in->rc_retain.target == handle && in->rc_retain.kept_read == rv) ||
                            (in->kind == IRON_LIR_RC_RELEASE && in->rc_release.for_kept_receiver &&
                             in->rc_release.target == handle && in->rc_release.kept_read == rv))
                            hmput(dead, in, true);
                    }
            }
            /* The pin of what the object behind a handle owns, for a
             * method that is given the object by value (#2864): the
             * handle retained for the pin is let go with it, and where no
             * later operand runs code the call reads the object through
             * the handle where it is made, as it did before the object
             * was an operand. */
            for (ptrdiff_t di = 0, nd = hmlen(dead); di < nd; di++) {
                IronLIR_Instr *pin = dead[di].key;
                const char *pg = iter_pin_glue(fn, pin);
                if (!pg || strcmp(pg, "$lent_pin") != 0) continue;
                /* (A keep that yields the value, for an object that holds
                 * an interface value, names the read itself; the call
                 * keeps the read then.) */
                bool yields = pin->call.arg_count == 2 && iron_lir_hold_yields(fn, pin);
                if (pin->call.arg_count != 1 && !yields) continue;
                IronLIR_ValueId key = pin->call.args[0];
                IronLIR_Instr *stored = NULL;
                bool one_store = true;
                for (int bi = 0; bi < fn->block_count; bi++)
                    for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                        IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                        if (!in || in->kind != IRON_LIR_STORE || in->store.ptr != key) continue;
                        if (stored) one_store = false;
                        stored = in;
                    }
                if (!stored || !one_store) continue;
                IronLIR_ValueId rv = stored->store.value;
                IronLIR_Instr *read = rv != IRON_LIR_VALUE_INVALID &&
                                      rv < (IronLIR_ValueId)arrlen(fn->value_table)
                                      ? fn->value_table[rv] : NULL;
                if (!read || read->kind != IRON_LIR_PTR_LOAD || !read->ptr_load.lent_value) continue;
                IronLIR_ValueId handle = read->ptr_load.fp;
                IronLIR_Instr *call = NULL;
                bool used = false;
                for (int bi = 0; bi < fn->block_count; bi++)
                    for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                        IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                        if (!in) continue;
                        if ((in->kind == IRON_LIR_RC_RETAIN && in->rc_retain.for_kept_receiver &&
                             in->rc_retain.target == handle && in->rc_retain.kept_read == rv) ||
                            (in->kind == IRON_LIR_RC_RELEASE && in->rc_release.for_kept_receiver &&
                             in->rc_release.target == handle && in->rc_release.kept_read == rv)) {
                            hmput(dead, in, true);
                            continue;
                        }
                        if (in == read || in == stored || !instr_uses_value(in, rv)) continue;
                        if (!call && in->kind == IRON_LIR_CALL && in->call.arg_count > 0 &&
                            in->call.args[0] == rv)
                            call = in;
                        else
                            used = true;
                    }
                if (yields || !read->ptr_load.read_at_call || used || !call) continue;
                for (int ai = 1; ai < call->call.arg_count; ai++)
                    if (call->call.args[ai] == rv) used = true;
                if (used || call->call.func_ptr == rv) continue;
                call->call.args[0] = handle;
                hmput(dead, read, true);
                hmput(dead, stored, true);
            }
            for (ptrdiff_t di = 0; di < hmlen(dead); di++)
                iron_lir_hold_yield_place(fn, dead[di].key);
            /* The keep of a part of the variable of a round (#3027): the
             * value was read for the keep, and the read goes with it. */
            for (ptrdiff_t di = 0, nd = hmlen(dead); di < nd; di++) {
                IronLIR_Instr *pin = dead[di].key;
                if (pin->kind != IRON_LIR_CALL || !pin->call.own_read) continue;
                IronLIR_ValueId v = IRON_LIR_VALUE_INVALID;
                for (int bi = 0; bi < fn->block_count; bi++)
                    for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                        IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                        if (!in || in->kind != IRON_LIR_STORE || in->store.ptr != pin->call.args[0]) continue;
                        v = in->store.value;
                        hmput(dead, in, true);
                    }
                for (int guard = 0; guard < 64; guard++) {
                    IronLIR_Instr *read = v != IRON_LIR_VALUE_INVALID &&
                                          v < (IronLIR_ValueId)arrlen(fn->value_table)
                                          ? fn->value_table[v] : NULL;
                    if (!read) break;
                    IronLIR_ValueId from;
                    if (read->kind == IRON_LIR_LOAD) from = IRON_LIR_VALUE_INVALID;
                    else if (read->kind == IRON_LIR_CAST) from = read->cast.value;
                    else if (read->kind == IRON_LIR_GET_FIELD) from = read->field.object;
                    else if (read->kind == IRON_LIR_GET_INDEX) from = read->index.array;
                    else break;
                    bool used = false;
                    for (int bi = 0; bi < fn->block_count && !used; bi++)
                        for (int ii = 0; ii < fn->blocks[bi]->instr_count && !used; ii++) {
                            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                            used = in && in != read && hmgeti(dead, in) < 0 && instr_uses_value(in, v);
                        }
                    if (used) break;
                    hmput(dead, read, true);
                    v = from;
                }
            }
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                int n = 0;
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    if (hmgeti(dead, blk->instrs[ii]) >= 0) continue;
                    blk->instrs[n++] = blk->instrs[ii];
                }
                if (n != blk->instr_count) {
                    arrsetlen(blk->instrs, n);
                    blk->instr_count = n;
                }
            }
        }
        hmfree(dead);
    }
    if (summaries) iron_lir_func_summaries_free(summaries);
    iron_lir_shared_change_free(shared);
    iron_lir_shared_change_free(nulls);
    iron_lir_shared_change_free(written);
    iron_lir_shared_change_free(parts);
    iron_lir_shared_change_free(writes);
    iron_lir_shared_change_free(byte_writes);
}

/* ── A hold that yields the lent value (#2088) ────────────────────────────
 * `$match_hold(place, key, value)` with a result: the hold of an interface
 * value lent to an operation. `$lent_pin(slot, value)` with a result: the
 * keep of what a value that holds an interface value owns (#2027). The
 * operation is given the result, which the emitter reads out of the key
 * or the slot. Where the hold is removed, or the key would hold the same
 * bytes as the place (no variant of the interface is kept behind a
 * pointer), the operation is given `value` as before: the uses of the
 * result are put back and the hold yields nothing. */
bool iron_lir_hold_yields(const IronLIR_Func *fn, const IronLIR_Instr *hold) {
    if (!hold || hold->kind != IRON_LIR_CALL || hold->call.func_decl || !hold->type ||
        hold->type->kind == IRON_TYPE_VOID ||
        (hold->call.arg_count != 3 && hold->call.arg_count != 2))
        return false;
    IronLIR_ValueId fptr = hold->call.func_ptr;
    if (fptr == IRON_LIR_VALUE_INVALID || fptr >= (IronLIR_ValueId)arrlen(fn->value_table) ||
        !fn->value_table[fptr] || fn->value_table[fptr]->kind != IRON_LIR_FUNC_REF)
        return false;
    const char *n = fn->value_table[fptr]->func_ref.func_name;
    if (!n) return false;
    /* (`$lent_pin_round(slot, value)`: the keep of the round of a `for`
     * loop, whose result is what the variable reads, #2359.) */
    return hold->call.arg_count == 3 ? strcmp(n, "$match_hold") == 0
                                     : strcmp(n, "$lent_pin") == 0 || strcmp(n, "$lent_pin_round") == 0;
}

IronLIR_ValueId iron_lir_hold_yield_key(const IronLIR_Func *fn, const IronLIR_Instr *hold) {
    if (!iron_lir_hold_yields(fn, hold)) return IRON_LIR_VALUE_INVALID;
    return hold->call.args[hold->call.arg_count == 3 ? 1 : 0];
}

void iron_lir_hold_yield_place(IronLIR_Func *fn, IronLIR_Instr *hold) {
    if (!iron_lir_hold_yields(fn, hold)) return;
    /* The keep of a round is followed by the store of its result into the
     * loop variable (keep_for_round, #2359). The variable holds `value`
     * already, stored before the keep: the second store goes with the
     * result, so a loop whose keep yields nothing is the code it was. */
    if (hold->call.arg_count == 2 && strcmp(call_callee_name(fn, hold), "$lent_pin_round") == 0) {
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii + 1 < blk->instr_count; ii++) {
                if (blk->instrs[ii] != hold) continue;
                IronLIR_Instr *st = blk->instrs[ii + 1];
                /* (Only that store: where the load of the variable was
                 * folded into its uses, the store that follows may be the
                 * one that fills the slot of an operation's keep with the
                 * variable, which has no other, #2876.) */
                bool again = false;
                for (int pj = ii - 1; pj >= 0 && st->kind == IRON_LIR_STORE && !again; pj--) {
                    IronLIR_Instr *before = blk->instrs[pj];
                    again = before->kind == IRON_LIR_STORE && before->store.ptr == st->store.ptr &&
                            before->store.value == hold->call.args[1];
                }
                if (st->kind == IRON_LIR_STORE && st->store.value == hold->id && again) {
                    for (int jj = ii + 1; jj + 1 < blk->instr_count; jj++)
                        blk->instrs[jj] = blk->instrs[jj + 1];
                    blk->instr_count--;
                    arrsetlen(blk->instrs, blk->instr_count);
                }
                bi = fn->block_count;
                break;
            }
        }
    }
    ValueReplEntry *repl = NULL;
    hmput(repl, hold->id, hold->call.args[hold->call.arg_count - 1]);
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++)
            if (blk->instrs[ii] != hold) apply_replacements(blk->instrs[ii], repl);
    }
    hmfree(repl);
    /* A load of a slot the result was stored in answers for the result
     * (ssa_rename_recursive points its entry at the stored value): it
     * answers for itself again, or the type of what it loads would be the
     * type this call no longer has. An arm of a type match that is lent its
     * subject reads the subject through such a load (#2397). */
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in != hold && in->id != IRON_LIR_VALUE_INVALID &&
                in->id < (IronLIR_ValueId)arrlen(fn->value_table) && fn->value_table[in->id] == hold)
                fn->value_table[in->id] = in;
        }
    }
    hold->type = NULL;
    /* The keep of a value is `$lent_pin(slot)` again, and the hold of a
     * place `$match_hold(place, key)`: three operands and no result is the
     * hold of an element of a list of interface values (#2033). */
    arrsetlen(hold->call.args, hold->call.arg_count - 1);
    hold->call.arg_count--;
}

/* ── The keep of a `for` variable for the round (#2136, #2287) ───────────
 * hir_to_lir keeps the element a `for` variable copied from the start of
 * each round to its end (keep_for_round) and marks the instructions of
 * each keep with its number. A round in which nothing may change a place
 * that is not a local of the function cannot replace the element: the
 * question a function asks about the values it was lent
 * (iron_lir_hold_lent_params), asked of the instructions between the start
 * of the keep and its ends. Such a keep is taken out whole, with the slot
 * it used, so the loop is the code it was without it. A keep stays where
 *   - an instruction of the round may change such a place
 *     (iron_lir_instr_changes_shared with the function's own locals left
 *     out), or
 *   - a way through the round reaches a return or runs out without
 *     passing an end, or a block is not found, or
 *   - a value the keep made is used by an instruction that is not part of
 *     it (the variable's own slot is not such a value).
 * Run on the functions as hir_to_lir flattened them, before SSA
 * construction (a function lifted from a lambda is in SSA form by then:
 * a copy its variable reads has become an operand of a phi, and that keep
 * stays), and before the pins and the holds are looked at: what is left
 * of a keep is then looked at by the rules of its own kind. */
/* The calls of a round that replace no element, beside those
 * shared_change.h knows.
 *
 * `out.push(v)` on a list that is a local of the function itself (not a
 * global, not what a `var` parameter refers to, not a variable a closure
 * shares): the runtime appends the value it is given and releases
 * nothing. The buffer it may move is that local's, which lies in no
 * element of another list; when the local is the list of the loop itself,
 * the pin of the loop stops a move. So it replaces no element, whatever
 * the element owns. (shared_change.h counts it as a change because a pin
 * on a lent list asks about moved buffers as well.) */
static bool round_quiet_call(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (in->kind != IRON_LIR_CALL || in->call.func_decl) return false;
    const char *n = call_callee_name(fn, in);
    /* The view an arm of a type match takes of its subject, and its end
     * (#2019, #2192): as for `$match_hold`, the end releases a value only
     * when it was parked, and a value is parked by a release at the held
     * place while the view lasts, which is an instruction of the round or
     * of what it calls, and is the change. The view adds none. */
    if (n && (strcmp(n, "$match_view") == 0 || strcmp(n, "$match_unview") == 0)) return true;
    if (!in->call.self_by_addr || in->call.arg_count != 2) return false;
    size_t len = n ? strlen(n) : 0;
    if (len < 16 || strncmp(n, "Iron_List_", 10) != 0 || strcmp(n + len - 5, "_push") != 0) return false;
    IronLIR_ValueId r = in->call.args[0];
    if (r == IRON_LIR_VALUE_INVALID || r >= (IronLIR_ValueId)arrlen(fn->value_table) ||
        r <= (IronLIR_ValueId)(2 * fn->param_count))
        return false;
    IronLIR_Instr *d = fn->value_table[r];
    /* The receiver is given by address: the slot, or the read of it. */
    if (d && d->kind == IRON_LIR_LOAD) {
        r = d->load.ptr;
        if (r == IRON_LIR_VALUE_INVALID || r >= (IronLIR_ValueId)arrlen(fn->value_table) ||
            r <= (IronLIR_ValueId)(2 * fn->param_count))
            return false;
        d = fn->value_table[r];
    }
    return d && d->kind == IRON_LIR_ALLOCA && !d->alloca.global_name &&
           d->alloca.reference_param == 0 && !d->alloca.is_boxed && d->alloca.alloc_type &&
           d->alloca.alloc_type->kind == IRON_TYPE_ARRAY;
}

/* ── Where the keep of a `for` variable ends ──────────────────────────────
 * keep_for_round keeps the element for the round, and hir_to_lir offers an
 * end of the keep wherever a statement of the round ends or a block of it
 * begins, after the condition of an `if`, and on the way past the body of
 * an `if` without `else` (round_offer_end). The keep is there for what
 * reads the element as the round found it. So it may end where none of
 * that can be read any more before the round is over, and it has to: an
 * element that owns a list is kept by a pin on that list, and a round
 * that reads the variable and then replaces the element (which every mode
 * accepts: the variable is not read again) must not stop at a pin nothing
 * needs.
 *
 * What may read the element as it was, for the keep `id` of a function:
 *   - the slot of the variable and the slot of the index (an element read
 *     where it sits is read through the index), marked by round_at, and
 *     every value the start of the keep reads or makes;
 *   - the result of an instruction that reads one of these, unless it is
 *     a number or a truth value (which hold no pointer) or the value a
 *     declared local was bound to, which the local owns (round_at -1,
 *     round_mark_owned);
 *   - when such an instruction may write: every slot of the function it
 *     may write to (the slot a store names; for a call and the rest every
 *     slot an operand was computed from that can hold a view or a
 *     pointer: a callee copies what it stores), unless the slot is that
 *     of a declared local that owns its value. A global, the caller's variable
 *     and what lies behind a handle are not locals of the round: what is
 *     written there is read by other code, which the keep never covered.
 * One pass over the whole function to a fixed point. It errs to the side
 * of keeping: the binding of a match arm, a narrowed optional, the
 * variable of an inner loop and every temporary read the element.
 *
 * An offered end is good when no instruction that reads one of these is
 * reached from it before the round is over (an end written on a way out
 * of the round, or the start of the next round). No end is good when a
 * slot made before the loop got such a value (a view kept in a variable
 * of the function outlives the round), or when a pointer into the element
 * is written anywhere but straight into a slot (a field behind a handle,
 * a callee that may keep it: code that names no local can read it back):
 * the keep then lasts for the round.
 *
 * Which ends stay: the ways through the round are walked from the start
 * of the keep with the state "kept" or "ended"; a good end reached while
 * kept ends the keep, and an end reached after that goes. Where a way
 * that has ended the keep and one that has not meet before an end, the
 * ends that were used on the first are no longer good, and the walk is
 * done again: in the worst case the keep ends where the round does, as it
 * was written. The block made for the way past an `if` goes again when
 * its end does. */
static bool round_plain_type(const Iron_Type *t) {
    return t && (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL);
}

/* A declared local that owns its value: its slot, or the value it was
 * bound to (hir_to_lir.c, round_mark_owned). */
static bool round_owned(const IronLIR_Instr *d) {
    return d && d->round_keep == 0 && d->round_at == -1;
}

/* The instructions that compute a value and write it nowhere. */
static bool round_writes_nothing(IronLIR_InstrKind k) {
    static const IronLIR_InstrKind quiet[] = {
        IRON_LIR_CONST_INT, IRON_LIR_CONST_FLOAT, IRON_LIR_CONST_BOOL, IRON_LIR_CONST_STRING,
        IRON_LIR_CONST_NULL, IRON_LIR_ADD, IRON_LIR_SUB, IRON_LIR_MUL, IRON_LIR_DIV, IRON_LIR_MOD,
        IRON_LIR_EQ, IRON_LIR_NEQ, IRON_LIR_LT, IRON_LIR_LTE, IRON_LIR_GT, IRON_LIR_GTE,
        IRON_LIR_AND, IRON_LIR_OR, IRON_LIR_SHL, IRON_LIR_SHR, IRON_LIR_BAND, IRON_LIR_BOR,
        IRON_LIR_BXOR, IRON_LIR_NEG, IRON_LIR_NOT, IRON_LIR_BNOT, IRON_LIR_LOAD, IRON_LIR_GET_FIELD,
        IRON_LIR_GET_INDEX, IRON_LIR_CAST, IRON_LIR_IS_NULL, IRON_LIR_IS_NOT_NULL, IRON_LIR_FUNC_REF,
        IRON_LIR_JUMP, IRON_LIR_BRANCH, IRON_LIR_SWITCH, IRON_LIR_RETURN,
        /* a value made of its operands, in memory of its own */
        IRON_LIR_INTERP_STRING, IRON_LIR_CONSTRUCT, IRON_LIR_ARRAY_LIT, IRON_LIR_SLICE,
        IRON_LIR_ADDR_OF, IRON_LIR_PTR_LOAD, IRON_LIR_PTR_OFFSET, IRON_LIR_PTR_DIFF,
        IRON_LIR_MAKE_CLOSURE, IRON_LIR_HEAP_ALLOC, IRON_LIR_RC_ALLOC,
        /* a count */
        IRON_LIR_RC_RETAIN, IRON_LIR_RC_RELEASE, IRON_LIR_WEAK_RC_RETAIN, IRON_LIR_WEAK_RC_RELEASE,
        IRON_LIR_WEAK_RC_DOWNGRADE, IRON_LIR_WEAK_RC_UPGRADE,
    };
    for (size_t i = 0; i < sizeof(quiet) / sizeof(quiet[0]); i++)
        if (quiet[i] == k) return true;
    return false;
}

/* The slots of the function `v` was computed from: marked in `reads` when
 * they can hold a pointer and are not owned by a declared local. With
 * `by_callee` the write is made by code that was given the value: it
 * copies what it stores (a parameter is a value of its own), so only a
 * slot whose type can hold a view or a pointer gets the element as it
 * was from it. Returns whether one was newly marked. */
static bool round_mark_slots(IronLIR_Func *fn, IronLIR_ValueId v, bool by_callee, bool *reads,
                             int *stamp, int gen, IronLIR_ValueId **stack) {
    bool changed = false;
    ptrdiff_t n = arrlen(fn->value_table);
    arrsetlen(*stack, 0);
    arrput(*stack, v);
    while (arrlen(*stack) > 0) {
        IronLIR_ValueId cur = arrpop(*stack);
        if (cur == IRON_LIR_VALUE_INVALID || (ptrdiff_t)cur >= n || stamp[cur] == gen) continue;
        stamp[cur] = gen;
        IronLIR_Instr *d = fn->value_table[cur];
        if (!d) continue;
        if (d->kind == IRON_LIR_ALLOCA) {
            /* A slot of the function itself: what a global or the
             * caller's variable holds is not the round's to keep. */
            if (!reads[cur] && !round_plain_type(d->alloca.alloc_type) && !round_owned(d) &&
                !d->alloca.global_name && d->alloca.reference_param == 0 &&
                (!by_callee || iron_type_may_borrow(d->alloca.alloc_type))) {
                reads[cur] = true;
                changed = true;
            }
            continue;
        }
        /* A handle read out of a slot and given on: what is written
         * through it is written behind the handle, not in the slot. */
        if (by_callee && d->kind == IRON_LIR_LOAD && d->load.ptr != IRON_LIR_VALUE_INVALID &&
            (ptrdiff_t)d->load.ptr < n && fn->value_table[d->load.ptr] &&
            fn->value_table[d->load.ptr]->kind == IRON_LIR_ALLOCA) {
            const Iron_Type *at = fn->value_table[d->load.ptr]->alloca.alloc_type;
            if (at && (at->kind == IRON_TYPE_RC || at->kind == IRON_TYPE_WEAK_RC || at->kind == IRON_TYPE_PTR))
                continue;
        }
        IronLIR_Operands operands = iron_lir_operands(d);
        IronLIR_ValueId op;
        while (iron_lir_next_operand(&operands, &op)) arrput(*stack, op);
    }
    return changed;
}

/* Whether the instruction, one that may write, is given a pointer into
 * the element as it was and may put it where no slot of the function
 * names it: any write but a store straight into a slot, and any call (the
 * receiver a call is given by address is a slot, not a pointer value). */
static bool round_gives_pointer(IronLIR_Func *fn, const IronLIR_Instr *in, const bool *reads) {
    ptrdiff_t n = arrlen(fn->value_table);
    if (in->kind == IRON_LIR_STORE && in->store.ptr != IRON_LIR_VALUE_INVALID &&
        (ptrdiff_t)in->store.ptr < n && fn->value_table[in->store.ptr] &&
        fn->value_table[in->store.ptr]->kind == IRON_LIR_ALLOCA)
        return false;
    IronLIR_Operands operands = iron_lir_operands(in);
    IronLIR_ValueId op;
    while (iron_lir_next_operand(&operands, &op)) {
        if (op == IRON_LIR_VALUE_INVALID || (ptrdiff_t)op >= n || !reads[op]) continue;
        const IronLIR_Instr *d = fn->value_table[op];
        if (!d || d->kind == IRON_LIR_ALLOCA) continue;
        const Iron_Type *t = d->type;
        if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        if (t && t->kind == IRON_TYPE_PTR) return true;
    }
    return false;
}

/* Whether the place `v` was read out of lies in a value of `reads`. A
 * number of the element is a value of its own and no read once it was
 * taken, but the address of one (`val p: *Int = x.n`, `Ptr.of(x.n)`, a
 * `var` argument) is a pointer into what holds it. */
static bool round_place_reads(IronLIR_Func *fn, IronLIR_ValueId v, const bool *reads) {
    ptrdiff_t n = arrlen(fn->value_table);
    for (ptrdiff_t steps = 0; steps < n && v != IRON_LIR_VALUE_INVALID && (ptrdiff_t)v < n; steps++) {
        if (reads[v]) return true;
        const IronLIR_Instr *d = fn->value_table[v];
        if (!d) return false;
        if (d->kind == IRON_LIR_GET_FIELD) v = d->field.object;
        else if (d->kind == IRON_LIR_GET_INDEX) v = d->index.array;
        else if (d->kind == IRON_LIR_CAST) v = d->cast.value;
        else if (d->kind == IRON_LIR_LOAD) v = d->load.ptr;
        else if (d->kind == IRON_LIR_PTR_LOAD) v = d->ptr_load.fp;
        else return false;
    }
    return false;
}

static bool round_instr_reads(IronLIR_Func *fn, const IronLIR_Instr *in, const bool *reads) {
    ptrdiff_t n = arrlen(fn->value_table);
    if (in->kind == IRON_LIR_ADDR_OF && round_place_reads(fn, in->addr_of.target, reads)) return true;
    if (in->kind == IRON_LIR_CALL && in->call.args_by_addr)
        for (int i = 0; i < in->call.arg_count; i++)
            if (in->call.args_by_addr[i] && round_place_reads(fn, in->call.args[i], reads)) return true;
    IronLIR_Operands operands = iron_lir_operands(in);
    IronLIR_ValueId op;
    while (iron_lir_next_operand(&operands, &op))
        if (op != IRON_LIR_VALUE_INVALID && (ptrdiff_t)op < n && reads[op]) return true;
    return false;
}

static void round_successors(const IronLIR_Instr *in, IronLIR_BlockId **succ) {
    arrsetlen(*succ, 0);
    if (in->kind == IRON_LIR_JUMP) {
        arrput(*succ, in->jump.target);
    } else if (in->kind == IRON_LIR_BRANCH) {
        arrput(*succ, in->branch.then_block);
        arrput(*succ, in->branch.else_block);
    } else if (in->kind == IRON_LIR_SWITCH) {
        arrput(*succ, in->sw.default_block);
        for (int k = 0; k < in->sw.case_count; k++) arrput(*succ, in->sw.case_blocks[k]);
    }
}

/* An offered end of a keep: its group, where its first instruction is,
 * whether it is good, and the states it is reached in. */
typedef struct {
    int group;
    IronLIR_Block *blk;
    int at;
    bool good;
    int state;
} RoundOffer;

/* The slots of the variable and the index of the round the keep `id` is
 * of, or NULL. */
static const IronLIR_RoundNames *round_names_of(const IronLIR_Func *fn, int id) {
    for (ptrdiff_t i = arrlen(fn->round_names) - 1; i >= 0; i--)
        if (fn->round_names[i].keep == id) return &fn->round_names[i];
    return NULL;
}

/* Whether `in` ends another keep of the same round: the guard of the
 * round and its share of the copy of the loop go by one variable and one
 * index, and neither reads the element for the program. Nor does the end
 * of the hold itself (`$round_unhold`), which releases what was replaced
 * and stays where the round ends. */
static bool round_ends_sibling(const IronLIR_Func *fn, const IronLIR_RoundNames *names, const IronLIR_Instr *in) {
    if (names->hold != IRON_LIR_VALUE_INVALID && in->round_at == IRON_LIR_ROUND_STAYS && in->kind == IRON_LIR_CALL &&
        in->call.arg_count == 1 && in->call.args[0] == names->hold)
        return true;
    if (in->round_keep >= 0 || in->round_keep == -names->keep) return false;
    const IronLIR_RoundNames *other = round_names_of(fn, -in->round_keep);
    return other && other->var == names->var;
}

/* What an instruction is for the ways through the round of a keep. */
typedef enum { ROUND_STEP_NONE, ROUND_STEP_READ, ROUND_STEP_OVER } RoundStep;
static RoundStep round_step(IronLIR_Func *fn, const IronLIR_RoundNames *names, const IronLIR_Instr *in,
                            const bool *reads) {
    if (in->round_keep == -names->keep)
        return in->round_at < 0 ? ROUND_STEP_NONE   /* another offered end */
                                : ROUND_STEP_OVER;  /* a way out of the round */
    if (in->round_keep == names->keep && in->kind != IRON_LIR_ALLOCA) return ROUND_STEP_OVER; /* the next round */
    if (round_instr_reads(fn, in, reads) && !round_ends_sibling(fn, names, in)) return ROUND_STEP_READ;
    return in->kind == IRON_LIR_RETURN ? ROUND_STEP_OVER : ROUND_STEP_NONE;
}

/* Marks the offers of a keep from which no instruction that reads the
 * element as it was is reached before the round is over. `live` of a
 * block: one is reached from where it begins. */
static void round_good_offers(IronLIR_Func *fn, const IronLIR_RoundNames *names, const bool *reads,
                              RoundOffer *offers) {
    struct { IronLIR_BlockId key; int value; } *index = NULL;
    enum { PASSES = 2 };
    int *live = (int *)malloc((size_t)(fn->block_count + 1) * sizeof(int));
    if (!live) iron_oom_abort("lir_optimize.c:round_good_offers");
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        hmput(index, blk->id, bi);
        live[bi] = PASSES;
        for (int ii = 0; ii < blk->instr_count && live[bi] == PASSES; ii++) {
            RoundStep step = round_step(fn, names, blk->instrs[ii], reads);
            if (step != ROUND_STEP_NONE) live[bi] = step == ROUND_STEP_READ;
        }
    }
    IronLIR_BlockId *succ = NULL;
    for (bool changed = true; changed;) {
        changed = false;
        for (int bi = fn->block_count - 1; bi >= 0; bi--) {
            IronLIR_Block *blk = fn->blocks[bi];
            if (live[bi] != PASSES || blk->instr_count == 0) continue;
            round_successors(blk->instrs[blk->instr_count - 1], &succ);
            for (ptrdiff_t k = 0; k < arrlen(succ); k++) {
                ptrdiff_t si = hmgeti(index, succ[k]);
                if (si >= 0 && live[index[si].value] != 1) continue;
                live[bi] = 1;
                changed = true;
                break;
            }
        }
    }
    for (ptrdiff_t oi = 0; oi < arrlen(offers); oi++) {
        IronLIR_Block *blk = offers[oi].blk;
        RoundStep step = ROUND_STEP_NONE;
        for (int ii = offers[oi].at + 1; ii < blk->instr_count && step == ROUND_STEP_NONE; ii++)
            step = round_step(fn, names, blk->instrs[ii], reads);
        offers[oi].good = step == ROUND_STEP_OVER;
        if (step != ROUND_STEP_NONE) continue;
        offers[oi].good = true;
        round_successors(blk->instrs[blk->instr_count - 1], &succ);
        for (ptrdiff_t k = 0; k < arrlen(succ); k++) {
            ptrdiff_t si = hmgeti(index, succ[k]);
            if (si < 0 || live[index[si].value] == 1) offers[oi].good = false;
        }
    }
    arrfree(succ);
    hmfree(index);
    free(live);
}

/* Whether the instruction `target` is reached from the one after `at` in
 * `blk` before the round of the keep `id` is over. */
static bool round_reached(IronLIR_Func *fn, int id, IronLIR_Block *blk, int at,
                          const IronLIR_Instr *target) {
    bool reached = false;
    struct { IronLIR_BlockId key; bool value; } *seen = NULL;
    struct { IronLIR_Block *blk; int from; } *work = NULL, item = { blk, at + 1 };
    IronLIR_BlockId *succ = NULL;
    arrput(work, item);
    while (arrlen(work) > 0 && !reached) {
        item = arrpop(work);
        for (int ii = item.from; ii < item.blk->instr_count && !reached; ii++) {
            IronLIR_Instr *in = item.blk->instrs[ii];
            if (in == target) {
                reached = true;
                break;
            }
            if (in->round_keep == -id) {
                if (in->round_at < 0) continue; /* another offered end */
                break;                          /* a way out of the round */
            }
            if (in->round_keep == id && in->kind != IRON_LIR_ALLOCA) break; /* the next round */
            if (in->kind == IRON_LIR_RETURN) break;
            if (in->kind != IRON_LIR_JUMP && in->kind != IRON_LIR_BRANCH && in->kind != IRON_LIR_SWITCH)
                continue;
            round_successors(in, &succ);
            for (ptrdiff_t k = 0; k < arrlen(succ); k++) {
                if (hmgeti(seen, succ[k]) >= 0) continue;
                hmput(seen, succ[k], true);
                IronLIR_Block *nb = find_block(fn, succ[k]);
                if (!nb) { reached = true; break; }
                item.blk = nb;
                item.from = 0;
                arrput(work, item);
            }
            break;
        }
    }
    arrfree(succ);
    arrfree(work);
    hmfree(seen);
    return reached;
}

enum { ROUND_KEPT = 1, ROUND_ENDED = 2 };
typedef struct { int key; int value; } RoundGroupEntry;
typedef struct { const IronLIR_Instr *key; int value; } RoundExitEntry;

/* Walks the ways through the round of the keep `id` from the instruction
 * after `at` in `start`, with the offers as they stand. Sets the state
 * each offer and each end on a way out is reached in (`exits`: by
 * instruction). Returns the first instruction, of an offer that is good
 * or of a way out, that is reached both kept and ended; NULL when there
 * is none. */
static const IronLIR_Instr *round_walk(IronLIR_Func *fn, int id, IronLIR_Block *start, int at,
                                       RoundOffer *offers, RoundGroupEntry *by_group,
                                       RoundExitEntry **exits) {
    struct { IronLIR_BlockId key; int value; } *in_state = NULL;
    IronLIR_BlockId *work = NULL, *succ = NULL;
    const IronLIR_Instr *clash = NULL;
    for (ptrdiff_t i = 0; i < arrlen(offers); i++) offers[i].state = 0;
    hmfree(*exits);
    /* The start block is entered in the middle the first time. */
    for (int pass = 0; pass == 0 || arrlen(work) > 0; pass++) {
        IronLIR_Block *blk = start;
        int from = at + 1, state = ROUND_KEPT;
        if (pass > 0) {
            IronLIR_BlockId bid = arrpop(work);
            blk = find_block(fn, bid);
            if (!blk) continue;
            from = 0;
            state = hmget(in_state, bid);
        }
        int last_group = 0;
        for (int ii = from; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->round_keep == -id && in->round_at < 0) {
                if (-in->round_at == last_group) continue;
                last_group = -in->round_at;
                ptrdiff_t gi = hmgeti(by_group, last_group);
                if (gi < 0) continue;
                RoundOffer *o = &offers[by_group[gi].value];
                o->state |= state;
                if (o->good) state = ROUND_ENDED;
                continue;
            }
            last_group = 0;
            if (in->round_keep == -id) {
                /* A way out of the round: every instruction of its end.
                 * (Not the end of the whole loop that follows the end of
                 * a share of its copy.) */
                for (int jj = ii; jj < blk->instr_count && blk->instrs[jj]->round_keep == -id &&
                                  blk->instrs[jj]->round_at > 0 &&
                                  blk->instrs[jj]->round_aux == in->round_aux; jj++) {
                    ptrdiff_t ei = hmgeti(*exits, blk->instrs[jj]);
                    hmput(*exits, blk->instrs[jj], (ei >= 0 ? (*exits)[ei].value : 0) | state);
                }
                break;
            }
            if (in->round_keep == id && in->kind != IRON_LIR_ALLOCA) break; /* the next round */
            if (in->kind == IRON_LIR_RETURN) break;
            if (in->kind != IRON_LIR_JUMP && in->kind != IRON_LIR_BRANCH && in->kind != IRON_LIR_SWITCH)
                continue;
            round_successors(in, &succ);
            for (ptrdiff_t k = 0; k < arrlen(succ); k++) {
                ptrdiff_t si = hmgeti(in_state, succ[k]);
                int old = si >= 0 ? in_state[si].value : 0;
                if ((old | state) == old) continue;
                hmput(in_state, succ[k], old | state);
                arrput(work, succ[k]);
            }
            break;
        }
    }
    for (ptrdiff_t i = 0; i < arrlen(offers) && !clash; i++)
        if (offers[i].good && offers[i].state == (ROUND_KEPT | ROUND_ENDED))
            clash = offers[i].blk->instrs[offers[i].at];
    for (ptrdiff_t i = 0; i < hmlen(*exits) && !clash; i++)
        if ((*exits)[i].value == (ROUND_KEPT | ROUND_ENDED)) clash = (*exits)[i].key;
    arrfree(work);
    arrfree(succ);
    hmfree(in_state);
    return clash;
}

/* The block of a way past an `if` whose end went (it was not chosen, or the
 * whole keep was taken out): the branch goes straight on again. */
static void round_drop_empty_edges(IronLIR_Func *fn) {
    int kept_blocks = 0;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        if (blk->label && strcmp(blk->label, "round_else") == 0 && blk->instr_count == 1 &&
            blk->instrs[0]->kind == IRON_LIR_JUMP) {
            IronLIR_BlockId to = blk->instrs[0]->jump.target;
            for (int bj = 0; bj < fn->block_count; bj++) {
                IronLIR_Block *from = fn->blocks[bj];
                if (from == blk || from->instr_count == 0) continue;
                IronLIR_Instr *term = from->instrs[from->instr_count - 1];
                if (term->kind == IRON_LIR_BRANCH && term->branch.else_block == blk->id)
                    term->branch.else_block = to;
            }
            arrfree(blk->instrs);
            blk->instrs = NULL;
            blk->instr_count = 0;
            continue;
        }
        fn->blocks[kept_blocks++] = blk;
    }
    if (kept_blocks != fn->block_count) {
        arrsetlen(fn->blocks, kept_blocks);
        fn->block_count = kept_blocks;
    }
}

/* Whether `in` is the hold of a place read through a bounded vector that
 * may no longer have the element (index.gone). */
static bool hold_may_be_gone(IronLIR_Func *fn, IronLIR_Instr *in) {
    const char *name = in->kind == IRON_LIR_CALL && in->call.arg_count >= 2 ? call_callee_name(fn, in) : NULL;
    if (!name || strcmp(name, "$match_hold") != 0) return false;
    IronLIR_ValueId v = in->call.args[0];
    for (int guard = 0; guard < 64 && v != IRON_LIR_VALUE_INVALID && (ptrdiff_t)v < arrlen(fn->value_table); guard++) {
        IronLIR_Instr *d = fn->value_table[v];
        if (d && d->kind == IRON_LIR_GET_FIELD) v = d->field.object;
        else if (d && d->kind == IRON_LIR_GET_INDEX && d->index.gone) return true;
        else if (d && d->kind == IRON_LIR_GET_INDEX) v = d->index.array;
        else return false;
    }
    return false;
}

static int round_id_newest_first(const void *a, const void *b) {
    int x = *(const int *)a, y = *(const int *)b;
    return (x < y) - (x > y);
}

/* The hold of an interface value (`$round_hold`) was numbered as a keep so
 * that its ends could be settled. It is taken out by a rule of its own
 * (iron_lir_prune_round_holds), not by that of the keeps. */
static void round_holds_unnumbered(IronLIR_Func *fn) {
    struct { int key; bool value; } *holds = NULL;
    for (int bi = 0; bi < fn->block_count; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            if (in->round_keep > 0 && in->kind == IRON_LIR_CALL && !in->call.func_decl) {
                const char *n = call_callee_name(fn, in);
                if (n && strcmp(n, "$round_hold") == 0) hmput(holds, in->round_keep, true);
            }
        }
    if (!holds) return;
    for (int bi = 0; bi < fn->block_count; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            if (in->round_keep == 0 || hmgeti(holds, in->round_keep < 0 ? -in->round_keep : in->round_keep) < 0)
                continue;
            in->round_keep = 0;
            in->round_at = 0;
        }
    hmfree(holds);
}

static void round_ends_settle(IronLIR_Module *module) {
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;
        /* The keeps that have offered ends. */
        struct { int key; bool value; } *keeps = NULL;
        for (int bi = 0; bi < fn->block_count; bi++)
            for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                if (in->round_keep < 0 && in->round_at < 0) hmput(keeps, -in->round_keep, true);
            }
        if (hmlen(keeps) == 0) {
            hmfree(keeps);
            continue;
        }
        ptrdiff_t nvals = arrlen(fn->value_table);
        bool *reads = (bool *)malloc((size_t)(nvals + 1) * sizeof(bool));
        bool *named = (bool *)malloc((size_t)(nvals + 1) * sizeof(bool));
        int *stamp = (int *)calloc((size_t)(nvals + 1), sizeof(int));
        if (!reads || !named || !stamp) iron_oom_abort("lir_optimize.c:iron_lir_settle_round_ends");
        IronLIR_ValueId *stack = NULL;
        int gen = 0;
        /* The instructions that go. */
        struct { const IronLIR_Instr *key; bool value; } *gone = NULL;
        /* The keeps of an inner round first (they were made later): its
         * ends read what it kept, which may be a part of what the outer
         * one keeps, and those that are not used are no reads. */
        int *ids = NULL;
        for (ptrdiff_t ki = 0; ki < hmlen(keeps); ki++) arrput(ids, keeps[ki].key);
        qsort(ids, (size_t)arrlen(ids), sizeof(*ids), round_id_newest_first);
        for (ptrdiff_t ki = 0; ki < arrlen(ids); ki++) {
            int id = ids[ki];
            IronLIR_RoundNames none = { id, IRON_LIR_VALUE_INVALID, IRON_LIR_VALUE_INVALID,
                                        IRON_LIR_VALUE_INVALID };
            const IronLIR_RoundNames *names = round_names_of(fn, id);
            if (!names) names = &none;
            /* The share of a round in the copy its loop owns
             * (`$loop_unpin_at`): the round starts where it reads its
             * element out of the copy (round_aux), not where the loop
             * took the copy. */
            bool share = false;
            for (int bi = 0; bi < fn->block_count && !share; bi++)
                for (int ii = 0; ii < fn->blocks[bi]->instr_count && !share; ii++)
                    share = fn->blocks[bi]->instrs[ii]->round_keep == id &&
                            fn->blocks[bi]->instrs[ii]->round_aux;
            memset(reads, 0, (size_t)(nvals + 1) * sizeof(bool));
            memset(named, 0, (size_t)(nvals + 1) * sizeof(bool));
            int slots = 0; /* the slot of the variable and the slot of the index */
            IronLIR_ValueId first_named = IRON_LIR_VALUE_INVALID;
            /* The start of the keep: one run of one block. */
            IronLIR_Block *start = NULL;
            int start_at = -1;
            bool one_run = true;
            RoundOffer *offers = NULL;
            RoundGroupEntry *by_group = NULL;
            for (int bi = 0; bi < fn->block_count; bi++)
                for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                    IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                    if (in->kind == IRON_LIR_ALLOCA) {
                        bool name = in->id == names->var || in->id == names->at;
                        if ((name || in->round_keep == id) &&
                            in->id != IRON_LIR_VALUE_INVALID && (ptrdiff_t)in->id < nvals) {
                            reads[in->id] = true;
                            named[in->id] = name;
                            if (name) {
                                slots++;
                                if (first_named == IRON_LIR_VALUE_INVALID || in->id < first_named)
                                    first_named = in->id;
                            }
                        }
                        continue;
                    }
                    if (in->round_keep == -id && in->round_at < 0) {
                        if (hmgeti(by_group, -in->round_at) < 0) {
                            RoundOffer o = { -in->round_at, fn->blocks[bi], ii, false, 0 };
                            hmput(by_group, o.group, (int)arrlen(offers));
                            arrput(offers, o);
                        }
                        continue;
                    }
                    if (in->round_keep != id || (share && !in->round_aux)) continue;
                    if (start && (start != fn->blocks[bi] || start_at != ii - 1)) one_run = false;
                    start = fn->blocks[bi];
                    start_at = ii;
                    if (in->id != IRON_LIR_VALUE_INVALID && (ptrdiff_t)in->id < nvals) reads[in->id] = true;
                    IronLIR_Operands operands = iron_lir_operands(in);
                    IronLIR_ValueId op;
                    while (iron_lir_next_operand(&operands, &op))
                        if (op != IRON_LIR_VALUE_INVALID && (ptrdiff_t)op < nvals) {
                            IronLIR_Instr *d = fn->value_table[op];
                            /* not the functions the keep calls */
                            if (d && d->kind != IRON_LIR_FUNC_REF) reads[op] = true;
                        }
                }
            /* Without both slots (a function already in SSA form) the
             * reads of the variable cannot all be named, and without one
             * start the ways through the round cannot be walked: the keep
             * lasts for the round. */
            bool settle = slots == 2 && start && one_run;
            bool escapes = false;
            for (bool changed = settle; changed;) {
                changed = false;
                for (int bi = 0; bi < fn->block_count; bi++)
                    for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                        IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                        if (in->kind == IRON_LIR_ALLOCA || !round_instr_reads(fn, in, reads) ||
                            round_ends_sibling(fn, names, in)) continue;
                        if (in->id != IRON_LIR_VALUE_INVALID && (ptrdiff_t)in->id < nvals && !reads[in->id] &&
                            !round_owned(in) &&
                            (!round_plain_type(in->type) ||
                             (in->kind == IRON_LIR_LOAD && in->load.ptr != IRON_LIR_VALUE_INVALID &&
                              (ptrdiff_t)in->load.ptr < nvals && named[in->load.ptr]))) {
                            reads[in->id] = true;
                            changed = true;
                        }
                        /* A task that was given the element as it was
                         * (a borrowed capture is the address of the
                         * variable, #2388) reads it until it is awaited,
                         * which no operand of a later instruction shows:
                         * the keep lasts for the round. It ended after
                         * the last read the function itself made, and
                         * the task read a lock the round had let go. */
                        if (in->kind == IRON_LIR_SPAWN) escapes = true;
                        /* What it may write the value to. */
                        if (round_writes_nothing(in->kind)) continue;
                        /* The glue of the keep itself (`$lent_pin_round`,
                         * `$parts_hold`, `$round_guard`) is given the list
                         * or the view the loop reads and writes to no slot
                         * of the program: a view bound to a `var` before
                         * the loop was taken for a slot that got a pointer
                         * into the element, and the keep of every round
                         * over it lasted to the end of the round (#2759,
                         * a line of #2659). */
                        if (in->kind == IRON_LIR_CALL && in->round_keep == id) continue;
                        /* The hold of a place that is the variable's own
                         * part where the list no longer has it (#2361):
                         * what the part owns is pinned from the key until
                         * the hold ends, so the end of the hold reads it.
                         * The round ended first, and released the parked
                         * value under that pin. */
                        if (hold_may_be_gone(fn, in) && !reads[in->call.args[1]]) {
                            reads[in->call.args[1]] = true;
                            changed = true;
                        }
                        /* The pin of a map held for an operation yields a
                         * pointer (`__hash.pin`), and its end is given it:
                         * neither stores it where the program reads. The
                         * keep of a round that lent the variable's map to a
                         * call lasted to the end of the round, and a change
                         * of the map after the last read stopped (#3007). */
                        if (hash_pin_call(fn, in, "__hash.pin") ||
                            hash_pin_call(fn, in, "iron_list_iter_unpin") ||
                            elem_hold_call(fn, in) || hash_pin_call(fn, in, "$hold_elem_end")) continue;
                        /* A pointer into the element written anywhere but
                         * straight into a slot (a field behind a handle, a
                         * callee that may keep it) can be read back by
                         * code that names no local: the keep lasts for the
                         * round. */
                        if (round_gives_pointer(fn, in, reads)) escapes = true;
                        if (in->kind == IRON_LIR_STORE) {
                            if (round_mark_slots(fn, in->store.ptr, false, reads, stamp, ++gen, &stack))
                                changed = true;
                            continue;
                        }
                        IronLIR_Operands operands = iron_lir_operands(in);
                        IronLIR_ValueId op;
                        while (iron_lir_next_operand(&operands, &op))
                            if (round_mark_slots(fn, op, in->kind == IRON_LIR_CALL, reads, stamp, ++gen,
                                                 &stack))
                                changed = true;
                    }
            }
            if (escapes) settle = false;
            /* A slot made before the loop that got such a value is read
             * after the round. */
            for (IronLIR_ValueId v = 1; settle && v < first_named && (ptrdiff_t)v < nvals; v++) {
                IronLIR_Instr *d = fn->value_table[v];
                if (d && d->kind == IRON_LIR_ALLOCA && reads[v] && d->round_keep != id) settle = false;
            }
            if (settle) round_good_offers(fn, names, reads, offers);
            RoundExitEntry *exits = NULL;
            while (settle) {
                const IronLIR_Instr *clash = round_walk(fn, id, start, start_at, offers, by_group, &exits);
                if (!clash) break;
                /* An end in a loop of the body that is on its own way: the
                 * next turn of the loop meets it again. */
                bool dropped = false;
                for (ptrdiff_t oi = 0; oi < arrlen(offers) && !dropped; oi++) {
                    if (!offers[oi].good || offers[oi].blk->instrs[offers[oi].at] != clash ||
                        !round_reached(fn, id, offers[oi].blk, offers[oi].at, clash))
                        continue;
                    offers[oi].good = false;
                    dropped = true;
                }
                if (dropped) continue;
                /* The ends used on a way to it are no longer good. */
                for (ptrdiff_t oi = 0; oi < arrlen(offers); oi++) {
                    if (!offers[oi].good || !(offers[oi].state & ROUND_KEPT)) continue;
                    if (offers[oi].blk->instrs[offers[oi].at] == clash ||
                        !round_reached(fn, id, offers[oi].blk, offers[oi].at, clash))
                        continue;
                    offers[oi].good = false;
                    dropped = true;
                }
                if (!dropped) settle = false;
            }
            for (int bi = 0; bi < fn->block_count; bi++)
                for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                    IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                    if (in->round_keep != -id || in->round_at == 0) continue;
                    if (in->round_at < 0) {
                        ptrdiff_t gi = hmgeti(by_group, -in->round_at);
                        RoundOffer *o = gi >= 0 ? &offers[by_group[gi].value] : NULL;
                        if (!settle || !o || !o->good || o->state != ROUND_KEPT) hmput(gone, in, true);
                    } else if (settle && in->round_at != IRON_LIR_ROUND_STAYS) {
                        ptrdiff_t ei = hmgeti(exits, in);
                        if (ei >= 0 && exits[ei].value == ROUND_ENDED) hmput(gone, in, true);
                    }
                }
            hmfree(exits);
            hmfree(by_group);
            arrfree(offers);
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                int n = 0;
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    IronLIR_Instr *in = blk->instrs[ii];
                    if (in->round_keep < 0 && hmgeti(gone, in) >= 0) continue;
                    blk->instrs[n++] = in;
                }
                if (n != blk->instr_count) {
                    arrsetlen(blk->instrs, n);
                    blk->instr_count = n;
                }
            }
            hmfree(gone);
            gone = NULL;
        }
        round_drop_empty_edges(fn);
        arrfree(ids);
        hmfree(keeps);
        arrfree(stack);
        free(reads);
        free(named);
        free(stamp);
    }
}

void iron_lir_settle_round_ends(IronLIR_Module *module) {
    if (!module) return;
    round_ends_settle(module);
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        round_holds_unnumbered(fn);
        arrfree(fn->round_names);
        fn->round_names = NULL;
    }
}

/* A call of a function value that this function made right here (the
 * call a list stage is lowered to, #2266, given a lambda written at the
 * stage; `val f = func(...) { ... }` and `f(x)`) runs the body of that
 * lambda and nothing else: it changes what that body changes, as a call
 * of the lambda by name would (prune_iter_pins asks the same). What the
 * body does to a variable it shares with this function counts in its own
 * entry, as a store to a place that is not its own. */
static bool round_made_function_changes_nothing(IronLIR_Module *module, IronLIR_Func *fn,
                                                IronLIR_Instr *in, IronLIR_SharedChangeEntry *shared) {
    if (in->kind != IRON_LIR_CALL || in->call.func_decl) return false;
    IronLIR_ValueId fp = in->call.func_ptr;
    IronLIR_Instr *fd = fp != IRON_LIR_VALUE_INVALID && fp < (IronLIR_ValueId)arrlen(fn->value_table)
                        ? fn->value_table[fp] : NULL;
    if (!fd || fd->kind != IRON_LIR_MAKE_CLOSURE || !fd->make_closure.lifted_func_name) return false;
    IronLIR_Func *cf = gencheck_find_func(module, fd->make_closure.lifted_func_name);
    if (!cf || cf->is_extern || cf->block_count == 0) return false;
    return !iron_lir_shared_change_lookup(shared, fd->make_closure.lifted_func_name);
}

/* `$loop_guard_skip(span, index[, key])`, which a round of a loop over an
 * array of fixed size or a bounded vector starts with (hir_to_lir.c,
 * loop_guard_round, #2398). It names the slot of the guard of the loop
 * and that of the guard of the round without being a part of either. */
static bool loop_guard_skip(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (in->kind != IRON_LIR_CALL || in->call.func_decl || in->call.arg_count < 2) return false;
    const char *n = call_callee_name(fn, in);
    return n && (strcmp(n, "$loop_guard_skip") == 0 || strcmp(n, "$loop_guard_track_next") == 0);
}

/* What names the element of a round for its keep, in the last operand, and
 * goes with the keep (#3105): `$loop_guard_track_at(view, index, variable,
 * round)` of a loop over a view or a growable list (#3106), and `$loop_guard_track_var(array, round)`
 * of a view made of an array in the variable, or of the variable itself when
 * it is captured, with the read of an interface element before the round
 * (#3107). */
static bool loop_track_names(IronLIR_Func *fn, IronLIR_Instr *in, bool views_only) {
    if (in->kind != IRON_LIR_CALL || in->call.func_decl || in->call.arg_count < 2) return false;
    const char *n = call_callee_name(fn, in);
    return n && (strcmp(n, "$loop_guard_track_var") == 0 ||
                 (!views_only && strcmp(n, "$loop_guard_track_at") == 0));
}

/* A call that reads where the element of a round is, the slot in its third
 * operand, without being a part of that keep (hir_to_lir.c,
 * loop_track_start, #3042): `$lent_guard(place, key, round)` of a call that
 * is lent the variable, and `$loop_guard_track(array, span, round)` of a
 * loop over an array in it. Without the keep the operand goes. */
static bool loop_track_read(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (in->kind != IRON_LIR_CALL || in->call.func_decl || in->call.arg_count != 3) return false;
    const char *n = call_callee_name(fn, in);
    return n && (strcmp(n, "$lent_guard") == 0 || strcmp(n, "$loop_guard_track") == 0);
}

/* The keeps `$loop_guard_track` and `$loop_guard_track_take` start, by
 * their number, with the slot each made: which of them are read by a call
 * that is lent a variable, through any number of loops. The rest go into
 * `dead` (stb_ds, by the number of the keep, and by its negative). */
typedef struct { int key; bool value; } RoundDeadEntry;
typedef struct { int key; IronLIR_ValueId value; } LoopTrackEntry;
static void loop_tracks_unread(IronLIR_Func *fn, LoopTrackEntry *tracks, RoundDeadEntry **dead) {
    struct { IronLIR_ValueId key; bool value; } *read = NULL;
    for (bool changed = true; changed;) {
        changed = false;
        for (int bi = 0; bi < fn->block_count; bi++)
            for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                IronLIR_ValueId of = IRON_LIR_VALUE_INVALID;
                if (loop_track_read(fn, in)) {
                    /* (of a loop that is itself read, for one in the variable) */
                    if (strcmp(call_callee_name(fn, in), "$lent_guard") == 0 ||
                        hmgeti(read, in->call.args[1]) >= 0)
                        of = in->call.args[2];
                } else if (loop_track_names(fn, in, true)) {
                    /* (which loop reads the view is not known here) */
                    of = in->call.args[in->call.arg_count - 1];
                } else if (loop_guard_skip(fn, in) && in->call.arg_count == 3 &&
                           hmgeti(read, in->call.args[2]) >= 0) {
                    of = in->call.args[0];
                }
                if (of == IRON_LIR_VALUE_INVALID || hmgeti(read, of) >= 0) continue;
                /* (not through a round whose keep goes) */
                bool goes = false;
                for (ptrdiff_t t = 0; t < hmlen(tracks); t++)
                    if (tracks[t].value == of && hmgeti(*dead, tracks[t].key) >= 0) goes = true;
                if (goes) continue;
                hmput(read, of, true);
                changed = true;
            }
    }
    for (ptrdiff_t t = 0; t < hmlen(tracks); t++) {
        if (hmgeti(read, tracks[t].value) >= 0) continue;
        hmput(*dead, tracks[t].key, true);
        hmput(*dead, -tracks[t].key, true);
    }
    hmfree(read);
}

/* `$loop_guard(array, span, held)`, the guard of such a loop that names
 * the slot of the loop's copy, whose keep is another (hir_to_lir.c,
 * loop_guard_start): the guard does not keep the copy. */
static bool loop_guard_held(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (in->kind != IRON_LIR_CALL || in->call.func_decl || in->call.arg_count != 3) return false;
    const char *n = call_callee_name(fn, in);
    return n && strcmp(n, "$loop_guard") == 0;
}

/* Whether the keep `id` of a round keeps an interface value: the type of
 * a slot one of its instructions makes or is given. */
static bool round_keep_holds_iface(IronLIR_Func *fn, int id) {
    for (int bi = 0; bi < fn->block_count; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            if (in->round_keep != id) continue;
            if (iron_lir_type_holds_iface(in->kind == IRON_LIR_ALLOCA ? in->alloca.alloc_type : in->type, 0))
                return true;
            IronLIR_Operands operands = iron_lir_operands(in);
            IronLIR_ValueId op;
            while (iron_lir_next_operand(&operands, &op)) {
                IronLIR_Instr *d = op != IRON_LIR_VALUE_INVALID && op < (IronLIR_ValueId)arrlen(fn->value_table)
                                   ? fn->value_table[op] : NULL;
                if (d && iron_lir_type_holds_iface(d->kind == IRON_LIR_ALLOCA ? d->alloca.alloc_type : d->type, 0))
                    return true;
            }
        }
    return false;
}

/* Whether the keep of a handle that starts at instruction `at` of `blk`
 * (IronLIR_Instr.view_handle, #2982) is needed: something on a way from
 * there to an end of the keep may change a place. The question is asked
 * with the locals of the function counted as places: the handle may have
 * been read out of one, and a later operand may take it from there. A way
 * on which the keep does not end is no way to take it out by. */
static bool view_handle_needed(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Block *blk, int at,
                               IronLIR_SharedChangeEntry *shared) {
    int id = blk->instrs[at]->view_handle;
    bool needed = false;
    struct { IronLIR_BlockId key; bool value; } *seen = NULL;
    struct ViewHandleWork { IronLIR_Block *blk; int from; } *work = NULL, item = { blk, at + 1 };
    IronLIR_BlockId *succ = NULL;
    arrput(work, item);
    while (arrlen(work) > 0 && !needed) {
        item = arrpop(work);
        bool left = false;      /* the keep ends in the block, or the block goes on to others */
        for (int ii = item.from; ii < item.blk->instr_count && !needed && !left; ii++) {
            IronLIR_Instr *in = item.blk->instrs[ii];
            if (in->view_handle == -id) { left = true; break; }
            if (in->view_handle == id || in->kind == IRON_LIR_RETURN) { needed = true; break; }
            if (in->kind != IRON_LIR_JUMP && in->kind != IRON_LIR_BRANCH && in->kind != IRON_LIR_SWITCH) {
                needed = !round_quiet_call(fn, in) &&
                         !round_made_function_changes_nothing(module, fn, in, shared) &&
                         iron_lir_instr_changes_shared(module, fn, in, shared, false);
                continue;
            }
            round_successors(in, &succ);
            for (ptrdiff_t k = 0; k < arrlen(succ); k++) {
                if (hmgeti(seen, succ[k]) >= 0) continue;
                hmput(seen, succ[k], true);
                struct ViewHandleWork next = { find_block(fn, succ[k]), 0 };
                if (!next.blk) { needed = true; break; }
                arrput(work, next);
            }
            left = true;
        }
        if (!left) needed = true;
    }
    arrfree(succ);
    arrfree(work);
    hmfree(seen);
    return needed;
}

void iron_lir_prune_view_handles(IronLIR_Module *module) {
    if (!module) return;
    IronLIR_SharedChangeEntry *shared = NULL;
    bool computed = false;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;
        struct { int key; bool value; } *dead = NULL;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                int id = blk->instrs[ii]->view_handle;
                if (id <= 0) continue;
                if (!computed) {
                    shared = iron_lir_shared_change_compute(module);
                    computed = true;
                }
                if (!view_handle_needed(module, fn, blk, ii, shared)) hmput(dead, id, true);
            }
        }
        if (hmlen(dead) == 0) continue;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            int n = 0;
            for (int ii = 0; ii < blk->instr_count; ii++) {
                int id = blk->instrs[ii]->view_handle;
                if (id != 0 && hmgeti(dead, id < 0 ? -id : id) >= 0) continue;
                blk->instrs[n++] = blk->instrs[ii];
            }
            if (n != blk->instr_count) {
                arrsetlen(blk->instrs, n);
                blk->instr_count = n;
            }
        }
        hmfree(dead);
    }
    iron_lir_shared_change_free(shared);
}

void iron_lir_prune_round_keeps(IronLIR_Module *module) {
    if (!module) return;
    IronLIR_SharedChangeEntry *shared = NULL;
    IronLIR_SharedChangeEntry *written = NULL;
    IronLIR_SharedChangeEntry *writes = NULL;
    bool computed = false;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;
        /* The last instruction of the start of each keep. */
        typedef struct { IronLIR_Block *blk; int at; } RoundStart;
        struct { int key; RoundStart value; } *starts = NULL;
        LoopTrackEntry *tracks = NULL;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->round_keep <= 0 || in->kind == IRON_LIR_ALLOCA || in->round_aux) continue;
                ptrdiff_t si = hmgeti(starts, in->round_keep);
                /* The start is one run of one block. */
                if (si >= 0 && (starts[si].value.blk != blk || starts[si].value.at != ii - 1)) {
                    starts[si].value.blk = NULL;
                    continue;
                }
                RoundStart st = { blk, ii };
                hmput(starts, in->round_keep, st);
                const char *sn = in->kind == IRON_LIR_CALL && !in->call.func_decl
                                 ? call_callee_name(fn, in) : NULL;
                if (sn && strcmp(sn, "$loop_guard_track") == 0)
                    hmput(tracks, in->round_keep, in->call.args[1]);
                else if (sn && strcmp(sn, "$loop_guard_track_take") == 0)
                    hmput(tracks, in->round_keep, in->call.args[0]);
            }
        }
        RoundDeadEntry *dead = NULL;
        if (tracks) loop_tracks_unread(fn, tracks, &dead);
        for (ptrdiff_t si = 0; si < hmlen(starts); si++) {
            int id = starts[si].key;
            if (!starts[si].value.blk || hmgeti(dead, id) >= 0) continue;
            if (!computed) {
                shared = iron_lir_shared_change_compute(module);
                computed = true;
            }
            /* The keep is also what gives the variable a copy of an
             * implementor that lies in a cell. Without it such a one is
             * read where it lies and one in the bytes of the value out of
             * the variable, so a write of a number into an implementor
             * keeps it as well (#2490). */
            bool ifaces = round_keep_holds_iface(fn, id);
            if (ifaces && !written) written = iron_lir_implementor_write_compute(module);
            /* Where an element is, is asked for a call that records an
             * object declared `nocopy` in it: any write to that object
             * counts, of a number too (#3042). */
            bool track = hmgeti(tracks, id) >= 0;
            if (track && !writes) writes = iron_lir_shared_write_compute(module);
            bool may = false, ended_once = false;
            struct { IronLIR_BlockId key; bool value; } *seen = NULL;
            struct { IronLIR_Block *blk; int from; } *work = NULL,
                item = { starts[si].value.blk, starts[si].value.at + 1 };
            arrput(work, item);
            while (arrlen(work) > 0 && !may) {
                item = arrpop(work);
                bool ended = false;
                for (int ii = item.from; ii < item.blk->instr_count && !may; ii++) {
                    IronLIR_Instr *in = item.blk->instrs[ii];
                    if (in->round_keep == -id) {
                        /* (One round is done with its element: the copy
                         * of the loop keeps those of the others.) */
                        if (in->round_aux) continue;
                        ended = ended_once = true;
                        break;
                    }
                    /* What reads the keep (round_aux) changes nothing. */
                    if (in->round_keep == id && in->round_aux) continue;
                    if (in->round_keep == id ||
                        (!round_quiet_call(fn, in) &&
                         !round_made_function_changes_nothing(module, fn, in, shared) &&
                         iron_lir_instr_changes_shared(module, fn, in, shared, true)) ||
                        (track && !round_quiet_call(fn, in) &&
                         !round_made_function_changes_nothing(module, fn, in, writes) &&
                         iron_lir_instr_writes_shared(module, fn, in, writes, true)) ||
                        (ifaces && !round_quiet_call(fn, in) &&
                         !round_made_function_changes_nothing(module, fn, in, written) &&
                         iron_lir_instr_writes_implementor(module, fn, in, written))) {
                        may = true;
                        break;
                    }
                    if (in->kind == IRON_LIR_RETURN) {
                        may = true;
                        break;
                    }
                    if (in->kind != IRON_LIR_JUMP && in->kind != IRON_LIR_BRANCH &&
                        in->kind != IRON_LIR_SWITCH)
                        continue;
                    IronLIR_BlockId *succ = NULL;
                    if (in->kind == IRON_LIR_JUMP) {
                        arrput(succ, in->jump.target);
                    } else if (in->kind == IRON_LIR_BRANCH) {
                        arrput(succ, in->branch.then_block);
                        arrput(succ, in->branch.else_block);
                    } else {
                        arrput(succ, in->sw.default_block);
                        for (int k = 0; k < in->sw.case_count; k++) arrput(succ, in->sw.case_blocks[k]);
                    }
                    for (ptrdiff_t k = 0; k < arrlen(succ); k++) {
                        if (hmgeti(seen, succ[k]) >= 0) continue;
                        hmput(seen, succ[k], true);
                        IronLIR_Block *nb = find_block(fn, succ[k]);
                        if (!nb) { may = true; break; }
                        item.blk = nb;
                        item.from = 0;
                        arrput(work, item);
                    }
                    arrfree(succ);
                    ended = true;
                    break;
                }
                if (!ended) may = true;
            }
            arrfree(work);
            hmfree(seen);
            if (may || !ended_once) continue;
            /* No value of the keep is read outside it. */
            struct { IronLIR_ValueId key; bool value; } *made = NULL;
            for (int bi = 0; bi < fn->block_count; bi++)
                for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                    IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                    if ((in->round_keep == id || in->round_keep == -id) && in->id != IRON_LIR_VALUE_INVALID)
                        hmput(made, in->id, true);
                }
            for (int bi = 0; bi < fn->block_count && !may; bi++)
                for (int ii = 0; ii < fn->blocks[bi]->instr_count && !may; ii++) {
                    IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                    if (in->round_keep == id || in->round_keep == -id) continue;
                    /* (it goes, or loses its key, with the keep: below) */
                    if (loop_guard_skip(fn, in) || loop_track_names(fn, in, false)) continue;
                    if (loop_track_read(fn, in)) {
                        if (hmgeti(made, in->call.args[0]) >= 0 || hmgeti(made, in->call.args[1]) >= 0)
                            may = true;
                        continue;
                    }
                    /* (loses the slot with the keep: below) */
                    if (loop_guard_held(fn, in)) {
                        if (hmgeti(made, in->call.args[0]) >= 0 || hmgeti(made, in->call.args[1]) >= 0)
                            may = true;
                        continue;
                    }
                    IronLIR_Operands operands = iron_lir_operands(in);
                    IronLIR_ValueId op;
                    while (iron_lir_next_operand(&operands, &op))
                        if (hmgeti(made, op) >= 0) { may = true; break; }
                }
            hmfree(made);
            if (!may) {
                hmput(dead, id, true);
                hmput(dead, -id, true);
            }
        }
        hmfree(starts);
        /* (a loop none of whose rounds is left that a call reads) */
        if (tracks) loop_tracks_unread(fn, tracks, &dead);
        hmfree(tracks);
        if (hmlen(dead) > 0) {
            /* What the keeps that go made: the slot of a guard of a loop
             * over an array of fixed size or a bounded vector, or of the
             * guard of one of its rounds (#2398). */
            struct { IronLIR_ValueId key; bool value; } *unmade = NULL;
            for (int bi = 0; bi < fn->block_count; bi++)
                for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                    IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                    if (in->round_keep != 0 && hmgeti(dead, in->round_keep) >= 0 &&
                        in->id != IRON_LIR_VALUE_INVALID)
                        hmput(unmade, in->id, true);
                }
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                int n = 0;
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    IronLIR_Instr *in = blk->instrs[ii];
                    if (in->round_keep != 0 && hmgeti(dead, in->round_keep) >= 0) continue;
                    /* A hold whose key takes the bytes of a variable this
                     * keep kept (hir_to_lir.c, #2326) takes those of the
                     * place again. */
                    if (in->kind == IRON_LIR_CALL && in->call.hold_key_round > 0 &&
                        hmgeti(dead, in->call.hold_key_round) >= 0)
                        in->call.hold_key_round = 0;
                    /* Nothing in the round changes a vector in the list. */
                    if (in->kind == IRON_LIR_GET_INDEX && in->index.gone && in->index.gone_keep > 0 &&
                        hmgeti(dead, in->index.gone_keep) >= 0)
                        in->index.gone = IRON_LIR_VALUE_INVALID;
                    if (loop_guard_skip(fn, in)) {
                        /* `$loop_guard_skip(span, index[, key])`: without
                         * the guard of the loop there is nothing to take
                         * an element out of; without the guard of the
                         * round the element is guarded no longer. */
                        if (hmgeti(unmade, in->call.args[0]) >= 0) continue;
                        if (in->call.arg_count == 3 && hmgeti(unmade, in->call.args[2]) >= 0)
                            in->call.arg_count = 2;
                    }
                    if (loop_track_names(fn, in, false) &&
                        hmgeti(unmade, in->call.args[in->call.arg_count - 1]) >= 0)
                        continue;
                    if (loop_track_read(fn, in) && hmgeti(unmade, in->call.args[2]) >= 0)
                        in->call.arg_count = 2;
                    /* Without the copy its holds are gone, and the guard
                     * stops every release that runs a `drop` block. */
                    if (loop_guard_held(fn, in) && hmgeti(unmade, in->call.args[2]) >= 0)
                        in->call.arg_count = 2;
                    blk->instrs[n++] = in;
                }
                if (n != blk->instr_count) {
                    arrsetlen(blk->instrs, n);
                    blk->instr_count = n;
                }
            }
            hmfree(unmade);
            round_drop_empty_edges(fn);
        }
        hmfree(dead);
    }
    iron_lir_shared_change_free(shared);
    iron_lir_shared_change_free(written);
    iron_lir_shared_change_free(writes);
}

/* ── Match subject holds (#1994) ──────────────────────────────────────────
 * hir_to_lir holds the place of a match subject for each arm that views
 * its payload (`$match_hold(place, key)` where the arm starts,
 * `$match_unhold(key)` on every way out). An arm that cannot release
 * anything needs none: nothing between the hold and its ends frees,
 * releases, spawns, runs glue (the `$drop` of an assignment is glue) or
 * calls a function that is not known to do none of these: the fact that
 * removes a loop pin, read the same way. Those holds are removed here. */
static const char *match_hold_glue(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (!in || in->kind != IRON_LIR_CALL || in->call.func_decl) return NULL;
    IronLIR_ValueId fptr = in->call.func_ptr;
    if (fptr == IRON_LIR_VALUE_INVALID || fptr >= (IronLIR_ValueId)arrlen(fn->value_table) ||
        !fn->value_table[fptr] || fn->value_table[fptr]->kind != IRON_LIR_FUNC_REF)
        return NULL;
    const char *n = fn->value_table[fptr]->func_ref.func_name;
    /* A third operand and no result: the hold of an element of a list of
     * interface values, with the value the operation is given (#2033). A
     * third operand and a result: the hold yields the value the operation
     * is given, and the operand is the value it stands for (#2088). */
    if (n && strcmp(n, "$match_hold") == 0 && (in->call.arg_count == 2 || in->call.arg_count == 3))
        return n;
    if (n && strcmp(n, "$match_unhold") == 0 && in->call.arg_count == 1) return n;
    /* The view of a type match arm and its end (#2019, #2192). */
    if (n && strcmp(n, "$match_view") == 0 && in->call.arg_count >= 1) return n;
    if (n && strcmp(n, "$match_unview") == 0 && in->call.arg_count == 1) return n;
    return NULL;
}

/* How many calls of `fn` go through the function reference `ref`. */
static int match_glue_ref_uses(IronLIR_Func *fn, IronLIR_ValueId ref) {
    int n = 0;
    for (int bi = 0; bi < fn->block_count; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            if (in && in->kind == IRON_LIR_CALL && in->call.func_ptr == ref) n++;
        }
    return n;
}

/* The copy or the drop of a String binding: a count on characters, which
 * own nothing. Every arm that binds a String payload has both. */
static bool match_hold_string_glue(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (in->kind != IRON_LIR_CALL || in->call.func_decl || in->call.arg_count != 1) return false;
    IronLIR_ValueId fptr = in->call.func_ptr;
    if (fptr == IRON_LIR_VALUE_INVALID || fptr >= (IronLIR_ValueId)arrlen(fn->value_table) ||
        !fn->value_table[fptr] || fn->value_table[fptr]->kind != IRON_LIR_FUNC_REF)
        return false;
    const char *n = fn->value_table[fptr]->func_ref.func_name;
    if (!n || (strcmp(n, "$drop") != 0 && strcmp(n, "$copy") != 0)) return false;
    IronLIR_ValueId a = in->call.args[0];
    IronLIR_Instr *def = a != IRON_LIR_VALUE_INVALID && a < (IronLIR_ValueId)arrlen(fn->value_table)
                         ? fn->value_table[a] : NULL;
    if (!def || def->kind != IRON_LIR_ALLOCA) return false;
    Iron_Type *t = def->alloca.alloc_type;
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && t->kind == IRON_TYPE_STRING;
}

/* A runtime function that only reads: the length of a list or of a
 * String, and the builtins the inliner already treats as pure. */
static bool match_hold_quiet_call(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in) {
    if (in->kind != IRON_LIR_CALL) return false;
    const char *n = call_callee_name(fn, in);
    if (!n) return false;
    /* Not a function of the program that happens to have the name. */
    IronLIR_Func *own = gencheck_find_func(module, n);
    if (own && !own->is_extern && own->block_count > 0) return false;
    if (is_pure_builtin(n) || strcmp(n, "string_len") == 0) return true;
    /* A type test compares a tag (`x is T`, the test of an arm of a type
     * match, which lies between the hold of a subject that is lent to the
     * match and its ends, #2397). */
    if (!in->call.func_decl && strncmp(n, "$is:", 4) == 0) return true;
    size_t len = strlen(n);
    return strncmp(n, "Iron_List_", 10) == 0 && len > 14 && strcmp(n + len - 4, "_len") == 0;
}

/* With `views`, the same for the view an arm of a type match has of a
 * `for` variable (`$match_view(variable, element)`, `$match_unview(view)`,
 * #2192): an arm that can release nothing cannot release the element. The
 * arm still reads through the view's pointer, so the two calls are not
 * removed but renamed: `$match_alias` sets the pointer and holds nothing,
 * `$match_unalias` ends the pointers made from the view. Run before the
 * pins of the loops are looked at: neither changes a list. The view of a
 * subject that is no `for` variable (one operand) is left as it is. */
static void prune_match_holds(IronLIR_Module *module, bool views) {
    IronLIR_FuncSummaryEntry *summaries = NULL;
    IronLIR_SharedChangeEntry *shared = NULL;
    IronLIR_SharedChangeEntry *written = NULL;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;
        struct { IronLIR_Instr *key; bool value; } *dead = NULL;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *pb = fn->blocks[bi];
            for (int pi = 0; pi < pb->instr_count; pi++) {
                IronLIR_Instr *hold = pb->instrs[pi];
                const char *g = match_hold_glue(fn, hold);
                if (!g || g[7] != (views ? 'v' : 'h')) continue;
                if (hold->call.lent_copies) continue;
                if (views && hold->call.arg_count != 2) continue;
                if (!summaries) summaries = iron_lir_compute_func_summaries(module);
                IronLIR_ValueId key = views ? hold->id : hold->call.args[1];
                /* An interface value lent to an operation is read as it was
                 * when the hold started, a large implementor out of a copy
                 * of its cell (#2088). Without the hold the operation reads
                 * that one where it lies, so a write of a number into an
                 * implementor keeps the hold as well (#2490). */
                IronLIR_Instr *ks = !views && key != IRON_LIR_VALUE_INVALID &&
                                    key < (IronLIR_ValueId)arrlen(fn->value_table)
                                    ? fn->value_table[key] : NULL;
                bool lent_iface = ks && ks->kind == IRON_LIR_ALLOCA && !hold->call.subject_hold &&
                                  iron_lir_type_holds_iface(ks->alloca.alloc_type, 0);
                if (lent_iface && !written) written = iron_lir_implementor_write_compute(module);
                /* The region: everything reachable from the hold up to an
                 * end of the same arm. A way out of the function that
                 * passes no end, or a branch that is not followed, keeps
                 * the hold. */
                bool may = false;
                IronLIR_Instr **ends = NULL;
                struct { IronLIR_BlockId key; bool value; } *seen = NULL;
                struct { IronLIR_Block *blk; int from; } *work = NULL, item = { pb, pi + 1 };
                arrput(work, item);
                while (arrlen(work) > 0 && !may) {
                    item = arrpop(work);
                    bool ended = false;
                    for (int ii = item.from; ii < item.blk->instr_count && !may; ii++) {
                        IronLIR_Instr *in = item.blk->instrs[ii];
                        const char *ug = match_hold_glue(fn, in);
                        if (ug && ug[7] == 'u' && ug[9] == (views ? 'v' : 'h') &&
                            in->call.args[0] == key) {
                            arrput(ends, in);
                            ended = true;
                            break;
                        }
                        if (match_hold_string_glue(fn, in) || match_hold_quiet_call(module, fn, in)) continue;
                        /* A function of the program that changes no place
                         * but its own locals, itself or through what it
                         * calls, releases nothing at the held place, which
                         * is never a local of its own (shared_change.h):
                         * that it frees a temporary or drops a String
                         * binding of its own is no reason to keep the hold
                         * of an operand lent to it (#2050). */
                        if (!ug && in->kind == IRON_LIR_CALL) {
                            const char *cn = call_callee_name(fn, in);
                            IronLIR_Func *cf = gencheck_find_func(module, cn);
                            if (cf && !cf->is_extern && cf->block_count > 0) {
                                if (!shared) shared = iron_lir_shared_change_compute(module);
                                if (!iron_lir_shared_change_lookup(shared, cn) &&
                                    !(lent_iface && iron_lir_shared_change_lookup(written, cn)))
                                    continue;
                            }
                        }
                        if (ug || iter_instr_may_change_list(module, fn, in, summaries, NULL, false) ||
                            (lent_iface && iron_lir_instr_writes_implementor(module, fn, in, written))) {
                            may = true;         /* another arm's hold or end counts as glue */
                            break;
                        }
                        if (in->kind == IRON_LIR_JUMP || in->kind == IRON_LIR_BRANCH) {
                            IronLIR_BlockId succ[2];
                            int ns = 0;
                            if (in->kind == IRON_LIR_JUMP) succ[ns++] = in->jump.target;
                            else {
                                succ[ns++] = in->branch.then_block;
                                succ[ns++] = in->branch.else_block;
                            }
                            for (int k = 0; k < ns; k++) {
                                if (hmgeti(seen, succ[k]) >= 0) continue;
                                hmput(seen, succ[k], true);
                                IronLIR_Block *nb = find_block(fn, succ[k]);
                                if (!nb) { may = true; break; }
                                item.blk = nb;
                                item.from = 0;
                                arrput(work, item);
                            }
                            ended = true;
                            break;
                        }
                        if (in->kind == IRON_LIR_SWITCH || in->kind == IRON_LIR_RETURN) {
                            may = true;
                            break;
                        }
                    }
                    /* A block that runs out without a terminator this pass
                     * knows is not followed. */
                    if (!ended) may = true;
                }
                /* A view is renamed through its function reference, which
                 * must be the call's alone. */
                for (ptrdiff_t u = 0; views && !may && u <= arrlen(ends); u++) {
                    IronLIR_Instr *c = u < arrlen(ends) ? ends[u] : hold;
                    if (match_glue_ref_uses(fn, c->call.func_ptr) != 1) may = true;
                }
                if (!may && arrlen(ends) > 0 && views) {
                    fn->value_table[hold->call.func_ptr]->func_ref.func_name = "$match_alias";
                    for (ptrdiff_t u = 0; u < arrlen(ends); u++)
                        fn->value_table[ends[u]->call.func_ptr]->func_ref.func_name = "$match_unalias";
                } else if (!may && arrlen(ends) > 0) {
                    hmput(dead, hold, true);
                    for (ptrdiff_t u = 0; u < arrlen(ends); u++) hmput(dead, ends[u], true);
                }
                arrfree(ends);
                arrfree(work);
                hmfree(seen);
            }
        }
        /* The hold of an element of a list of interface values (three
         * operands, #2033) names the element by a read of it that nothing
         * else uses when the operand is a `for` variable: the read goes
         * with the hold. */
        for (ptrdiff_t d = 0, nd = hmlen(dead); d < nd; d++) {
            IronLIR_Instr *h = dead[d].key;
            if (h->call.arg_count != 3 || iron_lir_hold_yields(fn, h) ||
                h->call.args[0] == h->call.args[2])
                continue;
            IronLIR_ValueId pv = h->call.args[0];
            IronLIR_Instr *read = pv != IRON_LIR_VALUE_INVALID &&
                                  pv < (IronLIR_ValueId)arrlen(fn->value_table)
                                  ? fn->value_table[pv] : NULL;
            if (!read || read->kind != IRON_LIR_GET_INDEX) continue;
            bool used = false;
            for (int bi = 0; bi < fn->block_count && !used; bi++)
                for (int ii = 0; ii < fn->blocks[bi]->instr_count && !used; ii++) {
                    IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                    used = in && in != h && instr_uses_value(in, pv);
                }
            if (!used) hmput(dead, read, true);
        }
        if (hmlen(dead) > 0) {
            /* A hold that yields the value the operation is given (#2088)
             * is removed with its uses: they read the place again. */
            for (ptrdiff_t di = 0; di < hmlen(dead); di++)
                iron_lir_hold_yield_place(fn, dead[di].key);
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                int n = 0;
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    if (hmgeti(dead, blk->instrs[ii]) >= 0) continue;
                    blk->instrs[n++] = blk->instrs[ii];
                }
                if (n != blk->instr_count) {
                    arrsetlen(blk->instrs, n);
                    blk->instr_count = n;
                }
            }
        }
        hmfree(dead);
    }
    if (summaries) iron_lir_func_summaries_free(summaries);
    iron_lir_shared_change_free(shared);
    iron_lir_shared_change_free(written);
}

/* ── Var parameter generations ────────────────────────────────────────────
 * A call hands the callee the generation of each place it passes to a
 * `var` parameter (iron_stk.var_gens). The callee reads it only where it
 * makes a pointer from that parameter: an address taken of (a field or
 * inline element of) it, a pointer-receiver method that needs its
 * receiver's generation called on it, or the parameter passed on to a
 * `var` parameter whose callee reads it. A parameter none of these reach
 * needs no generation, and a call whose callee needs none for an argument
 * hands none over; the caller's block then needs no runtime scope for that
 * argument. Computed to the least fixpoint, like the escape summaries. */

/* The var parameter (its reference slot) place `v` is in, or INVALID. Follows
 * every projection emit_place_gen follows, and more. */
static IronLIR_ValueId var_param_root(IronLIR_Func *fn, IronLIR_ValueId v, int depth) {
    for (; depth < 32; depth++) {
        if (v == IRON_LIR_VALUE_INVALID || v >= (IronLIR_ValueId)arrlen(fn->value_table)) break;
        IronLIR_Instr *d = fn->value_table[v];
        if (!d) break;
        switch ((int)d->kind) {
        case IRON_LIR_ALLOCA: {
            /* A pointer made from the view of a type match arm on a var
             * parameter takes the generation of the view, not the
             * parameter's (#2024): the view is no var parameter. */
            if (lir_type_view_subject(fn, d) != IRON_LIR_VALUE_INVALID)
                return IRON_LIR_VALUE_INVALID;
            return d->alloca.reference_param ? v : IRON_LIR_VALUE_INVALID;
        }
        case IRON_LIR_LOAD:      v = d->load.ptr; break;
        case IRON_LIR_GET_FIELD: v = d->field.object; break;
        case IRON_LIR_GET_INDEX: v = d->index.array; break;
        case IRON_LIR_CAST:      v = d->cast.value; break;
        default:                 return IRON_LIR_VALUE_INVALID;
        }
    }
    return IRON_LIR_VALUE_INVALID;
}

/* The callee whose var parameters a call's summary may describe: a known
 * function of the module with a body. NULL for an indirect, interface or
 * external callee, which may read any generation. */
static IronLIR_Func *var_gen_callee(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in) {
    IronLIR_Func *cf = esc_callee(module, fn, in);
    if (!cf || cf->is_extern || cf->block_count == 0 || !cf->name) return NULL;
    return cf;
}

/* Whether `in` calls a native of the standard library: C that does not know
 * iron_stk.var_gens and keeps no pointer to what a `var` parameter is
 * given. */
static bool var_gen_native(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in) {
    IronLIR_Func *cf = esc_callee(module, fn, in);
    return cf && cf->is_extern && cf->is_runtime_stub;
}

/* Marks the var parameter of fn that place v is in as needing its
 * generation; true when that changed the summary. */
static bool var_gen_mark(IronLIR_Func *fn, bool *need, IronLIR_ValueId v) {
    IronLIR_ValueId r = var_param_root(fn, v, 0);
    if (r == IRON_LIR_VALUE_INVALID) return false;
    int k = (int)fn->value_table[r]->alloca.reference_param - 1;
    if (k < 0 || k >= fn->param_count || need[k]) return false;
    need[k] = true;
    return true;
}

/* One pass over the module for the summaries of the var parameters; true when
 * it changed one. */
static bool var_gen_step(IronLIR_Module *module, EscSummary *sums) {
    bool changed = false;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0 || !fn->name || !fn->param_is_var) continue;
        bool *need = shget(sums, (char *)fn->name);
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind == IRON_LIR_ADDR_OF) {
                    changed |= var_gen_mark(fn, need, in->addr_of.target);
                    continue;
                }
                if (in->kind != IRON_LIR_CALL) continue;
                if (in->call.pass_self_gen && in->call.arg_count > 0)
                    changed |= var_gen_mark(fn, need, in->call.args[0]);
                if (!in->call.var_scopes || var_gen_native(module, fn, in)) continue;
                IronLIR_Func *cf = var_gen_callee(module, fn, in);
                bool *cneed = cf ? shget(sums, (char *)cf->name) : NULL;
                for (int ai = 0; ai < in->call.arg_count; ai++) {
                    if (in->call.var_scopes[ai] < 0) continue;
                    if (cneed && ai < cf->param_count && ai < 64 && !cneed[ai]) continue;
                    changed |= var_gen_mark(fn, need, in->call.args[ai]);
                }
            }
        }
    }
    return changed;
}

/* Receiver provenance (#542): which pointer-receiver methods need their
 * receiver's generation (needs_self_gen), and which calls hand it over
 * (pass_self_gen). A method needs it that takes the address of a place in
 * `self`, and one that gives such a place to code that needs its generation
 * (#2125): as the receiver of such a method, called by its name or through
 * an interface, or for a `var` parameter whose generation the callee reads.
 * One pass over the module; true when it marked a method or a call. */
static bool self_gen_step(IronLIR_Module *module, EscSummary *sums) {
    bool changed = false;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                bool open = fn->is_mut_receiver_method && !fn->needs_self_gen;
                bool need = false;
                if (in->kind == IRON_LIR_ADDR_OF) {
                    need = open && place_from_self(fn, in->addr_of.target, 0);
                } else if (in->kind == IRON_LIR_CALL) {
                    if (in->call.self_by_addr && in->call.arg_count > 0) {
                        if (!in->call.pass_self_gen) {
                            const char *cname = call_callee_name(fn, in);
                            IronLIR_Func *cf = gencheck_find_func(module, cname);
                            if (cf ? cf->needs_self_gen : self_gen_dispatch_target(module, cname))
                                in->call.pass_self_gen = changed = true;
                        }
                        need = open && in->call.pass_self_gen && place_from_self(fn, in->call.args[0], 0);
                    }
                    if (open && !need && in->call.var_scopes && !var_gen_native(module, fn, in)) {
                        IronLIR_Func *cf = var_gen_callee(module, fn, in);
                        bool *cneed = cf ? shget(sums, (char *)cf->name) : NULL;
                        for (int ai = 0; ai < in->call.arg_count && !need; ai++)
                            need = in->call.var_scopes[ai] >= 0 &&
                                   !(cneed && ai < cf->param_count && ai < 64 && !cneed[ai]) &&
                                   place_from_self(fn, in->call.args[ai], 0);
                    }
                }
                if (need) fn->needs_self_gen = changed = true;
            }
        }
    }
    return changed;
}

/* Both to their least fixpoint: each asks the other. Returns the summaries
 * of the var parameters. */
static EscSummary *mark_self_and_var_gens(IronLIR_Module *module) {
    EscSummary *sums = NULL;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        /* A library was built without the calls of the program: each of its
         * methods takes what it is handed (emit_c.c), and which of them make
         * a pointer from it is not known here. */
        if (fn->is_library_decl && fn->is_mut_receiver_method) fn->needs_self_gen = true;
        if (fn->is_extern || fn->block_count == 0 || !fn->name) continue;
        bool *v = (bool *)calloc((size_t)(fn->param_count > 0 ? fn->param_count : 1), sizeof(bool));
        if (!v) iron_oom_abort("lir_optimize.c:mark_self_and_var_gens");
        shput(sums, (char *)fn->name, v);
    }
    for (bool changed = true; changed; ) {
        changed = false;
        while (self_gen_step(module, sums)) changed = true;
        while (var_gen_step(module, sums)) changed = true;
    }
    return sums;
}

/* ── The hold of a `for` variable for the round (#2218) ───────────────────
 * hir_to_lir holds the element of every round of a loop over a list of
 * interface values that other code can reach (`$round_hold(element, key, variable)`
 * where the round starts, `$round_unhold(key)` on every way out of it) and marks the read of the element as one that copies a large
 * implementor (index.for_element_copy). Both answer an assignment of an
 * element of the list while the round runs. An element is assigned by a
 * store to a place that is not a local of the function, or by code this
 * module cannot see: a round in which no instruction may change such a
 * place (shared_change.h, asked the way the pin of a list asks it, since
 * the list may be a local) needs neither, and both are removed here.
 * Runs once, on the functions as hir_to_lir flattened them, before SSA
 * construction: a variable whose hold is removed is a value like that of
 * any other loop.
 *
 * The holds of other rounds and the view an arm of a type match has of a
 * `for` variable (`$match_view(variable, element)`) change nothing: the end
 * of either releases a value only when it was parked, and a value is parked
 * by a release at the held place while the hold lasts, which is an
 * instruction of the round or of what it calls, and is the change. */
static const char *round_hold_glue(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (in->kind != IRON_LIR_CALL || in->call.func_decl) return NULL;
    const char *n = call_callee_name(fn, in);
    if (n && strcmp(n, "$round_hold") == 0 &&
        (in->call.arg_count == 3 || in->call.arg_count == 2))
        return n;
    if (n && (strcmp(n, "$round_unhold") == 0 || strcmp(n, "$round_done") == 0) && in->call.arg_count == 1)
        return n;
    return NULL;
}

/* The interfaces an element of whose lists some code of the module lends
 * by address: `xs[i]` as the receiver of a method that changes it, as a
 * `var` argument, or under `&`. Only such a call ends by giving the rounds
 * that hold the element their element again (IRON_ROUND_REFRESH, emit_c.c,
 * which asks the same of the same instructions: note_lent_element in
 * emit_split.c; the emitter refuses a hold that was not told of its
 * variable for an interface it finds lent). An element of an array of
 * fixed size counts here too: more is no harm. */
typedef IronLIR_IfaceSet RoundLentIface;
static void round_note_lent(IronLIR_Func *fn, IronLIR_ValueId v, RoundLentIface **lent) {
    if (v == IRON_LIR_VALUE_INVALID || v >= (IronLIR_ValueId)arrlen(fn->value_table)) return;
    IronLIR_Instr *el = fn->value_table[v];
    if (!el || el->kind != IRON_LIR_GET_INDEX || !el->type) return;
    Iron_Type *t = el->type;
    if (t->kind == IRON_TYPE_PTR && t->ptr.pointee) t = t->ptr.pointee;
    if (t->kind != IRON_TYPE_INTERFACE || !t->interface.decl) return;
    hmput(*lent, (const void *)t->interface.decl, true);
}
static RoundLentIface *round_lent_ifaces(IronLIR_Module *module) {
    RoundLentIface *lent = NULL;
    hmput(lent, (const void *)module, true);        /* never NULL: computed once */
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (!fn || fn->is_extern || fn->block_count == 0) continue;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind == IRON_LIR_ADDR_OF) round_note_lent(fn, in->addr_of.target, &lent);
                if (in->kind != IRON_LIR_CALL) continue;
                if (in->call.args_by_addr)
                    for (int i = 0; i < in->call.arg_count; i++)
                        if (in->call.args_by_addr[i]) round_note_lent(fn, in->call.args[i], &lent);
                if (in->call.self_by_addr && in->call.arg_count > 0)
                    round_note_lent(fn, in->call.args[0], &lent);
            }
        }
    }
    return lent;
}

IronLIR_IfaceSet *iron_lir_ifaces_changed_by_position(IronLIR_Module *module) {
    IronLIR_IfaceSet *set = round_lent_ifaces(module);
    (void)hmdel(set, (const void *)module);
    static const char *const changes[] = {
        "_set", "_set_unchecked", "_insert", "_remove", "_pop", "_reverse", "_sort",
    };
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (!fn || fn->is_extern) continue;
        for (int bi = 0; bi < fn->block_count; bi++) {
            for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                IronLIR_ValueId list = IRON_LIR_VALUE_INVALID;
                if (in->kind == IRON_LIR_SET_INDEX) {
                    list = in->index.array;
                } else if (in->kind == IRON_LIR_CALL && !in->call.func_decl && in->call.arg_count > 0) {
                    const char *n = call_callee_name(fn, in);
                    size_t nl = n ? strlen(n) : 0;
                    if (!n || strncmp(n, "Iron_List_", 10) != 0) continue;
                    for (size_t c = 0; c < sizeof(changes) / sizeof(changes[0]); c++) {
                        size_t cl = strlen(changes[c]);
                        if (nl > cl && strcmp(n + nl - cl, changes[c]) == 0) list = in->call.args[0];
                    }
                }
                if (list == IRON_LIR_VALUE_INVALID) continue;
                Iron_Type *t = NULL;
                if (list <= (IronLIR_ValueId)fn->param_count) t = fn->params[list - 1].type;
                if (list < (IronLIR_ValueId)arrlen(fn->value_table) && fn->value_table[list]) {
                    IronLIR_Instr *d = fn->value_table[list];
                    t = d->kind == IRON_LIR_ALLOCA ? d->alloca.alloc_type : d->type;
                }
                if (t && t->kind == IRON_TYPE_PTR && t->ptr.pointee) t = t->ptr.pointee;
                if (t && t->kind == IRON_TYPE_ARRAY && t->array.elem &&
                    t->array.elem->kind == IRON_TYPE_INTERFACE && t->array.elem->interface.decl)
                    hmput(set, (const void *)t->array.elem->interface.decl, true);
            }
        }
    }
    return set;
}

/* ── The view keeps of rounds that need none (#2505) ─────────────────────
 * A round of a `for` loop over interface values that makes a view of a
 * part of its variable has a slot for what such views keep (view_keep_note
 * in hir_to_lir.c): `store slot, 0` when the function is entered,
 * `$view_keep(slot, value)` before each call that makes such a view,
 * `$view_unkeep(slot)` on every way out of the round. The slot and all of
 * these are taken out where nothing between a keep and an end of its
 * round may change a place that is not a local of the function, by the
 * question the hold of the round is asked (iron_lir_prune_round_holds):
 * what a view points into is then released by nothing the round runs. A
 * keep that could not be placed (one operand) stays, and the emitter
 * fails the build there. */
static const char *view_keep_glue(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (in->kind != IRON_LIR_CALL || in->call.func_decl) return NULL;
    const char *n = call_callee_name(fn, in);
    if (n && strcmp(n, "$view_keep") == 0 && (in->call.arg_count == 2 || in->call.arg_count == 1))
        return n;
    if (n && strcmp(n, "$view_unkeep") == 0 && in->call.arg_count >= 1 && in->call.arg_count <= 3)
        return n;
    return NULL;
}

/* ── Where the keeps of a round may end early ────────────────────────────
 * `$view_unkeep(slot, slot)` is an end that was offered after a statement
 * of the round (view_keep_offer in hir_to_lir.c). It stays where no view
 * made under a keep of the round may be read any more, and is taken out
 * otherwise: the keeps then last until a later offer or the end of the
 * round. A view is a value of the function or the value of a slot of
 * view type and of nothing else (E0369: no field, element, payload,
 * optional or closure holds one, and none is read after the round of the
 * variable it is a view of), so what may be read is found from the
 * instructions:
 *   - the result of the call a keep was written for;
 *   - a slot such a value is stored in, and what is loaded from it;
 *   - the result, of view type, of an instruction that is given one of
 *     these (a slice, a function that returns a view of its argument).
 * An offer is under such a value when a use of it can be reached from the
 * offer without passing the instruction that makes it, or, for a slot, a
 * load without passing a store. A view stored anywhere else, or a slot
 * whose address is given away, takes every offer of the round out. */
typedef struct { IronLIR_ValueId key; bool value; } ViewTaint;

static bool view_slot(IronLIR_Func *fn, IronLIR_ValueId v) {
    IronLIR_Instr *d = v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(fn->value_table)
                       ? fn->value_table[v] : NULL;
    return d && d->kind == IRON_LIR_ALLOCA;
}

/* Whether a use of `v` (a slot when `slot`) is reached from the
 * instruction after `at` in `blk`. `budget` counts the instructions
 * looked at; when it runs out the answer is yes. */
static bool view_read_after(IronLIR_Func *fn, IronLIR_Block *blk, int at, IronLIR_ValueId v,
                            bool slot, IronLIR_ValueId round_slot, long *budget) {
    struct { IronLIR_BlockId key; bool value; } *seen = NULL;
    struct { IronLIR_Block *blk; int from; } *work = NULL, item = { blk, at + 1 };
    arrput(work, item);
    bool read = false;
    while (arrlen(work) > 0 && !read) {
        item = arrpop(work);
        bool ended = false;
        for (int ii = item.from; ii < item.blk->instr_count; ii++) {
            IronLIR_Instr *in = item.blk->instrs[ii];
            if (--*budget < 0) { read = true; break; }
            /* The end of the round: no view made in it is read after it. */
            const char *g = view_keep_glue(fn, in);
            if (g && g[6] == 'u' && in->call.arg_count == 1 && in->call.args[0] == round_slot) {
                ended = true;
                break;
            }
            if (slot) {
                if (in->kind == IRON_LIR_STORE && in->store.ptr == v && in->store.value != v) {
                    ended = true;       /* another value from here on */
                    break;
                }
                if (iron_lir_instr_uses_value(in, v)) { read = true; break; }
            } else {
                if (in->id == v) { ended = true; break; }
                if (iron_lir_instr_uses_value(in, v)) { read = true; break; }
            }
            if (in->kind == IRON_LIR_JUMP || in->kind == IRON_LIR_BRANCH) {
                IronLIR_BlockId succ[2];
                int ns = 0;
                if (in->kind == IRON_LIR_JUMP) succ[ns++] = in->jump.target;
                else {
                    succ[ns++] = in->branch.then_block;
                    succ[ns++] = in->branch.else_block;
                }
                for (int k = 0; k < ns; k++) {
                    if (hmgeti(seen, succ[k]) >= 0) continue;
                    hmput(seen, succ[k], true);
                    IronLIR_Block *nb = find_block(fn, succ[k]);
                    if (!nb) { read = true; break; }
                    item.blk = nb;
                    item.from = 0;
                    arrput(work, item);
                }
                ended = true;
                break;
            }
            if (in->kind == IRON_LIR_RETURN) { ended = true; break; }
            if (iron_lir_is_terminator(in->kind)) { read = true; break; }   /* not followed */
        }
        if (!ended) read = true;
    }
    arrfree(work);
    hmfree(seen);
    return read;
}

/* Of `offers` (the offered ends of the round of `slot`), those under
 * which a view of the round may be read: a stb_ds array the caller frees. */
static IronLIR_Instr **view_keeps_settle(IronLIR_Func *fn, IronLIR_ValueId slot,
                                         IronLIR_Instr **keeps, IronLIR_Instr **offers) {
    IronLIR_Instr **under_list = NULL;
    ViewTaint *taint = NULL;
    bool escapes = false;
    /* The call each keep was written for: the next instruction of its
     * block that is given the kept value. */
    for (ptrdiff_t k = 0; k < arrlen(keeps) && !escapes; k++) {
        bool found = false;
        for (int bi = 0; bi < fn->block_count && !found; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count && !found; ii++) {
                if (blk->instrs[ii] != keeps[k]) continue;
                /* (Right after the call, where that is one that may move
                 * the buffer itself and gives a `ViewMut` of it.) */
                IronLIR_Instr *pc = ii >= 2 ? blk->instrs[ii - 2] : NULL;
                if (pc && pc->kind == IRON_LIR_CALL && pc->type && pc->type->kind == IRON_TYPE_VIEW &&
                    pc->type->view.is_mut && iron_lir_instr_uses_value(pc, keeps[k]->call.args[1])) {
                    if (pc->id != IRON_LIR_VALUE_INVALID) hmput(taint, pc->id, true);
                    found = true;
                    break;
                }
                for (int jj = ii + 1; jj < blk->instr_count; jj++) {
                    IronLIR_Instr *c = blk->instrs[jj];
                    if (c->kind != IRON_LIR_CALL || c == keeps[k] ||
                        !iron_lir_instr_uses_value(c, keeps[k]->call.args[1]))
                        continue;
                    if (c->id != IRON_LIR_VALUE_INVALID) hmput(taint, c->id, true);
                    found = true;
                    break;
                }
            }
        }
        if (!found) escapes = true;
    }
    for (bool changed = true; changed && !escapes;) {
        changed = false;
        for (int bi = 0; bi < fn->block_count && !escapes; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count && !escapes; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind == IRON_LIR_STORE) {
                    if (hmgeti(taint, in->store.value) < 0) continue;
                    if (!view_slot(fn, in->store.ptr)) { escapes = true; break; }
                    if (hmgeti(taint, in->store.ptr) < 0) {
                        hmput(taint, in->store.ptr, true);
                        changed = true;
                    }
                    continue;
                }
                bool given = false;
                for (ptrdiff_t t = 0; t < hmlen(taint) && !given; t++)
                    given = iron_lir_instr_uses_value(in, taint[t].key);
                if (!given) continue;
                if (in->kind != IRON_LIR_LOAD) {
                    /* The address of a slot that holds a view, given to
                     * anything but a load. */
                    for (ptrdiff_t t = 0; t < hmlen(taint) && !escapes; t++)
                        escapes = view_slot(fn, taint[t].key) &&
                                  iron_lir_instr_uses_value(in, taint[t].key);
                    if (escapes) break;
                }
                if (in->id == IRON_LIR_VALUE_INVALID || hmgeti(taint, in->id) >= 0) continue;
                if (in->type && in->type->kind == IRON_TYPE_VIEW) {
                    hmput(taint, in->id, true);
                    changed = true;
                }
            }
        }
    }
    /* An end offered inside an expression (three operands) is held to
     * more: what an instruction that is no call of a function of the
     * program gives when it is given a view, or such a value, and is no
     * number or a String (an element read out of the view, a part of
     * one, the slot it waits in) may be an operand that waits for its
     * operation and reads what the view points into. A String that waits
     * is its own owner, as one read out of a list is; a function of the
     * program returns what it owns, a view excepted, and a view is in
     * `taint` already. */
    ViewTaint *wide = NULL;
    for (ptrdiff_t t = 0; t < hmlen(taint); t++) hmput(wide, taint[t].key, true);
    for (bool changed = true; changed && !escapes;) {
        changed = false;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (view_keep_glue(fn, in)) continue;
                if (in->kind == IRON_LIR_STORE) {
                    if (hmgeti(wide, in->store.value) < 0 || !view_slot(fn, in->store.ptr) ||
                        hmgeti(wide, in->store.ptr) >= 0)
                        continue;
                    hmput(wide, in->store.ptr, true);
                    changed = true;
                    continue;
                }
                if (in->id == IRON_LIR_VALUE_INVALID || hmgeti(wide, in->id) >= 0) continue;
                if (in->kind == IRON_LIR_CALL && in->call.func_decl) continue;
                if (!in->type || in->type->kind == IRON_TYPE_BOOL || in->type->kind == IRON_TYPE_VOID ||
                    in->type->kind == IRON_TYPE_STRING || iron_type_is_numeric(in->type))
                    continue;
                bool given = false;
                for (ptrdiff_t t = 0; t < hmlen(wide) && !given; t++)
                    given = iron_lir_instr_uses_value(in, wide[t].key);
                if (!given) continue;
                hmput(wide, in->id, true);
                changed = true;
            }
        }
    }
    long budget = 2000000;
    for (ptrdiff_t o = 0; o < arrlen(offers); o++) {
        bool under = escapes;
        if (offers[o]->call.arg_count == 3) {
            IronLIR_Block *eb = NULL;
            int ei = -1;
            for (int bi = 0; bi < fn->block_count && !eb; bi++)
                for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++)
                    if (fn->blocks[bi]->instrs[ii] == offers[o]) { eb = fn->blocks[bi]; ei = ii; break; }
            if (!eb) under = true;
            for (ptrdiff_t t = 0; t < hmlen(wide) && !under; t++)
                under = view_read_after(fn, eb, ei, wide[t].key, view_slot(fn, wide[t].key), slot,
                                        &budget);
            if (under) arrput(under_list, offers[o]);
            continue;
        }
        IronLIR_Block *ob = NULL;
        int oi = -1;
        for (int bi = 0; bi < fn->block_count && !ob; bi++)
            for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++)
                if (fn->blocks[bi]->instrs[ii] == offers[o]) { ob = fn->blocks[bi]; oi = ii; break; }
        if (!ob) under = true;
        for (ptrdiff_t t = 0; t < hmlen(taint) && !under; t++)
            under = view_read_after(fn, ob, oi, taint[t].key, view_slot(fn, taint[t].key), slot,
                                    &budget);
        if (under) arrput(under_list, offers[o]);
    }
    hmfree(taint);
    hmfree(wide);
    return under_list;
}

void iron_lir_prune_view_keeps(IronLIR_Module *module) {
    if (!module) return;
    IronLIR_SharedChangeEntry *shared = NULL;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;
        struct { IronLIR_Instr *key; bool value; } *dead = NULL;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *pb = fn->blocks[bi];
            for (int pi = 0; pi < pb->instr_count; pi++) {
                /* A slot, by the store that empties it. */
                IronLIR_Instr *start = pb->instrs[pi];
                if (start->kind != IRON_LIR_STORE) continue;
                IronLIR_ValueId slot = start->store.ptr;
                IronLIR_Instr *sl = slot != IRON_LIR_VALUE_INVALID &&
                                    slot < (IronLIR_ValueId)arrlen(fn->value_table)
                                    ? fn->value_table[slot] : NULL;
                if (!sl || sl->kind != IRON_LIR_ALLOCA || !sl->alloca.name_hint ||
                    strcmp(sl->alloca.name_hint, "__view_keeps") != 0)
                    continue;
                IronLIR_Instr **keeps = NULL, **ends = NULL, **offers = NULL;
                struct { IronLIR_Block *blk; int from; } *work = NULL, item = { pb, pi + 1 };
                bool unplaced = false;
                for (int ub = 0; ub < fn->block_count; ub++)
                    for (int ui = 0; ui < fn->blocks[ub]->instr_count; ui++) {
                        IronLIR_Instr *u = fn->blocks[ub]->instrs[ui];
                        const char *g = view_keep_glue(fn, u);
                        if (!g) continue;
                        if (u->call.args[0] != slot) continue;
                        if (g[6] == 'u') {
                            if (u->call.arg_count == 1) arrput(ends, u);
                            else arrput(offers, u);
                        } else {
                            arrput(keeps, u);
                            if (u->call.arg_count != 2) unplaced = true;
                            /* What a keep holds can only be released
                             * between the keep and an end of its round. */
                            item.blk = fn->blocks[ub];
                            item.from = ui + 1;
                            arrput(work, item);
                        }
                    }
                bool may = unplaced;
                if (!may && arrlen(keeps) > 0) {
                    if (!shared) shared = iron_lir_shared_change_compute(module);
                    /* The region: everything reachable from a keep up to
                     * an end of its round. A way out of the function that
                     * passes no end, or a branch that is not followed,
                     * keeps the keeps. */
                    struct { IronLIR_BlockId key; bool value; } *seen = NULL;
                    while (arrlen(work) > 0 && !may) {
                        item = arrpop(work);
                        bool ended = false;
                        for (int ii = item.from; ii < item.blk->instr_count && !may; ii++) {
                            IronLIR_Instr *in = item.blk->instrs[ii];
                            const char *g = view_keep_glue(fn, in);
                            if (g && g[6] == 'u' && in->call.arg_count == 1 &&
                                in->call.args[0] == slot) {
                                ended = true;
                                break;
                            }
                            if (g) continue;
                            if (round_hold_glue(fn, in)) continue;
                            /* Making the view of a list writes nothing. */
                            if (in->kind == IRON_LIR_CALL && !in->call.func_decl) {
                                const char *cn = call_callee_name(fn, in);
                                if (cn && strcmp(cn, "iron_t_list_view") == 0) continue;
                            }
                            const char *mg = match_hold_glue(fn, in);
                            if (mg && ((strcmp(mg, "$match_view") == 0 && in->call.arg_count == 2) ||
                                       strcmp(mg, "$match_unview") == 0))
                                continue;
                            if (iron_lir_instr_changes_shared(module, fn, in, shared, false)) {
                                may = true;
                                break;
                            }
                            if (in->kind == IRON_LIR_JUMP || in->kind == IRON_LIR_BRANCH) {
                                IronLIR_BlockId succ[2];
                                int ns = 0;
                                if (in->kind == IRON_LIR_JUMP) succ[ns++] = in->jump.target;
                                else {
                                    succ[ns++] = in->branch.then_block;
                                    succ[ns++] = in->branch.else_block;
                                }
                                for (int k = 0; k < ns; k++) {
                                    if (hmgeti(seen, succ[k]) >= 0) continue;
                                    hmput(seen, succ[k], true);
                                    IronLIR_Block *nb = find_block(fn, succ[k]);
                                    if (!nb) { may = true; break; }
                                    item.blk = nb;
                                    item.from = 0;
                                    arrput(work, item);
                                }
                                ended = true;
                                break;
                            }
                            if (iron_lir_is_terminator(in->kind)) {
                                may = true;         /* a switch, a return: not followed */
                                break;
                            }
                        }
                        if (!ended) may = true;
                    }
                    hmfree(seen);
                }
                arrfree(work);
                if (!may) {
                    hmput(dead, start, true);
                    for (ptrdiff_t k = 0; k < arrlen(keeps); k++) hmput(dead, keeps[k], true);
                    for (ptrdiff_t k = 0; k < arrlen(ends); k++) hmput(dead, ends[k], true);
                    for (ptrdiff_t k = 0; k < arrlen(offers); k++) hmput(dead, offers[k], true);
                    bool used = false;
                    for (int ub = 0; ub < fn->block_count && !used; ub++)
                        for (int ui = 0; ui < fn->blocks[ub]->instr_count && !used; ui++) {
                            IronLIR_Instr *u = fn->blocks[ub]->instrs[ui];
                            used = u != sl && hmgeti(dead, u) < 0 && iron_lir_instr_uses_value(u, slot);
                        }
                    if (!used) {
                        hmput(dead, sl, true);
                        fn->value_table[slot] = NULL;
                    }
                }
                else if (!unplaced && arrlen(offers) > 0) {
                    /* The round keeps its keeps: where they may end early. */
                    IronLIR_Instr **under = view_keeps_settle(fn, slot, keeps, offers);
                    for (ptrdiff_t k = 0; k < arrlen(under); k++) hmput(dead, under[k], true);
                    arrfree(under);
                }
                arrfree(keeps);
                arrfree(ends);
                arrfree(offers);
            }
        }
        if (hmlen(dead) > 0) {
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                int n = 0;
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    if (hmgeti(dead, blk->instrs[ii]) >= 0) continue;
                    blk->instrs[n++] = blk->instrs[ii];
                }
                if (n != blk->instr_count) {
                    arrsetlen(blk->instrs, n);
                    blk->instr_count = n;
                }
            }
        }
        hmfree(dead);
    }
    if (shared) iron_lir_shared_change_free(shared);
}

/* ── Views read after a call that may run a function value (#2963) ───────
 * A view is a pointer and a length and pins nothing. A change of what it
 * reads that the code shows is an error of every build where the callee
 * reaches it without being given it (E0377, view_every_build in
 * borrow_structural.c). What a function value changes is not shown, nor
 * which function is behind one, so that is left to the checker, and a build
 * without it read freed memory. Here each view that may be read after such
 * a call is pinned while the call runs: `$view_pin(slot, view)` before it,
 * `$view_unpin(slot)` after it (iron_view_pin). What moves or frees the
 * bytes the view reads then stops the program.
 *
 * The calls:
 *   - a call of a function value, unless it is a lambda written in this
 *     function whose body changes nothing;
 *   - a call that is given a function value, and one of a function that
 *     makes such a call, itself or through what it calls;
 *   - a call of an interface method, of a function of a library or of a
 *     foreign function, whose body is not here (a native of the standard
 *     library runs only what it is given);
 *   - in a function that may be run by a function value (its name is used
 *     as a value, it is a lambda, it is a method an interface may run, or
 *     such a function calls it), every
 *     instruction that may change a place that is not its own: the caller
 *     that gives it a view, or the value it takes a view in, does not name
 *     it, so nobody was told of the clash;
 *   - the same in a function with two parameters that may be one place
 *     (view_pin_params_overlap, #3001).
 * None of them where the callee changes no place but its own
 * (shared_change.h). A view held across anything else is not pinned: its
 * change is shown to the checker. */
typedef struct { char *key; int value; } ViewPinFuncs;
#define VP_RUNS   1     /* may run a function value whose body is not known where it is called */
#define VP_VALUE  2     /* may be run by a function value */

static bool view_pin_type_is_func(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && t->kind == IRON_TYPE_FUNC;
}

static Iron_Type *view_pin_value_type(IronLIR_Func *fn, IronLIR_ValueId v) {
    if (v == IRON_LIR_VALUE_INVALID) return NULL;
    if (v < (IronLIR_ValueId)arrlen(fn->value_table) && fn->value_table[v]) {
        IronLIR_Instr *d = fn->value_table[v];
        return d->kind == IRON_LIR_ALLOCA ? d->alloca.alloc_type : d->type;
    }
    return v >= 1 && v <= (IronLIR_ValueId)fn->param_count ? fn->params[v - 1].type : NULL;
}

/* The function a call runs, as far as the function `fn` shows it: its name,
 * or the lambda that was made right here. */
static const char *view_pin_callee(IronLIR_Func *fn, IronLIR_Instr *in, bool *lambda) {
    const char *name = call_callee_name(fn, in);
    *lambda = false;
    if (name || in->call.func_decl) return name;
    IronLIR_ValueId fp = in->call.func_ptr;
    IronLIR_Instr *fd = fp != IRON_LIR_VALUE_INVALID && fp < (IronLIR_ValueId)arrlen(fn->value_table)
                        ? fn->value_table[fp] : NULL;
    if (!fd || fd->kind != IRON_LIR_MAKE_CLOSURE) return NULL;
    *lambda = true;
    return fd->make_closure.lifted_func_name;
}

/* May the call `in` run a function value (VP_RUNS)? */
static bool view_pin_call_runs(IronLIR_Module *module, ViewPinFuncs *funcs,
                               IronLIR_SharedChangeEntry *shared, IronLIR_Func *fn,
                               IronLIR_Instr *in) {
    bool lambda;
    const char *name = view_pin_callee(fn, in, &lambda);
    if (!name) return true;
    if (name[0] == '$') return false;
    for (int i = 0; i < in->call.arg_count; i++)
        if (view_pin_type_is_func(view_pin_value_type(fn, in->call.args[i]))) return true;
    ptrdiff_t at = shgeti(funcs, name);
    if (at >= 0) return (funcs[at].value & VP_RUNS) != 0;
    /* The runtime runs no code of the program but what it is given, and a
     * built-in that changes nothing (`range`, and `assert`, which may end
     * the program) runs none. */
    return strcmp(name, "assert") != 0 && strncmp(name, "Iron_", 5) != 0 && strncmp(name, "iron_", 5) != 0 &&
           iron_lir_instr_changes_viewed(module, fn, in, shared, false);
}

static bool view_pin_mark(ViewPinFuncs *funcs, const char *name, int what) {
    ptrdiff_t at = name ? shgeti(funcs, name) : -1;
    if (at < 0 || (funcs[at].value & what) == what) return false;
    funcs[at].value |= what;
    return true;
}

/* Is `fn` a method of an object that implements an interface, or one the
 * interface gives? A call through the interface runs it and does not name
 * it. */
static bool view_pin_of_implementor(IronLIR_Func *fn) {
    const Iron_Type *t = fn->param_count > 0 ? fn->params[0].type : NULL;
    if (t && t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
    return t && (t->kind == IRON_TYPE_INTERFACE ||
                 (t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->implements_count > 0));
}

static ViewPinFuncs *view_pin_functions(IronLIR_Module *module, IronLIR_SharedChangeEntry *shared) {
    ViewPinFuncs *funcs = NULL;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (!fn->name) continue;
        if (!fn->is_extern && fn->block_count > 0) shput(funcs, (char *)fn->name, 0);
        /* A native of the library runs no function value but one it is
         * given, except those of ml, which keep a function (the hook of a
         * gradient) and run it in a later call. (An audio callback of
         * raylib runs on a thread of its own and is `threadsafe`.) */
        else if (fn->is_runtime_stub)
            shput(funcs, (char *)fn->name, strncmp(fn->name, "mlnative_", 9) == 0 ? VP_RUNS : 0);
        else if (fn->is_library_decl)
            shput(funcs, (char *)fn->name, VP_RUNS);
    }
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;
        /* The program that links a library may have a function value run any
         * function the library gives it, which no code here shows. */
        if (view_pin_of_implementor(fn) || (g_archive_abi && fn->public_api))
            view_pin_mark(funcs, fn->name, VP_VALUE);
        struct { IronLIR_ValueId key; bool value; } *called = NULL;
        for (int bi = 0; bi < fn->block_count; bi++)
            for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                if (in->kind == IRON_LIR_CALL && !in->call.func_decl)
                    hmput(called, in->call.func_ptr, true);
                if (in->kind == IRON_LIR_MAKE_CLOSURE)
                    view_pin_mark(funcs, in->make_closure.lifted_func_name, VP_VALUE);
            }
        /* A name that is an operand of anything but its own call. */
        for (int bi = 0; bi < fn->block_count; bi++)
            for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                if (in->kind == IRON_LIR_FUNC_REF && hmgeti(called, in->id) < 0)
                    view_pin_mark(funcs, in->func_ref.func_name, VP_VALUE);
            }
        hmfree(called);
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (int fi = 0; fi < module->func_count; fi++) {
            IronLIR_Func *fn = module->funcs[fi];
            if (fn->is_extern || fn->block_count == 0) continue;
            int mine = shget(funcs, fn->name);
            for (int bi = 0; bi < fn->block_count; bi++)
                for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                    IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                    if (in->kind != IRON_LIR_CALL) continue;
                    if (!(mine & VP_RUNS) && view_pin_call_runs(module, funcs, shared, fn, in)) {
                        mine |= VP_RUNS;
                        shput(funcs, fn->name, mine);
                        changed = true;
                    }
                    bool lambda;
                    if ((mine & VP_VALUE) &&
                        view_pin_mark(funcs, view_pin_callee(fn, in, &lambda), VP_VALUE))
                        changed = true;
                }
        }
    }
    return funcs;
}

/* ── Two parameters that may be one place (#3001) ──
 * `func run(var a: Crate, var b: Crate)` takes a view of a part of `a` and
 * changes the same part of `b`. The call that writes one place twice is an
 * error of every build; one that gives two places which are one when the
 * program runs (`run(cs[i], cs[j])`, two handles to one object) is not, and
 * the function cannot tell. So it is treated as one that a function value
 * may run: a view is pinned over whatever may change a place that is not
 * the function's own. Only where a parameter that can be changed through
 * may be, hold or lie in another one, by their types. */
#define VP_TYPES 16   /* objects being looked at; past them the answer is yes */

/* Is a value of type `part`, or for a view of one of its elements, stored
 * in or reached from a value of type `t`? */
static bool view_pin_type_has(const Iron_Type *t, const Iron_Type *part,
                              const Iron_ObjectDecl **open, int depth) {
    if (!t) return true;
    if (iron_type_equals(t, part)) return true;
    switch ((int)t->kind) {
    case IRON_TYPE_NULLABLE:
        return view_pin_type_has(t->nullable.inner, part, open, depth);
    case IRON_TYPE_PTR:
        return view_pin_type_has(t->ptr.pointee, part, open, depth);
    case IRON_TYPE_RC:
        return view_pin_type_has(t->rc.inner, part, open, depth);
    case IRON_TYPE_VIEW:
        return view_pin_type_has(t->view.elem, part, open, depth);
    case IRON_TYPE_ARRAY:
        return view_pin_type_has(t->array.elem, part, open, depth);
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (!t->tuple.elem_types || view_pin_type_has(t->tuple.elem_types[i], part, open, depth))
                return true;
        return false;
    case IRON_TYPE_ENUM:
        return !t->enu.decl || t->enu.decl->has_payloads;
    case IRON_TYPE_INTERFACE:
        return true;
    case IRON_TYPE_OBJECT: {
        const Iron_ObjectDecl *od = t->object.decl;
        if (!od || od->extends_name || depth >= VP_TYPES) return true;
        if ((t->object.elem && view_pin_type_has(t->object.elem, part, open, depth)) ||
            (t->object.elem2 && view_pin_type_has(t->object.elem2, part, open, depth)))
            return true;
        for (int i = 0; i < depth; i++)
            if (open[i] == od) return false;
        open[depth] = od;
        for (int i = 0; i < od->field_count; i++) {
            const Iron_Field *f = (const Iron_Field *)od->fields[i];
            const Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached)
                                    : NULL;
            if (view_pin_type_has(ft, part, open, depth + 1)) return true;
        }
        return false;
    }
    default:
        return false;
    }
}

/* The type of what is at the place a parameter is given: behind the
 * address, the handle, the optional. */
static const Iron_Type *view_pin_place_type(const Iron_Type *t) {
    for (int i = 0; t && i < 4; i++) {
        if (t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
        else if (t->kind == IRON_TYPE_RC) t = t->rc.inner;
        else if (t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        else break;
    }
    return t;
}

static bool view_pin_params_overlap(IronLIR_Module *module, IronLIR_Func *fn) {
    const Iron_ObjectDecl *open[VP_TYPES];
    for (int i = 0; i < fn->param_count; i++) {
        const Iron_Type *given = fn->params[i].type;
        const Iron_Type *seen = given && given->kind == IRON_TYPE_NULLABLE ? given->nullable.inner
                                                                           : given;
        /* What the function may change its caller's places through. */
        bool changes = (fn->param_is_var && fn->param_is_var[i]) ||
                       (seen && (seen->kind == IRON_TYPE_RC ||
                                 (seen->kind == IRON_TYPE_VIEW && seen->view.is_mut) ||
                                 (seen->kind == IRON_TYPE_PTR && !(i == 0 && fn->is_readonly))));
        const Iron_Type *b = view_pin_place_type(given);
        /* (A writable view gives its elements other values and grows no list.) */
        if (b && b->kind == IRON_TYPE_VIEW) b = b->view.elem;
        /* (Nor does an object of numbers hold what a view reads: no change
         * of it frees or moves anything.) */
        if (!changes || (b && iron_lir_only_numbers(module, b))) continue;
        for (int k = 0; k < fn->param_count; k++) {
            if (k == i) continue;
            const Iron_Type *a = view_pin_place_type(fn->params[k].type);
            if (a && a->kind == IRON_TYPE_VIEW) {
                /* (The bytes of a String, or numbers of a list: any place
                 * that may hold one.) */
                const Iron_Type *e = a->view.elem;
                if (!e || !b || iron_type_is_numeric(e) || view_pin_type_has(b, e, open, 0) ||
                    view_pin_type_has(e, b, open, 0))
                    return true;
                continue;
            }
            if (a && (iron_type_is_numeric(a) || a->kind == IRON_TYPE_BOOL)) continue;
            if (!a || !b || view_pin_type_has(a, b, open, 0) || view_pin_type_has(b, a, open, 0))
                return true;
        }
    }
    return false;
}

/* The end of a value the function holds itself. It may have come out of the
 * place the view is of: what an element had before `xs[i] = v` gave it
 * another, what `pop()` or `take()` moved into a local. */
static bool view_pin_drops(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (in->kind != IRON_LIR_CALL) return in->kind == IRON_LIR_RC_RELEASE;
    const char *name = call_callee_name(fn, in);
    return name && strcmp(name, "$drop") == 0;
}

/* Whether a view that is read after `in` is pinned while `in` runs. */
static bool view_pin_wanted(IronLIR_Module *module, ViewPinFuncs *funcs,
                            IronLIR_SharedChangeEntry *shared, IronLIR_Func *fn, bool by_value,
                            IronLIR_Instr *in) {
    if (in->kind == IRON_LIR_CALL && view_pin_call_runs(module, funcs, shared, fn, in)) {
        bool lambda;
        const char *name = view_pin_callee(fn, in, &lambda);
        /* A body that is here says what it changes; that it runs a
         * function value it was given is one of those changes. */
        if (name && shgeti(funcs, name) >= 0) return iron_lir_shared_change_lookup(shared, name);
        if (!name) return true;
        return iron_lir_instr_changes_viewed(module, fn, in, shared, false);
    }
    switch ((int)in->kind) {
    case IRON_LIR_CALL:
    case IRON_LIR_STORE:
    case IRON_LIR_SET_FIELD:
    case IRON_LIR_SET_INDEX:
    case IRON_LIR_PTR_STORE:
    case IRON_LIR_RC_RELEASE:
        return by_value &&
               (view_pin_drops(fn, in) || iron_lir_instr_changes_viewed(module, fn, in, shared, true));
    default:
        return false;
    }
}

/* What a function does with its `var` view parameters, one bit for each of
 * the first 64: reads the view it was given; may leave that view there. */
typedef struct {
    char *key;
    struct { uint64_t reads, leaves; } value;
} ViewVarParams;

/* The views of a function: a parameter, the value of an instruction, and a
 * variable of view type (a slot), with the sets of those that may be read
 * from the start of each block on. */
typedef struct {
    IronLIR_Func *fn;
    struct { IronLIR_ValueId key; int value; } *index;
    IronLIR_ValueId *views;          /* stb_ds */
    bool            *slots;          /* stb_ds: the view is what a slot holds */
    struct { IronLIR_BlockId key; int value; } *block_at;
    uint64_t        *sets;           /* `words` for each block */
    int              words;
    /* For the pin of a whole life (#3004). `of`: a value read out of a
     * variable and read before the variable changes, which reads the
     * variable's view. A `var` view parameter is read by the caller. */
    bool             whole;
    bool             no_return;     /* (but for this question of task_var_params) */
    struct { IronLIR_ValueId key; IronLIR_ValueId value; } *of;
    ViewVarParams *var_params;          /* stb_ds, by the name of the function; not its own */
    /* The views a task captured, by the `await` that ends it (NULL: none
     * was found here), which is where the task has read them last. */
    struct { IronLIR_Instr *await; IronLIR_ValueId view; bool by_address; } *captured;   /* stb_ds */
} ViewReads;

static void view_reads_note(ViewReads *r, IronLIR_ValueId v, const Iron_Type *t, bool slot) {
    if (v == IRON_LIR_VALUE_INVALID || !t || t->kind != IRON_TYPE_VIEW || hmgeti(r->index, v) >= 0)
        return;
    hmput(r->index, v, (int)arrlen(r->views));
    arrput(r->views, v);
    arrput(r->slots, slot);
}

static void view_reads_find(ViewReads *r, IronLIR_Func *fn) {
    memset(r, 0, sizeof(*r));
    r->fn = fn;
    for (int p = 0; p < fn->param_count; p++)
        if (!fn->param_is_var || !fn->param_is_var[p])
            view_reads_note(r, (IronLIR_ValueId)(p + 1), fn->params[p].type, false);
    for (int bi = 0; bi < fn->block_count; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            bool slot = in->kind == IRON_LIR_ALLOCA;
            view_reads_note(r, in->id, slot ? in->alloca.alloc_type : in->type, slot);
        }
}

static void view_reads_free(ViewReads *r) {
    hmfree(r->index);
    arrfree(r->views);
    arrfree(r->slots);
    hmfree(r->block_at);
    hmfree(r->of);
    arrfree(r->captured);
    free(r->sets);
}

/* Does `in` give the variable `slot` another view: a store, or a call that
 * is given its address? */
static bool view_reads_gives(ViewReads *r, IronLIR_Instr *in, IronLIR_ValueId slot) {
    if (in->kind == IRON_LIR_STORE) return in->store.ptr == slot;
    for (int c = 0; in->kind == IRON_LIR_AWAIT && c < (int)arrlen(r->captured); c++)
        if (r->captured[c].await == in && r->captured[c].view == slot && r->captured[c].by_address)
            return true;                /* the task may have assigned it */
    if (in->kind != IRON_LIR_CALL) return false;
    const char *name = in->call.func_decl ? NULL : call_callee_name(r->fn, in);
    if (name && name[0] == '$') return false;
    for (int i = 0; i < in->call.arg_count; i++)
        if (in->call.args[i] == slot) return true;
    return false;
}

/* `live` holds what may be read after `in`; it is left with what may be
 * read before it. `after` (not NULL) is given what may be read once `in`
 * has run and has made its value or its store. */
static void view_reads_step(ViewReads *r, IronLIR_Instr *in, uint64_t *live, uint64_t *after) {
    IronLIR_BlockId to[2];
    int ns = 0;
    if (in->kind == IRON_LIR_JUMP) {
        to[ns++] = in->jump.target;
    } else if (in->kind == IRON_LIR_BRANCH) {
        to[ns++] = in->branch.then_block;
        to[ns++] = in->branch.else_block;
    } else if (in->kind == IRON_LIR_SWITCH) {
        to[ns++] = in->sw.default_block;
    }
    int cases = in->kind == IRON_LIR_SWITCH ? in->sw.case_count : 0;
    for (int k = 0; k < ns + cases; k++) {
        ptrdiff_t s = hmgeti(r->block_at, k < ns ? to[k] : in->sw.case_blocks[k - ns]);
        for (int w = 0; s >= 0 && w < r->words; w++)
            live[w] |= r->sets[(size_t)r->block_at[s].value * (size_t)r->words + (size_t)w];
    }
    /* A value is made once, and a store gives a slot another view: before
     * either there is nothing to read. */
    /* (The variable of a `var` parameter comes with the view it was given.) */
    bool given_slot = in->kind == IRON_LIR_ALLOCA && in->alloca.reference_param != 0;
    ptrdiff_t made = in->id != IRON_LIR_VALUE_INVALID && !given_slot ? hmgeti(r->index, in->id) : -1;
    ptrdiff_t over = in->kind == IRON_LIR_STORE ? hmgeti(r->index, in->store.ptr) : -1;
    if (over >= 0 && !r->slots[r->index[over].value]) over = -1;
    /* The length of a view is a part of it, not of what it reads: a view of
     * which nothing else is read later need not be pinned, and neither need
     * the variable it is loaded from. */
    bool reads = !(in->kind == IRON_LIR_GET_FIELD && in->field.field &&
                   strcmp(in->field.field, "len") == 0 && hmgeti(r->index, in->field.object) >= 0) &&
                 !(in->kind == IRON_LIR_LOAD && made >= 0 &&
                   !((live[r->index[made].value / 64] >> (r->index[made].value % 64)) & 1)) &&
                 /* (A copy in a variable that is not read is no read.) */
                 !(r->whole && over >= 0 &&
                   !((live[r->index[over].value / 64] >> (r->index[over].value % 64)) & 1));
    if (made >= 0) live[r->index[made].value / 64] &= ~(1ull << (r->index[made].value % 64));
    if (over >= 0) live[r->index[over].value / 64] &= ~(1ull << (r->index[over].value % 64));
    if (after) memcpy(after, live, (size_t)r->words * sizeof(uint64_t));
    if (!reads) return;
    /* The end of the cell of a variable that a lambda shares: it gives back
     * the variable, and reads nothing the view is of. */
    const char *ends = in->kind == IRON_LIR_CALL ? call_callee_name(r->fn, in) : NULL;
    if (ends && strcmp(ends, "iron_cell_release") == 0) return;
    if (r->whole && in->kind == IRON_LIR_CALL && !in->call.func_decl) {
        const char *glue = call_callee_name(r->fn, in);
        if (glue && strncmp(glue, "$view_", 6) == 0) return;    /* reads no element */
    }
    if (r->whole && !r->no_return && in->kind == IRON_LIR_RETURN)
        for (int v = 0; v < (int)arrlen(r->views); v++)
            if (r->slots[v] && r->views[v] < (IronLIR_ValueId)arrlen(r->fn->value_table) &&
                r->fn->value_table[r->views[v]] &&
                r->fn->value_table[r->views[v]]->alloca.reference_param != 0)
                live[v / 64] |= 1ull << (v % 64);
    for (int c = 0; c < (int)arrlen(r->captured); c++) {
        if (r->captured[c].await ? r->captured[c].await != in : in->kind != IRON_LIR_RETURN) continue;
        ptrdiff_t u = hmgeti(r->index, r->captured[c].view);
        if (u >= 0) live[r->index[u].value / 64] |= 1ull << (r->index[u].value % 64);
    }
    /* A variable given to a `var` parameter that the function only assigns
     * is not read there, and holds another view afterwards. */
    const char *called = r->var_params && in->kind == IRON_LIR_CALL ? call_callee_name(r->fn, in) : NULL;
    ptrdiff_t callee = called ? shgeti(r->var_params, called) : -1;
    for (int i = 0; callee >= 0 && i < in->call.arg_count && i < 64; i++) {
        ptrdiff_t u = hmgeti(r->index, in->call.args[i]);
        if (u >= 0 && r->slots[r->index[u].value] && !((r->var_params[callee].value.leaves >> i) & 1))
            live[r->index[u].value / 64] &= ~(1ull << (r->index[u].value % 64));
    }
    IronLIR_Operands ops = iron_lir_operands(in);
    IronLIR_ValueId o;
    while (iron_lir_next_operand(&ops, &o)) {
        if (callee >= 0) {
            bool read = false, given = false;
            for (int i = 0; i < in->call.arg_count; i++) {
                if (in->call.args[i] != o) continue;
                given = true;
                read = read || i >= 64 || ((r->var_params[callee].value.reads >> i) & 1);
            }
            ptrdiff_t u = hmgeti(r->index, o);
            if (given && !read && u >= 0 && r->slots[r->index[u].value]) continue;
        }
        if (r->whole && hmgeti(r->of, o) >= 0) o = hmget(r->of, o);
        ptrdiff_t u = hmgeti(r->index, o);
        if (u >= 0 && u != over) live[r->index[u].value / 64] |= 1ull << (r->index[u].value % 64);
        /* A lambda reads what it captured when it is run, which is where it
         * is given to a call and not where it is made: another argument of
         * the call is worked out in between. */
        IronLIR_Instr *d = o != IRON_LIR_VALUE_INVALID && o < (IronLIR_ValueId)arrlen(r->fn->value_table)
                           ? r->fn->value_table[o] : NULL;
        for (int c = 0; d && d->kind == IRON_LIR_MAKE_CLOSURE && c < d->make_closure.capture_count; c++) {
            ptrdiff_t held = hmgeti(r->index, d->make_closure.captures[c]);
            if (held >= 0) live[r->index[held].value / 64] |= 1ull << (r->index[held].value % 64);
        }
    }
}

static void view_reads_solve(ViewReads *r) {
    IronLIR_Func *fn = r->fn;
    r->words = ((int)arrlen(r->views) + 63) / 64;
    r->sets = calloc((size_t)fn->block_count * (size_t)r->words, sizeof(uint64_t));
    uint64_t *live = calloc((size_t)r->words, sizeof(uint64_t));
    if (!r->sets || !live) iron_oom_abort("lir_optimize.c:view_reads_solve");
    for (int bi = 0; bi < fn->block_count; bi++) hmput(r->block_at, fn->blocks[bi]->id, bi);
    for (bool changed = true; changed;) {
        changed = false;
        for (int bi = fn->block_count - 1; bi >= 0; bi--) {
            IronLIR_Block *blk = fn->blocks[bi];
            memset(live, 0, (size_t)r->words * sizeof(uint64_t));
            for (int ii = blk->instr_count - 1; ii >= 0; ii--)
                view_reads_step(r, blk->instrs[ii], live, NULL);
            for (int w = 0; w < r->words; w++) {
                uint64_t *set = &r->sets[(size_t)bi * (size_t)r->words + (size_t)w];
                if ((live[w] | *set) != *set) {
                    *set |= live[w];
                    changed = true;
                }
            }
        }
    }
    free(live);
}

/* Is view `v` the value read out of a slot that is itself in `set`? One pin
 * is enough. */
static bool view_reads_of_slot(const ViewReads *r, int v, const uint64_t *set) {
    IronLIR_ValueId id = r->views[v];
    IronLIR_Instr *d = id < (IronLIR_ValueId)arrlen(r->fn->value_table) ? r->fn->value_table[id] : NULL;
    if (r->slots[v] || !d || d->kind != IRON_LIR_LOAD) return false;
    for (int s = 0; s < (int)arrlen(r->views); s++)
        if (r->views[s] == d->load.ptr) return (set[s / 64] >> (s % 64)) & 1;
    return false;
}

/* The parameter of the callee that argument `i` of the call `in` becomes, in
 * a function of this module with a body, or NULL. */
static IronLIR_Func *view_pin_param_of(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                       int i) {
    bool lambda;
    const char *name = view_pin_callee(fn, in, &lambda);
    if (!name || lambda) return NULL;
    IronLIR_Func *cf = find_ir_func(module, name);
    if (!cf || cf->is_extern || cf->block_count == 0 || cf->param_count != in->call.arg_count) return NULL;
    return cf->param_is_var && cf->param_is_var[i] ? NULL : cf;
}

/* May `fn` run the function value it is given as parameter `p` after it has
 * changed something it does not own (#3139)? `first(a, b)` that runs `a` and
 * then `b` does not: what `a` reads is read before `b` changes it. The
 * parameter is followed through its own calls and through functions it is
 * handed to; any other use (kept, returned, captured, given to a function
 * value) is `true`, and so is a second run of `a`, which may itself be the
 * change. The slot the parameter is stored in on entry is only copied into
 * and dropped. */
static bool view_pin_param_runs_late(IronLIR_Module *module, IronLIR_SharedChangeEntry *shared,
                                     IronLIR_Func *fn, int p, int depth) {
    if (depth > 4) return true;
    IronLIR_ValueId v = (IronLIR_ValueId)(p + 1), slot = IRON_LIR_VALUE_INVALID;
    for (int pass = 0; pass < 2; pass++)
        for (int bi = 0; bi < fn->block_count; bi++)
            for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                if (pass == 0) {
                    if (in->kind != IRON_LIR_STORE || in->store.value != v) continue;
                    if (slot != IRON_LIR_VALUE_INVALID) return true;
                    slot = in->store.ptr;
                    IronLIR_Instr *d = slot < (IronLIR_ValueId)arrlen(fn->value_table)
                                       ? fn->value_table[slot] : NULL;
                    if (!d || d->kind != IRON_LIR_ALLOCA) return true;
                    continue;
                }
                IronLIR_Operands ops = iron_lir_operands(in);
                IronLIR_ValueId o;
                bool uses = false;
                while (iron_lir_next_operand(&ops, &o)) uses |= o == v || (o == slot && o != IRON_LIR_VALUE_INVALID);
                if (!uses || (in->kind == IRON_LIR_STORE && in->store.value == v)) continue;
                if (in->kind != IRON_LIR_CALL) return true;
                const char *name = call_callee_name(fn, in);
                bool glue = name && (strcmp(name, "$copy") == 0 || strcmp(name, "$drop") == 0);
                for (int i = 0; i < in->call.arg_count; i++) {
                    if (in->call.args[i] == slot && !glue) return true;
                    if (in->call.args[i] != v) continue;
                    IronLIR_Func *cf = view_pin_param_of(module, fn, in, i);
                    if (!cf || view_pin_param_runs_late(module, shared, cf, i, depth + 1)) return true;
                }
            }
    /* Is it run after a change? The flow of the views, asked of this value. */
    ViewReads r;
    memset(&r, 0, sizeof(r));
    r.fn = fn;
    hmput(r.index, v, 0);
    arrput(r.views, v);
    arrput(r.slots, false);
    view_reads_solve(&r);
    bool late = false;
    for (int bi = 0; bi < fn->block_count && !late; bi++) {
        uint64_t live = 0, after = 0;
        for (int ii = fn->blocks[bi]->instr_count - 1; ii >= 0 && !late; ii--) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            view_reads_step(&r, in, &live, &after);
            const char *name = in->kind == IRON_LIR_CALL ? call_callee_name(fn, in) : NULL;
            /* The count it takes of what it was given on entry. */
            bool entry = (in->kind == IRON_LIR_STORE && in->store.value == v) ||
                         (name && strcmp(name, "$copy") == 0 && in->call.arg_count == 1 &&
                          in->call.args[0] == slot);
            /* What the callee owns is no part of what the caller's view
             * reads: a parameter is lent, so a local of the callee is the
             * last to hold it only after another change. */
            late = after && !entry && iron_lir_instr_changes_viewed(module, fn, in, shared, true);
        }
    }
    view_reads_free(&r);
    return late;
}

/* The views the call `in` may read after a change while it runs, in `set`
 * beside those that are read after it: what a lambda written as an argument
 * captured, when the callee may run it after a change, or again
 * (`forEach`). A callee pins what it was given itself. */
static void view_reads_in_call(ViewReads *r, IronLIR_Module *module, IronLIR_SharedChangeEntry *shared,
                               IronLIR_Instr *in, uint64_t *set) {
    if (in->kind != IRON_LIR_CALL) return;
    for (int i = 0; i < in->call.arg_count; i++) {
        IronLIR_ValueId a = in->call.args[i];
        IronLIR_Instr *d = a != IRON_LIR_VALUE_INVALID && a < (IronLIR_ValueId)arrlen(r->fn->value_table)
                           ? r->fn->value_table[a] : NULL;
        int late = -1;
        for (int c = 0; d && d->kind == IRON_LIR_MAKE_CLOSURE && c < d->make_closure.capture_count; c++) {
            ptrdiff_t held = hmgeti(r->index, d->make_closure.captures[c]);
            if (held < 0) continue;
            if (late < 0) {
                IronLIR_Func *cf = view_pin_param_of(module, r->fn, in, i);
                late = !cf || view_pin_param_runs_late(module, shared, cf, i, 0);
            }
            if (late) set[r->index[held].value / 64] |= 1ull << (r->index[held].value % 64);
        }
    }
}

/* Is view `v` one of bytes (`Bytes`, `ViewMut[UInt8]`)? */
static bool view_reads_byte_view(const ViewReads *r, int v) {
    IronLIR_ValueId id = r->views[v];
    IronLIR_Instr *d = id < (IronLIR_ValueId)arrlen(r->fn->value_table) ? r->fn->value_table[id] : NULL;
    const Iron_Type *t = r->slots[v] ? d->alloca.alloc_type : view_pin_value_type(r->fn, id);
    return t && t->kind == IRON_TYPE_VIEW && t->view.elem &&
           (t->view.elem->kind == IRON_TYPE_UINT8 || t->view.elem->kind == IRON_TYPE_INT8);
}

static bool view_reads_of_bytes(const ViewReads *r, const uint64_t *set) {
    for (int v = 0; v < (int)arrlen(r->views); v++)
        if (((set[v / 64] >> (v % 64)) & 1) && view_reads_byte_view(r, v)) return true;
    return false;
}

/* Takes the views of bytes out of `set`: the instruction changes nothing
 * they can read (iron_lir_instr_changes_bytes, #3508). */
static void view_reads_leave_bytes(const ViewReads *r, uint64_t *set) {
    for (int v = 0; v < (int)arrlen(r->views); v++)
        if (view_reads_byte_view(r, v)) set[v / 64] &= ~(1ull << (v % 64));
}

static void view_pin_glue(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Block *blk, const char *name,
                          IronLIR_ValueId slot, IronLIR_ValueId view, Iron_Span span) {
    if (view != IRON_LIR_VALUE_INVALID) module->pins_views = true;
    IronLIR_Instr *ref = iron_lir_func_ref(fn, blk, name, NULL, span);
    IronLIR_ValueId args[2] = { slot, view };
    IronLIR_Instr *call = iron_lir_call(fn, blk, NULL, ref->id, args,
                                        view == IRON_LIR_VALUE_INVALID ? 1 : 2, NULL, span);
    /* The slot is given by its address: it holds a pointer, whatever values
     * the function is seen to store in it (value_range.c). */
    call->call.self_by_addr = true;
}

void iron_lir_pin_views_over_calls(IronLIR_Module *module) {
    if (!module) return;
    ViewPinFuncs *funcs = NULL;
    IronLIR_SharedChangeEntry *shared = NULL;
    IronLIR_SharedChangeEntry *bytes = NULL;    /* for the views of bytes */
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;
        ViewReads r;
        view_reads_find(&r, fn);
        int nv = (int)arrlen(r.views);
        if (nv == 0) {
            view_reads_free(&r);
            continue;
        }
        if (!shared) shared = iron_lir_viewed_change_compute(module);
        if (!funcs) funcs = view_pin_functions(module, shared);
        bool by_value = (shget(funcs, fn->name) & VP_VALUE) != 0 || view_pin_params_overlap(module, fn);
        /* The instructions a view is pinned over, each with the views that
         * are read after it. */
        struct { IronLIR_Instr *key; uint64_t *value; } *over = NULL;
        IronLIR_ValueId *slot_of = NULL;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            int wanted = 0;
            for (int ii = 0; ii < blk->instr_count; ii++)
                wanted += view_pin_wanted(module, funcs, shared, fn, by_value, blk->instrs[ii]);
            if (wanted == 0) continue;
            if (!r.sets) view_reads_solve(&r);
            uint64_t *live = calloc((size_t)r.words, sizeof(uint64_t));
            if (!live) iron_oom_abort("lir_optimize.c:iron_lir_pin_views_over_calls");
            for (int ii = blk->instr_count - 1; ii >= 0; ii--) {
                IronLIR_Instr *in = blk->instrs[ii];
                uint64_t *after = NULL;
                if (view_pin_wanted(module, funcs, shared, fn, by_value, in)) {
                    after = calloc((size_t)r.words, sizeof(uint64_t));
                    if (!after) iron_oom_abort("lir_optimize.c:iron_lir_pin_views_over_calls");
                }
                view_reads_step(&r, in, live, after);
                if (after) view_reads_in_call(&r, module, shared, in, after);
                if (after && view_reads_of_bytes(&r, after)) {
                    if (!bytes) bytes = iron_lir_bytes_change_compute(module);
                    if (!iron_lir_instr_changes_bytes(module, fn, in, bytes))
                        view_reads_leave_bytes(&r, after);
                }
                if (after) hmput(over, in, after);
            }
            free(live);
        }
        /* A slot for the pin of each such view, at the start of the function. */
        for (int v = 0; v < nv; v++) {
            bool pinned = false;
            for (ptrdiff_t k = 0; k < hmlen(over) && !pinned; k++)
                pinned = ((over[k].value[v / 64] >> (v % 64)) & 1) &&
                         !view_reads_of_slot(&r, v, over[k].value);
            arrput(slot_of, IRON_LIR_VALUE_INVALID);
            if (!pinned) continue;
            IronLIR_Block *entry = fn->blocks[0];
            slot_of[v] = iron_lir_alloca(fn, entry, iron_type_make_primitive(IRON_TYPE_INT),
                                         "__view_pin", entry->instrs[0]->span)->id;
            IronLIR_Instr *slot = arrpop(entry->instrs);
            arrins(entry->instrs, 0, slot);
        }
        for (int bi = 0; bi < fn->block_count && hmlen(over) > 0; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            IronLIR_Instr **old = blk->instrs;
            int count = blk->instr_count;
            blk->instrs = NULL;
            blk->instr_count = 0;
            for (int ii = 0; ii < count; ii++) {
                IronLIR_Instr *in = old[ii];
                ptrdiff_t at = hmgeti(over, in);
                const uint64_t *set = at >= 0 ? over[at].value : NULL;
                for (int v = 0; set && v < nv; v++) {
                    if (!((set[v / 64] >> (v % 64)) & 1) || view_reads_of_slot(&r, v, set)) continue;
                    IronLIR_ValueId view = r.views[v];
                    if (r.slots[v])
                        view = iron_lir_load(fn, blk, view, fn->value_table[view]->alloca.alloc_type,
                                             in->span)->id;
                    view_pin_glue(module, fn, blk, "$view_pin", slot_of[v], view, in->span);
                }
                arrput(blk->instrs, in);
                blk->instr_count = (int)arrlen(blk->instrs);
                for (int v = nv - 1; set && v >= 0; v--)
                    if (((set[v / 64] >> (v % 64)) & 1) && !view_reads_of_slot(&r, v, set))
                        view_pin_glue(module, fn, blk, "$view_unpin", slot_of[v], IRON_LIR_VALUE_INVALID, in->span);
            }
            arrfree(old);
        }
        for (ptrdiff_t k = 0; k < hmlen(over); k++) free(over[k].value);
        hmfree(over);
        arrfree(slot_of);
        view_reads_free(&r);
    }
    shfree(funcs);
    if (shared) iron_lir_shared_change_free(shared);
    if (bytes) iron_lir_shared_change_free(bytes);
}

/* ── Views whose source a running task may change (#3004) ────────────────
 * The block of a task runs beside the code that started it, and nothing in
 * that code says when: the handle may be awaited out of a list, a field or
 * a parameter, or the task may only answer over a channel. The view check
 * ends the views a block changes at the `spawn` and at an `await` that
 * names it (view_check.c); for every other task a default build kept
 * reading the bytes the task had freed.
 *
 * So a view is pinned from where it is taken to where it is last read
 * (`$view_pin(slot, view, slot)`, `$view_unpin(slot)`; the pin of #2963)
 * when what it is a view of is a place that other threads reach and that
 * code which may run beside the function changes. A task that frees or
 * moves what the view reads, or takes an element it reads out of its
 * place, stops the program. A task that changes something else, that has
 * ended before the view is taken, or that waits (for a lock, a message)
 * until the view has been read, runs.
 *
 * Which views are pinned is decided from above: a view pinned without need
 * costs the pin and stops nothing, since the stop is at the release of the
 * very bytes it reads. A program that starts no task, and calls no library
 * that could start one, has none.
 *
 *   - `tasks`: the functions a task may run (the blocks of `spawn` and of
 *     `parallel for` and what they call). A function of the program that
 *     is one of these runs beside all other code, any other beside those.
 *   - `ended[1]`, `ended[0]`: what these functions change, and what all
 *     do: the globals by name, and the types of what they may free or move
 *     in a place that is not their own.
 *   - `params`: the parameters given by address (and the ones nothing
 *     keeps for the call, a `nocopy` object and a view) that may name a
 *     place other threads reach. */
typedef struct {
    struct { char *key; bool value; } *globals;
    struct { char *key; bool value; } *types;
    struct { const void *key; bool value; } *seen;      /* objects and enums whose parts are in `types` */
    bool any;                                           /* something that is not known */
} TaskEnds;

/* Of a function: the slots shared with a closure or a task (a counted cell,
 * a variable a lifted function names in its environment, one whose address
 * is put in an environment), and for the slot of a parameter and the
 * variable of a `for` loop what is stored there: they hold its bytes.
 * `lent`: the same for a slot that is given the bytes of a place and no
 * copy of what they own (`$copy`), as the subject of a `match` is: a
 * payload an arm views is what the place owns (#3109). */
typedef struct {
    struct { IronLIR_ValueId key; bool value; } *shared;
    struct { IronLIR_ValueId key; IronLIR_ValueId value; } *from;
    struct { IronLIR_ValueId key; IronLIR_ValueId value; } *lent;
} TaskSlots;

typedef struct { char *key; int *value; } TaskMethods;

typedef struct {
    IronLIR_Module *module;
    Iron_Arena     *arena;
    TaskSlots      *slots;                              /* by function */
    int            *values;                             /* stb_ds: the functions used as a value */
    TaskMethods    *methods;                            /* the functions by the last word of their name */
    ViewPinFuncs   *funcs;                              /* VP_VALUE: may be run by a function value */
    struct { char *key; int value; } *at;               /* index into module->funcs */
    bool     *tasks;
    bool    **params;                                   /* [function][parameter] */
    bool     *read;                                     /* while `params` is found: not to be read again */
    bool      library;                                  /* its functions are called from outside */
    /* Where only a library can start a task, a view is pinned over a call by
     * the function that is given it, up to its own last read (#2963: a
     * function that has read the view may change what it is of). A library
     * does not know which program calls it: its functions pin what they are
     * given, and it holds its own views over its calls as well. */
    bool      own_params;                               /* a function pins the views it is given */
    bool      hands;                                    /* and the caller lets go of them there */
    TaskEnds  ended[2];
    ViewVarParams *var_params;
    TaskEnds  aside[2];     /* the part of it done through a ViewMut or a pointer: no name says of what */
} TaskViews;

typedef enum { TR_LOCAL, TR_GLOBAL, TR_SHARED, TR_HANDLE, TR_PARAM, TR_VIEW } TaskRootKind;
typedef struct { TaskRootKind kind; const char *name; IronLIR_ValueId id; int param; } TaskRoot;

static IronLIR_Instr *task_def(IronLIR_Func *fn, IronLIR_ValueId v) {
    return v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(fn->value_table)
           ? fn->value_table[v] : NULL;
}

static bool task_is_handle(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC || t->kind == IRON_TYPE_PTR);
}

/* A capture that is the variable of the function around the closure, not a
 * value of its own. */
static bool task_capture_by_address(const Iron_CaptureEntry *cap) {
    return cap->is_mutable || cap->is_borrowed;
}

/* The value a hold yields is the one it was given (iron_lir_hold_yields). */
static IronLIR_ValueId task_yielded(IronLIR_Func *fn, const IronLIR_Instr *d) {
    return d->kind == IRON_LIR_CALL && iron_lir_hold_yields(fn, d)
           ? d->call.args[d->call.arg_count - 1] : IRON_LIR_VALUE_INVALID;
}

/* Is `v` read out of a place, with nothing copied? */
static bool task_reads_place(IronLIR_Func *fn, IronLIR_ValueId v) {
    IronLIR_Instr *d = task_def(fn, v);
    if (!d) return v >= 1 && v <= (IronLIR_ValueId)fn->param_count;
    switch ((int)d->kind) {
    case IRON_LIR_LOAD: case IRON_LIR_GET_FIELD: case IRON_LIR_GET_INDEX:
    case IRON_LIR_CAST: case IRON_LIR_PTR_LOAD:
        return true;
    default:
        return task_yielded(fn, d) != IRON_LIR_VALUE_INVALID;
    }
}

static void task_find_slots(IronLIR_Func *fn, TaskSlots *s) {
    for (int bi = 0; bi < fn->block_count; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            const IronLIR_ValueId *ids = NULL;
            const Iron_CaptureEntry *caps = NULL;
            int n = 0;
            switch ((int)in->kind) {
            case IRON_LIR_ALLOCA:
                if (in->alloca.is_boxed) hmput(s->shared, in->id, true);
                for (int c = 0; fn->capture_metadata && c < fn->capture_count; c++)
                    if (task_capture_by_address(&fn->capture_metadata[c]) && fn->capture_metadata[c].name &&
                        in->alloca.name_hint &&
                        strcmp(fn->capture_metadata[c].name, in->alloca.name_hint) == 0)
                        hmput(s->shared, in->id, true);
                break;
            case IRON_LIR_STORE: {
                IronLIR_Instr *d = task_def(fn, in->store.ptr);
                bool param = in->store.value >= 1 && in->store.value <= (IronLIR_ValueId)fn->param_count;
                if (d && d->kind == IRON_LIR_ALLOCA && in->store.value != in->store.ptr &&
                    (param || d->alloca.for_variable) && hmgeti(s->from, in->store.ptr) < 0)
                    hmput(s->from, in->store.ptr, in->store.value);
                else if (d && d->kind == IRON_LIR_ALLOCA && !d->alloca.global_name &&
                         d->alloca.reference_param == 0 && hmgeti(s->lent, in->store.ptr) < 0 && task_reads_place(fn, in->store.value))
                    hmput(s->lent, in->store.ptr, in->store.value);
                break;
            }
            case IRON_LIR_SPAWN:
                ids = in->spawn.captures; caps = in->spawn.capture_metadata; n = in->spawn.capture_count;
                break;
            case IRON_LIR_MAKE_CLOSURE:
                ids = in->make_closure.captures; caps = in->make_closure.capture_metadata;
                n = in->make_closure.capture_count;
                break;
            case IRON_LIR_PARALLEL_FOR:
                ids = in->parallel_for.captures; caps = in->parallel_for.capture_metadata;
                n = in->parallel_for.capture_count;
                break;
            default:
                break;
            }
            for (int c = 0; ids && c < n; c++)
                if (!caps || task_capture_by_address(&caps[c])) hmput(s->shared, ids[c], true);
        }
    for (int bi = 0; hmlen(s->lent) > 0 && bi < fn->block_count; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            const char *n = in->kind == IRON_LIR_CALL && !in->call.func_decl ? call_callee_name(fn, in) : NULL;
            if (n && strcmp(n, "$copy") == 0 && in->call.arg_count > 0)
                (void)hmdel(s->lent, in->call.args[0]);
        }
}

/* A parameter whose parts are the caller's own though it is given by value.
 * A call keeps a String it is given, and the buffer of a list, but not what
 * the elements own: `l[0].bytes()` reads a text the caller's list has let go
 * once its element is assigned. A `nocopy` object is not kept at all. */
static bool task_type_unkept(const Iron_Type *t) {
    if (!t) return true;
    switch ((int)t->kind) {
    case IRON_TYPE_ARRAY: case IRON_TYPE_NULLABLE: case IRON_TYPE_OBJECT:
    case IRON_TYPE_ENUM: case IRON_TYPE_TUPLE: case IRON_TYPE_INTERFACE:
        return true;
    default:
        return false;
    }
}

/* The place `v` is read from, through fields, elements and reads. */
static TaskRoot task_root(TaskViews *tv, int fi, IronLIR_ValueId v) {
    IronLIR_Func *fn = tv->module->funcs[fi];
    TaskSlots *slots = &tv->slots[fi];
    TaskRoot r = { TR_LOCAL, NULL, v, -1 };
    for (int guard = 0; guard < 256; guard++) {
        r.id = v;
        IronLIR_Instr *d = task_def(fn, v);
        const Iron_Type *t = view_pin_value_type(fn, v);
        if (t && t->kind == IRON_TYPE_VIEW) { r.kind = TR_VIEW; return r; }
        if (guard > 0 && task_is_handle(t)) { r.kind = TR_HANDLE; return r; }
        if (!d) {
            if (v >= 1 && v <= (IronLIR_ValueId)fn->param_count) {
                r.param = (int)v - 1;
                if (task_type_unkept(t) || (v == 1 && fn->is_mut_receiver_method) ||
                    (fn->param_is_var && fn->param_is_var[v - 1]))
                    r.kind = TR_PARAM;
            }
            return r;
        }
        switch ((int)d->kind) {
        case IRON_LIR_ALLOCA:
            if (d->alloca.global_name) { r.kind = TR_GLOBAL; r.name = d->alloca.global_name; return r; }
            if (d->alloca.reference_param != 0) {
                r.kind = TR_PARAM;
                r.param = (int)d->alloca.reference_param - 1;
                if (r.param >= fn->param_count) r.kind = TR_HANDLE;
                return r;
            }
            if (hmgeti(slots->shared, v) >= 0) { r.kind = TR_SHARED; return r; }
            if (hmgeti(slots->from, v) >= 0) v = hmget(slots->from, v);
            else if (hmgeti(slots->lent, v) >= 0) v = hmget(slots->lent, v);
            else return r;
            break;
        case IRON_LIR_LOAD:      v = d->load.ptr; break;
        case IRON_LIR_GET_FIELD: v = d->field.object; break;
        case IRON_LIR_GET_INDEX: v = d->index.array; break;
        case IRON_LIR_CAST:      v = d->cast.value; break;
        case IRON_LIR_PTR_LOAD:
        case IRON_LIR_ADDR_OF:
        case IRON_LIR_PTR_OFFSET:
            r.kind = TR_HANDLE;
            return r;
        default: {
            IronLIR_ValueId given = task_yielded(fn, d);
            if (given == IRON_LIR_VALUE_INVALID) return r;
            v = given;
            break;
        }
        }
    }
    r.kind = TR_HANDLE;
    return r;
}

/* ── What a function may free or move ────────────────────────────────── */

static void task_ends_type(TaskViews *tv, TaskEnds *e, const Iron_Type *t) {
    if (e->any) return;
    if (!t) { e->any = true; return; }
    if (iron_type_is_numeric(t)) return;
    switch ((int)t->kind) {
    case IRON_TYPE_BOOL: case IRON_TYPE_NULL: case IRON_TYPE_VOID:
    case IRON_TYPE_VIEW: case IRON_TYPE_SIMD: case IRON_TYPE_WEAK_RC:
        return;
    case IRON_TYPE_STRING:
        shput(e->types, "String", true);
        return;
    case IRON_TYPE_NULLABLE:
        task_ends_type(tv, e, t->nullable.inner);
        return;
    case IRON_TYPE_RC:
        task_ends_type(tv, e, t->rc.inner);
        return;
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            task_ends_type(tv, e, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL);
        return;
    case IRON_TYPE_ARRAY:
        /* (A bounded vector may get shorter, #3167.) */
        if (t->array.size < 0 || t->array.is_bounded)
            shput(e->types, (char *)iron_type_to_string(t, tv->arena), true);
        task_ends_type(tv, e, t->array.elem);
        return;
    case IRON_TYPE_ENUM: {
        const Iron_EnumDecl *ed = t->enu.decl;
        if (!ed || (ed->has_payloads && !t->enu.variant_payload_types)) { e->any = true; return; }
        if (!ed->has_payloads || hmgeti(e->seen, (const void *)t) >= 0) return;
        hmput(e->seen, (const void *)t, true);
        for (int j = 0; j < ed->variant_count; j++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[j];
            for (int k = 0; ev && k < ev->payload_count; k++)
                task_ends_type(tv, e, t->enu.variant_payload_types[j]
                                      ? t->enu.variant_payload_types[j][k] : NULL);
        }
        return;
    }
    case IRON_TYPE_OBJECT: {
        const Iron_ObjectDecl *od = t->object.decl;
        if (!od) { e->any = true; return; }
        if (t->object.elem) task_ends_type(tv, e, t->object.elem);
        if (t->object.elem2) task_ends_type(tv, e, t->object.elem2);
        if (od->name && strcmp(od->name, "StringBuilder") == 0) {
            shput(e->types, "StringBuilder", true);
            return;
        }
        if (od->extends_name || od->generic_param_count > 0) {
            if (!t->object.elem) e->any = true;
            return;
        }
        if (hmgeti(e->seen, (const void *)od) >= 0) return;
        hmput(e->seen, (const void *)od, true);
        for (int i = 0; i < od->field_count; i++) {
            const Iron_Field *f = (const Iron_Field *)od->fields[i];
            task_ends_type(tv, e, f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL);
        }
        return;
    }
    default:
        e->any = true;      /* an interface value, a function value, a pointer */
        return;
    }
}

/* A change of the place `v`, in which something of type `t` ends. */
static void task_ends_place(TaskViews *tv, TaskEnds *e, int fi, IronLIR_ValueId v, const Iron_Type *t) {
    TaskRoot r = task_root(tv, fi, v);
    if (r.kind == TR_LOCAL) return;
    TaskEnds own = { .any = false };
    task_ends_type(tv, &own, t);
    bool owns = own.any || shlen(own.types) > 0;
    shfree(own.types);
    hmfree(own.seen);
    if (!owns) return;                  /* numbers written where they lie move nothing */
    if (r.kind == TR_GLOBAL) shput(e->globals, (char *)r.name, true);
    if (r.kind == TR_VIEW || r.kind == TR_HANDLE) task_ends_type(tv, &tv->aside[e - tv->ended], t);
    task_ends_type(tv, e, t);
}

static const Iron_Type *task_place_type(IronLIR_Func *fn, IronLIR_ValueId place, IronLIR_ValueId value) {
    const Iron_Type *vt = view_pin_value_type(fn, value);
    /* (`null` written over a value says nothing of what was there.) */
    return vt && vt->kind != IRON_TYPE_NULL ? vt : view_pin_value_type(fn, place);
}

/* The natives that make a view or ask a length: they change nothing. */
static bool task_native_reads(const char *n) {
    static const char *const reads[] = {
        "iron_string_bytes", "iron_t_list_view", "iron_t_bvec_view", "iron_sb_len", "iron_sb_bytes",
        "iron_task_wrap", "println", "print", "__hash.get", "__hash.has", "__hash.len", NULL };
    for (int i = 0; reads[i]; i++)
        if (strcmp(n, reads[i]) == 0) return true;
    return false;
}

static int task_func_at(TaskViews *tv, const char *name) {
    ptrdiff_t at = name ? shgeti(tv->at, name) : -1;
    if (at < 0) return -1;
    IronLIR_Func *f = tv->module->funcs[tv->at[at].value];
    return f->is_extern || f->block_count == 0 ? -1 : tv->at[at].value;
}

static void task_ends_instr(TaskViews *tv, TaskEnds *e, int fi, IronLIR_Instr *in) {
    IronLIR_Func *fn = tv->module->funcs[fi];
    switch ((int)in->kind) {
    case IRON_LIR_STORE:
        /* (The bytes of a place written to a slot of the function's own.) */
        if (hmgeti(tv->slots[fi].lent, in->store.ptr) >= 0 &&
            hmgeti(tv->slots[fi].shared, in->store.ptr) < 0)
            return;
        task_ends_place(tv, e, fi, in->store.ptr, task_place_type(fn, in->store.ptr, in->store.value));
        return;
    case IRON_LIR_SET_FIELD:
        task_ends_place(tv, e, fi, in->field.object, task_place_type(fn, in->field.object, in->field.value));
        return;
    case IRON_LIR_SET_INDEX:
        task_ends_place(tv, e, fi, in->index.array, task_place_type(fn, in->index.array, in->index.value));
        return;
    case IRON_LIR_PTR_STORE:
        task_ends_type(tv, e, view_pin_value_type(fn, in->ptr_store.value));
        task_ends_type(tv, &tv->aside[e - tv->ended], view_pin_value_type(fn, in->ptr_store.value));
        return;
    case IRON_LIR_RC_RELEASE: {
        const Iron_Type *t = view_pin_value_type(fn, in->rc_release.target);
        task_ends_type(tv, e, t);
        return;
    }
    case IRON_LIR_FREE:
    case IRON_LIR_ARENA_POP:
        e->any = true;
        return;
    case IRON_LIR_CALL: {
        const char *name = call_callee_name(fn, in);
        if (name && name[0] == '$') {
            if (strcmp(name, "$drop") == 0 && in->call.arg_count == 1)
                task_ends_place(tv, e, fi, in->call.args[0], view_pin_value_type(fn, in->call.args[0]));
            return;
        }
        int callee = task_func_at(tv, name);
        if (callee < 0 && name && task_native_reads(name)) return;
        for (int i = 0; i < in->call.arg_count; i++) {
            /* A function of the program changes what it is given by
             * address; its own body says so for the types, and this is
             * where a global has its name. A native may change the
             * receiver it is given. */
            bool by_addr = (i == 0 && in->call.self_by_addr) ||
                           (in->call.args_by_addr && in->call.args_by_addr[i]) ||
                           (callee >= 0 && tv->module->funcs[callee]->param_is_var &&
                            i < tv->module->funcs[callee]->param_count &&
                            tv->module->funcs[callee]->param_is_var[i]) ||
                           (callee >= 0 && i == 0 && tv->module->funcs[callee]->is_mut_receiver_method);
            const Iron_Type *t = view_pin_value_type(fn, in->call.args[i]);
            if (callee < 0 && t && t->kind == IRON_TYPE_VIEW && t->view.is_mut)
                t = t->view.elem;           /* a native writes the elements it is lent */
            if (by_addr || callee < 0) task_ends_place(tv, e, fi, in->call.args[i], t);
        }
        return;
    }
    default:
        return;
    }
}

static bool task_type_ended(TaskViews *tv, TaskEnds *e, const Iron_Type *t) {
    if (e->any || !t) return true;
    if (t->kind == IRON_TYPE_STRING) return shgeti(e->types, "String") >= 0;
    if (t->kind == IRON_TYPE_ARRAY && t->array.size < 0 && !t->array.is_bounded)
        return shgeti(e->types, iron_type_to_string(t, tv->arena)) >= 0;
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
        strcmp(t->object.decl->name, "StringBuilder") == 0)
        return shgeti(e->types, "StringBuilder") >= 0;
    return shlen(e->types) > 0;     /* elements that lie in what holds them */
}

/* ── Which functions, which parameters ───────────────────────────────── */

/* Calls `what` for each function of the module that `in` may run. */
typedef void (*TaskCallee)(TaskViews *tv, int func, void *arg);
static void task_callees(TaskViews *tv, IronLIR_Func *fn, IronLIR_Instr *in, TaskCallee what, void *arg) {
    if (in->kind == IRON_LIR_SPAWN || in->kind == IRON_LIR_PARALLEL_FOR) {
        int at = task_func_at(tv, in->kind == IRON_LIR_SPAWN ? in->spawn.lifted_func_name
                                                             : in->parallel_for.chunk_func_name);
        if (at >= 0) what(tv, at, arg);
        return;
    }
    if (in->kind != IRON_LIR_CALL) return;
    bool lambda;
    const char *name = view_pin_callee(fn, in, &lambda);
    int at = task_func_at(tv, name);
    if (at >= 0) { what(tv, at, arg); return; }
    if (name && name[0] == '$') return;
    bool given = false;
    for (int i = 0; i < in->call.arg_count; i++)
        given = given || view_pin_type_is_func(view_pin_value_type(fn, in->call.args[i]));
    ptrdiff_t known = name ? shgeti(tv->at, name) : -1;
    bool native = name && (strncmp(name, "Iron_", 5) == 0 || strncmp(name, "iron_", 5) == 0 ||
                           strncmp(name, "__", 2) == 0 ||
                           (known >= 0 && tv->module->funcs[tv->at[known].value]->is_runtime_stub));
    if (native && !given) return;
    /* A function value, or one a native or a function that is not here is
     * given: any function that is used as a value. The dispatcher of an
     * interface (`shape_area`): any method whose name ends in the same
     * word. */
    for (ptrdiff_t k = 0; k < arrlen(tv->values); k++) what(tv, tv->values[k], arg);
    const char *method = name && !native ? strrchr(name, '_') : NULL;
    ptrdiff_t m = method ? shgeti(tv->methods, method) : -1;
    for (ptrdiff_t k = 0; m >= 0 && k < arrlen(tv->methods[m].value); k++)
        what(tv, tv->methods[m].value[k], arg);
}

static void task_reach(TaskViews *tv, int func, void *arg) {
    int **work = arg;
    if (tv->tasks[func]) return;
    tv->tasks[func] = true;
    arrput(*work, func);
}

/* The views of a function that may be of a place other threads reach: a
 * set of the values and slots that hold one. `risk` (not NULL): only those
 * whose source the code that runs beside the function may end. */
typedef struct { IronLIR_ValueId key; bool value; } TaskTaint;

static bool task_root_shared(TaskViews *tv, int fi, const TaskRoot *r, TaskTaint *shared) {
    switch (r->kind) {
    case TR_GLOBAL: case TR_SHARED: case TR_HANDLE: return true;
    case TR_PARAM:  return tv->params[fi] && tv->params[fi][r->param];
    case TR_VIEW:   return hmgeti(shared, r->id) >= 0;
    case TR_LOCAL:  return false;
    }
    return true;
}

static bool task_root_at_risk(TaskViews *tv, int fi, const TaskRoot *r, TaskTaint *shared,
                              const Iron_Type *t) {
    TaskEnds *e = &tv->ended[tv->tasks[fi] ? 0 : 1];
    if (!task_root_shared(tv, fi, r, shared)) return false;
    if (r->kind == TR_GLOBAL) {
        if (shgeti(e->globals, r->name) >= 0) return true;
        const TaskEnds *aside = &tv->aside[tv->tasks[fi] ? 0 : 1];
        if (aside->any || shlen(aside->types) > 0) return task_type_ended(tv, &tv->aside[tv->tasks[fi] ? 0 : 1], t);
        /* A global of a library: its functions change it. */
        for (int g = 0; g < tv->module->global_count; g++)
            if (tv->module->globals[g].name && strcmp(tv->module->globals[g].name, r->name) == 0)
                return tv->module->globals[g].is_library_decl;
        return false;
    }
    return task_type_ended(tv, e, t);
}

/* Is `in` a native that makes a view of a view it is given and of nothing
 * the elements own? */
static bool task_view_of_view(IronLIR_Func *fn, IronLIR_Instr *in) {
    const char *n = in->kind == IRON_LIR_CALL && !in->call.func_decl ? call_callee_name(fn, in) : NULL;
    return n && (strncmp(n, "iron_view_", 10) == 0 || strncmp(n, "iron_t_view_", 12) == 0);
}

static bool task_taint_add(TaskTaint **set, IronLIR_ValueId v) {
    if (v == IRON_LIR_VALUE_INVALID || hmgeti(*set, v) >= 0) return false;
    hmput(*set, v, true);
    return true;
}

static void task_taints(TaskViews *tv, int fi, TaskTaint **shared, TaskTaint **risk) {
    IronLIR_Func *fn = tv->module->funcs[fi];
    for (int p = 0; tv->params[fi] && p < fn->param_count; p++)
        if (tv->params[fi][p] && fn->params[p].type && fn->params[p].type->kind == IRON_TYPE_VIEW) {
            task_taint_add(shared, (IronLIR_ValueId)(p + 1));
            if (tv->own_params && !(fn->param_is_var && fn->param_is_var[p]))
                task_taint_add(risk, (IronLIR_ValueId)(p + 1));
        }
    for (bool changed = true; changed;) {
        changed = false;
        for (int bi = 0; bi < fn->block_count; bi++)
            for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                if (in->kind == IRON_LIR_ALLOCA) {
                    IronLIR_ValueId p = in->alloca.reference_param;
                    if (p >= 1 && p <= (IronLIR_ValueId)fn->param_count &&
                        hmgeti(*shared, p) >= 0 && task_taint_add(shared, in->id))
                        changed = true;
                    continue;
                }
                IronLIR_ValueId to = IRON_LIR_VALUE_INVALID, from = IRON_LIR_VALUE_INVALID;
                if (in->kind == IRON_LIR_STORE) { to = in->store.ptr; from = in->store.value; }
                else if (in->kind == IRON_LIR_LOAD) { to = in->id; from = in->load.ptr; }
                if (from != IRON_LIR_VALUE_INVALID) {
                    if (hmgeti(*shared, from) >= 0 && task_taint_add(shared, to)) changed = true;
                    if (hmgeti(*risk, from) >= 0 && task_taint_add(risk, to)) changed = true;
                    continue;
                }
                if (in->kind != IRON_LIR_CALL) continue;
                bool makes = in->type && in->type->kind == IRON_TYPE_VIEW;
                bool any_shared = false, any_risk = false;
                bool within = task_view_of_view(fn, in);
                for (int i = 0; i < in->call.arg_count; i++) {
                    IronLIR_ValueId a = in->call.args[i];
                    const Iron_Type *t = view_pin_value_type(fn, a);
                    if (t && t->kind == IRON_TYPE_VIEW) {
                        any_shared = any_shared || hmgeti(*shared, a) >= 0;
                        any_risk = any_risk || hmgeti(*risk, a) >= 0 ||
                                   (!within && hmgeti(*shared, a) >= 0);
                        continue;
                    }
                    if (!t || (t->kind != IRON_TYPE_STRING && t->kind != IRON_TYPE_ARRAY &&
                               t->kind != IRON_TYPE_OBJECT))
                        continue;
                    TaskRoot r = task_root(tv, fi, a);
                    any_shared = any_shared || task_root_shared(tv, fi, &r, *shared);
                    any_risk = any_risk || task_root_at_risk(tv, fi, &r, *shared, t);
                }
                if (makes) {
                    if (any_shared && task_taint_add(shared, in->id)) changed = true;
                    if (any_risk && task_taint_add(risk, in->id)) changed = true;
                    continue;
                }
                /* A variable of view type given by address: the function
                 * may leave a view of anything it reaches in it. */
                if (within || (call_callee_name(fn, in) && call_callee_name(fn, in)[0] == '$')) continue;
                for (int i = 0; i < in->call.arg_count; i++) {
                    IronLIR_Instr *d = task_def(fn, in->call.args[i]);
                    if (!d || d->kind != IRON_LIR_ALLOCA || !d->alloca.alloc_type ||
                        d->alloca.alloc_type->kind != IRON_TYPE_VIEW)
                        continue;
                    if (task_taint_add(shared, d->id)) changed = true;
                    if (task_taint_add(risk, d->id)) changed = true;
                }
            }
    }
}

/* The parameters of what `in` may run that are given a shared place. */
typedef struct { IronLIR_Func *fn; int fi; IronLIR_Instr *in; TaskTaint *shared; bool exact; } TaskGiven;

static void task_give(TaskViews *tv, int func, void *arg) {
    TaskGiven *g = arg;
    IronLIR_Func *f = tv->module->funcs[func];
    bool any = false;
    for (int i = 0; i < g->in->call.arg_count; i++) {
        TaskRoot r = task_root(tv, g->fi, g->in->call.args[i]);
        const Iron_Type *t = view_pin_value_type(g->fn, g->in->call.args[i]);
        bool shared = (t && task_is_handle(t)) || task_root_shared(tv, g->fi, &r, g->shared);
        any = any || shared;
        if (!g->exact || !shared || i >= f->param_count || tv->params[func][i]) continue;
        tv->params[func][i] = true;
        tv->read[func] = false;
    }
    for (int p = 0; !g->exact && any && p < f->param_count; p++)
        if (!tv->params[func][p]) {
            tv->params[func][p] = true;
            tv->read[func] = false;
        }
}

static void task_views_params(TaskViews *tv) {
    int n = tv->module->func_count;
    bool *done = calloc((size_t)n + 1, sizeof(bool));
    if (!done) iron_oom_abort("lir_optimize.c:task_views_params");
    tv->read = done;
    for (bool again = true; again;) {
        again = false;
        for (int fi = 0; fi < n; fi++) {
            IronLIR_Func *fn = tv->module->funcs[fi];
            if (done[fi] || fn->is_extern || fn->block_count == 0) continue;
            done[fi] = true;
            again = true;
            TaskTaint *shared = NULL, *risk = NULL;
            task_taints(tv, fi, &shared, &risk);
            for (int bi = 0; bi < fn->block_count; bi++)
                for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                    IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                    if (in->kind != IRON_LIR_CALL) continue;
                    bool lambda;
                    TaskGiven g = { fn, fi, in, shared, false };
                    g.exact = task_func_at(tv, view_pin_callee(fn, in, &lambda)) >= 0 && !lambda;
                    task_callees(tv, fn, in, task_give, &g);
                }
            hmfree(shared);
            hmfree(risk);
        }
    }
    tv->read = NULL;
    free(done);
}

static bool task_views_open(TaskViews *tv, IronLIR_Module *module, ViewPinFuncs *funcs) {
    memset(tv, 0, sizeof(*tv));
    tv->module = module;
    tv->funcs = funcs;
    int n = module->func_count;
    bool starts = false, has_main = false, foreign = false;
    for (int fi = 0; fi < n; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        /* A function of a library may start a task that runs a function
         * value it was given, and so may foreign code that is given one and
         * a native that asks for a `threadsafe` one (the audio of raylib). */
        if (fn->is_library_decl && !fn->is_runtime_stub && fn->block_count == 0) foreign = true;
        for (int p = 0; (fn->is_extern || fn->is_runtime_stub) && p < fn->param_count && !foreign; p++) {
            const Iron_Type *t = fn->params[p].type;
            foreign = t && t->kind == IRON_TYPE_FUNC && (t->func.is_threadsafe || !fn->is_runtime_stub);
        }
        if (!fn->name || fn->is_extern || fn->block_count == 0) continue;
        if (strcmp(fn->name, "main") == 0) has_main = true;
        tv->arena = fn->arena;
        for (int bi = 0; bi < fn->block_count && !starts; bi++)
            for (int ii = 0; ii < fn->blocks[bi]->instr_count && !starts; ii++)
                starts = fn->blocks[bi]->instrs[ii]->kind == IRON_LIR_SPAWN ||
                         fn->blocks[bi]->instrs[ii]->kind == IRON_LIR_PARALLEL_FOR;
    }
    /* (The tests of a package are run by a program of their own; a module
     * without `main` is taken for a library.) */
    tv->library = !has_main && !module->test_mode;
    if ((!starts && !foreign && !tv->library) || !tv->arena) return false;
    tv->own_params = tv->library || !starts;
    tv->hands = !tv->library && !starts;
    tv->tasks = calloc((size_t)n + 1, sizeof(bool));
    tv->params = calloc((size_t)n + 1, sizeof(bool *));
    tv->slots = calloc((size_t)n + 1, sizeof(TaskSlots));
    if (!tv->tasks || !tv->params || !tv->slots) iron_oom_abort("lir_optimize.c:task_views_open");
    int *work = NULL;
    for (int fi = 0; fi < n; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->name) shput(tv->at, (char *)fn->name, fi);
        tv->params[fi] = calloc((size_t)fn->param_count + 1, sizeof(bool));
        if (!tv->params[fi]) iron_oom_abort("lir_optimize.c:task_views_open");
        for (int p = 0; tv->library && p < fn->param_count; p++) tv->params[fi][p] = true;
        if (!fn->name || fn->is_extern || fn->block_count == 0) continue;
        task_find_slots(fn, &tv->slots[fi]);
        if (shget(funcs, fn->name) & VP_VALUE) arrput(tv->values, fi);
        const char *tail = strrchr(fn->name, '_');
        if (!tail) continue;
        ptrdiff_t m = shgeti(tv->methods, tail);
        int *list = m >= 0 ? tv->methods[m].value : NULL;
        arrput(list, fi);
        shput(tv->methods, (char *)tail, list);
    }
    for (int fi = 0; fi < n; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;
        if (tv->library || (foreign && fn->name && (shget(funcs, fn->name) & VP_VALUE)))
            task_reach(tv, fi, &work);
        /* A `drop` or `copy` block runs wherever a value ends or is copied. */
        const char *tail = fn->name ? strrchr(fn->name, '_') : NULL;
        if (tail && (strcmp(tail, "_drop") == 0 || strcmp(tail, "_copy") == 0)) task_reach(tv, fi, &work);
        for (int bi = 0; bi < fn->block_count; bi++)
            for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++)
                if (fn->blocks[bi]->instrs[ii]->kind != IRON_LIR_CALL)
                    task_callees(tv, fn, fn->blocks[bi]->instrs[ii], task_reach, &work);
    }
    while (arrlen(work) > 0) {
        IronLIR_Func *fn = module->funcs[arrpop(work)];
        for (int bi = 0; bi < fn->block_count; bi++)
            for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++)
                task_callees(tv, fn, fn->blocks[bi]->instrs[ii], task_reach, &work);
    }
    arrfree(work);
    for (int fi = 0; fi < n; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0 || !fn->name) continue;
        if (strcmp(fn->name, "__iron_module_init") == 0 || strcmp(fn->name, "__iron_module_deinit") == 0)
            continue;
        for (int bi = 0; bi < fn->block_count; bi++)
            for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++)
                for (int all = 0; all < 2; all++)
                    if (all == 0 || tv->tasks[fi])
                        task_ends_instr(tv, &tv->ended[all], fi, fn->blocks[bi]->instrs[ii]);
    }
    task_views_params(tv);
    return true;
}

static void task_views_close(TaskViews *tv) {
    shfree(tv->var_params);
    for (int fi = 0; tv->params && fi < tv->module->func_count; fi++) free(tv->params[fi]);
    for (int fi = 0; tv->slots && fi < tv->module->func_count; fi++) {
        hmfree(tv->slots[fi].shared);
        hmfree(tv->slots[fi].from);
        hmfree(tv->slots[fi].lent);
    }
    for (ptrdiff_t m = 0; m < shlen(tv->methods); m++) arrfree(tv->methods[m].value);
    shfree(tv->methods);
    arrfree(tv->values);
    free(tv->slots);
    free(tv->params);
    free(tv->tasks);
    shfree(tv->at);
    for (int k = 0; k < 2; k++) {
        shfree(tv->ended[k].globals);
        shfree(tv->ended[k].types);
        hmfree(tv->ended[k].seen);
        shfree(tv->aside[k].types);
        hmfree(tv->aside[k].seen);
    }
}

/* ── Where the pins go ───────────────────────────────────────────────── */

/* An instruction a view may be read over without a pin: it is one step, and
 * no code of the program runs in it. */
static bool task_quick(IronLIR_Func *fn, IronLIR_Instr *in) {
    switch ((int)in->kind) {
    case IRON_LIR_AWAIT: case IRON_LIR_SPAWN: case IRON_LIR_PARALLEL_FOR:
    case IRON_LIR_RC_RELEASE: case IRON_LIR_FREE: case IRON_LIR_ARENA_POP:
        return false;
    case IRON_LIR_CALL: {
        const char *n = in->call.func_decl ? NULL : call_callee_name(fn, in);
        return n && (strcmp(n, "iron_view_slice") == 0 || strcmp(n, "iron_view_as_read") == 0 ||
                     strcmp(n, "iron_view_load_u64_le_or") == 0 || strncmp(n, "$view_", 6) == 0 ||
                     strncmp(n, "iron_t_simd_", 12) == 0 || strncmp(n, "iron_simd_", 10) == 0);
    }
    default:
        return true;
    }
}

/* A step that only makes a value of others. What was read out of a view is
 * not a copy yet (an element's text is the list's), so the pin is held over
 * the ones that follow the last read. */
static bool task_plain(const IronLIR_Instr *in) {
    switch ((int)in->kind) {
    case IRON_LIR_LOAD: case IRON_LIR_GET_FIELD: case IRON_LIR_GET_INDEX:
    case IRON_LIR_INTERP_STRING: case IRON_LIR_CAST: case IRON_LIR_FUNC_REF:
    case IRON_LIR_IS_NULL: case IRON_LIR_IS_NOT_NULL:
        return true;
    default:
        return in->kind <= IRON_LIR_BNOT;    /* constants and operators */
    }
}

/* The views the tasks of the function captured. A task reads them until it
 * has ended, and it can capture one only where its handle is awaited by its
 * name in the same block (E0369). */
static void task_captured(ViewReads *r) {
    IronLIR_Func *fn = r->fn;
    for (int sb = 0; sb < fn->block_count; sb++)
        for (int si = 0; si < fn->blocks[sb]->instr_count; si++) {
            IronLIR_Instr *spawn = fn->blocks[sb]->instrs[si];
            if (spawn->kind != IRON_LIR_SPAWN) continue;
            bool any = false;
            for (int c = 0; c < spawn->spawn.capture_count; c++)
                any = any || hmgeti(r->index, spawn->spawn.captures[c]) >= 0;
            if (!any) continue;
            TaskTaint *handle = NULL;
            task_taint_add(&handle, spawn->id);
            IronLIR_Instr **awaits = NULL;
            for (bool changed = true; changed;) {
                changed = false;
                for (int bi = 0; bi < fn->block_count; bi++)
                    for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                        IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                        if (in->kind == IRON_LIR_STORE && hmgeti(handle, in->store.value) >= 0)
                            changed = task_taint_add(&handle, in->store.ptr) || changed;
                        else if (in->kind == IRON_LIR_LOAD && hmgeti(handle, in->load.ptr) >= 0)
                            changed = task_taint_add(&handle, in->id) || changed;
                        else if (in->kind == IRON_LIR_CALL && in->id != IRON_LIR_VALUE_INVALID)
                            for (int a = 0; a < in->call.arg_count; a++)
                                if (hmgeti(handle, in->call.args[a]) >= 0)
                                    changed = task_taint_add(&handle, in->id) || changed;
                    }
            }
            for (int bi = 0; bi < fn->block_count; bi++)
                for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                    IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                    if (in->kind == IRON_LIR_AWAIT && hmgeti(handle, in->await.handle) >= 0) arrput(awaits, in);
                }
            for (int c = 0; c < spawn->spawn.capture_count; c++) {
                if (hmgeti(r->index, spawn->spawn.captures[c]) < 0) continue;
                bool by_address = spawn->spawn.capture_metadata &&
                                  task_capture_by_address(&spawn->spawn.capture_metadata[c]);
                for (int k = 0; k < (int)arrlen(awaits) || k == 0; k++) {
                    __typeof__(*r->captured) e = { arrlen(awaits) ? awaits[k] : NULL,
                                                   spawn->spawn.captures[c], by_address };
                    arrput(r->captured, e);
                }
            }
            arrfree(awaits);
            hmfree(handle);
        }
}

/* For each view of `r` that is a value: is it read within its block only,
 * with nothing but quick steps up to the last read (`skip`), and for a
 * value read out of a variable, is every read of it before the variable is
 * given another view (`of`: the variable, whose pin then holds for it)? */
static void task_short_lives(ViewReads *r, bool *skip) {
    IronLIR_Func *fn = r->fn;
    int nv = (int)arrlen(r->views);
    int *block = calloc((size_t)nv + 1, sizeof(int)), *uses = calloc((size_t)nv + 1, sizeof(int));
    if (!block || !uses) iron_oom_abort("lir_optimize.c:task_short_lives");
    for (int bi = 0; bi < fn->block_count; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            IronLIR_Operands ops = iron_lir_operands(fn->blocks[bi]->instrs[ii]);
            IronLIR_ValueId o;
            while (iron_lir_next_operand(&ops, &o)) {
                ptrdiff_t u = hmgeti(r->index, o);
                if (u >= 0) uses[r->index[u].value]++;
            }
        }
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            ptrdiff_t made = in->kind != IRON_LIR_ALLOCA && in->id != IRON_LIR_VALUE_INVALID
                             ? hmgeti(r->index, in->id) : -1;
            if (made < 0) continue;
            int v = r->index[made].value, left = uses[v];
            bool quick = true, same = in->kind == IRON_LIR_LOAD;
            for (int jj = ii + 1; jj < blk->instr_count && left > 0; jj++) {
                IronLIR_Instr *u = blk->instrs[jj];
                IronLIR_Operands ops = iron_lir_operands(u);
                IronLIR_ValueId o;
                bool gives = false;
                quick = quick && task_quick(fn, u);
                while (iron_lir_next_operand(&ops, &o)) {
                    if (o == in->id) left--;
                    if (same && o == in->load.ptr && u->kind == IRON_LIR_CALL) gives = true;
                }
                if (same && left > 0 &&
                    (gives || (u->kind == IRON_LIR_STORE && u->store.ptr == in->load.ptr)))
                    same = false;
            }
            if (left > 0) quick = same = false;
            for (int c = 0; c < (int)arrlen(r->captured); c++)
                if (r->captured[c].view == in->id) quick = same = false;
            skip[v] = quick;
            if (same) hmput(r->of, in->id, in->load.ptr);
        }
    }
    free(block);
    free(uses);
}

/* The index of the block the `k`-th way out of `end` leads to; -1 when
 * there is no more, -2 for a block that is not here. */
static int task_way_out(const ViewReads *r, const IronLIR_Instr *end, int k) {
    IronLIR_BlockId to;
    if (end->kind == IRON_LIR_JUMP && k == 0) to = end->jump.target;
    else if (end->kind == IRON_LIR_BRANCH && k < 2) to = k == 0 ? end->branch.then_block : end->branch.else_block;
    else if (end->kind == IRON_LIR_SWITCH && k <= end->sw.case_count)
        to = k == 0 ? end->sw.default_block : end->sw.case_blocks[k - 1];
    else return -1;
    ptrdiff_t at = hmgeti(((ViewReads *)r)->block_at, to);
    return at >= 0 ? r->block_at[at].value : -2;
}

/* Is the parameter `v` read with nothing but quick steps from the start of
 * the function up to its last read, on every way through it and in no loop?
 * Such a function (it reads a number out of a packet, or loads one vector)
 * needs no pin, as a view that is made and read in one step needs none. */
static bool task_brief_param(ViewReads *r, int v) {
    IronLIR_Func *fn = r->fn;
#define TASK_LIVE_AT(bi) ((bi) == 0 || ((r->sets[(size_t)(bi) * (size_t)r->words + (size_t)(v / 64)] >> (v % 64)) & 1))
    bool brief = true;
    int *ways = calloc((size_t)fn->block_count + 1, sizeof(int)), *work = NULL, blocks = 0, seen = 0;
    uint64_t *live = calloc((size_t)r->words + 1, sizeof(uint64_t));
    if (!ways || !live) iron_oom_abort("lir_optimize.c:task_brief_param");
    for (int bi = 0; bi < fn->block_count && brief; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        if (!TASK_LIVE_AT(bi)) continue;
        blocks++;
        memset(live, 0, (size_t)r->words * sizeof(uint64_t));
        for (int ii = blk->instr_count - 1; ii >= 0 && brief; ii--) {
            bool slow = !task_quick(fn, blk->instrs[ii]);
            view_reads_step(r, blk->instrs[ii], live, NULL);
            brief = !(slow && ((live[v / 64] >> (v % 64)) & 1));
        }
        for (int k = 0, to; blk->instr_count && (to = task_way_out(r, blk->instrs[blk->instr_count - 1], k)) != -1; k++)
            if (to >= 0 && TASK_LIVE_AT(to)) ways[to]++;
    }
    /* A loop leaves blocks that are never without a way into them. */
    for (int bi = 0; brief && bi < fn->block_count; bi++)
        if (TASK_LIVE_AT(bi) && ways[bi] == 0) arrput(work, bi);
    while (arrlen(work) > 0) {
        IronLIR_Block *blk = fn->blocks[arrpop(work)];
        seen++;
        for (int k = 0, to; blk->instr_count && (to = task_way_out(r, blk->instrs[blk->instr_count - 1], k)) != -1; k++)
            if (to >= 0 && TASK_LIVE_AT(to) && --ways[to] == 0) arrput(work, to);
    }
#undef TASK_LIVE_AT
    arrfree(work);
    free(ways);
    free(live);
    return brief && seen == blocks;
}

/* Which functions only assign a `var` view parameter. Two that call each
 * other say so of each other: every function starts as one that reads
 * nothing and leaves nothing, and is read again until none of them says
 * more than before. */
static void task_var_params(TaskViews *tv) {
    int *with = NULL;
    for (int fi = 0; fi < tv->module->func_count; fi++) {
        IronLIR_Func *fn = tv->module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0 || !fn->name) continue;
        uint64_t given = 0;
        for (int bi = 0; bi < fn->block_count; bi++)
            for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                if (in->kind != IRON_LIR_ALLOCA || !in->alloca.alloc_type ||
                    in->alloca.alloc_type->kind != IRON_TYPE_VIEW)
                    continue;
                IronLIR_ValueId p = in->alloca.reference_param;
                if (p >= 1 && p <= 64) given |= 1ull << (p - 1);
            }
        if (!given) continue;
        ViewVarParams e = { .key = (char *)fn->name, .value = { ~given, ~given } };
        shputs(tv->var_params, e);
        arrput(with, fi);
    }
    for (bool changed = arrlen(with) > 0; changed;) {
        changed = false;
        for (int k = 0; k < (int)arrlen(with); k++) {
            IronLIR_Func *fn = tv->module->funcs[with[k]];
            ptrdiff_t at = shgeti(tv->var_params, fn->name);
            for (int ret = 0; ret < 2; ret++) {
                ViewReads r;
                view_reads_find(&r, fn);
                r.whole = true;
                /* What the parameter holds at a `return` is the caller's:
                 * that is what it leaves, not what it reads. */
                r.no_return = ret == 0;
                r.var_params = tv->var_params;
                task_captured(&r);
                view_reads_solve(&r);
                uint64_t bits = 0;
                for (int v = 0; v < (int)arrlen(r.views); v++) {
                    IronLIR_Instr *d = r.slots[v] ? task_def(fn, r.views[v]) : NULL;
                    IronLIR_ValueId p = d ? d->alloca.reference_param : 0;
                    if (p >= 1 && p <= 64 && ((r.sets[v / 64] >> (v % 64)) & 1)) bits |= 1ull << (p - 1);
                }
                view_reads_free(&r);
                uint64_t *fact = ret ? &tv->var_params[at].value.leaves : &tv->var_params[at].value.reads;
                if ((*fact | bits) != *fact) {
                    *fact |= bits;
                    changed = true;
                }
            }
        }
    }
    arrfree(with);
}

/* Does `in` run a function that pins the views it is given: one of the
 * program or of a library, by its name, as a function value or through an
 * interface, not a native or foreign code? */
static bool task_callee_pins(TaskViews *tv, IronLIR_Func *fn, IronLIR_Instr *in) {
    if (!tv->hands || in->kind != IRON_LIR_CALL) return false;
    bool lambda;
    const char *name = view_pin_callee(fn, in, &lambda);
    ptrdiff_t at = name ? shgeti(tv->at, name) : -1;
    if (at >= 0) {
        IronLIR_Func *f = tv->module->funcs[tv->at[at].value];
        return !f->is_runtime_stub && (f->is_library_decl || !f->is_extern);
    }
    return !name || (name[0] != '$' && strncmp(name, "Iron_", 5) != 0 && strncmp(name, "iron_", 5) != 0 &&
                     strncmp(name, "__", 2) != 0);
}

/* Is the view of `v` given by value in the call `in`, itself or read out of
 * the variable `v`? */
static bool task_gives_value(ViewReads *r, IronLIR_Instr *in, IronLIR_ValueId v) {
    bool given = false;
    for (int i = 0; i < in->call.arg_count; i++) {
        IronLIR_ValueId a = in->call.args[i];
        ptrdiff_t u = hmgeti(r->index, a);
        if (u >= 0 && r->slots[r->index[u].value]) {
            if (a == v) return false;       /* the variable itself: the function may assign it */
            continue;
        }
        given = given || a == v || (hmgeti(r->of, a) >= 0 && hmget(r->of, a) == v);
    }
    return given;
}

static void task_pin_function(TaskViews *tv, int fi) {
    IronLIR_Func *fn = tv->module->funcs[fi];
    TaskTaint *shared = NULL, *risk = NULL;
    task_taints(tv, fi, &shared, &risk);
    if (hmlen(risk) == 0) {
        hmfree(shared);
        hmfree(risk);
        return;
    }
    ViewReads r;
    view_reads_find(&r, fn);
    int nv = (int)arrlen(r.views);
    r.whole = true;
    r.var_params = tv->var_params;
    bool *skip = calloc((size_t)nv + 1, sizeof(bool));
    if (!skip) iron_oom_abort("lir_optimize.c:task_pin_function");
    task_captured(&r);
    task_short_lives(&r, skip);
    view_reads_solve(&r);
    size_t words = (size_t)r.words;
    /* What may be read at the end of each block, and at the end of one of
     * the blocks before it. */
    uint64_t *out = calloc((size_t)fn->block_count * words + 1, sizeof(uint64_t));
    uint64_t *into = calloc((size_t)fn->block_count * words + 1, sizeof(uint64_t));
    uint64_t *pin = calloc(words + 1, sizeof(uint64_t)), *live = calloc(words + 1, sizeof(uint64_t));
    IronLIR_ValueId *slot_of = NULL, *given = NULL;
    if (!out || !into || !pin || !live) iron_oom_abort("lir_optimize.c:task_pin_function");
    for (int v = 0; v < nv; v++) {
        arrput(slot_of, IRON_LIR_VALUE_INVALID);
        if (hmgeti(risk, r.views[v]) < 0 || skip[v] || hmgeti(r.of, r.views[v]) >= 0) continue;
        if (r.views[v] <= (IronLIR_ValueId)fn->param_count) {
            if (task_brief_param(&r, v)) continue;
            arrput(given, (IronLIR_ValueId)v);
        }
        pin[v / 64] |= 1ull << (v % 64);
        IronLIR_Block *entry = fn->blocks[0];
        Iron_Span span = entry->instrs[0]->span;
        Iron_Type *slot_type = iron_type_make_primitive(IRON_TYPE_INT);
        slot_of[v] = iron_lir_alloca(fn, entry, slot_type, "__view_pin", span)->id;
        IronLIR_ValueId none = iron_lir_const_int(fn, entry, 0, slot_type, span)->id;
        iron_lir_store(fn, entry, slot_of[v], none, span);
        IronLIR_Instr *st = arrpop(entry->instrs), *zero = arrpop(entry->instrs), *slot = arrpop(entry->instrs);
        arrins(entry->instrs, 0, slot);
        arrins(entry->instrs, 1, zero);
        arrins(entry->instrs, 2, st);
    }
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        IronLIR_Instr *end = blk->instr_count ? blk->instrs[blk->instr_count - 1] : NULL;
        if (!end) continue;
        memset(live, 0, words * sizeof(uint64_t));
        view_reads_step(&r, end, live, &out[(size_t)bi * words]);
        for (int k = 0, to; (to = task_way_out(&r, end, k)) != -1; k++)
            for (size_t w = 0; to >= 0 && w < words; w++)
                into[(size_t)to * words + w] |= out[(size_t)bi * words + w];
    }
#define TASK_HAS(set, v) (((set)[(v) / 64] >> ((v) % 64)) & 1)
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        int count = blk->instr_count;
        if (count == 0) continue;
        uint64_t *before = calloc((size_t)count * words + 1, sizeof(uint64_t));
        uint64_t *after = calloc((size_t)count * words + 1, sizeof(uint64_t));
        if (!before || !after) iron_oom_abort("lir_optimize.c:task_pin_function");
        memset(live, 0, words * sizeof(uint64_t));
        for (int ii = count - 1; ii >= 0; ii--) {
            view_reads_step(&r, blk->instrs[ii], live, NULL);
            memcpy(&before[(size_t)ii * words], live, words * sizeof(uint64_t));
        }
        for (int ii = 0; ii < count; ii++)
            memcpy(&after[(size_t)ii * words],
                   ii + 1 < count ? &before[(size_t)(ii + 1) * words] : &out[(size_t)bi * words],
                   words * sizeof(uint64_t));
        IronLIR_Instr **old = blk->instrs;
        blk->instrs = NULL;
        blk->instr_count = 0;
        /* The ways into this block on which a view was still to be read. */
        for (int v = 0; bi > 0 && v < nv; v++)
            if (TASK_HAS(pin, v) && TASK_HAS(&into[(size_t)bi * words], v) && !TASK_HAS(before, v))
                view_pin_glue(tv->module, fn, blk, "$view_unpin", slot_of[v], IRON_LIR_VALUE_INVALID, old[0]->span);
        /* (The variables of the pins are the first steps of the function.) */
        int first = 0;
        while (bi == 0 && arrlen(given) > 0 && first < count &&
               (old[first]->kind == IRON_LIR_ALLOCA || old[first]->kind == IRON_LIR_CONST_INT ||
                old[first]->kind == IRON_LIR_STORE))
            first++;
        int *over = NULL;    /* the pins that are let go at the next step that is not plain */
        for (int ii = 0; ii < count; ii++) {
            IronLIR_Instr *in = old[ii];
            if (!task_plain(in)) {
                for (int k = 0; k < (int)arrlen(over); k++)
                    view_pin_glue(tv->module, fn, blk, "$view_unpin", slot_of[over[k]], IRON_LIR_VALUE_INVALID,
                                  in->span);
                arrsetlen(over, 0);
            }
            const uint64_t *b = &before[(size_t)ii * words], *a = &after[(size_t)ii * words];
            bool end = iron_lir_is_terminator(in->kind), hands = task_callee_pins(tv, fn, in);
            for (int k = 0; bi == 0 && ii == first && k < (int)arrlen(given); k++)
                if (TASK_HAS(b, given[k]))
                    view_pin_glue(tv->module, fn, blk, "$view_pin", slot_of[given[k]], r.views[given[k]], in->span);
            for (int v = 0; hands && v < nv; v++)
                if (TASK_HAS(pin, v) && TASK_HAS(b, v) && !TASK_HAS(a, v) && task_gives_value(&r, in, r.views[v]))
                    view_pin_glue(tv->module, fn, blk, "$view_unpin", slot_of[v], IRON_LIR_VALUE_INVALID, in->span);
            for (int v = 0; end && v < nv; v++)
                if (TASK_HAS(pin, v) && TASK_HAS(b, v) && !TASK_HAS(a, v))
                    view_pin_glue(tv->module, fn, blk, "$view_unpin", slot_of[v], IRON_LIR_VALUE_INVALID, in->span);
            arrput(blk->instrs, in);
            blk->instr_count = (int)arrlen(blk->instrs);
            for (int v = 0; !end && v < nv; v++) {
                if (!TASK_HAS(pin, v)) continue;
                bool gives = r.slots[v] ? view_reads_gives(&r, in, r.views[v])
                                        : in->id == r.views[v];
                if (gives && TASK_HAS(a, v)) {
                    for (int k = (int)arrlen(over) - 1; k >= 0; k--)
                        if (over[k] == v) arrdel(over, k);
                    IronLIR_ValueId view = r.views[v];
                    if (r.slots[v])
                        view = iron_lir_load(fn, blk, view, fn->value_table[view]->alloca.alloc_type,
                                             in->span)->id;
                    view_pin_glue(tv->module, fn, blk, "$view_pin", slot_of[v], view, in->span);
                    /* (Three operands: the slot may hold a pin, which is
                     * let go once the new one is taken.) */
                    IronLIR_Instr *glue = blk->instrs[blk->instr_count - 1];
                    arrput(glue->call.args, slot_of[v]);
                    glue->call.arg_count = 3;
                } else if (TASK_HAS(b, v) && !TASK_HAS(a, v)) {
                    arrput(over, v);
                }
            }
        }
        arrfree(over);
        arrfree(old);
        free(before);
        free(after);
    }
#undef TASK_HAS
    free(out);
    free(into);
    free(pin);
    free(live);
    free(skip);
    arrfree(slot_of);
    arrfree(given);
    view_reads_free(&r);
    hmfree(shared);
    hmfree(risk);
}

void iron_lir_pin_views_of_tasks(IronLIR_Module *module) {
    if (!module || iron_lir_skip_names("taskpins")) return;
    bool views = false;
    for (int fi = 0; fi < module->func_count && !views; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        for (int bi = 0; !fn->is_extern && bi < fn->block_count && !views; bi++)
            for (int ii = 0; ii < fn->blocks[bi]->instr_count && !views; ii++) {
                const Iron_Type *t = fn->blocks[bi]->instrs[ii]->type;
                views = t && t->kind == IRON_TYPE_VIEW;
            }
    }
    if (!views) return;
    IronLIR_SharedChangeEntry *change = iron_lir_viewed_change_compute(module);
    ViewPinFuncs *funcs = view_pin_functions(module, change);
    TaskViews tv;
    if (task_views_open(&tv, module, funcs)) {
        task_var_params(&tv);
        for (int fi = 0; fi < module->func_count; fi++) {
            IronLIR_Func *fn = module->funcs[fi];
            if (fn->is_extern || fn->block_count == 0) continue;
            task_pin_function(&tv, fi);
        }
    }
    task_views_close(&tv);
    shfree(funcs);
    if (change) iron_lir_shared_change_free(change);
}

void iron_lir_prune_round_holds(IronLIR_Module *module) {
    if (!module) return;
    RoundLentIface *lent = NULL;
    IronLIR_SharedChangeEntry *shared = NULL;
    IronLIR_SharedChangeEntry *written = NULL;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;
        struct { IronLIR_Instr *key; bool value; } *dead = NULL;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *pb = fn->blocks[bi];
            for (int pi = 0; pi < pb->instr_count; pi++) {
                IronLIR_Instr *hold = pb->instrs[pi];
                const char *g = round_hold_glue(fn, hold);
                if (!g || g[7] != 'h') continue;
                if (!shared) shared = iron_lir_shared_change_compute(module);
                IronLIR_ValueId key = hold->call.args[1];
                /* A round that starts under a method of its own element
                 * reads the element where it lies (#2473), and only the
                 * hold says so. Without it an implementor that lies in the
                 * interface value was read out of the variable's copy and
                 * one kept in its column where it lies, so a round that
                 * changed no more than a number of the element read the old
                 * one or the new one by the size of the object (#2490).
                 * So where some code lends an element of such a list by its
                 * address, a write that may reach an implementor keeps the
                 * hold as well. */
                IronLIR_Instr *hks = key != IRON_LIR_VALUE_INVALID &&
                                     key < (IronLIR_ValueId)arrlen(fn->value_table)
                                     ? fn->value_table[key] : NULL;
                Iron_Type *hkt = hks && hks->kind == IRON_LIR_ALLOCA ? hks->alloca.alloc_type : NULL;
                if (!lent) lent = round_lent_ifaces(module);
                bool rows_lent = hkt && hkt->kind == IRON_TYPE_INTERFACE && hkt->interface.decl &&
                                 (hmgeti(lent, (const void *)hkt->interface.decl) >= 0 ||
                                  iron_lir_iface_crosses_library(hkt->interface.decl));
                if (rows_lent && !written) written = iron_lir_implementor_write_compute(module);
                /* The region: everything reachable from the hold up to an
                 * end of the same round. A way out of the function that
                 * passes no end, or a branch that is not followed, keeps
                 * the hold. */
                bool may = false;
                IronLIR_Instr **ends = NULL;
                struct { IronLIR_BlockId key; bool value; } *seen = NULL;
                struct { IronLIR_Block *blk; int from; } *work = NULL, item = { pb, pi + 1 };
                arrput(work, item);
                while (arrlen(work) > 0 && !may) {
                    item = arrpop(work);
                    bool ended = false;
                    for (int ii = item.from; ii < item.blk->instr_count && !may; ii++) {
                        IronLIR_Instr *in = item.blk->instrs[ii];
                        const char *ug = round_hold_glue(fn, in);
                        if (ug && ug[7] == 'u' && in->call.args[0] == key) {
                            arrput(ends, in);
                            ended = true;
                            break;
                        }
                        if (ug) {
                            /* (the hold no longer stops a change from here on) */
                            if (ug[7] == 'd' && in->call.args[0] == key) arrput(ends, in);
                            continue;
                        }
                        const char *mg = match_hold_glue(fn, in);
                        if (mg && ((strcmp(mg, "$match_view") == 0 && in->call.arg_count == 2) ||
                                   strcmp(mg, "$match_unview") == 0))
                            continue;
                        if (iron_lir_instr_changes_shared(module, fn, in, shared, false) ||
                            (rows_lent && iron_lir_instr_writes_implementor(module, fn, in, written))) {
                            may = true;
                            break;
                        }
                        if (in->kind == IRON_LIR_JUMP || in->kind == IRON_LIR_BRANCH) {
                            IronLIR_BlockId succ[2];
                            int ns = 0;
                            if (in->kind == IRON_LIR_JUMP) succ[ns++] = in->jump.target;
                            else {
                                succ[ns++] = in->branch.then_block;
                                succ[ns++] = in->branch.else_block;
                            }
                            for (int k = 0; k < ns; k++) {
                                if (hmgeti(seen, succ[k]) >= 0) continue;
                                hmput(seen, succ[k], true);
                                IronLIR_Block *nb = find_block(fn, succ[k]);
                                if (!nb) { may = true; break; }
                                item.blk = nb;
                                item.from = 0;
                                arrput(work, item);
                            }
                            ended = true;
                            break;
                        }
                        if (iron_lir_is_terminator(in->kind)) {
                            may = true;         /* a switch, a return: not followed */
                            break;
                        }
                    }
                    /* A block that runs out without a terminator this pass
                     * knows is not followed. */
                    if (!ended) may = true;
                }
                if (!may && arrlen(ends) > 0) {
                    hmput(dead, hold, true);
                    for (ptrdiff_t u = 0; u < arrlen(ends); u++) hmput(dead, ends[u], true);
                    /* The variable reads a large implementor where it sits. */
                    IronLIR_ValueId ev = hold->call.args[0];
                    IronLIR_Instr *el = ev != IRON_LIR_VALUE_INVALID &&
                                        ev < (IronLIR_ValueId)arrlen(fn->value_table)
                                        ? fn->value_table[ev] : NULL;
                    if (el && el->kind == IRON_LIR_GET_INDEX) el->index.for_element_copy = false;
                    /* The slot that named the round has no use left. */
                    IronLIR_Instr *ks = key != IRON_LIR_VALUE_INVALID &&
                                        key < (IronLIR_ValueId)arrlen(fn->value_table)
                                        ? fn->value_table[key] : NULL;
                    if (ks && ks->kind == IRON_LIR_ALLOCA) {
                        bool used = false;
                        for (int ub = 0; ub < fn->block_count && !used; ub++)
                            for (int ui = 0; ui < fn->blocks[ub]->instr_count && !used; ui++) {
                                IronLIR_Instr *u = fn->blocks[ub]->instrs[ui];
                                used = u != ks && hmgeti(dead, u) < 0 &&
                                       iron_lir_instr_uses_value(u, key);
                            }
                        if (!used) {
                            hmput(dead, ks, true);
                            fn->value_table[key] = NULL;
                        }
                    }
                }
                /* A hold that stays is told where the variable is only
                 * where a method may give the round its element again
                 * (#2327): for any other interface the variable stays the
                 * plain value it is in any other loop. */
                if (hmgeti(dead, hold) < 0 && hold->call.arg_count == 3) {
                    IronLIR_Instr *ks = key != IRON_LIR_VALUE_INVALID &&
                                        key < (IronLIR_ValueId)arrlen(fn->value_table)
                                        ? fn->value_table[key] : NULL;
                    Iron_Type *kt = ks && ks->kind == IRON_LIR_ALLOCA ? ks->alloca.alloc_type : NULL;
                    /* (A library, or the program that links it, may lend an
                     * element of a list both know: #2546.) */
                    if (kt && kt->kind == IRON_TYPE_INTERFACE && kt->interface.decl &&
                        hmgeti(lent, (const void *)kt->interface.decl) < 0 &&
                        !iron_lir_iface_crosses_library(kt->interface.decl))
                        hold->call.arg_count = 2;
                }
                arrfree(ends);
                arrfree(work);
                hmfree(seen);
            }
        }
        if (hmlen(dead) > 0) {
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                int n = 0;
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    if (hmgeti(dead, blk->instrs[ii]) >= 0) continue;
                    blk->instrs[n++] = blk->instrs[ii];
                }
                if (n != blk->instr_count) {
                    arrsetlen(blk->instrs, n);
                    blk->instr_count = n;
                }
            }
        }
        hmfree(dead);
    }
    hmfree(lent);
    iron_lir_shared_change_free(shared);
    iron_lir_shared_change_free(written);
}

/* A pointer is made into place `v`: when that is in a temporary, the
 * temporary needs its own generation. */
static void mark_temp_gen(IronLIR_Func *fn, IronLIR_ValueId v) {
    IronLIR_ValueId root = scope_place_root(fn, v, 0);
    if (root != IRON_LIR_VALUE_INVALID && fn->value_table[root]->alloca.owned_temp)
        fn->value_table[root]->alloca.temp_gen = true;
}

void iron_lir_prune_stack_scopes(IronLIR_Module *module) {
    if (!module) return;
    copy_lent_where_ordered(module);
    prune_match_holds(module, true);
    prune_iter_pins(module);
    prune_match_holds(module, false);
    EscSummary *var_sums = mark_self_and_var_gens(module);
    mark_pinned_receivers(module);
    mark_optional_pins(module);
    EscSummary *esc_sums = esc_param_summaries(module);
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;
        struct { int key; bool value; } *used = NULL;
        bool any_addr = false, any_scope = false;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind == IRON_LIR_SCOPE_ENTER) any_scope = true;
                if (in->kind == IRON_LIR_CALL && in->call.var_scopes) {
                    IronLIR_Func *cf = var_gen_callee(module, fn, in);
                    bool *cneed = cf ? shget(var_sums, (char *)cf->name) : NULL;
                    bool native = var_gen_native(module, fn, in);
                    in->call.var_nogen_mask = 0;
                    for (int i = 0; i < in->call.arg_count; i++) {
                        if (in->call.var_scopes[i] < 0) continue;
                        int sid = scope_of_place(fn, in->call.args[i]);
                        in->call.var_scopes[i] = sid;
                        if (i < 64 && (native || (cneed && i < cf->param_count && !cneed[i]))) {
                            in->call.var_nogen_mask |= 1ULL << i;
                            continue;
                        }
                        fn->has_addr_of = true;
                        if (sid > 0) hmput(used, sid, true);
                        else any_addr = true;
                    }
                }
                if (in->kind == IRON_LIR_CALL && in->call.pass_self_gen) {
                    int rs = scope_of_place(fn, in->call.args[0]);
                    in->call.recv_scope = rs;
                    mark_temp_gen(fn, in->call.args[0]);
                    fn->has_addr_of = true;
                    if (rs > 0) hmput(used, rs, true);
                    else any_addr = true;
                    continue;
                }
                if (in->kind != IRON_LIR_ADDR_OF) continue;
                int sid = scope_of_place(fn, in->addr_of.target);
                in->addr_of.scope_id = sid;
                mark_temp_gen(fn, in->addr_of.target);
                fn->has_addr_of = true;
                /* A pointer that never leaves the function cannot be read
                 * after its scope ends: that scope needs no runtime identity
                 * (the pointer takes a generation live for the whole call). */
                if (!esc_value_escapes_in(module, fn, in->id, esc_sums,
                                          sid > 0 && hmgeti(fn->flat_scopes, sid) < 0))
                    continue;
                if (sid > 0) hmput(used, sid, true);
                else any_addr = true;
            }
        }
        fn->takes_local_addr = any_addr || fn->needs_self_gen;
        if (any_scope) {
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                int n = 0;
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    IronLIR_Instr *in = blk->instrs[ii];
                    if ((in->kind == IRON_LIR_SCOPE_ENTER || in->kind == IRON_LIR_SCOPE_LEAVE) &&
                        hmgeti(used, in->scope.id) < 0)
                        continue;
                    blk->instrs[n++] = in;
                }
                if (n != blk->instr_count) {
                    arrsetlen(blk->instrs, n);
                    blk->instr_count = n;
                }
            }
        }
        hmfree(used);
    }
    esc_summaries_free(esc_sums);
    esc_summaries_free(var_sums);
}

/* Removes each function a dispatcher calls for a readonly implementor
 * (dispatch_of, #2986) that keeps nothing: only the call of the method is
 * left in it, and the dispatcher calls the method itself. */
static void drop_plain_dispatch_calls(IronLIR_Module *module) {
    int kept = 0;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        bool plain = fn->dispatch_of != NULL && !fn->is_extern;
        int calls = 0;
        for (int bi = 0; plain && bi < fn->block_count; bi++) {
            for (int ii = 0; plain && ii < fn->blocks[bi]->instr_count; ii++) {
                switch ((int)fn->blocks[bi]->instrs[ii]->kind) {
                    case IRON_LIR_CALL:
                        plain = ++calls == 1;
                        break;
                    case IRON_LIR_FUNC_REF: case IRON_LIR_ALLOCA: case IRON_LIR_STORE:
                    case IRON_LIR_LOAD: case IRON_LIR_RETURN: case IRON_LIR_JUMP:
                        break;
                    default:
                        plain = false;
                        break;
                }
            }
        }
        if (plain) iron_lir_func_destroy(fn);
        else module->funcs[kept++] = fn;
    }
    arrsetlen(module->funcs, kept);
    module->func_count = kept;
    iron_lir_module_funcs_removed(module);
}

/* ── The first lane of a mask (#3519) ─────────────────────────────────────
 * `m.bits()` packs a mask to one bit per lane. x86 has an instruction for
 * that; NEON needs a table, three additions of neighbours and a move out of
 * the vector. A search only asks whether a lane is set and which is the
 * first, and that a shift and a move answer: four bits per lane. So where
 * every use of the bits of 16 byte lanes is a comparison with 0 or
 * trailing_zeros(), the marks of iron_simd.h take their place
 * (iron_simd_marks, iron_simd_first_mark). On other targets those are the
 * bits and trailing_zeros() again. */
static bool first_lane_callee(IronLIR_Func *fn, IronLIR_Instr *in, const char *name) {
    if (in->kind != IRON_LIR_CALL || in->call.arg_count != 1) return false;
    const char *callee = call_callee_name(fn, in);
    return callee && strcmp(callee, name) == 0;
}

static void first_lane_rename(IronLIR_Func *fn, IronLIR_Block *blk, int at, const char *name) {
    IronLIR_Instr *call = blk->instrs[at];
    arrsetlen(blk->instrs, blk->instr_count);   /* a pass may have left more there */
    IronLIR_Instr *ref = iron_lir_func_ref(fn, blk, name, NULL, call->span);
    for (int i = blk->instr_count - 1; i > at; i--) blk->instrs[i] = blk->instrs[i - 1];
    blk->instrs[at] = ref;
    call->call.func_decl = NULL;
    call->call.func_ptr = ref->id;
}

static void find_first_lanes(IronLIR_Module *module) {
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        struct { IronLIR_ValueId key; int value; } *marks = NULL;   /* 1: every use so far fits */
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (!first_lane_callee(fn, in, "iron_simd_bits")) continue;
                IronLIR_ValueId m = in->call.args[0];
                IronLIR_Instr *mask = m < (IronLIR_ValueId)arrlen(fn->value_table) ? fn->value_table[m] : NULL;
                const Iron_Type *t = mask ? mask->type : NULL;
                if (t && t->kind == IRON_TYPE_SIMD && t->simd.lanes == 16 && t->simd.elem &&
                    (t->simd.elem->kind == IRON_TYPE_INT8 || t->simd.elem->kind == IRON_TYPE_UINT8))
                    hmput(marks, in->id, 0);
            }
        }
        if (!marks) continue;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                bool first = first_lane_callee(fn, in, "iron_ctz_u64");
                bool zero = false;
                if (in->kind == IRON_LIR_EQ || in->kind == IRON_LIR_NEQ) {
                    for (int side = 0; side < 2; side++) {
                        IronLIR_ValueId v = side ? in->binop.left : in->binop.right;
                        IronLIR_Instr *c = v < (IronLIR_ValueId)arrlen(fn->value_table) ? fn->value_table[v] : NULL;
                        zero |= c && c->kind == IRON_LIR_CONST_INT && c->const_int.value == 0;
                    }
                }
                IronLIR_Operands ops = iron_lir_operands(in);
                IronLIR_ValueId v;
                while (iron_lir_next_operand(&ops, &v)) {
                    ptrdiff_t k = hmgeti(marks, v);
                    if (k < 0) continue;
                    if (zero || first) marks[k].value |= first ? 1 : 0;
                    else marks[k].value = -1;
                }
            }
        }
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (first_lane_callee(fn, in, "iron_simd_bits") && hmgeti(marks, in->id) >= 0 && hmget(marks, in->id) == 1)
                    first_lane_rename(fn, blk, ii++, "iron_simd_marks");
                else if (first_lane_callee(fn, in, "iron_ctz_u64") && hmgeti(marks, in->call.args[0]) >= 0 &&
                         hmget(marks, in->call.args[0]) == 1)
                    first_lane_rename(fn, blk, ii++, "iron_simd_first_mark");
            }
        }
        hmfree(marks);
    }
}

/* A readonly receiver is a snapshot, even with the checker off (#3575).
 * Read a large receiver through a const pointer only if its method cannot
 * run user code, write through another name or make the address observable.
 * Leave the keeps and the order of evaluation chosen by lowering intact. */
static bool receiver_read(const IronLIR_Instr *in) {
    switch ((int)in->kind) {
        case IRON_LIR_CONST_INT: case IRON_LIR_CONST_FLOAT: case IRON_LIR_CONST_BOOL:
        case IRON_LIR_ADD: case IRON_LIR_SUB: case IRON_LIR_MUL: case IRON_LIR_DIV: case IRON_LIR_MOD:
        case IRON_LIR_EQ: case IRON_LIR_NEQ: case IRON_LIR_LT: case IRON_LIR_LTE:
        case IRON_LIR_GT: case IRON_LIR_GTE: case IRON_LIR_AND: case IRON_LIR_OR:
        case IRON_LIR_SHL: case IRON_LIR_SHR: case IRON_LIR_BAND: case IRON_LIR_BOR:
        case IRON_LIR_BXOR: case IRON_LIR_NEG: case IRON_LIR_NOT: case IRON_LIR_BNOT:
        case IRON_LIR_GET_FIELD: case IRON_LIR_GET_INDEX: case IRON_LIR_CAST:
        case IRON_LIR_LOAD: case IRON_LIR_FUNC_REF:
            return true;
        default:
            return false;
    }
}

static bool receiver_scalar(const Iron_Type *t) {
    return t && (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL);
}

static bool large_receiver_reader(IronLIR_Func *fn) {
    if (!fn->is_user_method || !fn->is_readonly || fn->is_mut_receiver_method ||
        fn->is_extern || fn->is_library_decl || fn->param_is_lent || fn->param_lends_source ||
        fn->param_count == 0 || !fn->block_count || !fn->params[0].name ||
        strcmp(fn->params[0].name, "self") != 0 || !receiver_scalar(fn->return_type) ||
        view_pin_of_implementor(fn)) return false;
    const Iron_Type *t = fn->params[0].type;
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl) return false;
    for (int i = 1; i < fn->param_count; i++)
        if (!receiver_scalar(fn->params[i].type) || (fn->param_is_var && fn->param_is_var[i]))
            return false;
    /* Count at least four machine words before changing the calling
     * convention. A list has its pointer and two counts. */
    size_t bytes = 0;
    for (int i = 0; i < t->object.decl->field_count; i++) {
        Iron_Field *f = (Iron_Field *)t->object.decl->fields[i];
        const Iron_Type *ft = f->resolved_type ? f->resolved_type : f->field_type_cached;
        if (!ft) return false;
        size_t count = 1;
        if (ft->kind == IRON_TYPE_ARRAY) {
            if (ft->array.size < 0) bytes += 24;
            count = ft->array.size < 0 ? 0 : (size_t)ft->array.size;
            ft = ft->array.elem;
        }
        if (!receiver_scalar(ft)) return false;
        switch ((int)ft->kind) {
            case IRON_TYPE_BOOL: case IRON_TYPE_INT8: case IRON_TYPE_UINT8: bytes += count; break;
            case IRON_TYPE_INT16: case IRON_TYPE_UINT16: bytes += 2 * count; break;
            case IRON_TYPE_INT32: case IRON_TYPE_UINT32: case IRON_TYPE_FLOAT32: bytes += 4 * count; break;
            default: bytes += 8 * count; break;
        }
    }
    if (bytes < 32) return false;
    for (int b = 0; b < fn->block_count; b++) {
        IronLIR_Block *block = fn->blocks[b];
        for (int i = 0; i < block->instr_count; i++) {
            IronLIR_Instr *in = block->instrs[i];
            if (in->kind == IRON_LIR_RETURN || in->kind == IRON_LIR_JUMP || in->kind == IRON_LIR_BRANCH)
                continue;
            if (!receiver_read(in)) return false;
        }
    }
    return true;
}

/* A parameter already names the value passed to the call. A load can
 * name its slot only when the evaluation of the following arguments
 * cannot have changed that slot. Do not chase a field or an element. */
static bool receiver_still_here(IronLIR_Func *fn, IronLIR_Block *block, int at, IronLIR_Func *reader) {
    IronLIR_Instr *call = block->instrs[at];
    if (call->call.arg_count != reader->param_count || call->call.self_by_addr ||
        call->call.self_through_handle || call->call.args_by_addr) return false;
    IronLIR_ValueId v = call->call.args[0];
    if (!iron_type_equals(bce_value_type(fn, v), reader->params[0].type)) return false;
    IronLIR_Instr *def = v < (IronLIR_ValueId)arrlen(fn->value_table) ? fn->value_table[v] : NULL;
    if (!def) return v > 0 && v <= (IronLIR_ValueId)fn->param_count;
    /* A call result has its own variable, kept below even if the call
     * could otherwise be written inline as a C expression. */
    if (def->kind == IRON_LIR_CALL) return true;
    if (def->kind != IRON_LIR_LOAD || !slot_is_own_variable(fn, def->load.ptr, false)) return false;
    for (int i = at - 1; i >= 0; i--) {
        if (block->instrs[i] == def) return true;
        if (!receiver_read(block->instrs[i])) return false;
    }
    return false;
}

static bool *lent_receiver_flags(Iron_Arena *arena, int count) {
    bool *flags = iron_arena_alloc(arena, (size_t)count * sizeof(bool), _Alignof(bool));
    if (!flags) iron_oom_abort("lir_optimize.c: lent receiver");
    memset(flags, 0, (size_t)count * sizeof(bool));
    flags[0] = true;
    return flags;
}

static void lend_readonly_receivers(IronLIR_Module *module) {
    if (g_archive_abi) return;
    struct { char *key; IronLIR_Func *value; } *readers = NULL;
    for (int i = 0; i < module->func_count; i++) {
        IronLIR_Func *fn = module->funcs[i];
        if (large_receiver_reader(fn)) shput(readers, (char *)fn->name, fn);
    }
    if (!readers) return;

    /* One signature for all calls. Drop a candidate if its name escapes
     * as a function value or one of its callers needs a snapshot. */
    typedef struct { IronLIR_Instr *call; const char *name; } ReaderCall;
    ReaderCall *calls = NULL;
    for (int f = 0; f < module->func_count; f++) {
        IronLIR_Func *fn = module->funcs[f];
        for (int b = 0; b < fn->block_count; b++) {
            IronLIR_Block *block = fn->blocks[b];
            for (int i = 0; i < block->instr_count; i++) {
                IronLIR_Instr *in = block->instrs[i];
                IronLIR_Operands ops = iron_lir_operands(in);
                if (in->kind == IRON_LIR_CALL) {
                    const char *name = call_callee_name(fn, in);
                    IronLIR_Func *reader = name ? shget(readers, name) : NULL;
                    if (reader) {
                        if (receiver_still_here(fn, block, i, reader)) arrput(calls, ((ReaderCall){ in, name }));
                        else shdel(readers, name);
                    }
                    ops.index = ops.count;  /* only the arguments can escape */
                } else if (in->kind == IRON_LIR_MAKE_CLOSURE && in->make_closure.lifted_func_name) {
                    shdel(readers, in->make_closure.lifted_func_name);
                }
                IronLIR_ValueId v;
                while (iron_lir_next_operand(&ops, &v)) {
                    if (v >= (IronLIR_ValueId)arrlen(fn->value_table)) continue;
                    IronLIR_Instr *def = fn->value_table[v];
                    if (def && def->kind == IRON_LIR_FUNC_REF && def->func_ref.func_name)
                        shdel(readers, def->func_ref.func_name);
                }
            }
        }
    }
    for (ptrdiff_t i = 0; i < arrlen(calls); i++) {
        IronLIR_Instr *in = calls[i].call;
        IronLIR_Func *reader = shget(readers, calls[i].name);
        if (!reader) continue;
        if (!reader->param_is_lent)
            reader->param_is_lent = lent_receiver_flags(module->arena, reader->param_count);
        in->call.args_by_addr = lent_receiver_flags(module->arena, in->call.arg_count);
        in->call.lends_source = true;  /* the value lent needs a place in C */
    }
    arrfree(calls);
    shfree(readers);
}

bool iron_lir_optimize(IronLIR_Module *module, IronLIR_OptimizeInfo *info,
                      Iron_Arena *arena, bool dump_passes, bool skip_new_passes,
                      bool elision_enabled) {
    if (!module) return false;

    /* Initialize info maps to NULL (stb_ds convention) */
    memset(info, 0, sizeof(*info));
    info->optimizing = !skip_new_passes;

    /* Phase 0: Structural passes (always run, not skippable) */
    iron_lir_prune_stack_scopes(module);
    if (!skip_new_passes) iron_lir_conditions_as_branches(module);
    phi_eliminate(module);
    if (dump_passes) {
        char *ir_text = iron_lir_print(module, true);
        if (ir_text) { fprintf(stderr, "=== After phi-eliminate ===\n%s\n", ir_text); free(ir_text); }
    }

    analyze_array_param_modes(module, info, arena);
    if (dump_passes) {
        char *ir_text = iron_lir_print(module, true);
        if (ir_text) { fprintf(stderr, "=== After array-param-modes ===\n%s\n", ir_text); free(ir_text); }
    }

    optimize_array_repr(module, info);
    if (dump_passes) {
        char *ir_text = iron_lir_print(module, true);
        if (ir_text) { fprintf(stderr, "=== After array-repr ===\n%s\n", ir_text); free(ir_text); }
    }

    if (!lir_pass_skipped("inline")) run_function_inlining(module, info, arena);
    if (dump_passes) {
        char *ir_text = iron_lir_print(module, true);
        if (ir_text) { fprintf(stderr, "=== After function-inlining ===\n%s\n", ir_text); free(ir_text); }
    }

    /* Check cloned arrays and fills for escapes in the caller. */
    optimize_array_repr(module, info);
    if (dump_passes) {
        char *ir_text = iron_lir_print(module, true);
        if (ir_text) { fprintf(stderr, "=== After array-repr (post-inline) ===\n%s\n", ir_text); free(ir_text); }
    }

    /* Phase 30 OPT-03 (Plan 30-02): lower generation checks to first-class
     * IRON_LIR_GENCHECK intrinsics BEFORE the fixpoint/elision loop and BEFORE
     * the skip_new_passes early-return below. UNCONDITIONAL (even at -O0 /
     * no_optimize): emit_c no longer inlines checks, so the GENCHECK intrinsics
     * MUST exist for emit_c to expand — otherwise checks would vanish. At -O0
     * the Plan 30-03 elision pass is skipped, so every GENCHECK survives →
     * emitted C is byte-identical to today. Placed after the structural passes
     * (phi-eliminate / inlining / array-repr) so all value-id remapping is done
     * before the GENCHECK operands are pinned. */
    lower_genchecks(module);
    if (dump_passes) {
        char *ir_text = iron_lir_print(module, true);
        if (ir_text) { fprintf(stderr, "=== After lower-genchecks ===\n%s\n", ir_text); free(ir_text); }
    }

    if (skip_new_passes) return false;

    /* After inlining, which shows a function's arithmetic the values its
     * arguments hold; before the passes that take variables apart. */
    iron_lir_overflow_ranges(module);

    /* Fixpoint loop: copy-prop -> const-fold -> DCE.
     * Each pass is followed by a verification GATE (optimize_verify_or_die):
     * a pass that corrupts the IR aborts compilation instead of sailing into
     * emission (the old code computed the verdict and threw it away). The
     * baseline snapshot lets already-invalid hand-built test modules through
     * unchanged while keeping the gate strict for real builds. */
    bool any_changed = false;
    int verify_baseline = optimize_verify_error_count(module, arena);

    for (int iter = 0; iter < 32; iter++) {
        bool changed = false;

        if (!lir_pass_skipped("copyprop")) changed |= run_copy_propagation(module);
        if (dump_passes) {
            char *ir_text = iron_lir_print(module, true);
            if (ir_text) { fprintf(stderr, "=== After copy-prop (iter %d) ===\n%s\n", iter, ir_text); free(ir_text); }
        }
        optimize_verify_or_die(module, arena, "copy-propagation", verify_baseline);

        if (!lir_pass_skipped("constfold")) changed |= run_constant_folding(module);
        if (dump_passes) {
            char *ir_text = iron_lir_print(module, true);
            if (ir_text) { fprintf(stderr, "=== After const-fold (iter %d) ===\n%s\n", iter, ir_text); free(ir_text); }
        }
        optimize_verify_or_die(module, arena, "constant-folding", verify_baseline);

        if (!lir_pass_skipped("dce")) changed |= run_dce(module);
        if (dump_passes) {
            char *ir_text = iron_lir_print(module, true);
            if (ir_text) { fprintf(stderr, "=== After dce (iter %d) ===\n%s\n", iter, ir_text); free(ir_text); }
        }
        optimize_verify_or_die(module, arena, "dead-code-elimination", verify_baseline);

        if (!lir_pass_skipped("sle")) changed |= run_store_load_elim(module);
        if (dump_passes) {
            char *ir_text = iron_lir_print(module, true);
            if (ir_text) { fprintf(stderr, "=== After store-load-elim (iter %d) ===\n%s\n", iter, ir_text); free(ir_text); }
        }
        optimize_verify_or_die(module, arena, "store-load-elimination", verify_baseline);

        if (!lir_pass_skipped("sr")) changed |= run_strength_reduction(module);
        if (dump_passes) {
            char *ir_text = iron_lir_print(module, true);
            if (ir_text) { fprintf(stderr, "=== After strength-reduction (iter %d) ===\n%s\n", iter, ir_text); free(ir_text); }
        }
        optimize_verify_or_die(module, arena, "strength-reduction", verify_baseline);

        if (!changed) break;
        any_changed = true;
    }

    /* PHI-01/PHI-02: dead alloca elimination — remove zero-load phi-origin
     * allocas and their stores.  Runs once post-fixpoint; copy-prop has
     * already eliminated single-store alloca loads by this point. */
    if (!lir_pass_skipped("dae")) run_dead_alloca_elimination(module);
    if (dump_passes) {
        char *ir_text = iron_lir_print(module, true);
        if (ir_text) { fprintf(stderr, "=== After dead-alloca-elim ===\n%s\n", ir_text); free(ir_text); }
    }

    /* P2b: coalesce safe scalar LOAD snapshots into the C local represented
     * by their ALLOCA.  This specifically cleans up multi-predecessor phi
     * slots that single-store copy propagation cannot touch. */
    if (!lir_pass_skipped("coalesce")) run_scalar_copy_coalescing(module);
    if (dump_passes) {
        char *ir_text = iron_lir_print(module, true);
        if (ir_text) { fprintf(stderr, "=== After scalar-copy-coalesce ===\n%s\n", ir_text); free(ir_text); }
    }
    optimize_verify_or_die(module, arena, "scalar-copy-coalescing", verify_baseline);

    /* Phase 29 OPT-01: atomic refcount elision. Runs after the fixpoint and
     * dead-alloca-elim — CFG/sequences are settled (CONTEXT GA3 "after CFG
     * simplification / before final lowering"). Gated: OFF at -O0/debug.
     * Deletion-only, then re-verify the mutated stream (mirror the per-pass
     * verify discipline above). */
    if (elision_enabled) {
        IronLIR_ElisionStat elision_stat = {0};
        if (!lir_pass_skipped("rcpe")) run_rc_pair_elimination(module, &elision_stat);
        if (dump_passes) {
            char *ir_text = iron_lir_print(module, true);
            if (ir_text) {
                fprintf(stderr, "=== After rc-pair-elim: %d pairs eliminated ===\n%s\n",
                        elision_stat.pairs_eliminated, ir_text);
                free(ir_text);
            }
        }
        optimize_verify_or_die(module, arena, "rc-pair-elimination", verify_baseline);

        /* Phase 30 OPT-03..07: 4-tier pointer (generation) check elision. Runs
         * after rc-pair-elim under the same gate (OFF at -O0/debug so the Phase
         * 31 debug allocator observes every deref). lower_genchecks (driver top,
         * Plan 02) already inserted the GENCHECK intrinsics this pass deletes. */
        IronLIR_GenCheckElisionStat gc_stat = {0};
        if (!lir_pass_skipped("gencheck")) run_pointer_check_elimination(module, &gc_stat);
        if (dump_passes) {
            char *ir_text = iron_lir_print(module, true);
            if (ir_text) {
                fprintf(stderr,
                        "=== After gencheck-elim: %d checks elided (T1=%d T2=%d T3=%d) ===\n%s\n",
                        gc_stat.checks_elided, gc_stat.by_tier[0],
                        gc_stat.by_tier[1], gc_stat.by_tier[2], ir_text);
                free(ir_text);
            }
        }

        optimize_verify_or_die(module, arena, "pointer-check-elimination", verify_baseline);

        /* 2026-07 remediation: LIST-01 bounds-check elision (Tier-1 dominator
         * redundancy + Tier-3 LICM hoisting on the emit-level array bounds
         * guards). Same gate as the other elision passes — OFF at -O0/--debug
         * so every guard is emitted there. Runs after gencheck elision so the
         * CFG/domtree work happens on the settled stream; verified like every
         * other mutating pass. */
        BoundsElisionStat bce_stat = {0};
        if (!lir_pass_skipped("bce")) run_bounds_check_elimination(module, &bce_stat);
        if (dump_passes) {
            char *ir_text = iron_lir_print(module, true);
            if (ir_text) {
                fprintf(stderr,
                        "=== After bounds-check-elim: %d/%d guards elided "
                        "(T1=%d T2=%d T3-hoisted=%d T4-asked=%d) ===\n%s\n",
                        bce_stat.elided_t1 + bce_stat.elided_t2 + bce_stat.hoisted_t3,
                        bce_stat.checks_total, bce_stat.elided_t1, bce_stat.elided_t2,
                        bce_stat.hoisted_t3, bce_stat.before_t4, ir_text);
                free(ir_text);
            }
        }
        optimize_verify_or_die(module, arena, "bounds-check-elimination", verify_baseline);
    }

    drop_plain_dispatch_calls(module);
    if (elision_enabled && !lir_pass_skipped("receiver")) lend_readonly_receivers(module);
    if (!skip_new_passes && !lir_pass_skipped("firstlane")) {
        find_first_lanes(module);
        optimize_verify_or_die(module, arena, "first-lane", verify_baseline);
    }

    /* #1133: drop the run-time checks of fully verified code the build
     * asked to (a release build with elide_checks on). Last of the passes
     * that change checks, so every check it sees is one the other passes
     * kept; before the inline info, which reads the bodies. */
    iron_lir_run_requested_elision(module);

    /* Phase 16: compute module-wide function purity and set up inline info */
    if (!skip_new_passes && !lir_pass_skipped("emitinline")) {
        iron_lir_compute_inline_info(module, info);
        if (dump_passes) {
            fprintf(stderr, "=== After inline-info: %td pure functions ===\n",
                    hmlen(info->func_purity));
        }
    }

    return any_changed;
}

void iron_lir_optimize_info_free(IronLIR_OptimizeInfo *info) {
    if (!info) return;
    hmfree(info->stack_array_ids);
    hmfree(info->heap_array_ids);
    hmfree(info->escaped_heap_ids);
    shfree(info->array_param_modes);
    /* Phase 16 maps */
    hmfree(info->use_counts);
    hmfree(info->inline_eligible);
    shfree(info->func_purity);
    hmfree(info->value_block);
}

/* ── --report-bounds-checks ────────────────────────────────────────────────
 * Lists every index access that still carries a bounds check after the
 * elimination passes, per function, at its Iron line. Accesses in the
 * prepended standard library are left out unless `include_stdlib`. */
int iron_lir_report_bounds_checks(IronLIR_Module *module, FILE *out, bool include_stdlib) {
    int total = 0;
    if (!module || !out) return 0;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;
        int in_fn = 0;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (!bce_checked_shape(fn, in) || in->index.bounds_elide) continue;
                const char *file = in->span.filename ? in->span.filename : "?";
                if (!include_stdlib && iron_stdlib_origin_classify(file) == 1) continue;
                Iron_Type *at = bce_value_type(fn, in->index.array);
                fprintf(out, "%s:%u: note: bounds check left in '%s' (%s of %s%s)\n",
                        file, in->span.line, fn->name,
                        in->kind == IRON_LIR_SET_INDEX ? "write" : "read",
                        at && at->kind == IRON_TYPE_VIEW ? (at->view.is_mut ? "a ViewMut" : "a view")
                        : at && at->kind == IRON_TYPE_ARRAY && at->array.size >= 0 ? "a fixed array"
                        : "a list",
                        in->index.bounds_ok ? ", asked once before the loop when all of it is in range" : "");
                in_fn++;
            }
        }
        total += in_fn;
    }
    fprintf(out, "note: --report-bounds-checks: %d bounds check%s left\n", total,
            total == 1 ? "" : "s");
    return total;
}
