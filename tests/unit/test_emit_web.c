/* test_emit_web.c: the C file of a --target=web build (src/lir/emit_web.c).
 *
 * Builds a `main` with a frame loop by hand, splits it
 * (iron_lir_web_main_loop_split) and reads what emit_web_module writes. What
 * the C does when it runs is tests/raylib/run_web.sh.
 */

#include "unity.h"
#include "lir/lir.h"
#include "lir/lir_optimize.h"
#include "lir/web_main_loop_split.h"
#include "lir/emit_web.h"
#include "analyzer/types.h"
#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "util/arena.h"
#include "cli/build.h"

#include <string.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>

/* ── Module-level fixtures ───────────────────────────────────────────────── */

static Iron_Arena    g_arena;
static Iron_DiagList g_diags;

void setUp(void) {
    g_arena = iron_arena_create(1024 * 512);
    g_diags = iron_diaglist_create();
    iron_types_init(&g_arena);
}

void tearDown(void) {
    iron_arena_free(&g_arena);
    iron_diaglist_free(&g_diags);
}

/* ── Helpers ─────────────────────────────────────────────────────────────── */

static Iron_Span ts(void) {
    return iron_span_make("test.iron", 1, 1, 1, 2);
}

/* Build a minimal Iron_FuncDecl stub with only `name` set (is_extern=true). */
static Iron_FuncDecl *make_decl(Iron_Arena *a, const char *name) {
    Iron_FuncDecl *d = ARENA_ALLOC(a, Iron_FuncDecl);
    memset(d, 0, sizeof(*d));
    d->name      = name;
    d->is_extern = true;
    return d;
}

/* ── Canonical module builder ────────────────────────────────────────────── *
 *
 * Builds an IronLIR_Module with one function "main" containing:
 *
 *   entry:
 *     %score = alloca Int  ("score")   <- a local the loop goes on using
 *     %zero  = const_int 0
 *     store %score, %zero
 *     call InitWindow(800, 600, null)
 *     jump loop_header
 *
 *   loop_header:
 *     %wsc = call WindowShouldClose()
 *     %neg = not %wsc
 *     branch %neg, loop_body, loop_exit
 *
 *   loop_body:
 *     %loaded = load %score
 *     %one    = const_int 1
 *     %added  = add %loaded, %one
 *     store %score, %added
 *     jump loop_header
 *
 *   loop_exit:
 *     return void
 */
static bool g_twin_slots; /* two more locals: another "score" and one without a name */

static IronLIR_Module *build_canonical_module_with_captures(Iron_Arena *a) {
    IronLIR_Module *mod = iron_lir_module_create(a, "test_emit_web");

    Iron_Type *int_type  = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *bool_type = iron_type_make_primitive(IRON_TYPE_BOOL);
    Iron_Type *void_type = iron_type_make_primitive(IRON_TYPE_VOID);
    Iron_Type *null_type = iron_type_make_primitive(IRON_TYPE_NULL);
    Iron_Span sp = ts();

    Iron_FuncDecl *init_decl = make_decl(a, "InitWindow");
    Iron_FuncDecl *wsc_decl  = make_decl(a, "WindowShouldClose");

    IronLIR_Func  *fn        = iron_lir_func_create(mod, "main",      NULL, 0, void_type);
    IronLIR_Block *entry     = iron_lir_block_create(fn, "entry");
    IronLIR_Block *loop_hdr  = iron_lir_block_create(fn, "loop_header");
    IronLIR_Block *loop_body = iron_lir_block_create(fn, "loop_body");
    IronLIR_Block *loop_exit = iron_lir_block_create(fn, "loop_exit");

    /* entry: alloca score, store 0, call InitWindow, jump to header */
    IronLIR_Instr *score_slot = iron_lir_alloca(fn, entry, int_type, "score", sp);
    IronLIR_Instr *zero       = iron_lir_const_int(fn, entry, 0, int_type, sp);
    iron_lir_store(fn, entry, score_slot->id, zero->id, sp);
    IronLIR_Instr *twin = NULL, *unnamed = NULL;
    if (g_twin_slots) {
        twin    = iron_lir_alloca(fn, entry, bool_type, "score", sp);
        unnamed = iron_lir_alloca(fn, entry, int_type, NULL, sp);
        IronLIR_Instr *yes = iron_lir_const_bool(fn, entry, true, bool_type, sp);
        iron_lir_store(fn, entry, twin->id, yes->id, sp);
        iron_lir_store(fn, entry, unnamed->id, zero->id, sp);
    }

    IronLIR_Instr *width  = iron_lir_const_int(fn, entry, 800, int_type, sp);
    IronLIR_Instr *height = iron_lir_const_int(fn, entry, 600, int_type, sp);
    IronLIR_Instr *title  = iron_lir_const_null(fn, entry, null_type, sp);
    IronLIR_ValueId init_args[3] = { width->id, height->id, title->id };
    iron_lir_call(fn, entry, init_decl, IRON_LIR_VALUE_INVALID,
                  init_args, 3, void_type, sp);
    iron_lir_jump(fn, entry, loop_hdr->id, sp);

    /* loop_header: cond = !WindowShouldClose(); branch cond, body, exit */
    IronLIR_Instr *wsc = iron_lir_call(fn, loop_hdr, wsc_decl,
                                       IRON_LIR_VALUE_INVALID,
                                       NULL, 0, bool_type, sp);
    IronLIR_Instr *neg = iron_lir_unop(fn, loop_hdr, IRON_LIR_NOT, wsc->id,
                                       bool_type, sp);
    iron_lir_branch(fn, loop_hdr, neg->id, loop_body->id, loop_exit->id, sp);

    /* loop_body: score++; jump back to header */
    IronLIR_Instr *loaded = iron_lir_load(fn, loop_body, score_slot->id, int_type, sp);
    IronLIR_Instr *one    = iron_lir_const_int(fn, loop_body, 1, int_type, sp);
    IronLIR_Instr *added  = iron_lir_binop(fn, loop_body, IRON_LIR_ADD,
                                           loaded->id, one->id, int_type, sp);
    iron_lir_store(fn, loop_body, score_slot->id, added->id, sp);
    if (g_twin_slots) {
        IronLIR_Instr *no = iron_lir_const_bool(fn, loop_body, false, bool_type, sp);
        iron_lir_store(fn, loop_body, twin->id, no->id, sp);
        iron_lir_store(fn, loop_body, unnamed->id, added->id, sp);
    }
    iron_lir_jump(fn, loop_body, loop_hdr->id, sp);

    /* loop_exit: return void */
    iron_lir_return(fn, loop_exit, IRON_LIR_VALUE_INVALID, true, void_type, sp);

    /* Wire CFG edges (preds/succs) */
    arrput(entry->succs,     loop_hdr->id);
    arrput(loop_hdr->preds,  entry->id);
    arrput(loop_hdr->succs,  loop_body->id);
    arrput(loop_hdr->succs,  loop_exit->id);
    arrput(loop_body->preds, loop_hdr->id);
    arrput(loop_body->succs, loop_hdr->id);
    arrput(loop_hdr->preds,  loop_body->id);
    arrput(loop_exit->preds, loop_hdr->id);

    return mod;
}

/* Helper: run the split pass + emit_web_module on a fresh module, return the
 * emitted C string (arena-allocated). */
static const char *build_and_emit(void) {
    Iron_Arena ir_arena = iron_arena_create(1024 * 512);
    iron_types_init(&ir_arena);
    IronLIR_Module *mod = build_canonical_module_with_captures(&ir_arena);

    iron_lir_web_main_loop_split(mod, &g_arena, &g_diags, IRON_TARGET_WEB);
    TEST_ASSERT_EQUAL_INT(0, g_diags.error_count);
    TEST_ASSERT_NOT_NULL(mod->web_frame);

    IronLIR_OptimizeInfo opt_info;
    memset(&opt_info, 0, sizeof(opt_info));

    const char *c = emit_web_module(mod, &g_arena, &g_diags, &opt_info,
                                    NULL, false, false);

    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
    return c;
}

/* ── Test 1: WEB-EMIT-06 — emscripten include present ───────────────────── */

void test_emit_web_emits_emscripten_include(void) {
    const char *c = build_and_emit();
    TEST_ASSERT_NOT_NULL(c);
    TEST_ASSERT_NOT_NULL(strstr(c, "#include <emscripten/emscripten.h>"));
}

/* ── Test 2: WEB-EMIT-07 — emscripten_set_main_loop_arg with (0, 0) ──────── */

void test_emit_web_emits_main_loop_arg_with_zero_zero(void) {
    const char *c = build_and_emit();
    TEST_ASSERT_NOT_NULL(c);

    const char *call = strstr(c, "emscripten_set_main_loop_arg(");
    TEST_ASSERT_NOT_NULL(call);

    /* Within 200 chars of the call site, find ", 0, 0)" — covers
     * simulate_infinite_loop=0 + fps=0 (WEB-EMIT-07 part 2). */
    const char *suffix = strstr(call, ", 0, 0)");
    TEST_ASSERT_NOT_NULL(suffix);
    TEST_ASSERT_LESS_THAN_INT(200, (int)(suffix - call));
}

/* ── Test 3: the end of the program ─────────────────────────────────────── */

void test_emit_web_last_round_ends_the_program(void) {
    const char *c = build_and_emit();
    TEST_ASSERT_NOT_NULL(c);
    const char *p = strstr(c, "static void iron_web_frame(void *unused) {");
    TEST_ASSERT_NOT_NULL(p);
    p = strstr(p, "if (" IRON_WEB_FRAME_FUNC "()) return;"); TEST_ASSERT_NOT_NULL(p);
    p = strstr(p, "emscripten_cancel_main_loop();");         TEST_ASSERT_NOT_NULL(p);
    p = strstr(p, "iron_web_exit();");                       TEST_ASSERT_NOT_NULL(p);
    const char *exit_fn = strstr(c, "static void iron_web_exit(void) {");
    TEST_ASSERT_NOT_NULL(exit_fn);
    TEST_ASSERT_NOT_NULL(strstr(exit_fn, "iron_runtime_shutdown();"));
}

/* ── Test 4: main starts the loop, and is not left by a return of its own ── */

void test_emit_web_main_starts_the_loop(void) {
    const char *c = build_and_emit();
    TEST_ASSERT_NOT_NULL(c);
    TEST_ASSERT_NOT_NULL(strstr(c, "bool Iron_main(void) {"));
    TEST_ASSERT_NOT_NULL(strstr(c, "bool " IRON_WEB_FRAME_FUNC "(void) {"));
    TEST_ASSERT_NOT_NULL(strstr(c, "if (Iron_main()) emscripten_set_main_loop_arg("));
    TEST_ASSERT_NOT_NULL(strstr(c, "else iron_web_exit();"));
}

/* ── Test 7: extern prototypes + struct bodies present in web output ──────
 *
 * Regression for the FFI-fix gap: cf06593 wired auto-generated extern
 * prototypes and the struct bodies they name into iron_lir_emit_c (native) but
 * left emit_web_module untouched, so `iron build --target=web` produced
 * generated C with no `void InitWindow(...)` forward decl and no
 * `struct Color { ... }` body. emcc then failed with
 *   "call to undeclared function 'InitWindow'" and
 *   "use of undeclared identifier 'Color'".
 *
 * This test builds a module with one Color object decl, three extern decls
 * (InitWindow taking Int32/Int32/String, ClearBackground taking Color,
 * WindowShouldClose returning Bool with no params), one more for the
 * 64-bit `Int` (llabs), and the canonical
 * web main loop. After emit_web_module runs the output must contain:
 *   - struct Iron_Color { ... }   (the one C name of the object: an object
 *     an extern func takes by value is named as every other object, so a
 *     list or a field of it names a type that exists, #2520)
 *   - void InitWindow(int32_t _p0, int32_t _p1, const char *_p2);
 *   - int64_t llabs(int64_t _p0);   (#877: Int is int64_t, never C int)
 *   - void ClearBackground(Iron_Color _p0);
 *   - bool WindowShouldClose(void);
 */
static IronLIR_Module *build_module_with_raylib_extern_decls(Iron_Arena *a) {
    IronLIR_Module *mod = build_canonical_module_with_captures(a);

    /* Register a Color object type so emit_type_decls produces a struct body */
    Iron_ObjectDecl *color_od = ARENA_ALLOC(a, Iron_ObjectDecl);
    memset(color_od, 0, sizeof(*color_od));
    color_od->name = "Color";
    Iron_Type *color_type = iron_type_make_object(a, color_od);
    iron_lir_module_add_type_decl(mod, IRON_LIR_TYPE_OBJECT, "Color", color_type);

    Iron_Type *int_type    = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *int32_type  = iron_type_make_primitive(IRON_TYPE_INT32);
    Iron_Type *bool_type   = iron_type_make_primitive(IRON_TYPE_BOOL);
    Iron_Type *string_type = iron_type_make_primitive(IRON_TYPE_STRING);

    /* InitWindow(Int32, Int32, String) → emit
     * `void InitWindow(int32_t _p0, int32_t _p1, const char *_p2);` */
    Iron_Type **init_params = (Iron_Type **)iron_arena_alloc(
        a, sizeof(Iron_Type *) * 3, _Alignof(Iron_Type *));
    init_params[0] = int32_type;
    init_params[1] = int32_type;
    init_params[2] = string_type;
    iron_lir_module_add_extern(mod, "InitWindow", "InitWindow", init_params, 3, NULL);

    /* ClearBackground(Color) → emit `void ClearBackground(Iron_Color _p0);` */
    Iron_Type **cb_params = (Iron_Type **)iron_arena_alloc(
        a, sizeof(Iron_Type *), _Alignof(Iron_Type *));
    cb_params[0] = color_type;
    iron_lir_module_add_extern(mod, "ClearBackground", "ClearBackground", cb_params, 1, NULL);

    /* WindowShouldClose() → emit `bool WindowShouldClose(void);` (zero-arg path) */
    iron_lir_module_add_extern(mod, "WindowShouldClose", "WindowShouldClose",
                               NULL, 0, bool_type);

    /* llabs(Int) -> Int → emit `int64_t llabs(int64_t _p0);` */
    Iron_Type **ll_params = (Iron_Type **)iron_arena_alloc(
        a, sizeof(Iron_Type *), _Alignof(Iron_Type *));
    ll_params[0] = int_type;
    iron_lir_module_add_extern(mod, "llabs", "llabs", ll_params, 1, int_type);

    return mod;
}

void test_emit_web_extern_prototypes_and_struct_bodies(void) {
    Iron_Arena ir_arena = iron_arena_create(1024 * 512);
    iron_types_init(&ir_arena);
    IronLIR_Module *mod = build_module_with_raylib_extern_decls(&ir_arena);

    iron_lir_web_main_loop_split(mod, &g_arena, &g_diags, IRON_TARGET_WEB);
    TEST_ASSERT_EQUAL_INT(0, g_diags.error_count);

    IronLIR_OptimizeInfo opt_info;
    memset(&opt_info, 0, sizeof(opt_info));

    const char *c = emit_web_module(mod, &g_arena, &g_diags, &opt_info,
                                    NULL, false, false);
    TEST_ASSERT_NOT_NULL(c);

    /* The struct body has the object's one C name, also when the object
     * appears in the parameter list of an extern decl (#2520). */
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(c, "struct Iron_Color"),
        "emit_web_module must emit the struct Iron_Color body via emit_type_decls");
    TEST_ASSERT_NULL_MESSAGE(strstr(c, "struct Color"),
        "an object an extern func takes by value has one C name, Iron_Color (#2520)");

    /* Extern function prototypes — emit_extern_prototypes formats them
     * with `_p<i>` parameter names. */
    TEST_ASSERT_NOT_NULL_MESSAGE(
        strstr(c, "void InitWindow(int32_t _p0, int32_t _p1, const char *_p2);"),
        "InitWindow forward declaration missing — extern prototype loop did not run on web target");
    TEST_ASSERT_NOT_NULL_MESSAGE(
        strstr(c, "int64_t llabs(int64_t _p0);"),
        "an Int parameter and result of an extern must be int64_t (#877)");
    TEST_ASSERT_NOT_NULL_MESSAGE(
        strstr(c, "void ClearBackground(Iron_Color _p0);"),
        "ClearBackground forward declaration missing — extern prototype loop did not run on web target");
    TEST_ASSERT_NOT_NULL_MESSAGE(
        strstr(c, "bool WindowShouldClose(void);"),
        "WindowShouldClose forward declaration missing — zero-arg extern prototype path broken");

    iron_lir_module_destroy(mod);
    iron_arena_free(&ir_arena);
}

/* ── Test 6: WEB-EMIT-05 structural invariant — emit_web.c must not
 *   #include "lir/emit_c.h" (boundary enforcement) ─────────────────────── */

void test_emit_web_clean_boundary_invariant(void) {
    /* Load emit_web.c from the source tree. The test binary's working directory
     * is the CMake build directory; use the IRON_SOURCE_DIR define if available,
     * or fall back to "../src". */
#ifdef IRON_SOURCE_DIR
    const char *emit_web_path = IRON_SOURCE_DIR "/lir/emit_web.c";
#else
    const char *emit_web_path = "../src/lir/emit_web.c";
#endif

    FILE *f = fopen(emit_web_path, "r");
    if (!f) {
        /* If the file is not accessible from the test working directory,
         * skip this sub-test rather than fail — the primary grep invariant
         * is already enforced by Plan 02's verify command. */
        TEST_IGNORE_MESSAGE("emit_web.c not accessible from test working directory; skipping boundary invariant sub-test");
        return;
    }

    /* Read the whole file into a heap buffer */
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);

    char *contents = (char *)malloc((size_t)sz + 1);
    TEST_ASSERT_NOT_NULL(contents);

    size_t nread = fread(contents, 1, (size_t)sz, f);
    fclose(f);
    contents[nread] = '\0';

    /* The file must NOT contain #include "lir/emit_c.h" */
    const char *found = strstr(contents, "#include \"lir/emit_c.h\"");
    free(contents);

    TEST_ASSERT_NULL_MESSAGE(found,
        "emit_web.c must not #include \"lir/emit_c.h\" — boundary invariant violated (WEB-EMIT-05)");
}

/* ── Two locals of one name, and one without a name (#3149) ─────────────────
 *
 * Two variables of different scopes, or a variable and a parameter of an
 * inlined callee, have the same name. Each is a static of its own: one for
 * both let the second overwrite the first. */
void test_emit_web_locals_of_one_name_are_two_statics(void) {
    g_twin_slots = true;
    const char *c = build_and_emit();
    g_twin_slots = false;
    TEST_ASSERT_NOT_NULL(c);
    int longs = 0, bools = 0;
    for (const char *p = c; (p = strstr(p, "static int64_t iron_web_local_")); p++) longs++;
    for (const char *p = c; (p = strstr(p, "static bool iron_web_local_")); p++) bools++;
    TEST_ASSERT_EQUAL_INT(2, longs);
    TEST_ASSERT_EQUAL_INT(1, bools);
    for (int i = 0; i < 3; i++) {
        char text[48];
        snprintf(text, sizeof(text), " iron_web_local_%d;", i);
        const char *at = strstr(c, text);
        TEST_ASSERT_NOT_NULL_MESSAGE(at, text);
        TEST_ASSERT_NULL_MESSAGE(strstr(at + 1, text), text);
        /* Named in both functions, and not after either. */
        snprintf(text, sizeof(text), " iron_web_local_%d\n", i);
        at = strstr(at, text);
        TEST_ASSERT_NOT_NULL_MESSAGE(at, text);
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(at + 1, text), text);
    }
}

/* ── Main runner ─────────────────────────────────────────────────────────── */

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_emit_web_emits_emscripten_include);
    RUN_TEST(test_emit_web_emits_main_loop_arg_with_zero_zero);
    RUN_TEST(test_emit_web_last_round_ends_the_program);
    RUN_TEST(test_emit_web_main_starts_the_loop);
    RUN_TEST(test_emit_web_extern_prototypes_and_struct_bodies);
    RUN_TEST(test_emit_web_clean_boundary_invariant);
    RUN_TEST(test_emit_web_locals_of_one_name_are_two_statics);
    return UNITY_END();
}
