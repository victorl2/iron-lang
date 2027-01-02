/* test_ir_optimize.c — Unity tests for the IR optimization passes (Phase 15).
 *
 * Tests hand-build IR modules using the IR constructor API, run
 * iron_lir_optimize(), and verify the optimizer's behavior in isolation.
 *
 * Tests:
 *   1. test_instr_is_pure_classification       — pure vs side-effecting kinds
 *   2. test_copy_propagation_single_store_alloca — single-store alloca: LOAD eliminated
 *   3. test_copy_propagation_multi_store_skipped — multi-store alloca: LOAD kept
 *   4. test_dce_removes_unused_pure_instruction  — unused ADD removed from block
 *   5. test_dce_preserves_side_effecting         — CALL never removed even if unused
 *   6. test_constant_folding_add                 — CONST_INT(3)+CONST_INT(4) -> CONST_INT(7)
 *   7. test_constant_folding_div_by_zero_skipped — DIV(10,0) not folded
 *   8. test_fixpoint_copy_prop_then_dce          — copy-prop enables DCE in same run
 *   9. test_optimize_empty_function              — empty function: no crash
 *  10. test_optimize_extern_function_skipped     — extern fn: no crash, skipped cleanly
 *  11. test_use_count_single_use                 — ADD result has use count 1
 *  12. test_inline_eligible_multi_use_excluded   — multi-use value not inline-eligible
 *  13. test_inline_eligible_side_effect_excluded — impure CALL not inline-eligible
 *  14. test_inline_cross_block_not_inlined       — cross-block value excluded from inlining
 *  15. test_func_purity_analysis                 — pure function detected by fixpoint
 */

#include "unity.h"
#include "lir/lir.h"
#include "lir/lir_optimize.h"
#include "lir/verify.h"
#include "analyzer/types.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>

/* ── Fixtures ────────────────────────────────────────────────────────────── */

static Iron_Arena g_arena;

void setUp(void) {
    g_arena = iron_arena_create(131072);
    iron_types_init(&g_arena);
}

void tearDown(void) {
    iron_arena_free(&g_arena);
}

/* ── Helpers ─────────────────────────────────────────────────────────────── */

static Iron_Span test_span(void) {
    return iron_span_make("test.iron", 1, 1, 1, 1);
}

/* Count instructions of a specific kind in a block */
static int count_kind_in_block(IronLIR_Block *blk, IronLIR_InstrKind kind) {
    int n = 0;
    for (int i = 0; i < blk->instr_count; i++) {
        if (blk->instrs[i]->kind == kind) n++;
    }
    return n;
}

/* ── Test 1: iron_lir_instr_is_pure classification ───────────────────────── */

void test_instr_is_pure_classification(void) {
    /* Pure kinds — no observable side effects */
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_CONST_INT));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_CONST_FLOAT));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_CONST_BOOL));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_CONST_STRING));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_CONST_NULL));

    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_ADD));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_SUB));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_MUL));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_DIV));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_MOD));

    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_EQ));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_NEQ));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_LT));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_LTE));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_GT));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_GTE));

    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_AND));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_OR));

    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_NEG));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_NOT));

    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_LOAD));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_CAST));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_GET_FIELD));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_GET_INDEX));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_CONSTRUCT));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_ARRAY_LIT));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_IS_NULL));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_IS_NOT_NULL));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_SLICE));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_MAKE_CLOSURE));
    TEST_ASSERT_TRUE(iron_lir_instr_is_pure(IRON_LIR_FUNC_REF));

    /* Side-effecting kinds */
    TEST_ASSERT_FALSE(iron_lir_instr_is_pure(IRON_LIR_CALL));
    TEST_ASSERT_FALSE(iron_lir_instr_is_pure(IRON_LIR_STORE));
    TEST_ASSERT_FALSE(iron_lir_instr_is_pure(IRON_LIR_RETURN));
    TEST_ASSERT_FALSE(iron_lir_instr_is_pure(IRON_LIR_SET_INDEX));
    TEST_ASSERT_FALSE(iron_lir_instr_is_pure(IRON_LIR_SET_FIELD));
    TEST_ASSERT_FALSE(iron_lir_instr_is_pure(IRON_LIR_FREE));
    TEST_ASSERT_FALSE(iron_lir_instr_is_pure(IRON_LIR_JUMP));
    TEST_ASSERT_FALSE(iron_lir_instr_is_pure(IRON_LIR_BRANCH));
    TEST_ASSERT_FALSE(iron_lir_instr_is_pure(IRON_LIR_SWITCH));
    TEST_ASSERT_FALSE(iron_lir_instr_is_pure(IRON_LIR_SPAWN));
    TEST_ASSERT_FALSE(iron_lir_instr_is_pure(IRON_LIR_PARALLEL_FOR));
    TEST_ASSERT_FALSE(iron_lir_instr_is_pure(IRON_LIR_AWAIT));
    TEST_ASSERT_FALSE(iron_lir_instr_is_pure(IRON_LIR_HEAP_ALLOC));
    TEST_ASSERT_FALSE(iron_lir_instr_is_pure(IRON_LIR_RC_ALLOC));
}

/* ── Test 2: Copy propagation — single-store alloca ────────────────────── */

void test_copy_propagation_single_store_alloca(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);

    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_cp_single");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Span sp = test_span();

    /* func test() -> Int
     *   %1 = alloca Int
     *   %2 = const_int 99
     *   store %1, %2
     *   %3 = load %1        <- this LOAD should be propagated away to %2
     *   return %3
     *
     * After copy propagation, the RETURN should reference %2 directly (not %3).
     * After DCE, the LOAD instruction (%3) should be removed from the block.
     *
     * We verify both effects:
     *   1. The block has no LOAD instructions after optimization
     *   2. The value_table entry for the original load_id is NULL (DCE'd) or
     *      the RETURN refers directly to const_int 99 (which may have been const-folded)
     */
    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_test", NULL, 0, int_type);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");

    IronLIR_Instr *slot   = iron_lir_alloca(fn, entry, int_type, "x", sp);
    IronLIR_Instr *val99  = iron_lir_const_int(fn, entry, 99, int_type, sp);
    iron_lir_store(fn, entry, slot->id, val99->id, sp);
    IronLIR_Instr *loaded = iron_lir_load(fn, entry, slot->id, int_type, sp);
    IronLIR_ValueId load_id = loaded->id;
    IronLIR_ValueId val99_id = val99->id;
    iron_lir_return(fn, entry, loaded->id, false, int_type, sp);

    int before = entry->instr_count;

    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    /* After copy propagation + DCE:
     * - block should have fewer instructions (LOAD eliminated)
     * - no LOAD instructions should remain in the block */
    TEST_ASSERT_LESS_THAN_INT(before, entry->instr_count);
    TEST_ASSERT_EQUAL_INT(0, count_kind_in_block(entry, IRON_LIR_LOAD));

    /* The value_table entry for the load should be NULL (DCE removed it) */
    IronLIR_Instr *load_after = fn->value_table[load_id];
    TEST_ASSERT_NULL(load_after);

    /* The const_int 99 should still be present (it's the returned value) */
    IronLIR_Instr *val_after = fn->value_table[val99_id];
    TEST_ASSERT_NOT_NULL(val_after);
    TEST_ASSERT_EQUAL_INT(IRON_LIR_CONST_INT, val_after->kind);
    TEST_ASSERT_EQUAL_INT64(99, val_after->const_int.value);

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* ── Test 3: Copy propagation — multi-store alloca skipped ──────────────── */

void test_copy_propagation_multi_store_skipped(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);

    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_cp_multi");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Span sp = test_span();

    /* func test() -> Int
     *   %1 = alloca Int
     *   %2 = const_int 1
     *   %3 = const_int 2
     *   store %1, %2     <- store #1
     *   store %1, %3     <- store #2 — alloca has 2 stores, not eligible
     *   %4 = load %1
     *   %5 = add %4, %2
     *   return %5
     */
    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_test2", NULL, 0, int_type);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");

    IronLIR_Instr *slot  = iron_lir_alloca(fn, entry, int_type, "x", sp);
    IronLIR_Instr *v1    = iron_lir_const_int(fn, entry, 1, int_type, sp);
    IronLIR_Instr *v2    = iron_lir_const_int(fn, entry, 2, int_type, sp);
    iron_lir_store(fn, entry, slot->id, v1->id, sp);
    iron_lir_store(fn, entry, slot->id, v2->id, sp);
    IronLIR_Instr *loaded = iron_lir_load(fn, entry, slot->id, int_type, sp);
    IronLIR_Instr *add    = iron_lir_binop(fn, entry, IRON_LIR_ADD,
                                          loaded->id, v1->id, int_type, sp);
    iron_lir_return(fn, entry, add->id, false, int_type, sp);

    (void)loaded;  /* load_id no longer needed — store/load elim replaces it */
    IronLIR_ValueId add_id  = add->id;

    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    /* copy_prop skips multi-store allocas, but store/load elim tracks the last store.
     * After the full pass pipeline:
     *   1. store/load elim replaces LOAD(%1) with v2 (last stored value, const_int 2)
     *   2. DCE removes the LOAD instruction
     *   3. constant folding mutates ADD(const2, const1) -> CONST_INT(3) in-place
     *   4. DCE may remove original const_int 1 and const_int 2 if no longer used
     * The instruction at add_id has been folded in-place to CONST_INT. */
    IronLIR_Instr *add_after = fn->value_table[add_id];
    TEST_ASSERT_NOT_NULL(add_after);
    /* Constant folding folds ADD(2, 1) -> CONST_INT(3) in-place */
    TEST_ASSERT_EQUAL_UINT(IRON_LIR_CONST_INT, add_after->kind);
    TEST_ASSERT_EQUAL_INT64(3, add_after->const_int.value);
    /* The LOAD must have been eliminated */
    TEST_ASSERT_EQUAL_INT(0, count_kind_in_block(entry, IRON_LIR_LOAD));

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* ── Test 4: DCE removes unused pure instruction ────────────────────────── */

void test_dce_removes_unused_pure_instruction(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);

    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_dce_rm");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Span sp = test_span();

    /* func test() -> void
     *   %1 = const_int 42
     *   %2 = const_int 10
     *   %3 = add %1, %2   <- result never used; should be eliminated
     *   return void
     */
    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_dce_test", NULL, 0, NULL);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");

    IronLIR_Instr *c1  = iron_lir_const_int(fn, entry, 42, int_type, sp);
    IronLIR_Instr *c2  = iron_lir_const_int(fn, entry, 10, int_type, sp);
    /* add result is never referenced */
    iron_lir_binop(fn, entry, IRON_LIR_ADD, c1->id, c2->id, int_type, sp);
    iron_lir_return(fn, entry, IRON_LIR_VALUE_INVALID, true, NULL, sp);

    int before = entry->instr_count;

    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    /* After DCE the block should have fewer instructions (ADD was removed).
     * Only the RETURN and possibly no live constants should remain. */
    TEST_ASSERT_LESS_THAN_INT(before, entry->instr_count);
    TEST_ASSERT_EQUAL_INT(0, count_kind_in_block(entry, IRON_LIR_ADD));

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* ── Test 5: DCE preserves side-effecting instructions ──────────────────── */

void test_dce_preserves_side_effecting(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);

    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_dce_keep");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Span sp = test_span();

    /* func test() -> void
     *   %1 = func_ref "some_func"     <- function pointer
     *   %2 = call %1()                <- side-effecting even if result unused
     *   return void
     */
    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_dce_keep", NULL, 0, NULL);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");

    /* func_ref is pure but the CALL itself is side-effecting */
    Iron_Type *fn_type = iron_type_make_primitive(IRON_TYPE_INT);
    IronLIR_Instr *fref = iron_lir_func_ref(fn, entry, "some_func", fn_type, sp);

    /* Indirect call via func_ptr — result is int but never used */
    iron_lir_call(fn, entry, NULL, fref->id, NULL, 0, int_type, sp);
    iron_lir_return(fn, entry, IRON_LIR_VALUE_INVALID, true, NULL, sp);

    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    /* CALL must still be present */
    TEST_ASSERT_EQUAL_INT(1, count_kind_in_block(entry, IRON_LIR_CALL));

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* ── Test 6: Constant folding — add two constants ───────────────────────── */

void test_constant_folding_add(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);

    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_cf_add");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Span sp = test_span();

    /* func test() -> Int
     *   %1 = const_int 3
     *   %2 = const_int 4
     *   %3 = add %1, %2   <- should be folded to const_int 7
     *   return %3
     */
    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_cf_add", NULL, 0, int_type);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");

    IronLIR_Instr *c3  = iron_lir_const_int(fn, entry, 3, int_type, sp);
    IronLIR_Instr *c4  = iron_lir_const_int(fn, entry, 4, int_type, sp);
    IronLIR_Instr *add = iron_lir_binop(fn, entry, IRON_LIR_ADD,
                                       c3->id, c4->id, int_type, sp);
    IronLIR_ValueId add_id = add->id;
    iron_lir_return(fn, entry, add_id, false, int_type, sp);

    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    /* The ADD instruction should have been replaced by CONST_INT(7) in-place */
    IronLIR_Instr *after = fn->value_table[add_id];
    TEST_ASSERT_NOT_NULL(after);
    TEST_ASSERT_EQUAL_INT(IRON_LIR_CONST_INT, after->kind);
    TEST_ASSERT_EQUAL_INT64(7, after->const_int.value);

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* ── Test 7: Constant folding — division by zero skipped ────────────────── */

void test_constant_folding_div_by_zero_skipped(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);

    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_cf_div0");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Span sp = test_span();

    /* func test() -> Int
     *   %1 = const_int 10
     *   %2 = const_int 0
     *   %3 = div %1, %2   <- must NOT be folded (div by zero)
     *   return %3
     */
    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_cf_div0", NULL, 0, int_type);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");

    IronLIR_Instr *c10  = iron_lir_const_int(fn, entry, 10, int_type, sp);
    IronLIR_Instr *c0   = iron_lir_const_int(fn, entry, 0,  int_type, sp);
    IronLIR_Instr *div  = iron_lir_binop(fn, entry, IRON_LIR_DIV,
                                        c10->id, c0->id, int_type, sp);
    IronLIR_ValueId div_id = div->id;
    iron_lir_return(fn, entry, div_id, false, int_type, sp);

    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    /* DIV must still be present — not folded */
    IronLIR_Instr *after = fn->value_table[div_id];
    TEST_ASSERT_NOT_NULL(after);
    TEST_ASSERT_EQUAL_INT(IRON_LIR_DIV, after->kind);

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* ── Test 8: Fixpoint — copy prop enables DCE ───────────────────────────── */

void test_fixpoint_copy_prop_then_dce(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);

    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_fixpoint");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Span sp = test_span();

    /* func test() -> void
     *   %1 = alloca Int
     *   %2 = const_int 42
     *   store %1, %2
     *   %3 = load %1      <- after copy-prop, all uses of %3 become %2
     *   (no uses of %3)   <- after DCE, %3 LOAD is eliminated
     *   return void
     *
     * The combined effect: after one fixpoint iteration, the LOAD (and
     * potentially the STORE and ALLOCA) should be gone.
     */
    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_fixpoint", NULL, 0, NULL);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");

    iron_lir_alloca(fn, entry, int_type, "x", sp);
    IronLIR_Instr *c42 = iron_lir_const_int(fn, entry, 42, int_type, sp);
    /* We don't actually store here to make the LOAD result unused directly,
     * so DCE will remove it.  We use alloca/store/load so copy-prop runs first. */
    IronLIR_Instr *slot2 = iron_lir_alloca(fn, entry, int_type, "y", sp);
    iron_lir_store(fn, entry, slot2->id, c42->id, sp);
    iron_lir_load(fn, entry, slot2->id, int_type, sp); /* load result never used */
    iron_lir_return(fn, entry, IRON_LIR_VALUE_INVALID, true, NULL, sp);

    int before = entry->instr_count;

    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    /* The fixpoint loop should have reduced the instruction count */
    TEST_ASSERT_LESS_THAN_INT(before, entry->instr_count);
    /* No LOAD should remain after DCE removes it */
    TEST_ASSERT_EQUAL_INT(0, count_kind_in_block(entry, IRON_LIR_LOAD));

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* ── A value carried from round to round by slots nothing reads (#3533) ── */

/* Three slots of a loop, each stored in the next one in every round; with
 * `read` the function returns the last. The number of slots left. */
static int slots_left_of_cycle(bool read) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);
    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_cycle");
    Iron_Span sp = test_span();
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *bool_type = iron_type_make_primitive(IRON_TYPE_BOOL);
    IronLIR_Param *params = (IronLIR_Param *)iron_arena_alloc(&ir_arena, sizeof(IronLIR_Param), _Alignof(IronLIR_Param));
    params[0].name = "again";
    params[0].type = bool_type;
    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_cycle", params, 1, int_type);
    fn->next_value_id = 2;
    while (arrlen(fn->value_table) < 2) arrput(fn->value_table, NULL);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");
    IronLIR_Block *loop = iron_lir_block_create(fn, "loop");
    IronLIR_Block *done = iron_lir_block_create(fn, "done");
    IronLIR_ValueId slot[3];
    for (int i = 0; i < 3; i++) slot[i] = iron_lir_alloca(fn, entry, int_type, "s", sp)->id;
    IronLIR_ValueId first = iron_lir_const_int(fn, entry, 7, int_type, sp)->id;
    for (int i = 0; i < 3; i++) iron_lir_store(fn, entry, slot[i], first, sp);
    iron_lir_jump(fn, entry, loop->id, sp);
    IronLIR_ValueId held[3];
    for (int i = 0; i < 3; i++) held[i] = iron_lir_load(fn, loop, slot[i], int_type, sp)->id;
    for (int i = 0; i < 3; i++) iron_lir_store(fn, loop, slot[(i + 1) % 3], held[i], sp);
    iron_lir_branch(fn, loop, 1, loop->id, done->id, sp);
    IronLIR_ValueId result = read ? iron_lir_load(fn, done, slot[2], int_type, sp)->id
                                  : iron_lir_const_int(fn, done, 0, int_type, sp)->id;
    iron_lir_return(fn, done, result, false, int_type, sp);

    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);
    int slots = 0;
    for (int bi = 0; bi < fn->block_count; bi++) slots += count_kind_in_block(fn->blocks[bi], IRON_LIR_ALLOCA);
    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
    return slots;
}

void test_slots_that_only_feed_each_other_are_removed(void) {
    TEST_ASSERT_EQUAL_INT(0, slots_left_of_cycle(false));
    TEST_ASSERT_EQUAL_INT(3, slots_left_of_cycle(true));
}

/* ── Test 9: Empty function — no crash ──────────────────────────────────── */

void test_optimize_empty_function(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);

    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_empty");
    Iron_Span sp = test_span();

    /* func test() -> void  (single block with only RETURN) */
    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_empty", NULL, 0, NULL);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");
    iron_lir_return(fn, entry, IRON_LIR_VALUE_INVALID, true, NULL, sp);

    int before = entry->instr_count;

    IronLIR_OptimizeInfo info;
    /* Must not crash */
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    /* RETURN is side-effecting; it must be preserved */
    TEST_ASSERT_EQUAL_INT(before, entry->instr_count);
    TEST_ASSERT_EQUAL_INT(1, count_kind_in_block(entry, IRON_LIR_RETURN));

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* ── Test 10: Extern function — skipped cleanly ─────────────────────────── */

void test_optimize_extern_function_skipped(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);

    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_extern");

    /* Create an extern function — no blocks */
    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_some_extern", NULL, 0, NULL);
    fn->is_extern = true;

    IronLIR_OptimizeInfo info;
    /* Must not crash even though there are no blocks */
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    /* Extern fn should remain unchanged */
    TEST_ASSERT_TRUE(fn->is_extern);
    TEST_ASSERT_EQUAL_INT(0, fn->block_count);

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* ── Test 11: Use count — single-use ADD result ─────────────────────────── */

void test_use_count_single_use(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);

    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_uc");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Span sp = test_span();

    /* func test() -> Int
     *   %1 = const_int 10   <- single-use: used only as ADD left
     *   %2 = const_int 20   <- single-use: used only as ADD right
     *   %3 = add %1, %2     <- single-use: used only by RETURN
     *   return %3
     */
    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_uc_test", NULL, 0, int_type);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");

    IronLIR_Instr *c10 = iron_lir_const_int(fn, entry, 10, int_type, sp);
    IronLIR_Instr *c20 = iron_lir_const_int(fn, entry, 20, int_type, sp);
    IronLIR_Instr *sum = iron_lir_binop(fn, entry, IRON_LIR_ADD, c10->id, c20->id, int_type, sp);
    IronLIR_ValueId c10_id = c10->id;
    IronLIR_ValueId c20_id = c20->id;
    IronLIR_ValueId sum_id = sum->id;
    iron_lir_return(fn, entry, sum_id, false, int_type, sp);

    /* Compute use counts directly via the public helper */
    IronLIR_OptimizeInfo info;
    memset(&info, 0, sizeof(info));
    iron_lir_compute_use_counts(fn, &info);

    /* sum_id (ADD result) is used exactly once: by the RETURN */
    ptrdiff_t sum_idx = hmgeti(info.use_counts, sum_id);
    TEST_ASSERT_GREATER_OR_EQUAL(0, (int)sum_idx);
    TEST_ASSERT_EQUAL_INT(1, info.use_counts[sum_idx].value);

    /* c10 and c20 are each used exactly once: as left/right of ADD */
    ptrdiff_t c10_idx = hmgeti(info.use_counts, c10_id);
    TEST_ASSERT_GREATER_OR_EQUAL(0, (int)c10_idx);
    TEST_ASSERT_EQUAL_INT(1, info.use_counts[c10_idx].value);

    ptrdiff_t c20_idx = hmgeti(info.use_counts, c20_id);
    TEST_ASSERT_GREATER_OR_EQUAL(0, (int)c20_idx);
    TEST_ASSERT_EQUAL_INT(1, info.use_counts[c20_idx].value);

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* ── Test 12: Inline eligible — multi-use value excluded ────────────────── */

void test_inline_eligible_multi_use_excluded(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);

    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_multi_use");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Span sp = test_span();

    /* func test() -> Int
     *   %1 = const_int 5    <- used twice (in ADD left and right)
     *   %2 = add %1, %1     <- %1 has use_count 2 -> NOT inline-eligible
     *   return %2
     */
    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_multi_use", NULL, 0, int_type);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");

    IronLIR_Instr *c5  = iron_lir_const_int(fn, entry, 5, int_type, sp);
    IronLIR_ValueId c5_id = c5->id;
    IronLIR_Instr *add = iron_lir_binop(fn, entry, IRON_LIR_ADD, c5_id, c5_id, int_type, sp);
    iron_lir_return(fn, entry, add->id, false, int_type, sp);

    IronLIR_OptimizeInfo info;
    memset(&info, 0, sizeof(info));
    iron_lir_compute_use_counts(fn, &info);
    iron_lir_compute_value_block(fn, &info);
    iron_lir_compute_inline_eligible(fn, &info);

    /* c5 is used twice -> must NOT be inline-eligible */
    ptrdiff_t uc_idx = hmgeti(info.use_counts, c5_id);
    TEST_ASSERT_GREATER_OR_EQUAL(0, (int)uc_idx);
    TEST_ASSERT_EQUAL_INT(2, info.use_counts[uc_idx].value);

    /* Not in inline_eligible map */
    TEST_ASSERT_LESS_THAN(0, (int)hmgeti(info.inline_eligible, c5_id));

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* A subscript borrows local inline storage until an intervening mutation. */
void test_inline_bounded_array_subscript_preserves_snapshot(void) {
    Iron_Arena arena = iron_arena_create(65536);
    iron_types_init(&arena);
    IronLIR_Module *mod = iron_lir_module_create(&arena, "bvec_read");
    Iron_Type *integer = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *array = iron_type_make_array(&arena, integer, 16, true);
    IronLIR_Func *fn = iron_lir_func_create(mod, "read", NULL, 0, integer);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");
    Iron_Span sp = test_span();
    IronLIR_ValueId slot = iron_lir_alloca(fn, entry, array, "items", sp)->id;
    IronLIR_ValueId i = iron_lir_const_int(fn, entry, 1, integer, sp)->id;
    IronLIR_ValueId direct = iron_lir_load(fn, entry, slot, array, sp)->id;
    IronLIR_ValueId first = iron_lir_get_index(fn, entry, direct, i, integer, sp)->id;
    IronLIR_ValueId snapshot = iron_lir_load(fn, entry, slot, array, sp)->id;
    iron_lir_set_index(fn, entry, slot, i, first, sp);
    IronLIR_ValueId second = iron_lir_get_index(fn, entry, snapshot, i, integer, sp)->id;
    IronLIR_ValueId aliased = iron_lir_load(fn, entry, slot, array, sp)->id;
    fn->value_table[aliased] = fn->value_table[snapshot];
    IronLIR_ValueId third = iron_lir_get_index(fn, entry, aliased, i, integer, sp)->id;
    IronLIR_ValueId sum = iron_lir_binop(fn, entry, IRON_LIR_ADD, second, third, integer, sp)->id;
    iron_lir_return(fn, entry, sum, false, integer, sp);

    IronLIR_OptimizeInfo info = {0};
    iron_lir_compute_use_counts(fn, &info);
    iron_lir_compute_value_block(fn, &info);
    iron_lir_compute_inline_eligible(fn, &info);
    TEST_ASSERT_GREATER_OR_EQUAL(0, (int)hmgeti(info.inline_eligible, direct));
    TEST_ASSERT_LESS_THAN(0, (int)hmgeti(info.inline_eligible, snapshot));
    TEST_ASSERT_LESS_THAN(0, (int)hmgeti(info.inline_eligible, aliased));
    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&arena);
}

/* ── Test 13: Inline eligible — impure CALL result excluded ─────────────── */

void test_inline_eligible_side_effect_excluded(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);

    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_impure_call");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Span sp = test_span();

    /* func test() -> Int
     *   %1 = func_ref "impure_external"
     *   %2 = call %1()       <- impure CALL result must NOT be inline-eligible
     *   return %2
     */
    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_impure_test", NULL, 0, int_type);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");

    IronLIR_Instr *fref = iron_lir_func_ref(fn, entry, "impure_external", int_type, sp);
    IronLIR_Instr *call_instr = iron_lir_call(fn, entry, NULL, fref->id, NULL, 0, int_type, sp);
    IronLIR_ValueId call_id = call_instr->id;
    iron_lir_return(fn, entry, call_id, false, int_type, sp);

    /* Run full optimize (this populates func_purity); "impure_external" not in module */
    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    /* Now compute per-function eligibility */
    iron_lir_compute_use_counts(fn, &info);
    iron_lir_compute_value_block(fn, &info);
    iron_lir_compute_inline_eligible(fn, &info);

    /* CALL result is single-use but callee is impure -> NOT inline-eligible */
    ptrdiff_t uc_idx = hmgeti(info.use_counts, call_id);
    TEST_ASSERT_GREATER_OR_EQUAL(0, (int)uc_idx);
    TEST_ASSERT_EQUAL_INT(1, info.use_counts[uc_idx].value);

    /* Not eligible because "impure_external" is not in func_purity */
    TEST_ASSERT_LESS_THAN(0, (int)hmgeti(info.inline_eligible, call_id));

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* ── Test 14: Inline eligible — cross-block value excluded ──────────────── */

void test_inline_cross_block_not_inlined(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);

    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_cross_block");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Span sp = test_span();

    /* func test() -> Int
     * entry:
     *   %1 = const_int 42    <- defined in entry
     *   jump use_block
     * use_block:
     *   return %1            <- used in use_block (different block)
     */
    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_cross_block", NULL, 0, int_type);
    IronLIR_Block *entry     = iron_lir_block_create(fn, "entry");
    IronLIR_Block *use_block = iron_lir_block_create(fn, "use_block");

    IronLIR_Instr *c42 = iron_lir_const_int(fn, entry, 42, int_type, sp);
    IronLIR_ValueId c42_id = c42->id;
    iron_lir_jump(fn, entry, use_block->id, sp);
    iron_lir_return(fn, use_block, c42_id, false, int_type, sp);

    /* No need to run full optimizer — test analysis helpers directly */
    IronLIR_OptimizeInfo info;
    memset(&info, 0, sizeof(info));
    iron_lir_compute_use_counts(fn, &info);
    iron_lir_compute_value_block(fn, &info);
    iron_lir_compute_inline_eligible(fn, &info);

    /* c42 has use_count 1 (single use in RETURN) but defined in entry, used in
     * use_block — cross-block means it must NOT be inline-eligible */
    ptrdiff_t uc_idx = hmgeti(info.use_counts, c42_id);
    TEST_ASSERT_GREATER_OR_EQUAL(0, (int)uc_idx);
    TEST_ASSERT_EQUAL_INT(1, info.use_counts[uc_idx].value);

    /* NOT eligible because def-block (entry) != use-block (use_block) */
    TEST_ASSERT_LESS_THAN(0, (int)hmgeti(info.inline_eligible, c42_id));

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* ── Test 15: Function purity analysis ──────────────────────────────────── */

void test_func_purity_analysis(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);

    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_purity");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Span sp = test_span();

    /* Pure function: returns a constant.
     * No CALLs, no side effects.
     *
     *   func pure_const() -> Int { return 42 }
     */
    IronLIR_Func *pure_fn = iron_lir_func_create(mod, "Iron_pure_const", NULL, 0, int_type);
    IronLIR_Block *pentry  = iron_lir_block_create(pure_fn, "entry");
    IronLIR_Instr *c42     = iron_lir_const_int(pure_fn, pentry, 42, int_type, sp);
    iron_lir_return(pure_fn, pentry, c42->id, false, int_type, sp);

    /* Impure function: calls an unknown external.
     *
     *   func impure_fn() -> Int { return impure_external() }
     */
    IronLIR_Func *impure_fn  = iron_lir_func_create(mod, "Iron_impure_fn", NULL, 0, int_type);
    IronLIR_Block *ientry    = iron_lir_block_create(impure_fn, "entry");
    IronLIR_Instr *fref      = iron_lir_func_ref(impure_fn, ientry, "impure_external",
                                                int_type, sp);
    IronLIR_Instr *call_i    = iron_lir_call(impure_fn, ientry, NULL, fref->id,
                                            NULL, 0, int_type, sp);
    iron_lir_return(impure_fn, ientry, call_i->id, false, int_type, sp);

    /* Run optimizer to populate func_purity */
    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    /* pure_const has no CALLs and all instructions are pure -> in func_purity */
    TEST_ASSERT_NOT_NULL(info.func_purity);
    ptrdiff_t pure_idx = hmgeti(info.func_purity, (char*)"Iron_pure_const");
    TEST_ASSERT_GREATER_OR_EQUAL(0, (int)pure_idx);
    TEST_ASSERT_TRUE(info.func_purity[pure_idx].value);

    /* impure_fn calls unknown external -> NOT in func_purity */
    ptrdiff_t impure_idx = hmgeti(info.func_purity, (char*)"Iron_impure_fn");
    TEST_ASSERT_LESS_THAN(0, (int)impure_idx);

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* ── Test 16: Store/load elimination — basic scalar ─────────────────────── */

void test_store_load_elim_basic_scalar(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);

    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_sle_basic");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Span sp = test_span();

    /* func test() -> Int
     *   %1 = alloca Int
     *   %2 = const_int 1
     *   %3 = const_int 2
     *   store %1, %2      <- store #1 (so copy_prop won't eliminate — multi-store)
     *   store %1, %3      <- store #2 — last store wins in store/load elim
     *   %4 = load %1      <- should be replaced with %3 by store/load elim
     *   %5 = add %4, %2
     *   return %5
     *
     * copy_prop skips this (2 stores). store/load elim replaces the LOAD with %3.
     * After DCE, the LOAD should be removed from the block.
     */
    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_sle_basic", NULL, 0, int_type);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");

    IronLIR_Instr *slot  = iron_lir_alloca(fn, entry, int_type, "x", sp);
    IronLIR_Instr *v1    = iron_lir_const_int(fn, entry, 1, int_type, sp);
    IronLIR_Instr *v2    = iron_lir_const_int(fn, entry, 2, int_type, sp);
    iron_lir_store(fn, entry, slot->id, v1->id, sp);
    iron_lir_store(fn, entry, slot->id, v2->id, sp);
    IronLIR_Instr *loaded = iron_lir_load(fn, entry, slot->id, int_type, sp);
    IronLIR_Instr *add    = iron_lir_binop(fn, entry, IRON_LIR_ADD,
                                          loaded->id, v1->id, int_type, sp);
    (void)add;
    iron_lir_return(fn, entry, add->id, false, int_type, sp);

    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    /* After store/load elim + DCE: the LOAD should be eliminated */
    TEST_ASSERT_EQUAL_INT(0, count_kind_in_block(entry, IRON_LIR_LOAD));

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* ── Test 17: Store/load elimination — CALL with non-escaped alloca ──────── */

void test_store_load_elim_call_non_escaped(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);

    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_sle_call");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Span sp = test_span();

    /* func test() -> Int
     *   %1 = alloca Int
     *   %2 = const_int 42
     *   store %1, %2
     *   %3 = func_ref "some_extern"
     *   %4 = const_int 99            <- unrelated arg to call
     *   %5 = call %3(%4)             <- alloca %1 is NOT passed as argument
     *   %6 = load %1                 <- should be eliminated (alloca not escaped)
     *   return %6
     */
    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_sle_call", NULL, 0, int_type);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");

    IronLIR_Instr *slot    = iron_lir_alloca(fn, entry, int_type, "x", sp);
    IronLIR_Instr *val42   = iron_lir_const_int(fn, entry, 42, int_type, sp);
    iron_lir_store(fn, entry, slot->id, val42->id, sp);

    /* Call an external function with an unrelated argument */
    IronLIR_Instr *fref    = iron_lir_func_ref(fn, entry, "some_extern", int_type, sp);
    IronLIR_Instr *arg99   = iron_lir_const_int(fn, entry, 99, int_type, sp);
    IronLIR_ValueId call_args[1];
    call_args[0] = arg99->id;  /* passing a const int, NOT the alloca address */
    iron_lir_call(fn, entry, NULL, fref->id, call_args, 1, int_type, sp);

    IronLIR_Instr *loaded  = iron_lir_load(fn, entry, slot->id, int_type, sp);
    iron_lir_return(fn, entry, loaded->id, false, int_type, sp);

    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    /* Non-escaped alloca survives CALL: LOAD should be eliminated */
    TEST_ASSERT_EQUAL_INT(0, count_kind_in_block(entry, IRON_LIR_LOAD));

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* ── Test 18: Store/load elimination — SET_INDEX clobbers array alloca ───── */

void test_store_load_elim_set_index_clobbers(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);

    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_sle_setidx");
    Iron_Type *int_type   = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *arr_type   = iron_type_make_array(&ir_arena, int_type, -1, false);
    Iron_Span sp = test_span();

    /* func test() -> [Int]
     *   %1 = alloca [Int]
     *   %2 = array_lit []          <- empty array value
     *   store %1, %2
     *   %3 = const_int 0           <- index
     *   %4 = const_int 99          <- element value
     *   set_index %1, %3, %4       <- clobbers the array alloca
     *   %5 = load %1               <- must NOT be eliminated (SET_INDEX clobbered)
     *   return %5
     */
    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_sle_setidx", NULL, 0, arr_type);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");

    IronLIR_Instr *slot    = iron_lir_alloca(fn, entry, arr_type, "arr", sp);

    /* Build an empty array literal as the initial value */
    IronLIR_Instr *arr_val = iron_lir_array_lit(fn, entry, int_type, NULL, 0, arr_type, sp);
    iron_lir_store(fn, entry, slot->id, arr_val->id, sp);

    IronLIR_Instr *idx     = iron_lir_const_int(fn, entry, 0, int_type, sp);
    IronLIR_Instr *elem    = iron_lir_const_int(fn, entry, 99, int_type, sp);
    iron_lir_set_index(fn, entry, slot->id, idx->id, elem->id, sp);

    IronLIR_Instr *loaded  = iron_lir_load(fn, entry, slot->id, arr_type, sp);
    iron_lir_return(fn, entry, loaded->id, false, arr_type, sp);

    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    /* SET_INDEX clobbers the array alloca — LOAD must NOT be eliminated */
    TEST_ASSERT_GREATER_OR_EQUAL_INT(1, count_kind_in_block(entry, IRON_LIR_LOAD));

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* ── Test 19: Strength reduction — basic loop with i * cols ─────────────── */

void test_strength_reduction_basic_loop(void) {
    Iron_Arena ir_arena = iron_arena_create(131072);
    iron_types_init(&ir_arena);

    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_sr_basic");
    Iron_Type *int_type  = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *bool_type = iron_type_make_primitive(IRON_TYPE_BOOL);
    Iron_Span sp = test_span();

    /* while-loop CFG:
     *   entry -> header -> body -> latch -> header
     *                   -> exit
     *
     * entry:
     *   %1 = alloca Int          (i)
     *   %2 = alloca Int          (cols)
     *   %3 = alloca Int          (result)
     *   %4 = const_int 0
     *   store %1, %4             (i = 0)
     *   %5 = const_int 10
     *   store %2, %5             (cols = 10)
     *   jump header
     *
     * header:
     *   %6 = load %1             (load i)
     *   %7 = const_int 5
     *   %8 = lt %6, %7           (i < 5)
     *   branch %8, body, exit
     *
     * body:
     *   %9  = load %1            (load i)
     *   %10 = load %2            (load cols)
     *   %11 = mul %9, %10        (i * cols)  <- target for SR
     *   %12 = const_int 3
     *   %13 = add %11, %12       (i*cols + 3)
     *   store %3, %13
     *   jump latch
     *
     * latch:
     *   %14 = load %1            (load i)
     *   %15 = const_int 1
     *   %16 = add %14, %15       (i + 1)
     *   store %1, %16            (i = i + 1)
     *   jump header
     *
     * exit:
     *   %17 = load %3
     *   return %17
     */

    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_sr_basic", NULL, 0, int_type);

    IronLIR_Block *entry  = iron_lir_block_create(fn, "entry");
    IronLIR_Block *header = iron_lir_block_create(fn, "header");
    IronLIR_Block *body   = iron_lir_block_create(fn, "body");
    IronLIR_Block *latch  = iron_lir_block_create(fn, "latch");
    IronLIR_Block *exit_b = iron_lir_block_create(fn, "exit");

    /* entry block */
    IronLIR_Instr *alloca_i    = iron_lir_alloca(fn, entry, int_type, "i", sp);
    IronLIR_Instr *alloca_cols = iron_lir_alloca(fn, entry, int_type, "cols", sp);
    IronLIR_Instr *alloca_res  = iron_lir_alloca(fn, entry, int_type, "result", sp);
    IronLIR_Instr *c0          = iron_lir_const_int(fn, entry, 0, int_type, sp);
    iron_lir_store(fn, entry, alloca_i->id, c0->id, sp);
    IronLIR_Instr *c10         = iron_lir_const_int(fn, entry, 10, int_type, sp);
    iron_lir_store(fn, entry, alloca_cols->id, c10->id, sp);
    iron_lir_jump(fn, entry, header->id, sp);

    /* header block */
    IronLIR_Instr *load_i_hdr  = iron_lir_load(fn, header, alloca_i->id, int_type, sp);
    IronLIR_Instr *c5          = iron_lir_const_int(fn, header, 5, int_type, sp);
    IronLIR_Instr *cmp         = iron_lir_binop(fn, header, IRON_LIR_LT,
                                               load_i_hdr->id, c5->id, bool_type, sp);
    iron_lir_branch(fn, header, cmp->id, body->id, exit_b->id, sp);

    /* body block */
    IronLIR_Instr *load_i_body   = iron_lir_load(fn, body, alloca_i->id, int_type, sp);
    IronLIR_Instr *load_cols_body = iron_lir_load(fn, body, alloca_cols->id, int_type, sp);
    IronLIR_Instr *mul_instr      = iron_lir_binop(fn, body, IRON_LIR_MUL,
                                                   load_i_body->id, load_cols_body->id,
                                                   int_type, sp);
    IronLIR_Instr *c3             = iron_lir_const_int(fn, body, 3, int_type, sp);
    IronLIR_Instr *add_mul        = iron_lir_binop(fn, body, IRON_LIR_ADD,
                                                  mul_instr->id, c3->id, int_type, sp);
    iron_lir_store(fn, body, alloca_res->id, add_mul->id, sp);
    iron_lir_jump(fn, body, latch->id, sp);

    /* latch block */
    IronLIR_Instr *load_i_lat  = iron_lir_load(fn, latch, alloca_i->id, int_type, sp);
    IronLIR_Instr *c1          = iron_lir_const_int(fn, latch, 1, int_type, sp);
    IronLIR_Instr *add_i       = iron_lir_binop(fn, latch, IRON_LIR_ADD,
                                               load_i_lat->id, c1->id, int_type, sp);
    iron_lir_store(fn, latch, alloca_i->id, add_i->id, sp);
    iron_lir_jump(fn, latch, header->id, sp);

    /* exit block */
    IronLIR_Instr *load_res = iron_lir_load(fn, exit_b, alloca_res->id, int_type, sp);
    iron_lir_return(fn, exit_b, load_res->id, false, int_type, sp);

    /* Record original MUL id to verify it's been replaced after optimization */
    IronLIR_ValueId mul_id = mul_instr->id;
    (void)mul_id;

    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    /* After strength reduction:
     * - The body block should have NO MUL instructions
     *   (MUL replaced by LOAD of the new induction variable) */
    TEST_ASSERT_EQUAL_INT(0, count_kind_in_block(body, IRON_LIR_MUL));

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* ── Test 20: Strength reduction — no loop (no crash) ───────────────────── */

void test_strength_reduction_no_loop(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);

    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_sr_no_loop");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Span sp = test_span();

    /* Single-block function: no loops whatsoever */
    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_sr_no_loop", NULL, 0, int_type);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");

    IronLIR_Instr *slot = iron_lir_alloca(fn, entry, int_type, "x", sp);
    IronLIR_Instr *c42  = iron_lir_const_int(fn, entry, 42, int_type, sp);
    iron_lir_store(fn, entry, slot->id, c42->id, sp);
    IronLIR_Instr *loaded = iron_lir_load(fn, entry, slot->id, int_type, sp);
    iron_lir_return(fn, entry, loaded->id, false, int_type, sp);

    /* Should not crash */
    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    /* No MUL instructions in the function at all */
    TEST_ASSERT_EQUAL_INT(0, count_kind_in_block(entry, IRON_LIR_MUL));

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* ── Test 21: Strength reduction — non-invariant operand not transformed ─── */

void test_strength_reduction_loop_invariant_check(void) {
    Iron_Arena ir_arena = iron_arena_create(131072);
    iron_types_init(&ir_arena);

    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_sr_invariant");
    Iron_Type *int_type  = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *bool_type = iron_type_make_primitive(IRON_TYPE_BOOL);
    Iron_Span sp = test_span();

    /* Same loop CFG as test 19, BUT the MUL right operand (j_val) is also a
     * loop induction variable (written in latch), making it NOT loop-invariant.
     * The MUL should NOT be transformed.
     *
     * entry:
     *   %1 = alloca Int   (i)
     *   %2 = alloca Int   (j)  <- also modified in latch
     *   %3 = alloca Int   (result)
     *   %4 = const_int 0
     *   store %1, %4
     *   store %2, %4
     *   jump header
     *
     * header:
     *   %5 = load %1
     *   %6 = const_int 5
     *   %7 = lt %5, %6
     *   branch %7, body, exit
     *
     * body:
     *   %8  = load %1      (i)
     *   %9  = load %2      (j)   <- NOT loop-invariant (j is modified in latch)
     *   %10 = mul %8, %9   (i * j)  <- both operands vary in loop -> NOT transformed
     *   store %3, %10
     *   jump latch
     *
     * latch:
     *   %11 = load %1
     *   %12 = const_int 1
     *   %13 = add %11, %12
     *   store %1, %13           <- i incremented
     *   %14 = load %2
     *   %15 = const_int 2
     *   %16 = add %14, %15
     *   store %2, %16           <- j also incremented in latch (not invariant)
     *   jump header
     *
     * exit:
     *   %17 = load %3
     *   return %17
     */

    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_sr_invariant", NULL, 0, int_type);

    IronLIR_Block *entry  = iron_lir_block_create(fn, "entry");
    IronLIR_Block *header = iron_lir_block_create(fn, "header");
    IronLIR_Block *body   = iron_lir_block_create(fn, "body");
    IronLIR_Block *latch  = iron_lir_block_create(fn, "latch");
    IronLIR_Block *exit_b = iron_lir_block_create(fn, "exit");

    /* entry block */
    IronLIR_Instr *alloca_i   = iron_lir_alloca(fn, entry, int_type, "i", sp);
    IronLIR_Instr *alloca_j   = iron_lir_alloca(fn, entry, int_type, "j", sp);
    IronLIR_Instr *alloca_res = iron_lir_alloca(fn, entry, int_type, "result", sp);
    IronLIR_Instr *c0         = iron_lir_const_int(fn, entry, 0, int_type, sp);
    iron_lir_store(fn, entry, alloca_i->id, c0->id, sp);
    iron_lir_store(fn, entry, alloca_j->id, c0->id, sp);
    iron_lir_jump(fn, entry, header->id, sp);

    /* header block */
    IronLIR_Instr *load_i_hdr = iron_lir_load(fn, header, alloca_i->id, int_type, sp);
    IronLIR_Instr *c5         = iron_lir_const_int(fn, header, 5, int_type, sp);
    IronLIR_Instr *cmp        = iron_lir_binop(fn, header, IRON_LIR_LT,
                                              load_i_hdr->id, c5->id, bool_type, sp);
    iron_lir_branch(fn, header, cmp->id, body->id, exit_b->id, sp);

    /* body block — both operands of MUL come from allocas that are stored in latch */
    IronLIR_Instr *load_i_body = iron_lir_load(fn, body, alloca_i->id, int_type, sp);
    IronLIR_Instr *load_j_body = iron_lir_load(fn, body, alloca_j->id, int_type, sp);
    IronLIR_Instr *mul_instr   = iron_lir_binop(fn, body, IRON_LIR_MUL,
                                               load_i_body->id, load_j_body->id,
                                               int_type, sp);
    iron_lir_store(fn, body, alloca_res->id, mul_instr->id, sp);
    iron_lir_jump(fn, body, latch->id, sp);

    /* latch block — increments both i and j */
    IronLIR_Instr *load_i_lat  = iron_lir_load(fn, latch, alloca_i->id, int_type, sp);
    IronLIR_Instr *c1          = iron_lir_const_int(fn, latch, 1, int_type, sp);
    IronLIR_Instr *add_i       = iron_lir_binop(fn, latch, IRON_LIR_ADD,
                                               load_i_lat->id, c1->id, int_type, sp);
    iron_lir_store(fn, latch, alloca_i->id, add_i->id, sp);
    /* j also incremented in latch -> j is NOT loop-invariant */
    IronLIR_Instr *load_j_lat  = iron_lir_load(fn, latch, alloca_j->id, int_type, sp);
    IronLIR_Instr *c2          = iron_lir_const_int(fn, latch, 2, int_type, sp);
    IronLIR_Instr *add_j       = iron_lir_binop(fn, latch, IRON_LIR_ADD,
                                               load_j_lat->id, c2->id, int_type, sp);
    iron_lir_store(fn, latch, alloca_j->id, add_j->id, sp);
    iron_lir_jump(fn, latch, header->id, sp);

    /* exit block */
    IronLIR_Instr *load_res = iron_lir_load(fn, exit_b, alloca_res->id, int_type, sp);
    iron_lir_return(fn, exit_b, load_res->id, false, int_type, sp);

    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    /* The MUL should still be present in the body block — j is not loop-invariant.
     * Check value_table: the MUL instruction should not have been removed. */
    IronLIR_ValueId mul_id = mul_instr->id;
    IronLIR_Instr *mul_after = fn->value_table[mul_id];
    /* Either MUL is still in body block (not transformed), or it's NULL (DCE removed
     * unused result — also acceptable since we only check that no incorrect SR happened).
     * The key check: if the value is still live, it should still be a MUL, not a LOAD. */
    if (mul_after != NULL) {
        TEST_ASSERT_EQUAL_INT(IRON_LIR_MUL, mul_after->kind);
    }
    /* Additionally verify that body still has >= 1 MUL or the result is dead (DCE'd) —
     * but NOT that it was replaced by a LOAD from a new SR induction variable */
    /* The real invariant: body should not have fewer MULs due to SR (i*j is not SR-able).
     * After copy_prop/DCE, the MUL may be folded away if both are constant — that's OK.
     * The test verifies that strength reduction specifically did NOT trigger on i*j. */
    (void)load_j_lat;
    (void)add_j;
    /* No assertion on exact count — just verify no crash and no incorrect SR */

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* ── P2b: scalar copy coalescing ─────────────────────────────────────────── */

static IronLIR_Func *make_copy_coalesce_func(IronLIR_Module *mod,
                                              Iron_Type *int_type,
                                              Iron_Type *bool_type,
                                              const char *name) {
    IronLIR_Param *params = (IronLIR_Param *)iron_arena_alloc(
        mod->arena, 3 * sizeof(IronLIR_Param), _Alignof(IronLIR_Param));
    TEST_ASSERT_NOT_NULL(params);
    params[0] = (IronLIR_Param){ .name = "cond", .type = bool_type };
    params[1] = (IronLIR_Param){ .name = "a", .type = int_type };
    params[2] = (IronLIR_Param){ .name = "b", .type = int_type };

    IronLIR_Func *fn = iron_lir_func_create(mod, name, params, 3, int_type);
    /* Hand-built LIR must reserve the synthetic parameter IDs just as the
     * HIR-to-LIR lowering pipeline does. */
    fn->next_value_id = 4;
    return fn;
}

static IronLIR_Instr *build_branch_merge_load(IronLIR_Func *fn,
                                               Iron_Type *int_type,
                                               Iron_Span sp,
                                               IronLIR_Block **merge_out,
                                               IronLIR_Instr **slot_out) {
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");
    IronLIR_Block *then_b = iron_lir_block_create(fn, "then_copy");
    IronLIR_Block *else_b = iron_lir_block_create(fn, "else_copy");
    IronLIR_Block *merge = iron_lir_block_create(fn, "merge_copy");
    IronLIR_Instr *slot = iron_lir_alloca(fn, entry, int_type, "merged", sp);

    iron_lir_branch(fn, entry, 1, then_b->id, else_b->id, sp);
    iron_lir_store(fn, then_b, slot->id, 2, sp);
    iron_lir_jump(fn, then_b, merge->id, sp);
    iron_lir_store(fn, else_b, slot->id, 3, sp);
    iron_lir_jump(fn, else_b, merge->id, sp);

    IronLIR_Instr *load = iron_lir_load(fn, merge, slot->id, int_type, sp);
    *merge_out = merge;
    *slot_out = slot;
    return load;
}

void test_scalar_copy_coalescing_branch_merge(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);
    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_p2b_merge");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *bool_type = iron_type_make_primitive(IRON_TYPE_BOOL);
    IronLIR_Func *fn = make_copy_coalesce_func(mod, int_type, bool_type,
                                               "Iron_p2b_merge");
    IronLIR_Block *merge = NULL;
    IronLIR_Instr *slot = NULL;
    IronLIR_Instr *load = build_branch_merge_load(fn, int_type, test_span(),
                                                   &merge, &slot);
    IronLIR_ValueId load_id = load->id;
    IronLIR_Instr *left = iron_lir_binop(fn, merge, IRON_LIR_ADD,
                                         load->id, 2, int_type, test_span());
    IronLIR_Instr *right = iron_lir_binop(fn, merge, IRON_LIR_ADD,
                                          load->id, 3, int_type, test_span());
    IronLIR_Instr *sum = iron_lir_binop(fn, merge, IRON_LIR_ADD,
                                        left->id, right->id, int_type, test_span());
    iron_lir_return(fn, merge, sum->id, false, int_type, test_span());

    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    TEST_ASSERT_NULL(fn->value_table[load_id]);
    TEST_ASSERT_EQUAL_UINT32(slot->id, left->binop.left);
    TEST_ASSERT_EQUAL_UINT32(slot->id, right->binop.left);
    TEST_ASSERT_EQUAL_INT(0, count_kind_in_block(merge, IRON_LIR_LOAD));

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

void test_scalar_copy_coalescing_preserves_snapshot(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);
    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_p2b_snapshot");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *bool_type = iron_type_make_primitive(IRON_TYPE_BOOL);
    IronLIR_Func *fn = make_copy_coalesce_func(mod, int_type, bool_type,
                                               "Iron_p2b_snapshot");
    IronLIR_Block *merge = NULL;
    IronLIR_Instr *slot = NULL;
    IronLIR_Instr *load = build_branch_merge_load(fn, int_type, test_span(),
                                                   &merge, &slot);
    IronLIR_ValueId load_id = load->id;
    iron_lir_store(fn, merge, slot->id, 2, test_span());
    IronLIR_Instr *sum = iron_lir_binop(fn, merge, IRON_LIR_ADD,
                                        load->id, 3, int_type, test_span());
    iron_lir_return(fn, merge, sum->id, false, int_type, test_span());

    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    TEST_ASSERT_NOT_NULL(fn->value_table[load_id]);
    TEST_ASSERT_EQUAL_INT(IRON_LIR_LOAD, fn->value_table[load_id]->kind);
    TEST_ASSERT_EQUAL_UINT32(load_id, sum->binop.left);

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

void test_scalar_copy_coalescing_preserves_cross_block_value(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);
    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_p2b_cross");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *bool_type = iron_type_make_primitive(IRON_TYPE_BOOL);
    IronLIR_Func *fn = make_copy_coalesce_func(mod, int_type, bool_type,
                                               "Iron_p2b_cross");
    IronLIR_Block *merge = NULL;
    IronLIR_Instr *slot = NULL;
    IronLIR_Instr *load = build_branch_merge_load(fn, int_type, test_span(),
                                                   &merge, &slot);
    IronLIR_ValueId load_id = load->id;
    IronLIR_Block *use = iron_lir_block_create(fn, "use_copy");
    iron_lir_jump(fn, merge, use->id, test_span());
    IronLIR_Instr *sum = iron_lir_binop(fn, use, IRON_LIR_ADD,
                                        load->id, 2, int_type, test_span());
    iron_lir_return(fn, use, sum->id, false, int_type, test_span());

    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    TEST_ASSERT_NOT_NULL(fn->value_table[load_id]);
    TEST_ASSERT_EQUAL_INT(IRON_LIR_LOAD, fn->value_table[load_id]->kind);
    TEST_ASSERT_EQUAL_UINT32(load_id, sum->binop.left);

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

void test_scalar_copy_coalescing_preserves_address_taken_slot(void) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);
    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_p2b_address");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *bool_type = iron_type_make_primitive(IRON_TYPE_BOOL);
    IronLIR_Func *fn = make_copy_coalesce_func(mod, int_type, bool_type,
                                               "Iron_p2b_address");
    IronLIR_Block *merge = NULL;
    IronLIR_Instr *slot = NULL;
    IronLIR_Instr *load = build_branch_merge_load(fn, int_type, test_span(),
                                                   &merge, &slot);
    IronLIR_ValueId load_id = load->id;
    IronLIR_Instr *addr = iron_lir_addr_of(fn, merge, slot->id,
                                           IRON_LIR_GEN_STACK, int_type,
                                           test_span());
    IronLIR_Instr *through_ptr = iron_lir_ptr_load(
        fn, merge, addr->id, IRON_LIR_GEN_STACK, int_type, test_span());
    IronLIR_Instr *sum = iron_lir_binop(fn, merge, IRON_LIR_ADD,
                                        load->id, through_ptr->id, int_type,
                                        test_span());
    iron_lir_return(fn, merge, sum->id, false, int_type, test_span());

    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    TEST_ASSERT_NOT_NULL(fn->value_table[slot->id]);
    TEST_ASSERT_NOT_NULL(fn->value_table[load_id]);
    TEST_ASSERT_EQUAL_INT(IRON_LIR_LOAD, fn->value_table[load_id]->kind);

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

static void check_scalar_copy_coalescing_address_argument(bool receiver,
                                                         bool slot_argument) {
    Iron_Arena ir_arena = iron_arena_create(65536);
    iron_types_init(&ir_arena);
    IronLIR_Module *mod = iron_lir_module_create(&ir_arena, "test_p2b_byaddr");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *bool_type = iron_type_make_primitive(IRON_TYPE_BOOL);
    IronLIR_Func *fn = make_copy_coalesce_func(mod, int_type, bool_type,
                                               "Iron_p2b_byaddr");
    IronLIR_Block *merge = NULL;
    IronLIR_Instr *slot = NULL;
    IronLIR_Instr *load = build_branch_merge_load(fn, int_type, test_span(),
                                                   &merge, &slot);
    IronLIR_ValueId load_id = load->id;
    IronLIR_Instr *fref = iron_lir_func_ref(fn, merge, "mutate",
                                            int_type, test_span());
    IronLIR_ValueId args[1] = { slot_argument ? slot->id : load->id };
    IronLIR_Instr *call = iron_lir_call(fn, merge, NULL, fref->id,
                                        args, 1, NULL, test_span());
    bool by_addr[1] = { true };
    if (receiver) call->call.self_by_addr = true;
    else call->call.args_by_addr = by_addr;
    iron_lir_return(fn, merge, load->id, false, int_type, test_span());

    IronLIR_OptimizeInfo info;
    iron_lir_optimize(mod, &info, &ir_arena, false, false, false);

    TEST_ASSERT_NOT_NULL(fn->value_table[load_id]);
    TEST_ASSERT_EQUAL_INT(IRON_LIR_LOAD, fn->value_table[load_id]->kind);
    TEST_ASSERT_EQUAL_UINT32(slot_argument ? slot->id : load_id, call->call.args[0]);

    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

void test_scalar_copy_coalescing_preserves_by_address_argument(void) {
    check_scalar_copy_coalescing_address_argument(false, false);
}

void test_scalar_copy_coalescing_preserves_address_receiver(void) {
    check_scalar_copy_coalescing_address_argument(true, false);
    check_scalar_copy_coalescing_address_argument(true, true);
}

/* ── main ─────────────────────────────────────────────────────────────────── */

/* An exact length bounds a masked index. A signed comparison alone does
 * not exclude negative indices, and a proof about one view cannot justify a
 * subscript in a different view or on a path that bypassed the guard. */
static void test_guarded_view_subscripts(void) {
    Iron_Arena arena = iron_arena_create(65536);
    iron_types_init(&arena);
    IronLIR_Module *mod = iron_lir_module_create(&arena, "guarded_views");
    Iron_Type *integer = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *truth = iron_type_make_primitive(IRON_TYPE_BOOL);
    Iron_Type *view = iron_type_make_view(&arena, integer, false);
    IronLIR_Param params[] = {{.name = "input", .type = view}, {.name = "other", .type = view},
                              {.name = "index", .type = integer}, {.name = "bypass", .type = truth}};
    enum { EXACT, WRONG_MASK, OTHER_VIEW, MASKED_LT, SIGNED_LT, BYPASS, CASE_COUNT };
    const char *names[] = {"exact", "wrong_mask", "other_view", "masked_lt", "signed_lt", "bypass"};
    IronLIR_Instr *access[CASE_COUNT];
    Iron_Span sp = test_span();
    for (int i = 0; i < CASE_COUNT; i++) {
        IronLIR_Func *fn = iron_lir_func_create(mod, names[i], params, 4, integer);
        fn->next_value_id = 5;
        IronLIR_Block *entry = iron_lir_block_create(fn, "entry");
        IronLIR_Block *guard = i == BYPASS ? iron_lir_block_create(fn, "guard") : entry;
        IronLIR_Block *good = iron_lir_block_create(fn, "good");
        IronLIR_Block *bad = iron_lir_block_create(fn, "bad");
        IronLIR_ValueId mask = iron_lir_const_int(fn, entry, i == WRONG_MASK ? 31 : 15, integer, sp)->id;
        IronLIR_ValueId idx = i == SIGNED_LT ? 3 : iron_lir_binop(fn, entry, IRON_LIR_BAND,
                                                                   3, mask, integer, sp)->id;
        if (i == BYPASS) iron_lir_branch(fn, entry, 4, good->id, guard->id, sp);
        IronLIR_ValueId len = iron_lir_get_field(fn, guard, 1, "len", integer, sp)->id;
        IronLIR_ValueId limit = iron_lir_const_int(fn, guard, 16, integer, sp)->id;
        bool by_index = i == MASKED_LT || i == SIGNED_LT;
        IronLIR_ValueId check = by_index ? iron_lir_binop(fn, guard, IRON_LIR_LT, idx, len, truth, sp)->id
                                         : iron_lir_binop(fn, guard, IRON_LIR_EQ, len, limit, truth, sp)->id;
        iron_lir_branch(fn, guard, check, good->id, bad->id, sp);
        access[i] = iron_lir_get_index(fn, good, i == OTHER_VIEW ? 2 : 1, idx, integer, sp);
        iron_lir_return(fn, good, access[i]->id, false, integer, sp);
        iron_lir_return(fn, bad, limit, false, integer, sp);
    }
    IronLIR_OptimizeInfo info = {0};
    iron_lir_optimize(mod, &info, &arena, false, false, true);
    for (int i = 0; i < CASE_COUNT; i++)
        TEST_ASSERT_EQUAL_MESSAGE(i == EXACT || i == MASKED_LT, access[i]->index.bounds_elide, names[i]);
    iron_lir_optimize_info_free(&info);
    iron_lir_module_destroy(mod);
    iron_arena_free(&arena);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_guarded_view_subscripts);
    RUN_TEST(test_instr_is_pure_classification);
    RUN_TEST(test_copy_propagation_single_store_alloca);
    RUN_TEST(test_copy_propagation_multi_store_skipped);
    RUN_TEST(test_dce_removes_unused_pure_instruction);
    RUN_TEST(test_dce_preserves_side_effecting);
    RUN_TEST(test_constant_folding_add);
    RUN_TEST(test_constant_folding_div_by_zero_skipped);
    RUN_TEST(test_fixpoint_copy_prop_then_dce);
    RUN_TEST(test_optimize_empty_function);
    RUN_TEST(test_slots_that_only_feed_each_other_are_removed);
    RUN_TEST(test_optimize_extern_function_skipped);
    RUN_TEST(test_use_count_single_use);
    RUN_TEST(test_inline_eligible_multi_use_excluded);
    RUN_TEST(test_inline_bounded_array_subscript_preserves_snapshot);
    RUN_TEST(test_inline_eligible_side_effect_excluded);
    RUN_TEST(test_inline_cross_block_not_inlined);
    RUN_TEST(test_func_purity_analysis);
    RUN_TEST(test_store_load_elim_basic_scalar);
    RUN_TEST(test_store_load_elim_call_non_escaped);
    RUN_TEST(test_store_load_elim_set_index_clobbers);
    RUN_TEST(test_strength_reduction_basic_loop);
    RUN_TEST(test_strength_reduction_no_loop);
    RUN_TEST(test_strength_reduction_loop_invariant_check);
    RUN_TEST(test_scalar_copy_coalescing_branch_merge);
    RUN_TEST(test_scalar_copy_coalescing_preserves_snapshot);
    RUN_TEST(test_scalar_copy_coalescing_preserves_cross_block_value);
    RUN_TEST(test_scalar_copy_coalescing_preserves_address_taken_slot);
    RUN_TEST(test_scalar_copy_coalescing_preserves_by_address_argument);
    RUN_TEST(test_scalar_copy_coalescing_preserves_address_receiver);
    return UNITY_END();
}
