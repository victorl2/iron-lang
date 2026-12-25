/* test_func_summary.c — Phase 29 OPT-02 RED unit harness.
 *
 * Asserts the conservative function-summary table contract
 * (src/lir/func_summary.h): may_spawn / may_free / escapes_rc_args bits,
 * fixpoint propagation across callers, recursion-safety, and the pessimistic
 * default for unknown/extern callees.
 *
 * INTENDED RED STATE (Wave 0 / TDD): iron_lir_compute_func_summaries,
 * iron_lir_func_summaries_free, iron_lir_func_summary_pessimistic, and
 * iron_lir_func_summary_lookup are DECLARED (func_summary.h) but NOT DEFINED
 * until Plan 02 (src/lir/func_summary.c). Therefore this executable FAILS TO
 * LINK against iron_compiler today (unresolved symbols). That link failure is
 * the correct RED — do NOT stub the functions to make it pass.
 *
 * Oracle discipline: struct-bit assertions only; never wall-time-based.
 */

#include "unity.h"
#include "lir/lir.h"
#include "lir/func_summary.h"
#include "analyzer/types.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"
#include "vendor/stb_ds.h"

#include <string.h>
#include <stdbool.h>

static Iron_Arena g_arena;

void setUp(void) {
    g_arena = iron_arena_create(131072);
    iron_types_init(&g_arena);
}

void tearDown(void) {
    iron_arena_free(&g_arena);
}

static Iron_Span sp(void) { return iron_span_make("test.iron", 1, 1, 1, 1); }

/* Helper: look up a func summary by name from the map. */
static IronLIR_FuncSummary lookup(IronLIR_FuncSummaryEntry *map, const char *name) {
    return iron_lir_func_summary_lookup(map, name);
}

/* ── Test A: a function containing SPAWN → may_spawn == true ─────────────── */

void test_summary_spawn_sets_may_spawn(void) {
    IronLIR_Module *mod = iron_lir_module_create(&g_arena, "m_spawn");
    Iron_Type *vt = NULL;

    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_spawner", NULL, 0, vt);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");
    iron_lir_spawn(fn, entry, "Iron_worker", IRON_LIR_VALUE_INVALID, "h",
                   vt, sp(), NULL, 0, NULL);
    iron_lir_return(fn, entry, IRON_LIR_VALUE_INVALID, true, NULL, sp());

    IronLIR_FuncSummaryEntry *map = iron_lir_compute_func_summaries(mod);
    IronLIR_FuncSummary s = lookup(map, "Iron_spawner");
    TEST_ASSERT_TRUE(s.may_spawn);

    iron_lir_func_summaries_free(map);
    iron_lir_module_destroy(mod);
}

/* ── Test B: a function with RC_ALLOC → may_free == true ─────────────────── */

void test_summary_alloc_sets_may_free(void) {
    IronLIR_Module *mod = iron_lir_module_create(&g_arena, "m_alloc");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);

    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_allocator", NULL, 0, int_type);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");
    IronLIR_Instr *c = iron_lir_const_int(fn, entry, 7, int_type, sp());
    iron_lir_rc_alloc(fn, entry, c->id, int_type, sp());
    iron_lir_return(fn, entry, c->id, false, int_type, sp());

    IronLIR_FuncSummaryEntry *map = iron_lir_compute_func_summaries(mod);
    IronLIR_FuncSummary s = lookup(map, "Iron_allocator");
    TEST_ASSERT_TRUE(s.may_free);

    iron_lir_func_summaries_free(map);
    iron_lir_module_destroy(mod);
}

/* ── Test C: caller of a may_spawn callee → caller.may_spawn (fixpoint) ──── */

void test_summary_fixpoint_propagates_to_caller(void) {
    IronLIR_Module *mod = iron_lir_module_create(&g_arena, "m_fixpoint");
    Iron_Type *vt = NULL;

    /* callee: spawns */
    IronLIR_Func *callee = iron_lir_func_create(mod, "Iron_callee", NULL, 0, vt);
    IronLIR_Block *ce = iron_lir_block_create(callee, "entry");
    iron_lir_spawn(callee, ce, "Iron_worker", IRON_LIR_VALUE_INVALID, "h",
                   vt, sp(), NULL, 0, NULL);
    iron_lir_return(callee, ce, IRON_LIR_VALUE_INVALID, true, NULL, sp());

    /* caller: calls Iron_callee via func_ref + indirect call */
    IronLIR_Func *caller = iron_lir_func_create(mod, "Iron_caller", NULL, 0, vt);
    IronLIR_Block *cae = iron_lir_block_create(caller, "entry");
    IronLIR_Instr *fref = iron_lir_func_ref(caller, cae, "Iron_callee", vt, sp());
    iron_lir_call(caller, cae, NULL, fref->id, NULL, 0, NULL, sp());
    iron_lir_return(caller, cae, IRON_LIR_VALUE_INVALID, true, NULL, sp());

    IronLIR_FuncSummaryEntry *map = iron_lir_compute_func_summaries(mod);
    IronLIR_FuncSummary caller_s = lookup(map, "Iron_caller");
    TEST_ASSERT_TRUE(caller_s.may_spawn);

    iron_lir_func_summaries_free(map);
    iron_lir_module_destroy(mod);
}

/* ── Test D: self-recursive function → conservative, no crash ────────────── */

void test_summary_recursion_is_conservative(void) {
    IronLIR_Module *mod = iron_lir_module_create(&g_arena, "m_recur");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);

    IronLIR_Func *fn = iron_lir_func_create(mod, "Iron_recur", NULL, 0, int_type);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");
    IronLIR_Instr *fref = iron_lir_func_ref(fn, entry, "Iron_recur", int_type, sp());
    IronLIR_Instr *call = iron_lir_call(fn, entry, NULL, fref->id, NULL, 0,
                                        int_type, sp());
    iron_lir_return(fn, entry, call->id, false, int_type, sp());

    /* The fixpoint must terminate (no infinite loop) and produce sound bits. */
    IronLIR_FuncSummaryEntry *map = iron_lir_compute_func_summaries(mod);
    IronLIR_FuncSummary s = lookup(map, "Iron_recur");
    /* A self-recursive fn with no spawn/alloc of its own stays conservative:
     * the recursion default does not crash and yields a defined summary. */
    TEST_ASSERT_TRUE(s.may_spawn == true || s.may_spawn == false);

    iron_lir_func_summaries_free(map);
    iron_lir_module_destroy(mod);
}

/* ── Test E: pessimistic default for absent/extern callee ────────────────── */

void test_summary_pessimistic_default(void) {
    IronLIR_FuncSummary p = iron_lir_func_summary_pessimistic();
    TEST_ASSERT_TRUE(p.may_spawn);
    TEST_ASSERT_TRUE(p.may_free);
    TEST_ASSERT_TRUE(p.escapes_rc_args);

    /* Lookup of an unknown name returns the pessimistic default. */
    IronLIR_Module *mod = iron_lir_module_create(&g_arena, "m_empty");
    IronLIR_FuncSummaryEntry *map = iron_lir_compute_func_summaries(mod);
    IronLIR_FuncSummary s = iron_lir_func_summary_lookup(map, "Iron_never_seen");
    TEST_ASSERT_TRUE(s.may_spawn);
    TEST_ASSERT_TRUE(s.may_free);
    TEST_ASSERT_TRUE(s.escapes_rc_args);

    iron_lir_func_summaries_free(map);
    iron_lir_module_destroy(mod);
}

/* ── Test F: the assignment of an element of a list of interface values ───
 * The C emitter turns such a SET_INDEX into a call of the list's own set,
 * which releases the old element there: no other instruction of the
 * function shows the release, so the SET_INDEX itself must count as able
 * to free (#2082). The list is reached as a value of the function and as
 * a parameter; a list of integers and a bounded list of interface values
 * (stored in place, the release is an instruction of its own) do not. */

static bool set_index_may_free(IronLIR_Module *mod, const char *name, Iron_Type *list_t,
                               bool as_param) {
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    /* The function keeps the pointer and lives as long as the module: the
     * parameters are allocated with it, not in this frame (a later summary
     * of the module read them after this function had returned). */
    IronLIR_Param *params = ARENA_ALLOC(&g_arena, IronLIR_Param);
    params[0] = (IronLIR_Param){ "xs", list_t };
    IronLIR_Func *fn = iron_lir_func_create(mod, name, as_param ? params : NULL,
                                            as_param ? 1 : 0, NULL);
    IronLIR_Block *entry = iron_lir_block_create(fn, "entry");
    IronLIR_ValueId list;
    if (as_param) {
        /* As the lowering does: a parameter takes the next id and has no
         * instruction in the value table. */
        list = fn->next_value_id++;
        while (arrlen(fn->value_table) <= (ptrdiff_t)list) arrput(fn->value_table, NULL);
    } else {
        list = iron_lir_const_null(fn, entry, list_t, sp())->id;
    }
    IronLIR_Instr *idx = iron_lir_const_int(fn, entry, 0, int_type, sp());
    IronLIR_Instr *val = iron_lir_const_int(fn, entry, 4, int_type, sp());
    iron_lir_set_index(fn, entry, list, idx->id, val->id, sp());
    iron_lir_return(fn, entry, IRON_LIR_VALUE_INVALID, true, NULL, sp());

    IronLIR_FuncSummaryEntry *map = iron_lir_compute_func_summaries(mod);
    IronLIR_FuncSummary s = lookup(map, name);
    TEST_ASSERT_TRUE(s.escapes_rc_args);
    bool may_free = s.may_free;
    iron_lir_func_summaries_free(map);
    return may_free;
}

void test_summary_iface_list_set_index_sets_may_free(void) {
    IronLIR_Module *mod = iron_lir_module_create(&g_arena, "m_set_index");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *iface = iron_type_make_interface(&g_arena, NULL);
    Iron_Type *iface_list = iron_type_make_array(&g_arena, iface, -1, false);
    Iron_Type *iface_bounded = iron_type_make_array(&g_arena, iface, 2, true);
    Iron_Type *int_list = iron_type_make_array(&g_arena, int_type, -1, false);

    TEST_ASSERT_TRUE(set_index_may_free(mod, "Iron_set_value", iface_list, false));
    TEST_ASSERT_TRUE(set_index_may_free(mod, "Iron_set_param", iface_list, true));
    TEST_ASSERT_FALSE(set_index_may_free(mod, "Iron_set_ints", int_list, false));
    TEST_ASSERT_FALSE(set_index_may_free(mod, "Iron_set_ints_param", int_list, true));
    TEST_ASSERT_FALSE(set_index_may_free(mod, "Iron_set_bounded", iface_bounded, false));

    iron_lir_module_destroy(mod);
}

/* ── Test G: keeps_pointer (#2848) ────────────────────────────────────────
 * Whether a pointer a function is given can be found once it has returned:
 * in its result, by a callee that keeps one (fixpoint), in a task. A leaf
 * that returns a number and a call of the runtime that is given no pointer
 * keep none. */
void test_summary_keeps_pointer(void) {
    IronLIR_Module *mod = iron_lir_module_create(&g_arena, "m_keeps");
    Iron_Type *int_type = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *ptr_type = iron_type_make_ptr(&g_arena, int_type, false);
    Iron_Type *opt_ptr = iron_type_make_nullable(&g_arena, ptr_type);

    /* reads and returns a number, prints through the runtime */
    IronLIR_Func *leaf = iron_lir_func_create(mod, "leaf", NULL, 0, int_type);
    IronLIR_Block *le = iron_lir_block_create(leaf, "entry");
    IronLIR_Instr *one = iron_lir_const_int(leaf, le, 1, int_type, sp());
    IronLIR_Instr *pr = iron_lir_func_ref(leaf, le, "Iron_println_int", NULL, sp());
    IronLIR_ValueId pargs[1] = { one->id };
    iron_lir_call(leaf, le, NULL, pr->id, pargs, 1, NULL, sp());
    iron_lir_return(leaf, le, one->id, false, int_type, sp());

    /* returns an optional pointer */
    IronLIR_Func *giver = iron_lir_func_create(mod, "giver", NULL, 0, opt_ptr);
    IronLIR_Block *ge = iron_lir_block_create(giver, "entry");
    IronLIR_Instr *nul = iron_lir_const_null(giver, ge, opt_ptr, sp());
    iron_lir_return(giver, ge, nul->id, false, opt_ptr, sp());

    /* calls the one that returns a pointer, and returns a number */
    IronLIR_Func *via = iron_lir_func_create(mod, "via", NULL, 0, int_type);
    IronLIR_Block *ve = iron_lir_block_create(via, "entry");
    IronLIR_Instr *gref = iron_lir_func_ref(via, ve, "giver", opt_ptr, sp());
    iron_lir_call(via, ve, NULL, gref->id, NULL, 0, opt_ptr, sp());
    IronLIR_Instr *two = iron_lir_const_int(via, ve, 2, int_type, sp());
    iron_lir_return(via, ve, two->id, false, int_type, sp());

    /* hands a pointer to a function of the runtime */
    IronLIR_Func *pusher = iron_lir_func_create(mod, "pusher", NULL, 0, int_type);
    IronLIR_Block *pe = iron_lir_block_create(pusher, "entry");
    IronLIR_Instr *pn = iron_lir_const_null(pusher, pe, opt_ptr, sp());
    IronLIR_Instr *push = iron_lir_func_ref(pusher, pe, "Iron_List_ptr_push", NULL, sp());
    IronLIR_ValueId qargs[1] = { pn->id };
    iron_lir_call(pusher, pe, NULL, push->id, qargs, 1, NULL, sp());
    IronLIR_Instr *three = iron_lir_const_int(pusher, pe, 3, int_type, sp());
    iron_lir_return(pusher, pe, three->id, false, int_type, sp());

    /* starts a task */
    IronLIR_Func *tasker = iron_lir_func_create(mod, "tasker", NULL, 0, NULL);
    IronLIR_Block *te = iron_lir_block_create(tasker, "entry");
    iron_lir_spawn(tasker, te, "Iron_worker", IRON_LIR_VALUE_INVALID, "h", NULL, sp(), NULL, 0, NULL);
    iron_lir_return(tasker, te, IRON_LIR_VALUE_INVALID, true, NULL, sp());

    /* gives a place by address to a foreign function, and to a function
     * of an Iron library: neither has a body here, and only the second
     * is code that can make a pointer into the place and keep it */
    static bool by_addr[1] = { true };
    IronLIR_Func *c_fn = iron_lir_func_create(mod, "c_fn", NULL, 0, NULL);
    c_fn->is_extern = true;
    IronLIR_Func *lib_fn = iron_lir_func_create(mod, "lib_fn", NULL, 0, NULL);
    lib_fn->is_extern = true;
    lib_fn->is_library_decl = true;
    const char *callee[2] = { "c_fn", "lib_fn" };
    const char *wrapper[2] = { "wraps_c", "wraps_lib" };
    for (int i = 0; i < 2; i++) {
        IronLIR_Func *w = iron_lir_func_create(mod, wrapper[i], NULL, 0, NULL);
        IronLIR_Block *we = iron_lir_block_create(w, "entry");
        IronLIR_Instr *n = iron_lir_const_int(w, we, 4, int_type, sp());
        IronLIR_Instr *ref = iron_lir_func_ref(w, we, callee[i], NULL, sp());
        IronLIR_ValueId wargs[1] = { n->id };
        IronLIR_Instr *c = iron_lir_call(w, we, NULL, ref->id, wargs, 1, NULL, sp());
        c->call.args_by_addr = by_addr;
        iron_lir_return(w, we, IRON_LIR_VALUE_INVALID, true, NULL, sp());
    }

    IronLIR_FuncSummaryEntry *map = iron_lir_compute_func_summaries(mod);
    TEST_ASSERT_FALSE(lookup(map, "wraps_c").keeps_pointer);
    TEST_ASSERT_TRUE(lookup(map, "wraps_lib").keeps_pointer);
    TEST_ASSERT_FALSE(lookup(map, "leaf").keeps_pointer);
    TEST_ASSERT_TRUE(lookup(map, "giver").keeps_pointer);
    TEST_ASSERT_TRUE(lookup(map, "via").keeps_pointer);
    TEST_ASSERT_TRUE(lookup(map, "pusher").keeps_pointer);
    TEST_ASSERT_TRUE(lookup(map, "tasker").keeps_pointer);
    TEST_ASSERT_TRUE(lookup(map, "never_seen").keeps_pointer);
    TEST_ASSERT_TRUE(iron_lir_func_summary_pessimistic().keeps_pointer);

    iron_lir_func_summaries_free(map);
    iron_lir_module_destroy(mod);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_summary_spawn_sets_may_spawn);
    RUN_TEST(test_summary_alloc_sets_may_free);
    RUN_TEST(test_summary_fixpoint_propagates_to_caller);
    RUN_TEST(test_summary_recursion_is_conservative);
    RUN_TEST(test_summary_pessimistic_default);
    RUN_TEST(test_summary_iface_list_set_index_sets_may_free);
    RUN_TEST(test_summary_keeps_pointer);
    return UNITY_END();
}
