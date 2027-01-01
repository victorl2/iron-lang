#ifndef IRON_LIR_OPTIMIZE_H
#define IRON_LIR_OPTIMIZE_H

#include "lir/lir.h"
#include "lir/func_summary.h"   /* Phase 29 OPT-02: reusable conservative summaries */
#include "util/arena.h"
#include <stdio.h>
#include "vendor/stb_ds.h"

/* ── Expression inlining map types ─────────────────────────────────────────── */

/* Named typedefs required for stb_ds hmput with struct map fields (Phase 15-02 pattern).
 * C prohibits assignment between distinct anonymous struct types. */
typedef struct { IronLIR_ValueId key; int32_t value; }  IronLIR_UseCountEntry;
typedef struct { IronLIR_ValueId key; bool value; }     IronLIR_InlineEligEntry;
typedef struct { char *key; bool value; }              IronLIR_FuncPurityEntry;
typedef struct { IronLIR_ValueId key; uint32_t value; } IronLIR_ValueBlockEntry;

/* ── Store/load elimination types (Phase 17) ───────────────────────────────── */

/* Maps alloca ValueId -> last-stored ValueId (per-block tracking). */
typedef struct { IronLIR_ValueId key; IronLIR_ValueId value; } IronLIR_StoreTrackEntry;
/* Maps alloca ValueId -> escaped (passed to call/stored into memory/returned). */
typedef struct { IronLIR_ValueId key; bool value; }           IronLIR_EscapeEntry;

/* ── Strength reduction types (Phase 17-02) ────────────────────────────────── */

/* Dominator tree entry: block_id -> immediate dominator block_id */
typedef struct { IronLIR_BlockId key; IronLIR_BlockId value; } IronLIR_DomEntry;

/* Loop membership entry: block_id -> true if block is in a loop body */
typedef struct { IronLIR_BlockId key; bool value; } IronLIR_LoopMemberEntry;

/* Natural loop info */
typedef struct IronLIR_LoopInfo {
    IronLIR_BlockId          header;         /* loop header block */
    IronLIR_BlockId          latch;          /* back-edge source block */
    IronLIR_BlockId          preheader;      /* block that jumps to header from outside loop; 0 if none */
    IronLIR_LoopMemberEntry *body_blocks;    /* stb_ds hashmap: block_id -> true */
    IronLIR_ValueId          indvar_alloca;  /* induction variable alloca ID */
    IronLIR_ValueId          indvar_step;    /* step value ID (usually CONST_INT 1) */
    IronLIR_ValueId          indvar_init;    /* initial value ID (stored before loop) */
    struct IronLIR_LoopInfo *parent;         /* enclosing loop (NULL for outermost) */
} IronLIR_LoopInfo;

/* ── Array parameter passing mode ──────────────────────────────────────────── */

typedef enum {
    ARRAY_PARAM_LIST,      /* keep as Iron_List_T (default, safe fallback) */
    ARRAY_PARAM_CONST_PTR, /* const T* + len (read-only parameter) */
    ARRAY_PARAM_MUT_PTR    /* T* + len (mutable, no resize) */
} ArrayParamMode;

/* ── Optimization result context ───────────────────────────────────────────── */

/* Data computed by the optimizer that the emitter consumes.
 * All stb_ds maps — caller must free with iron_lir_optimize_info_free(). */
typedef struct {
    struct { IronLIR_ValueId key; IronLIR_ValueId value; } *stack_array_ids;
    struct { IronLIR_ValueId key; IronLIR_ValueId value; } *heap_array_ids;
    struct { IronLIR_ValueId key; bool value; }           *escaped_heap_ids;
    struct { char *key; int value; }                     *array_param_modes;

    /* Expression inlining analysis — computed by iron_lir_compute_inline_info().
     * use_counts/inline_eligible/value_block are per-function and reset each func in emit_func_body.
     * func_purity is per-module and computed once. */
    IronLIR_UseCountEntry   *use_counts;       /* per-function: ValueId -> use count */
    IronLIR_InlineEligEntry *inline_eligible;  /* per-function: ValueId -> inlineable */
    IronLIR_FuncPurityEntry *func_purity;      /* per-module: func_name -> pure */
    IronLIR_ValueBlockEntry *value_block;      /* per-function: ValueId -> defining BlockId */
    /* The optimizing passes ran (not --no-optimize, not --debug). Loop
     * fusion is one of them in spirit: the emitter fuses only then. */
    bool                     optimizing;
} IronLIR_OptimizeInfo;

/* Run all optimization passes on the module in place.
 * Populates info with data the emitter needs.
 * arena: used for string key allocation in analyze_array_param_modes.
 * dump_passes: print IR after each pass (--dump-ir-passes).
 * skip_new_passes: skip copy-prop/const-fold/DCE (--no-optimize).
 * elision_enabled: run the Phase 29 OPT-01 atomic refcount elision sub-pass in
 *   the driver tail (gated: !no_optimize && !debug_build — OFF at -O0/debug so
 *   the Phase 31 leak detector observes true refcount activity).
 * Returns true if any new optimization pass made changes. */
bool iron_lir_optimize(IronLIR_Module *module, IronLIR_OptimizeInfo *info,
                      Iron_Arena *arena, bool dump_passes, bool skip_new_passes,
                      bool elision_enabled);

/* Free stb_ds maps inside an OptimizeInfo. */
/* Building a library archive: no function gets a signature that depends
 * on its body (a list parameter as a pointer and a length), since the
 * programs that call it see only its declaration in the stub. */
void iron_lir_set_archive_abi(bool on);
bool iron_lir_archive_abi(void);
bool iron_lir_object_crosses_library(const Iron_ObjectDecl *decl);
bool iron_lir_iface_crosses_library(const Iron_InterfaceDecl *decl);

/* The interfaces an element of whose lists some code of the module assigns,
 * takes out or lends by address, whatever name it reaches the list by
 * (#2286). Asked of the functions as hir_to_lir flattened them. The caller
 * frees the map (hmfree). */
IronLIR_IfaceSet *iron_lir_ifaces_changed_by_position(IronLIR_Module *module);

void iron_lir_optimize_info_free(IronLIR_OptimizeInfo *info);

/* Compute module-wide function purity analysis and store on info->func_purity.
 * Must be called after iron_lir_optimize() for all passes to have run. */
void iron_lir_compute_inline_info(IronLIR_Module *module, IronLIR_OptimizeInfo *info);

/* Per-function analysis helpers — called from emit_func_body in emit_c.c.
 * Each resets and rebuilds the corresponding map on info. */
void iron_lir_compute_use_counts(IronLIR_Func *fn, IronLIR_OptimizeInfo *info);
void iron_lir_compute_value_block(IronLIR_Func *fn, IronLIR_OptimizeInfo *info);
void iron_lir_compute_inline_eligible(IronLIR_Func *fn, IronLIR_OptimizeInfo *info);

/* Returns true if the instruction kind has no observable side effects. */
bool iron_lir_instr_is_pure(IronLIR_InstrKind kind);
bool iron_lir_instr_may_trap(IronLIR_Func *fn, IronLIR_Instr *in);

/* ── Phase 29 OPT-01: atomic refcount elision ──────────────────────────────── */

/* Deterministic elision statistics — the regression-test oracle. Tests assert
 * the EXACT pairs_eliminated count (count-based, never timing-based) on small
 * hand-built LIR fixtures. */
typedef struct {
    int pairs_eliminated; /* exact count of retain/release pairs deleted */
} IronLIR_ElisionStat;

/* Test seam (also used by the driver in iron_lir_optimize). Runs the matched
 * redundant retain/release pair elimination over the whole module, mutating it
 * in place, and fills *stat. Returns true if it changed the module.
 *
 * The existing iron_lir_optimize() signature is intentionally NOT changed in
 * this plan — Plan 03 extends it with the opt-level gate and wires this pass
 * into the driver. The implementation of this function lands in Plan 03
 * (src/lir/lir_optimize.c); until then the symbol is unresolved and any test
 * calling it fails to link — the intended Wave 0 TDD RED state. */
bool run_rc_pair_elimination(IronLIR_Module *module, IronLIR_ElisionStat *stat);

/* ── Phase 30 OPT-03/OPT-08: pointer (generation) check elision ────────────── */

/* Deterministic gen-check elision statistics — the OPT-08 regression-test
 * oracle. Tests assert the EXACT counts (count-based, never timing-based) on
 * small hand-built LIR fixtures. by_tier indexes the four elision tiers:
 *   [0] Tier 1 — dominator-based redundant-check elimination (EarlyCSE)
 *   [1] Tier 2 — locally-fresh / non-escaping stack-local elision
 *   [2] Tier 3 — LICM check hoisting
 *   [3] Tier 4 — reserved (function-summary refinement; woven into the barrier
 *                classifier consumed by Tiers 1 & 3, not a separate deletion). */
typedef struct {
    int checks_total;   /* GENCHECKs present before the pass (= deref sites) */
    int checks_elided;  /* total deleted/hoisted across all tiers */
    int by_tier[4];     /* per-tier elision counts (see above) */
} IronLIR_GenCheckElisionStat;

/* Pre-optimizer GENCHECK insertion. Walks each function and inserts an
 * IRON_LIR_GENCHECK before every checked deref site (GET_FIELD-on-fat-ptr /
 * PTR_LOAD / PTR_STORE), copying gen_source + span from the deref so the late
 * emit_c expansion is byte-identical to today's inline check. Runs
 * UNCONDITIONALLY (even at -O0) so emit_c always has a GENCHECK to expand.
 *
 * Test seam (also used by the driver in iron_lir_optimize). Runs the 4-tier
 * pointer-check elimination over the whole module, mutating it in place, and
 * fills *stat. Returns true if it changed the module.
 *
 * IMPLEMENTATIONS LAND IN Plans 30-02 (lower_genchecks) / 30-03
 * (run_pointer_check_elimination). In Plan 30-01 these symbols are DECLARED but
 * NOT DEFINED — any test calling them fails to link, the intended Wave 0 TDD
 * RED. The test harness gates those call sites behind GENCHECK_PASS_READY so it
 * still links now; the asserts flip on when the passes land. */
bool run_pointer_check_elimination(IronLIR_Module *module,
                                   IronLIR_GenCheckElisionStat *stat);
void lower_genchecks(IronLIR_Module *module);
/* Drop the scope markers of blocks none of whose locals has its address
 * taken (#537). Runs first in iron_lir_optimize. */
void iron_lir_prune_stack_scopes(IronLIR_Module *module);

/* May anything be freed on a way from the instruction `from` to `to`, by an
 * instruction or by what a call runs? True whenever it is not known. */
bool iron_lir_may_free_between(IronLIR_Func *fn, IronLIR_Instr *from, IronLIR_Instr *to,
                               IronLIR_FuncSummaryEntry *summaries);

/* The array of fixed size or bounded vector the view value `view` was made
 * of, or a part of (`*sliced`; may be NULL), when this function made the
 * view out of a variable, `self`, a field of one or an element of an array
 * in one at a constant index, and nothing on the way is a list, a handle,
 * a pointer or an optional: storage that is named the same way
 * for as long as the view can be read, so an element of the view has what
 * the element has by the name of the array (#2998). INVALID for every other
 * view (one of a list, a parameter, a view assigned more than once). */
IronLIR_ValueId iron_lir_view_inline_source(IronLIR_Func *fn, IronLIR_ValueId view, bool *sliced);

/* Removes the hold a `for` loop over a list of interface values has on its
 * element for the round, and the copy of a large implementor that goes
 * with it (IronLIR_Instr.index.for_element_copy), where nothing the round
 * runs may change a place that is not a local of the function (#2218).
 * Runs once, before SSA construction. */
void iron_lir_prune_round_holds(IronLIR_Module *module);
/* The view keeps of rounds that need none (#2505). */
void iron_lir_prune_view_keeps(IronLIR_Module *module);
/* Pins each view that is read after a call which may run a function value,
 * for as long as the call runs (#2963). Run once, before SSA construction. */
void iron_lir_pin_views_over_calls(IronLIR_Module *module);
/* Pins each view whose source code that runs beside the function may
 * change (a task), from where it is taken to where it is last read (#3004).
 * Run once, before SSA construction. */
void iron_lir_pin_views_of_tasks(IronLIR_Module *module);

/* Leaves one end of each keep of a `for` variable on every way through
 * the round (hir_to_lir.c, keep_for_round): the first of the ends offered
 * inside the round after which no read of the variable, or of a local
 * that got a view of what it owns, can be reached before the round is
 * over; the end of the round when there is none. Run once, right after
 * lowering, before any pass that reads the keeps. */
void iron_lir_settle_round_ends(IronLIR_Module *module);

/* Takes out the keep of a `for` variable for the round (hir_to_lir.c,
 * keep_for_round) where nothing the round runs may change a place that is
 * not a local of the function. Run once, before SSA construction. */
void iron_lir_prune_round_keeps(IronLIR_Module *module);

/* Take out the keeps of handles that view operands were read through
 * (IronLIR_Instr.view_handle, #2982) where nothing between the start of a
 * keep and its ends may change a place that holds the handle. Before the
 * other passes that ask what a function changes. */
void iron_lir_prune_view_handles(IronLIR_Module *module);

/* Look up the array parameter mode. Non-static so emit_c.c can call it.
 * Note: stb_ds shgeti modifies the map header internally, so info cannot be const. */
/* Take off the overflow checks that cannot fail and note which compared
 * values are never negative (overflow_ranges.c); nothing in a build
 * without --check-overflow. */
void iron_lir_overflow_ranges(IronLIR_Module *module);

/* `if a or b`: a branch for each side in place of one on the merged truth
 * value, so that what each side says is known after it. Before the phis are
 * taken out; nothing in a build without --check-overflow. */
void iron_lir_conditions_as_branches(IronLIR_Module *module);

/* Whether `value` is an operand of `instr`. */
bool iron_lir_instr_uses_value(const IronLIR_Instr *instr, IronLIR_ValueId value);

ArrayParamMode iron_lir_get_array_param_mode(IronLIR_OptimizeInfo *info,
                                             const char *func_name,
                                             int param_index,
                                             Iron_Arena *arena);

/* Whether the locks of the program check their ranks (#3344): every build
 * but a --release one. Off by default. */
void iron_lir_set_lock_ranks(bool on);
bool iron_lir_lock_ranks(void);

/* Function inlining is on by default; `ironc build --debug` turns it off. */
void iron_lir_set_function_inlining(bool on);

/* Dropping run-time checks in fully verified code (#1133, elide_checks.c).
 * The driver asks for it before iron_lir_optimize: `on` for a release
 * build with elide_checks on, the borrow checker's result, and where
 * --report-elided writes (NULL for no report). iron_lir_optimize runs it
 * once, at the end of its passes, and clears the request. */
struct Iron_BorrowResult;
void iron_lir_set_verified_elision(bool on, const struct Iron_BorrowResult *borrow, FILE *report);
bool iron_lir_verified_elision_requested(void);
int iron_lir_run_requested_elision(IronLIR_Module *module);
/* The pass itself: drops the eligible checks of every elidable function
 * and returns how many it dropped; `report` (may be NULL) gets one line per
 * function. */
int iron_lir_elide_verified_checks(IronLIR_Module *module, const struct Iron_BorrowResult *borrow,
                                   FILE *report);

/* --report-bounds-checks: print each index access that keeps its bounds
 * check after optimization (file:line, function, kind) and a total. */
#include <stdio.h>
int iron_lir_report_bounds_checks(IronLIR_Module *module, FILE *out, bool include_stdlib);

/* The largest count of a `fill(n, v)` that may live in the frame (its
 * elements are scalars, so at most a few kilobytes). The generated C reads
 * the same number from iron_runtime.h. */
#define IRON_FILL_STACK_MAX_COUNT 256

/* True when `fill` is a `__builtin_fill` call whose count is a constant from
 * 1 to IRON_FILL_STACK_MAX_COUNT: it may be a C array of that size. */
bool iron_lir_fill_count_fits_stack(const IronLIR_Func *fn, const IronLIR_Instr *fill);

/* A hold that yields the value the operation is given (#2088):
 * `$match_hold(place, key, value)` with a result, the hold of an interface
 * value lent to an operation, and `$lent_pin(slot, value)` with a result,
 * the keep of a value that holds an interface value. The emitter reads the
 * result out of the key or the slot (iron_lir_hold_yield_key).
 * iron_lir_hold_yield_place gives the uses of the result `value` again,
 * for a hold that is removed or whose key would hold the bytes of the
 * place unchanged. */
bool iron_lir_hold_yields(const IronLIR_Func *fn, const IronLIR_Instr *hold);
IronLIR_ValueId iron_lir_hold_yield_key(const IronLIR_Func *fn, const IronLIR_Instr *hold);
void iron_lir_hold_yield_place(IronLIR_Func *fn, IronLIR_Instr *hold);

/* Whether IRON_LIR_SKIP names `name` (the list is in lir_optimize.c). */
bool iron_lir_skip_names(const char *name);

#endif /* IRON_LIR_OPTIMIZE_H */
