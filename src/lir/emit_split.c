/* emit_split.c -- Split collection struct generation, push/free functions, and prescan.
 *
 * Extracted from emit_c.c and emit_structs.c (Phase 52, Plan 03).
 *
 * Contains:
 *   - emit_prescan_split_collections: module-level scan for interface ARRAY_LITs
 *   - emit_split_arena_helpers: one-shot arena tracking helper emission
 *   - emit_split_collection_for_iface: per-interface struct/push/free emission
 */

#include "lir/shared_change.h"
#include "lir/emit_split.h"
#include "lir/emit_c.h"
#include "lir/lir_optimize.h"
#include "parser/ast.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>

/* ── Module-level prescan for split collections & layout analysis ─────────── */

/* A borrowed interface element needs its complete payload and a stable
 * logical position, including when assignment changes the implementor. */
static void note_lent_element(EmitCtx *ctx, IronLIR_Func *fn, IronLIR_ValueId id) {
    if ((size_t)id >= (size_t)arrlen(fn->value_table)) return;
    IronLIR_Instr *in = fn->value_table[id];
    if (!in || in->kind != IRON_LIR_GET_INDEX) return;
    Iron_Type *t = emit_get_value_type(fn, in->index.array);
    if (!t || t->kind != IRON_TYPE_ARRAY || t->array.size >= 0 || t->array.is_bounded) return;
    Iron_Type *elem = t->array.elem;
    if (!elem || elem->kind != IRON_TYPE_INTERFACE || !elem->interface.decl) return;
    const char *name = emit_mangle_name(elem->interface.decl->name, ctx->arena);
    shput(ctx->iface_elem_lent, name, true);
    shput(ctx->iface_elem_assigned, name, true);
}

/* The view of a `for` variable held at an element of a list of interface
 * values (`$match_view(variable, element)`, #2192): an assignment of the
 * element parks it for the arm (Iron_SplitList_<I>_set), which goes by the
 * element's entry in the order of the list. */
static void note_viewed_element(EmitCtx *ctx, IronLIR_Func *fn, IronLIR_Instr *call) {
    if (call->kind != IRON_LIR_CALL || call->call.func_decl || call->call.arg_count != 2 ||
        (size_t)call->call.func_ptr >= (size_t)arrlen(fn->value_table))
        return;
    IronLIR_Instr *ref = fn->value_table[call->call.func_ptr];
    if (!ref || ref->kind != IRON_LIR_FUNC_REF || !ref->func_ref.func_name ||
        strcmp(ref->func_ref.func_name, "$match_view") != 0 ||
        (size_t)call->call.args[1] >= (size_t)arrlen(fn->value_table))
        return;
    IronLIR_Instr *el = fn->value_table[call->call.args[1]];
    if (!el || el->kind != IRON_LIR_GET_INDEX) return;
    Iron_Type *t = emit_get_value_type(fn, el->index.array);
    if (!t || t->kind != IRON_TYPE_ARRAY || t->array.size >= 0 || t->array.is_bounded) return;
    Iron_Type *elem = t->array.elem;
    if (!elem || elem->kind != IRON_TYPE_INTERFACE || !elem->interface.decl) return;
    const char *name = emit_mangle_name(elem->interface.decl->name, ctx->arena);
    shput(ctx->iface_elem_viewed, name, true);
    emit_split_note_order_use(ctx, name);
}

/* An element of a list of interface values held while it is lent by value
 * to an operation (`$match_hold(element, key, given)`, #2033): the hold is on the
 * element's entry in the order of the list, where an assignment of the
 * element parks it (Iron_SplitList_<I>_set) and a reverse() takes the
 * hold along. */
static void note_held_element(EmitCtx *ctx, IronLIR_Func *fn, IronLIR_Instr *call) {
    /* (Three operands and a result is the hold that yields a lent value,
     * #2088.) */
    if (call->kind != IRON_LIR_CALL || call->call.func_decl || call->call.arg_count != 3 ||
        (call->type && call->type->kind != IRON_TYPE_VOID) ||
        (size_t)call->call.func_ptr >= (size_t)arrlen(fn->value_table))
        return;
    IronLIR_Instr *ref = fn->value_table[call->call.func_ptr];
    if (!ref || ref->kind != IRON_LIR_FUNC_REF || !ref->func_ref.func_name ||
        strcmp(ref->func_ref.func_name, "$match_hold") != 0 ||
        (size_t)call->call.args[0] >= (size_t)arrlen(fn->value_table))
        return;
    /* The read of the element is `xs[i]` or `xs.get(i)`; the value has the
     * type of the element either way, and nothing else of that type is
     * held this way (emit_c.c, emit_split_element_read). */
    IronLIR_Instr *el = fn->value_table[call->call.args[0]];
    if (!el || (el->kind != IRON_LIR_GET_INDEX && el->kind != IRON_LIR_CALL)) return;
    IronLIR_ValueId lv = el->kind == IRON_LIR_GET_INDEX ? el->index.array
                       : el->call.arg_count == 2 ? el->call.args[0] : IRON_LIR_VALUE_INVALID;
    if (lv == IRON_LIR_VALUE_INVALID) return;
    Iron_Type *t = emit_get_value_type(fn, lv);
    if (!t || t->kind != IRON_TYPE_ARRAY || t->array.size >= 0 || t->array.is_bounded) return;
    Iron_Type *elem = t->array.elem;
    if (!elem || elem->kind != IRON_TYPE_INTERFACE || !elem->interface.decl) return;
    const char *name = emit_mangle_name(elem->interface.decl->name, ctx->arena);
    /* (The order of the list is used by the read of the element, or by the
     * loop whose variable it is: the hold adds no use of its own.) */
    shput(ctx->iface_elem_held, name, true);
}

/* The hold of an interface value lent to an operation whose place is a
 * `var` parameter, or a variable a lambda captured by reference (#2585):
 * the place may be an element of a list of interface values given by its
 * position, and the hold is then on the element's entry in the order of
 * the list (emit_c.c, `<I>_lent_ref_place`), where an assignment of the
 * element parks it. */
static void note_held_ref(EmitCtx *ctx, IronLIR_Func *fn, IronLIR_Instr *call) {
    if (call->kind != IRON_LIR_CALL || call->call.func_decl ||
        (call->call.arg_count != 2 && call->call.arg_count != 3) ||
        (size_t)call->call.func_ptr >= (size_t)arrlen(fn->value_table))
        return;
    IronLIR_Instr *ref = fn->value_table[call->call.func_ptr];
    if (!ref || ref->kind != IRON_LIR_FUNC_REF || !ref->func_ref.func_name ||
        strcmp(ref->func_ref.func_name, "$match_hold") != 0 ||
        (size_t)call->call.args[0] >= (size_t)arrlen(fn->value_table))
        return;
    if (!emit_place_may_be_iface_ref(fn, call->call.args[0]) ||
        (size_t)call->call.args[1] >= (size_t)arrlen(fn->value_table))
        return;
    IronLIR_Instr *key = fn->value_table[call->call.args[1]];
    Iron_Type *t = key && key->kind == IRON_LIR_ALLOCA ? key->alloca.alloc_type : NULL;
    if (!t || t->kind != IRON_TYPE_INTERFACE || !t->interface.decl) return;
    shput(ctx->iface_elem_held, emit_mangle_name(t->interface.decl->name, ctx->arena), true);
}

/* An element of a list of interface values held for a round of the `for`
 * loop over the list (`$round_hold(element, key, variable)`, #2218): the hold is on
 * the element's entry in the order of the list, where an assignment of
 * the element parks the value it replaces (Iron_SplitList_<I>_set). */
static void note_round_element(EmitCtx *ctx, IronLIR_Func *fn, IronLIR_Instr *call) {
    if (call->kind != IRON_LIR_CALL || call->call.func_decl || (call->call.arg_count != 3 && call->call.arg_count != 2) ||
        (size_t)call->call.func_ptr >= (size_t)arrlen(fn->value_table))
        return;
    IronLIR_Instr *ref = fn->value_table[call->call.func_ptr];
    if (!ref || ref->kind != IRON_LIR_FUNC_REF || !ref->func_ref.func_name ||
        strcmp(ref->func_ref.func_name, "$round_hold") != 0 ||
        (size_t)call->call.args[0] >= (size_t)arrlen(fn->value_table))
        return;
    IronLIR_Instr *el = fn->value_table[call->call.args[0]];
    if (!el || el->kind != IRON_LIR_GET_INDEX) return;
    Iron_Type *t = emit_get_value_type(fn, el->index.array);
    if (!t || t->kind != IRON_TYPE_ARRAY || t->array.size >= 0 || t->array.is_bounded) return;
    Iron_Type *elem = t->array.elem;
    if (!elem || elem->kind != IRON_TYPE_INTERFACE || !elem->interface.decl) return;
    /* (The order of the list is used by the loop's read of the element:
     * the hold adds no use of its own.) */
    shput(ctx->iface_elem_round, emit_mangle_name(elem->interface.decl->name, ctx->arena), true);
}

bool emit_prescan_split_collections(EmitCtx *ctx) {
    /* P7 local auto-narrowing applies to every module, not only modules that
     * happen to have an interface registry.  Field compression shares the
     * same analysis context but is likewise independent of split detection. */
    ctx->value_range.arena = ctx->arena;
    iron_vr_analyze(&ctx->value_range, ctx->module, ctx->iface_reg);

    if (!ctx->iface_reg) return false;

    /* An interface a library and the program that links it both know
     * (#2546). The facts below are read from the code of this build, and
     * the other build may do to an element of such a list what this one
     * does not: assign it, lend it by address to a method that changes
     * it, hold it for a round of a `for` loop or for an arm of a type
     * match. So this build has, for such an interface, everything it
     * would have if its own code did all of that: the assignment helper
     * with its parking text, elements lent by position, the round's copy
     * and hold, and the refresh after a method that changed an element
     * where it is. Before, a library that changed or replaced an element
     * under the program's loop left the loop variable and the binding of
     * an arm on freed memory.
     *
     * The stop of a reverse is no such fact: it asks at the reverse
     * whether an element of the list is lent by position now, by this
     * build or by the other (IRON_LIST_ROW_CHECK, #2884). */
    for (int ri = 0; ri < (int)shlen(ctx->iface_reg->map); ri++) {
        Iron_IfaceEntry *entry = &ctx->iface_reg->map[ri].value;
        if (!entry->iface_decl ||
            !(entry->library_abi || iron_lir_iface_crosses_library(entry->iface_decl)))
            continue;
        const char *name = emit_mangle_name(entry->iface_decl->name, ctx->arena);
        shput(ctx->iface_elem_assigned, name, true);
        shput(ctx->iface_elem_lent, name, true);
        shput(ctx->iface_elem_round, name, true);
    }

    /* Iterate ALL functions to find interface-typed ARRAY_LITs */
    for (int fi = 0; fi < ctx->module->func_count; fi++) {
        IronLIR_Func *fn = ctx->module->funcs[fi];
        if (!fn || fn->is_extern || fn->block_count == 0) continue;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in2 = blk->instrs[ii];
                if (in2->kind == IRON_LIR_ADDR_OF)
                    note_lent_element(ctx, fn, in2->addr_of.target);
                note_viewed_element(ctx, fn, in2);
                note_held_element(ctx, fn, in2);
                note_held_ref(ctx, fn, in2);
                note_round_element(ctx, fn, in2);
                if (in2->kind == IRON_LIR_CALL && in2->call.args_by_addr)
                    for (int i = 0; i < in2->call.arg_count; i++)
                        if (in2->call.args_by_addr[i]) note_lent_element(ctx, fn, in2->call.args[i]);
                /* A receiver the callee changes is lent in place too: a copy
                 * stored back after the call would land in a list the callee
                 * freed, or over an element the callee assigned (#1574). */
                if (in2->kind == IRON_LIR_CALL && in2->call.self_by_addr && in2->call.arg_count > 0)
                    note_lent_element(ctx, fn, in2->call.args[0]);
                /* remove and pop take an element out of its implementor's
                 * array (_detach), which needs whole objects stored. pop is
                 * remove of the last position (#1573). */
                if (in2->kind == IRON_LIR_CALL && in2->call.arg_count >= 1 &&
                    in2->call.func_ptr != IRON_LIR_VALUE_INVALID &&
                    (ptrdiff_t)in2->call.func_ptr < arrlen(fn->value_table) &&
                    fn->value_table[in2->call.func_ptr] &&
                    fn->value_table[in2->call.func_ptr]->kind == IRON_LIR_FUNC_REF) {
                    const char *cn = fn->value_table[in2->call.func_ptr]->func_ref.func_name;
                    size_t cl = cn ? strlen(cn) : 0;
                    Iron_Type *at = emit_get_value_type(fn, in2->call.args[0]);
                    bool takes_out = cl > 10 && strncmp(cn, "Iron_List_", 10) == 0 &&
                        ((in2->call.arg_count >= 2 && strcmp(cn + cl - 7, "_remove") == 0) ||
                         strcmp(cn + cl - 4, "_pop") == 0);
                    if (takes_out &&
                        at && at->kind == IRON_TYPE_ARRAY && at->array.elem &&
                        at->array.elem->kind == IRON_TYPE_INTERFACE &&
                        at->array.elem->interface.decl) {
                        shput(ctx->iface_elem_assigned,
                              emit_mangle_name(at->array.elem->interface.decl->name, ctx->arena),
                              true);
                    }
                }
                if (in2->kind == IRON_LIR_SET_INDEX) {
                    Iron_Type *at = emit_get_value_type(fn, in2->index.array);
                    if (at && at->kind == IRON_TYPE_ARRAY && !at->array.is_bounded &&
                        at->array.elem && at->array.elem->kind == IRON_TYPE_INTERFACE &&
                        at->array.elem->interface.decl) {
                        const char *im = emit_mangle_name(
                            at->array.elem->interface.decl->name, ctx->arena);
                        shput(ctx->iface_elem_assigned, im, true);
                    }
                }
                /* The list type and its layout belong to the interface.
                 * A value id can only identify a literal within its own
                 * function (#1702). */
                const char *iface = iron_layout_literal_interface(in2);
                if (!iface) continue;
                const char *im = emit_mangle_name(iface, ctx->arena);
                const Iron_Type *t = in2->type;
                bool list = t && t->kind == IRON_TYPE_ARRAY;
                if (list && t->array.layout_hint && shgeti(ctx->layout_overrides, im) < 0)
                    shput(ctx->layout_overrides, im, in2);
                if (list && t->array.is_unordered)
                    shput(ctx->iface_unordered_lit, im, true);
                else
                    shput(ctx->iface_ordered_lit, im, true);
            }
        }
    }

    if (!shlen(ctx->iface_ordered_lit) && !shlen(ctx->iface_unordered_lit)) return false;
    ctx->layout.arena = ctx->arena;
    iron_layout_analyze(&ctx->layout, ctx->module, ctx->iface_reg);
    iron_layout_select(&ctx->layout, ctx->module, ctx->iface_reg);
    return true;
}

/* ── The order index ──────────────────────────────────────────────────────── */

/* A library and the program that links it are two builds, each emitting
 * the struct of a list that crosses between them: what one build uses says
 * nothing about the other, so both always keep the index. A library build
 * has no `main`; its consumer declares the library's functions. */
static bool split_build_is_whole_program(EmitCtx *ctx) {
    bool has_main = ctx->module->test_mode;
    for (int fi = 0; fi < ctx->module->func_count; fi++) {
        IronLIR_Func *fn = ctx->module->funcs[fi];
        if (!fn) continue;
        if (fn->is_library_decl) return false;
        if (fn->name && (strcmp(fn->name, "main") == 0 || strcmp(fn->name, "Iron_main") == 0))
            has_main = true;
    }
    return has_main;
}

bool emit_split_order_optional(EmitCtx *ctx, const char *iface_mangled) {
    if (ctx->split_order_build == 0)
        ctx->split_order_build = split_build_is_whole_program(ctx) ? 1 : 2;
    return ctx->split_order_build == 1 && ctx->iface_unordered_lit &&
           shgeti(ctx->iface_unordered_lit, iface_mangled) >= 0 &&
           !(ctx->iface_ordered_lit && shgeti(ctx->iface_ordered_lit, iface_mangled) >= 0);
}

void emit_split_note_order_use(EmitCtx *ctx, const char *iface_mangled) {
    if (!iface_mangled) return;
    if (ctx->iface_order_used && shgeti(ctx->iface_order_used, iface_mangled) >= 0) return;
    char *key = iron_arena_strdup(ctx->arena, iface_mangled, strlen(iface_mangled));
    if (!key) iron_oom_abort("emit_split.c:emit_split_note_order_use");
    shput(ctx->iface_order_used, key, true);
}

void emit_split_order_defines(EmitCtx *ctx, Iron_StrBuf *out) {
    for (ptrdiff_t i = 0; i < shlen(ctx->iface_unordered_lit); i++) {
        const char *im = ctx->iface_unordered_lit[i].key;
        if (!emit_split_order_optional(ctx, im)) continue;
        bool used = ctx->iface_order_used && shgeti(ctx->iface_order_used, im) >= 0;
        iron_strbuf_appendf(out, "#define IRON_SPLIT_ORDER_%s %d\n", im, used ? 1 : 0);
    }
}

/* `#if IRON_SPLIT_ORDER_<iface>` around the text that needs the order index
 * of an interface that may go without it; nothing for any other interface,
 * whose text is unconditional. */
static void order_if(Iron_StrBuf *sb, const char *iface_mangled, bool optional) {
    if (optional) iron_strbuf_appendf(sb, "#if IRON_SPLIT_ORDER_%s\n", iface_mangled);
}
static void order_endif(Iron_StrBuf *sb, bool optional) {
    if (optional) iron_strbuf_appendf(sb, "#endif\n");
}

/* ── Arena-tracked allocation helpers ─────────────────────────────────────── */

/* `slots` is the number of buffers a list of the interface can have: the
 * registry is allocated for all of them at once and never moves after
 * that, so it can stand for the list in the pin table (#1562). */
void emit_split_arena_helpers(EmitCtx *ctx) {
    iron_strbuf_appendf(&ctx->struct_bodies,
        "/* Phase 50: Arena-tracked allocation helpers for split collections */\n"
        "static inline void *_iron_sl_track(void ***tracked_arr, int *count, int *cap, int slots, void *ptr) {\n"
        "    if (!ptr) return NULL;\n"
        "    if (*count >= *cap) {\n"
        "        *cap = *cap ? *cap * 2 : slots > 8 ? slots : 8;\n"
        "        *tracked_arr = (void **)iron_mem_realloc(*tracked_arr, (size_t)*cap * sizeof(void *));\n"
        "    }\n"
        "    (*tracked_arr)[(*count)++] = ptr;\n"
        "    return ptr;\n"
        "}\n"
        "static inline void *_iron_sl_realloc_tracked(void ***tracked_arr, int *count, int *cap, int slots, size_t align, size_t old_bytes, void *old, size_t sz) {\n"
        "    if (old) IRON_LIST_GROW_CHECK(*tracked_arr);\n"
        "    void *p = iron_list_grow_bytes(old, old_bytes, sz, align);\n"
        "    if (!p) return NULL;\n"
        "    if (old) {\n"
        "        for (int i = 0; i < *count; i++) {\n"
        "            if ((*tracked_arr)[i] == old) { (*tracked_arr)[i] = p; return p; }\n"
        "        }\n"
        "    }\n"
        "    return _iron_sl_track(tracked_arr, count, cap, slots, p);\n"
        "}\n"
        "#define _iron_sl_grow(sl, slots, old_cap, p, bytes) "
        "_iron_sl_realloc_tracked(&(sl)->_tracked, &(sl)->_tracked_count, &(sl)->_tracked_cap, (slots), "
        "(sl)->storage_align, (size_t)(old_cap) * sizeof(*(p)), (p), (bytes))\n"
        "static inline void _iron_sl_free_all(void **tracked, int count, size_t align) {\n"
        "    for (int i = 0; i < count; i++) iron_list_free_bytes(tracked[i], align);\n"
        "    iron_mem_free(tracked);\n"
        "}\n\n");
}

/* ── Per-interface split collection emission ──────────────────────────────── */

/* An implementor with lifecycle glue (drop, copy, rc or list fields) is
 * stored as whole objects (AoS): its drop / copy glue works on an object,
 * which a per-field (SoA) layout does not hold. */
/* The layout of one implementor: lifecycle forces AoS, then a `layout:`
 * annotation on any collection of the interface, then the analysis. Used
 * both for the common-field decision and for the per-type storage, which
 * must agree (common fields only exist when no implementor is SoA). */
static bool iface_variant_is_boxed(EmitCtx *ctx, const char *iface_mangled,
                                   const char *type_name) {
    char key[512];
    snprintf(key, sizeof(key), "%s:%s", iface_mangled, type_name);
    return ctx->indirect_variants && shgeti(ctx->indirect_variants, key) >= 0;
}

/* A boxed (indirect) implementor: element reads borrow a pointer to the
 * element in place, which needs the whole object stored (AoS, not
 * reduced). */
static bool split_impl_is_boxed(EmitCtx *ctx, const char *iface_mangled,
                                Iron_IfaceImpl *impl) {
    char key[512];
    snprintf(key, sizeof(key), "%s:%s", iface_mangled, impl->type_name);
    return ctx->indirect_variants && shgeti(ctx->indirect_variants, key) >= 0;
}

/* A list of an interface that a library and its consumer both know has
 * the layout its declarations give it, the same in both builds (#1684):
 * one array of whole objects per implementor, in tag order, then the
 * order index. Everything a build decides from its own code is left out:
 * reduced storage (the fields that build reads), per-field arrays and
 * shared field arrays (how that build's loops read them, and a `layout:`
 * hint on one of its literals), and dropping the order index (that
 * build's literals being all `[I, unordered]` and its code not using the
 * index). The implementors are the
 * same on both sides because none of them is eliminated there
 * (iron_iface_fix_library_abi). */
static bool split_layout_is_declared(const Iron_IfaceEntry *entry) {
    return entry->library_abi;
}

static IronLayoutKind split_layout_kind(EmitCtx *ctx, const char *iface_mangled,
                                        Iron_IfaceEntry *entry, Iron_IfaceImpl *impl,
                                        const IronLIR_Instr *hint, bool warn) {
    if (split_layout_is_declared(entry)) return IRON_LAYOUT_AOS;
    if (impl->decl && (od_needs_drop(ctx, impl->decl) ||
                       od_needs_copy_fixup(ctx, impl->decl)))
        return IRON_LAYOUT_AOS;
    if (emit_impl_lent_ends(ctx, impl)) return IRON_LAYOUT_AOS;
    if (ctx->iface_elem_assigned && shgeti(ctx->iface_elem_assigned, iface_mangled) >= 0)
        return IRON_LAYOUT_AOS;
    if (split_impl_is_boxed(ctx, iface_mangled, impl))
        return IRON_LAYOUT_AOS;
    /* Only an override that actually changes the chosen layout can
     * warrant the performance warning (#1604). */
    IronLayoutKind suggested = iron_layout_get_kind(&ctx->layout, iface_mangled, impl->type_name);
    if (!hint) return suggested;
    IronLayoutKind chosen = hint->type->array.layout_hint == IRON_LAYOUT_HINT_SOA
        ? IRON_LAYOUT_SOA : IRON_LAYOUT_AOS;
    if (warn && chosen != suggested) {
        Iron_StrBuf message = iron_strbuf_create(128);
        iron_strbuf_appendf(&message,
            "'layout: %s' annotation may reduce performance. "
            "Compiler analysis suggests %s for %s. Annotation honored.",
            chosen == IRON_LAYOUT_SOA ? "soa" : "aos",
            suggested == IRON_LAYOUT_SOA ? "SoA" : "AoS", impl->type_name);
        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_WARNING, IRON_WARN_LAYOUT_OVERRIDE,
                       hint->span, iron_strbuf_get(&message), NULL);
        iron_strbuf_free(&message);
    }
    return chosen;
}

/* A pinned split list (#1562). The buffers of a split list are its
 * per-implementor arrays (or per-field arrays), the shared field arrays and
 * the order index; `_tracked` is the registry of them. A `for` loop
 * over the list pins the registry (iron_list_iter_pin, emit_c.c) and reads
 * the buffers through the list value it took. The registry is allocated
 * once, for every buffer the list can have, so its address stands for the
 * list as long as the list has a buffer. While the pin is held:
 *   - no buffer it has is grown or freed (_iron_sl_realloc_tracked, free,
 *     realign); a push that takes a first buffer for an implementor the
 *     list did not hold moves nothing and is allowed, like a push within
 *     the capacity: the element it adds lies past the count every reader
 *     took;
 *   - no element is dropped or moved out (clear, remove, pop, insert).
 * Assigning an element (set) is allowed as for any list; one that changes
 * the implementor appends to the new implementor's array and panics only
 * if that array or the order index has to grow. The array is there: a
 * list whose elements can be assigned takes a buffer for every
 * implementor with its first one (__first, #2236), because the element
 * keeps its position, which the readers do reach, and a buffer taken
 * after they took their list value is null in it. reverse and take leave
 * every buffer and element in place (the pin follows the buffers to the
 * list that took them).
 *
 * The element-editing helpers of an interface list (#180):
 *   set(i, v)    `xs[i] = v`: drops the element it replaces; the same
 *                implementor overwrites its slot, another one moves it;
 *   insert(i, v) appends v to its implementor's array, then gives it
 *                position i in the order index;
 *   remove(i)    returns the element (owned) and closes the gap;
 *   clear()      drops every element;
 *   reverse()    reverses the order index.
 * A value passed in is owned: a boxed payload moves out of its box, which
 * is freed. Taking an element out of its per-type array (_detach) refills
 * the slot with that array's last element, so set, remove and pop need
 * whole objects stored (split_layout_kind). pop() is remove of the last
 * position, written at the call (emit_c.c): the last order entry can name
 * any slot of its implementor's array once insert, reverse, remove or set
 * has run (#1573). */
static const char *lower_impl_name(EmitCtx *ctx, const char *name) {
    return emit_c_lower_user_identifier(name, ctx->arena);
}

/* Whether an element of a list of the interface may be given another
 * implementor while a second value of the list is read (a parameter, the
 * variable of a loop): the program assigns, removes or pops one somewhere,
 * or the other side of a library boundary may. Every implementor is then
 * stored as whole objects. The counts of the second value do not show it,
 * so what reads all elements goes by the order index (#2970). */
static bool split_elements_assigned(EmitCtx *ctx, const char *iface_mangled,
                                    const Iron_IfaceEntry *entry) {
    return split_layout_is_declared(entry) ||
           (ctx->iface_elem_assigned && shgeti(ctx->iface_elem_assigned, iface_mangled) >= 0);
}

/* `<SplitList>_lent_ends`: what ends with a list of interface values
 * (emit_lent_ends_fn), the elements in the array of each implementor. One
 * that can hold such an object is stored whole (split_layout_kind). */
void emit_split_ensure_lent_ends(EmitCtx *ctx, const Iron_Type *list_type) {
    const char *sl = emit_type_to_c((Iron_Type *)list_type, ctx);
    Iron_StrBuf key = iron_strbuf_create(96);
    iron_strbuf_appendf(&key, "%s_lent_ends", sl);
    bool done = shgeti(ctx->mono_registry, iron_strbuf_get(&key)) >= 0;
    if (!done)
        shput(ctx->mono_registry, iron_arena_strdup(ctx->arena, iron_strbuf_get(&key), key.len), true);
    iron_strbuf_free(&key);
    if (done) return;
    iron_strbuf_appendf(&ctx->prototypes, "static void %s_lent_ends(const void *_p, IronLentEnds *_to);\n", sl);
    Iron_IfaceEntry *entry = ctx->iface_reg
        ? iron_iface_lookup(ctx->iface_reg, list_type->array.elem->interface.decl->name) : NULL;
    Iron_StrBuf body = iron_strbuf_create(256);
    for (int j = 0; entry && j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive || !impl2->decl) continue;
        const char *fn = emit_lent_ends_fn(ctx, iron_type_make_object(ctx->arena, impl2->decl));
        if (!fn) continue;
        const char *ln = lower_impl_name(ctx, impl2->type_name);
        iron_strbuf_appendf(&body, "    iron_lent_ends_behind(_to, _sl->%s_items, _sl->%s_count, sizeof(*_sl->%s_items), %s);\n",
                            ln, ln, ln, fn);
    }
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static void %s_lent_ends(const void *_p, IronLentEnds *_to) {\n"
        "    const %s *_sl = (const %s *)_p;\n    (void)_sl; (void)_to;\n%s}\n", sl, sl, sl, iron_strbuf_get(&body));
    iron_strbuf_free(&body);
}

/* The arrays of the implementors of a list of interface values, and what
 * their elements own in blocks of their own, are read by an operation
 * that was given the owner of the list by value (#2876, emit_lent_stmt):
 * `<SplitList>_lent_ranges` records them for its keep. The registry
 * stands for the list as a whole. Written the first time a keep needs
 * it, the declaration before the body: an implementor may hold a list of
 * the same interface. */
void emit_split_ensure_lent_ranges(EmitCtx *ctx, const Iron_Type *list_type) {
    if (!list_type || list_type->kind != IRON_TYPE_ARRAY || !list_type->array.elem ||
        list_type->array.elem->kind != IRON_TYPE_INTERFACE || !list_type->array.elem->interface.decl)
        return;
    const char *sl = emit_type_to_c((Iron_Type *)list_type, ctx);
    Iron_StrBuf key = iron_strbuf_create(96);
    iron_strbuf_appendf(&key, "%s_lent_ranges", sl);
    if (shgeti(ctx->mono_registry, iron_strbuf_get(&key)) >= 0) {
        iron_strbuf_free(&key);
        return;
    }
    shput(ctx->mono_registry, iron_arena_strdup(ctx->arena, iron_strbuf_get(&key), key.len), true);
    iron_strbuf_free(&key);
    iron_strbuf_appendf(&ctx->prototypes, "static void %s_lent_ranges(const %s *_sl);\n", sl, sl);
    Iron_IfaceEntry *entry = ctx->iface_reg
        ? iron_iface_lookup(ctx->iface_reg, list_type->array.elem->interface.decl->name) : NULL;
    Iron_StrBuf fn = iron_strbuf_create(256);
    iron_strbuf_appendf(&fn, "static void %s_lent_ranges(const %s *_sl) {\n"
                             "    IRON_LENT_RANGE_PIN(_sl->_tracked, 1);\n", sl, sl);
    /* The list may be a value of it taken earlier, whose counts do not show
     * an element given another implementor since (#2970): the elements it
     * reaches are those its order index names. */
    const char *im = entry ? emit_mangle_name(entry->iface_decl->name, ctx->arena) : NULL;
    bool by_order = entry && split_elements_assigned(ctx, im, entry);
    bool order_optional = by_order && !split_layout_is_declared(entry) &&
                          emit_split_order_optional(ctx, im);
    if (by_order) {
        Iron_StrBuf walk = iron_strbuf_create(256), pins = iron_strbuf_create(128);
        order_if(&fn, im, order_optional);
        for (int j = 0; j < entry->impl_count; j++) {
            Iron_IfaceImpl *impl2 = &entry->impls[j];
            if (!impl2->is_alive) continue;
            const char *ln = lower_impl_name(ctx, impl2->type_name);
            iron_strbuf_appendf(&fn, "    int64_t _hi%d = 0;\n", impl2->tag);
            iron_strbuf_appendf(&walk, "        case %d: {\n            if (_k >= _hi%d) _hi%d = _k + 1;\n",
                                impl2->tag, impl2->tag, impl2->tag);
            if (impl2->decl) {
                char elv[384];
                snprintf(elv, sizeof(elv), "_sl->%s_items[_k]", ln);
                emit_lent_deep_object(ctx, &walk, impl2->decl, elv);
            }
            iron_strbuf_appendf(&walk, "            break;\n        }\n");
            iron_strbuf_appendf(&pins,
                "    IRON_LENT_RANGE_PIN(_sl->%s_items, (size_t)_hi%d * sizeof(*_sl->%s_items));\n",
                ln, impl2->tag, ln);
        }
        iron_strbuf_appendf(&fn,
            "    for (int64_t _e = 0; _e < _sl->_order_count; _e++) {\n"
            "        int64_t _k = _sl->_order[_e].idx;\n"
            "        switch (_sl->_order[_e].tag) {\n%s        default: break;\n        }\n    }\n%s",
            iron_strbuf_get(&walk), iron_strbuf_get(&pins));
        if (order_optional) iron_strbuf_appendf(&fn, "#else\n");
        iron_strbuf_free(&walk);
        iron_strbuf_free(&pins);
    }
    for (int j = 0; entry && (!by_order || order_optional) && j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive) continue;
        const char *ln = lower_impl_name(ctx, impl2->type_name);
        iron_strbuf_appendf(&fn,
            "    IRON_LENT_RANGE_PIN(_sl->%s_items, (size_t)_sl->%s_count * sizeof(*_sl->%s_items));\n",
            ln, ln, ln);
        if (!impl2->decl) continue;
        Iron_StrBuf body = iron_strbuf_create(64);
        char elv[384];
        snprintf(elv, sizeof(elv), "_sl->%s_items[_k]", ln);
        emit_lent_deep_object(ctx, &body, impl2->decl, elv);
        if (body.len > 0)
            iron_strbuf_appendf(&fn, "    for (int64_t _k = 0; _k < _sl->%s_count; _k++) {\n%s    }\n",
                                ln, iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    }
    if (order_optional) order_endif(&fn, true);
    iron_strbuf_appendf(&fn, "}\n");
    iron_strbuf_appendf(&ctx->lifted_funcs, "%s", iron_strbuf_get(&fn));
    iron_strbuf_free(&fn);
}

const char *emit_split_ensure_group_order(EmitCtx *ctx, const Iron_Type *list_type) {
    if (!list_type || list_type->kind != IRON_TYPE_ARRAY || !list_type->array.elem ||
        list_type->array.elem->kind != IRON_TYPE_INTERFACE || !list_type->array.elem->interface.decl)
        return NULL;
    Iron_IfaceEntry *entry = ctx->iface_reg
        ? iron_iface_lookup(ctx->iface_reg, list_type->array.elem->interface.decl->name) : NULL;
    if (!entry) return NULL;
    const char *sl = emit_type_to_c((Iron_Type *)list_type, ctx);
    Iron_StrBuf key = iron_strbuf_create(96);
    iron_strbuf_appendf(&key, "%s_group_order", sl);
    const char *name = iron_arena_strdup(ctx->arena, iron_strbuf_get(&key), key.len);
    iron_strbuf_free(&key);
    if (!name) iron_oom_abort("emit_split.c:emit_split_ensure_group_order");
    if (shgeti(ctx->mono_registry, name) >= 0) return name;
    shput(ctx->mono_registry, name, true);
    emit_split_note_order_use(ctx, emit_mangle_name(entry->iface_decl->name, ctx->arena));
    iron_strbuf_appendf(&ctx->prototypes, "static Iron_List_int64_t %s(%s _sl);\n", name, sl);
    /* First how many elements each implementor has, by the entries of the
     * order: the counts of a list value taken before an element was given
     * another implementor do not show it (#2970). */
    Iron_StrBuf at = iron_strbuf_create(128);
    int slots = 1;
    for (int j = 0; j < entry->impl_count; j++)
        if (entry->impls[j].is_alive && entry->impls[j].tag >= slots) slots = entry->impls[j].tag + 1;
    for (int j = 0; j < entry->impl_count; j++)
        if (entry->impls[j].is_alive)
            iron_strbuf_appendf(&at, "    _n = _at[%d]; _at[%d] = _next; _next += _n;\n",
                                entry->impls[j].tag, entry->impls[j].tag);
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static Iron_List_int64_t %s(%s _sl) {\n"
        "    int64_t _at[%d] = {0};\n"
        "    int64_t _n, _next = 0;\n"
        "    Iron_List_int64_t _l = Iron_List_int64_t_create_with_capacity(_sl._order_count);\n"
        "    for (int64_t _e = 0; _e < _sl._order_count; _e++) _at[_sl._order[_e].tag]++;\n"
        "%s"
        "    for (int64_t _e = 0; _e < _sl._order_count; _e++) _l.items[_at[_sl._order[_e].tag]++] = _e;\n"
        "    _l.count = _sl._order_count;\n"
        "    return _l;\n"
        "}\n",
        name, sl, slots, iron_strbuf_get(&at));
    iron_strbuf_free(&at);
    return name;
}

/* `<SplitList>_lent_copy`: the arrays of the list `_sl` and what its
 * elements own are copied for an operation that is given the list, or its
 * owner, by value (#3098, emit_lent_copy_value), and `_sl` names the
 * copies; `<SplitList>_lent_uncopy` lets them go. No `copy` and no `drop`
 * block runs. Written the first time a copy needs it, the declarations
 * before the bodies. */
void emit_split_ensure_lent_copy(EmitCtx *ctx, const Iron_Type *list_type) {
    if (!list_type || list_type->kind != IRON_TYPE_ARRAY || !list_type->array.elem ||
        list_type->array.elem->kind != IRON_TYPE_INTERFACE || !list_type->array.elem->interface.decl)
        return;
    const char *sl = emit_type_to_c((Iron_Type *)list_type, ctx);
    Iron_StrBuf key = iron_strbuf_create(96);
    iron_strbuf_appendf(&key, "%s_lent_copy", sl);
    if (shgeti(ctx->mono_registry, iron_strbuf_get(&key)) >= 0) {
        iron_strbuf_free(&key);
        return;
    }
    shput(ctx->mono_registry, iron_arena_strdup(ctx->arena, iron_strbuf_get(&key), key.len), true);
    iron_strbuf_free(&key);
    iron_strbuf_appendf(&ctx->prototypes,
                        "static void %s_lent_copy(%s *_sl);\nstatic void %s_lent_uncopy(%s *_sl);\n",
                        sl, sl, sl, sl);
    Iron_IfaceEntry *entry = ctx->iface_reg
        ? iron_iface_lookup(ctx->iface_reg, list_type->array.elem->interface.decl->name) : NULL;
    const char *im = entry ? emit_mangle_name(entry->iface_decl->name, ctx->arena) : NULL;
    /* (as `<SplitList>_clone` settles its copy, #2970) */
    bool settle = entry && split_elements_assigned(ctx, im, entry);
    for (int j = 0; settle && j < entry->impl_count; j++) {
        char soa_key[768];
        snprintf(soa_key, sizeof(soa_key), "%s:%s", im, entry->impls[j].type_name);
        if (entry->impls[j].is_alive && shgeti(ctx->soa_types, soa_key) >= 0) settle = false;
    }
    bool order_optional = settle && !split_layout_is_declared(entry) && emit_split_order_optional(ctx, im);
    for (int start = 1; start >= 0; start--) {
        Iron_StrBuf fn = iron_strbuf_create(256);
        iron_strbuf_appendf(&fn, "static void %s_lent_%s(%s *_sl) {\n", sl, start ? "copy" : "uncopy", sl);
        if (start) {
            iron_strbuf_appendf(&fn, "    const %s _from = *_sl;\n    *_sl = %s_copy_buffers(&_from, _from.storage_align);\n",
                                sl, sl);
            if (settle) {
                order_if(&fn, im, order_optional);
                iron_strbuf_appendf(&fn, "    %s_settle(_sl, &_from);\n", sl);
                order_endif(&fn, order_optional);
            }
        }
        for (int j = 0; entry && j < entry->impl_count; j++) {
            Iron_IfaceImpl *impl2 = &entry->impls[j];
            if (!impl2->is_alive || !impl2->decl) continue;
            const char *ln = lower_impl_name(ctx, impl2->type_name);
            Iron_StrBuf body = iron_strbuf_create(64);
            char elv[384];
            snprintf(elv, sizeof(elv), "_sl->%s_items[_k]", ln);
            emit_lent_copy_object(ctx, &body, impl2->decl, elv, start != 0);
            if (body.len > 0)
                iron_strbuf_appendf(&fn, "    for (int64_t _k = 0; _k < _sl->%s_count; _k++) {\n%s    }\n",
                                    ln, iron_strbuf_get(&body));
            iron_strbuf_free(&body);
        }
        if (!start)
            iron_strbuf_appendf(&fn, "    _iron_sl_free_all(_sl->_tracked, _sl->_tracked_count, _sl->storage_align);\n");
        iron_strbuf_appendf(&fn, "}\n");
        iron_strbuf_appendf(&ctx->lifted_funcs, "%s", iron_strbuf_get(&fn));
        iron_strbuf_free(&fn);
    }
}

/* The site an edit helper's bounds panic reports: the helper's name with
 * line 0, like the runtime's list bodies, so the panic names the Iron line
 * of the call (recorded by iron_list_call_site before every call, #418)
 * and does not trap inside the helper under --debug, since the call site
 * already ran the debug trap (#388, emit_debug_list_check). */
static const char *split_site(char *buf, size_t cap, const char *iface_mangled,
                              const char *method) {
    snprintf(buf, cap, "\"Iron_SplitList_%s_%s\", 0", iface_mangled, method);
    return buf;
}

/* Whether an element of this implementor can be recorded for a call that
 * was lent a copy of it (iron_lent_copy_guard, #2391, #2384). */
static bool split_impl_recorded(EmitCtx *ctx, const Iron_IfaceImpl *impl) {
    return impl->is_alive && impl->decl &&
           (emit_impl_lent_single(ctx, impl) || emit_impl_lent_listed(ctx, impl));
}

/* Every element of the list `_sl` is about to end (clear, free): what a
 * call was lent a copy of ends with it (#2577). */
static void split_elements_end(EmitCtx *ctx, Iron_StrBuf *sb, Iron_IfaceEntry *entry) {
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl = &entry->impls[j];
        /* (A `drop` block may hand a part of the element on.) */
        if (!split_impl_recorded(ctx, impl) || od_needs_drop(ctx, impl->decl)) continue;
        const char *ln = lower_impl_name(ctx, impl->type_name);
        iron_strbuf_appendf(sb, "    IRON_LENT_VALUE_ENDS(_sl->%s_items, (size_t)_sl->%s_count * sizeof(_sl->%s_items[0]));\n",
                            ln, ln, ln);
    }
}

static void emit_split_edit_helpers(EmitCtx *ctx, Iron_StrBuf *sb, const char *iface_mangled,
                                    Iron_IfaceEntry *entry, bool order_optional) {
    char site[320];
    bool edits = ctx->iface_elem_assigned &&
                 shgeti(ctx->iface_elem_assigned, iface_mangled) >= 0;
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive || !impl2->decl || !od_needs_drop(ctx, impl2->decl)) continue;
        const char *im = emit_mangle_name(impl2->type_name, ctx->arena);
        emit_ensure_drop(ctx, im, impl2->decl);
        iron_strbuf_appendf(sb, "static void %s_drop(%s *self);\n", im, im);
    }
    /* An object declared `nocopy` that left its array by value and was
     * stored in an element ends with it: `set` asks
     * (`$lent_changed_ends`, #3234). */
    Iron_StrBuf ends = iron_strbuf_create(64);
    for (int j = 0; edits && j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!emit_impl_lent_ends(ctx, impl2)) continue;
        const char *fn = emit_lent_ends_fn(ctx, iron_type_make_object(ctx->arena, impl2->decl));
        iron_strbuf_appendf(sb, "static void %s(const void *_p, IronLentEnds *_to);\n", fn);
        iron_strbuf_appendf(&ends, "    case %d: IRON_LENT_ENDS_CHECK(&_sl->%s_items[_oi], %s, false); break;\n",
                            impl2->tag, lower_impl_name(ctx, impl2->type_name), fn);
    }
    /* clear() works on every layout: each count goes back to zero. */
    iron_strbuf_appendf(sb,
        "static inline void Iron_SplitList_%s_clear(Iron_SplitList_%s *_sl) {\n"
        "    IRON_LIST_PIN_CHECK(_sl->_tracked);\n",
        iface_mangled, iface_mangled);
    split_elements_end(ctx, sb, entry);
    /* The elements end out of the list's reach (#2009, IRON_LIST_WALK_BEGIN
     * in iron_runtime.h): the list is left as take() leaves it while their
     * glue runs, and gets its arrays back afterwards. */
    bool walk = false;
    for (int j = 0; j < entry->impl_count && !walk; j++)
        walk = entry->impls[j].is_alive && entry->impls[j].decl &&
               od_needs_drop(ctx, entry->impls[j].decl);
    if (walk)
        iron_strbuf_appendf(sb,
            "    Iron_SplitList_%s _walk = *_sl;\n"
            "    iron_mem_set(_sl, 0, sizeof(*_sl)); _sl->storage_align = _walk.storage_align;\n",
            iface_mangled);
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive) continue;
        const char *ln = lower_impl_name(ctx, impl2->type_name);
        if (impl2->decl && od_needs_drop(ctx, impl2->decl))
            iron_strbuf_appendf(sb,
                "    for (int64_t _k = 0; _k < _walk.%s_count; _k++) %s_drop(&_walk.%s_items[_k]);\n",
                ln, emit_mangle_name(impl2->type_name, ctx->arena), ln);
    }
    if (walk)
        iron_strbuf_appendf(sb,
            "    if (_sl->_tracked) iron_glue_changed_panic();\n"
            "    *_sl = _walk;\n");
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive) continue;
        iron_strbuf_appendf(sb, "    _sl->%s_count = 0;\n", lower_impl_name(ctx, impl2->type_name));
    }
    order_if(sb, iface_mangled, order_optional);
    iron_strbuf_appendf(sb, "    _sl->_order_count = 0;\n");
    order_endif(sb, order_optional);
    iron_strbuf_appendf(sb, "    _sl->_total_count = 0;\n}\n\n");

    /* The position helpers (reverse, insert, set, remove) work on the
     * order index. */
    order_if(sb, iface_mangled, order_optional);

    /* A hold on an element is on its entry in the order (an element lent
     * by value to an operation, #2033; the view of a `for` variable,
     * #2192): the holds go with the entries (IRON_MATCH_REVERSED, #2020),
     * so that a later assignment of the element parks the value that is
     * being read and no other. */
    iron_strbuf_appendf(sb,
        "static inline void Iron_SplitList_%s_reverse(Iron_SplitList_%s *_sl) {\n"
        /* (Of fewer than two elements no position changes hands, and the
         * middle one of an odd number keeps its own.) */
        "    IRON_LIST_ROW_CHECK(_sl->_tracked, _sl->_order_count, true);\n"
        "    IRON_MATCH_REVERSED(_sl->_order, (size_t)_sl->_order_count, sizeof(*_sl->_order));\n"
        "    for (int64_t _a = 0, _b = _sl->_order_count - 1; _a < _b; _a++, _b--) {\n"
        "        unsigned char _t[sizeof(*_sl->_order)];\n"
        "        iron_mem_copy(_t, &_sl->_order[_a], sizeof(_t));\n"
        "        iron_mem_copy(&_sl->_order[_a], &_sl->_order[_b], sizeof(_t));\n"
        "        iron_mem_copy(&_sl->_order[_b], _t, sizeof(_t));\n"
        "    }\n"
        "}\n\n",
        iface_mangled, iface_mangled);
    order_endif(sb, order_optional);

    /* Appends an owned interface value to its implementor's array (and the
     * order index). A list literal of interface values uses it too, so it
     * exists whether or not the list has an order index. */
    iron_strbuf_appendf(sb,
        "static inline bool Iron_SplitList_%s__append(Iron_SplitList_%s *_sl, %s _val) {\n"
        "    switch (_val.tag) {\n",
        iface_mangled, iface_mangled, iface_mangled);
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive) continue;
        const char *impl_c = emit_c_user_identifier(impl2->type_name, ctx->arena);
        if (iface_variant_is_boxed(ctx, iface_mangled, impl2->type_name))
            iron_strbuf_appendf(sb,
                "    case %d: Iron_SplitList_%s_push_%s(_sl, *_val.data.%s); iron_mem_free(_val.data.%s); return true;\n",
                impl2->tag, iface_mangled, impl_c, impl_c, impl_c);
        else
            iron_strbuf_appendf(sb,
                "    case %d: Iron_SplitList_%s_push_%s(_sl, _val.data.%s); return true;\n",
                impl2->tag, iface_mangled, impl_c, impl_c);
    }
    iron_strbuf_appendf(sb, "    default: return false;\n    }\n}\n\n");

    order_if(sb, iface_mangled, order_optional);
    iron_strbuf_appendf(sb,
        "static inline void Iron_SplitList_%s_insert(Iron_SplitList_%s *_sl, int64_t _i, %s _val) {\n"
        "    if ((uint64_t)_i > (uint64_t)_sl->_order_count) iron_panic_index_oob(%s, _i, _sl->_order_count);\n"
        "    IRON_LIST_GROW_CHECK(_sl->_tracked);\n"
        "    if (!Iron_SplitList_%s__append(_sl, _val)) return;\n"
        "    int64_t _n = _sl->_order_count;\n"
        "    unsigned char _t[sizeof(*_sl->_order)];\n"
        "    iron_mem_copy(_t, &_sl->_order[_n - 1], sizeof(_t));\n"
        "    IRON_MATCH_SHIFTED(&_sl->_order[_i], &_sl->_order[_i + 1], (size_t)(_n - 1 - _i) * sizeof(*_sl->_order));\n"
        "    iron_mem_move(&_sl->_order[_i + 1], &_sl->_order[_i], (size_t)(_n - 1 - _i) * sizeof(*_sl->_order));\n"
        "    iron_mem_copy(&_sl->_order[_i], _t, sizeof(_t));\n"
        "}\n\n",
        iface_mangled, iface_mangled, iface_mangled, split_site(site, sizeof(site), iface_mangled, "insert"),
        iface_mangled);

    if (!edits) { iron_strbuf_free(&ends); order_endif(sb, order_optional); return; }

    /* Takes the element at per-type slot _oi of implementor _ot out of its
     * array: the array's last element fills the slot. */
    iron_strbuf_appendf(sb,
        "static inline void Iron_SplitList_%s__detach(Iron_SplitList_%s *_sl, uint8_t _ot, int64_t _oi) {\n"
        "    switch (_ot) {\n",
        iface_mangled, iface_mangled);
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive) continue;
        const char *ln = lower_impl_name(ctx, impl2->type_name);
        iron_strbuf_appendf(sb,
            "    case %d: {\n"
            "        int64_t _last = _sl->%s_count - 1;\n"
            "        if (_oi != _last) {\n"
            "            _sl->%s_items[_oi] = _sl->%s_items[_last];\n"
            /* The guard of the element that moved goes with it (#2320). */
            "            IRON_LENT_GUARD_MOVED(&_sl->%s_items[_last], &_sl->%s_items[_oi], sizeof(_sl->%s_items[0]));\n"
            "            for (int64_t _k = 0; _k < _sl->_order_count; _k++)\n"
            "                if (_sl->_order[_k].tag == %d && _sl->_order[_k].idx == _last) { _sl->_order[_k].idx = _oi; break; }\n"
            "        }\n"
            "        _sl->%s_count--;\n"
            "        break;\n"
            "    }\n",
            impl2->tag, ln, ln, ln, ln, ln, ln, impl2->tag, ln);
    }
    iron_strbuf_appendf(sb, "    default: break;\n    }\n}\n\n");

    /* set */
    iron_strbuf_appendf(sb,
        "static inline void Iron_SplitList_%s_set(Iron_SplitList_%s *_sl, int64_t _i, %s _val) {\n"
        "    if ((uint64_t)_i >= (uint64_t)_sl->_order_count) iron_panic_index_oob(%s, _i, _sl->_order_count);\n"
        "    uint8_t _ot = _sl->_order[_i].tag;\n"
        "    int64_t _oi = _sl->_order[_i].idx;\n",
        iface_mangled, iface_mangled, iface_mangled,
        split_site(site, sizeof(site), iface_mangled, "set"));
    /* Another implementor appends the value to its own array. While the
     * list is pinned, every reader of it (a `for` loop, a function given
     * the list, the list operand of `xs[f()]`) reads through the list
     * value it took, which shares the order index and so finds the new
     * entry at once, but knows only the buffers the list had when the
     * value was taken. An array taken afterwards is null in that value,
     * which was a read of a null array at the next read of the element
     * (#2236). A list made by this program has every implementor's array
     * from its first element on (__first, below), so the array is there
     * and the append either fits or stops at the pin where it grows.
     * Should a list ever reach here without the array, the assignment
     * stops at the pin before the element is touched. */
    iron_strbuf_appendf(sb, "    if (_ot != _val.tag) switch (_val.tag) {\n");
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive) continue;
        const char *ln = lower_impl_name(ctx, impl2->type_name);
        iron_strbuf_appendf(sb, "    case %d: if (!_sl->%s_items) "
                            "IRON_LIST_PIN_CHECK(_sl->_tracked); break;\n",
                            impl2->tag, ln);
    }
    iron_strbuf_appendf(sb, "    default: break;\n    }\n");
    /* Another implementor takes the element out of its array and moves
     * that array's last element into the slot: neither may be the receiver
     * of a method that is still running (#1574). */
    iron_strbuf_appendf(sb, "    if (_ot != _val.tag) switch (_ot) {\n");
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive) continue;
        const char *ln = lower_impl_name(ctx, impl2->type_name);
        iron_strbuf_appendf(sb, "    case %d: IRON_RECV_ROW_CHECK(&_sl->%s_items[_oi], sizeof(_sl->%s_items[0])); "
                            "IRON_RECV_ROW_CHECK(&_sl->%s_items[_sl->%s_count - 1], sizeof(_sl->%s_items[0])); break;\n",
                            impl2->tag, ln, ln, ln, ln, ln);
    }
    iron_strbuf_appendf(sb, "    default: break;\n    }\n");
    if (ends.len > 0)
        iron_strbuf_appendf(sb, "    switch (_ot) {\n%s    default: break;\n    }\n", iron_strbuf_get(&ends));
    iron_strbuf_free(&ends);
    /* The pointers a method made into the element, called on it while it
     * was lent by position, end where the element is replaced (#2105), and
     * so do those into the last element of the array when it moves into
     * the slot of an element that leaves for another implementor. */
    iron_strbuf_appendf(sb, "    if (atomic_load_explicit(&iron_payload_gen_count, memory_order_relaxed)) "
                            "switch (_ot) {\n");
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive) continue;
        const char *ln = lower_impl_name(ctx, impl2->type_name);
        iron_strbuf_appendf(sb, "    case %d: IRON_PAYLOAD_ROW_REPLACED(&_sl->%s_items[_oi]); "
                            "if (_ot != _val.tag) IRON_PAYLOAD_ROW_REPLACED(&_sl->%s_items[_sl->%s_count - 1]); "
                            "break;\n", impl2->tag, ln, ln, ln);
    }
    iron_strbuf_appendf(sb, "    default: break;\n    }\n");
    /* An arm of a type match that views this element (a `var` parameter
     * given the element, #2019) goes on reading the value it matched: the
     * element leaves the list as an interface value that owns it and is
     * parked for the arm instead of being released. The view is held by
     * the element's entry in the order, which stays where it is while the
     * list is lent. The same for the round of a `for` loop that holds its
     * element (#2218). Only a program with such an arm or such a round has
     * this text. */
    bool row_views = (entry->viewed && (shgeti(ctx->iface_elem_lent, iface_mangled) >= 0 ||
                                        shgeti(ctx->iface_elem_viewed, iface_mangled) >= 0)) ||
                     shgeti(ctx->iface_elem_held, iface_mangled) >= 0 ||
                     shgeti(ctx->iface_elem_round, iface_mangled) >= 0;
    if (row_views) {
        iron_strbuf_appendf(sb, "    bool _parked = false;\n"
                                "    if (iron_match_held_any()) {\n"
                                "        %s _old; iron_mem_set(&_old, 0, sizeof(_old));\n"
                                "        switch (_ot) {\n", iface_mangled);
        for (int j = 0; j < entry->impl_count; j++) {
            Iron_IfaceImpl *impl2 = &entry->impls[j];
            if (!impl2->is_alive) continue;
            iron_strbuf_appendf(sb, "        case %d: _old = %s_from_%s(_sl->%s_items[_oi]); break;\n",
                                impl2->tag, iface_mangled,
                                emit_c_user_identifier(impl2->type_name, ctx->arena),
                                lower_impl_name(ctx, impl2->type_name));
        }
        iron_strbuf_appendf(sb, "        default: break;\n        }\n"
                                "        _parked = iron_match_park_value_slow(&_sl->_order[_i], &_old, "
                                "sizeof(_old), _Alignof(%s));\n"
                                "        if (!_parked) switch (_ot) {\n", iface_mangled);
        /* Nothing reads it: only the box the value was put in goes; the
         * element is released below, where it is. */
        for (int j = 0; j < entry->impl_count; j++) {
            Iron_IfaceImpl *impl2 = &entry->impls[j];
            if (!impl2->is_alive || !iface_variant_is_boxed(ctx, iface_mangled, impl2->type_name)) continue;
            iron_strbuf_appendf(sb, "        case %d: iron_mem_free(_old.data.%s); break;\n", impl2->tag,
                                emit_c_user_identifier(impl2->type_name, ctx->arena));
        }
        iron_strbuf_appendf(sb, "        default: break;\n        }\n    }\n");
    }
    /* The element that is replaced leaves the list before its drop glue
     * runs (#2009): the glue may run a `drop` block that replaces or grows
     * this list, and what follows would write into arrays the block freed.
     * Its bytes are taken out here, the new value is stored, and the old
     * one is released last (`drop_old`), as for an element of any other
     * list. What guards the bytes where they lie is asked here, where the
     * drop glue of the element would have asked it. */
    Iron_StrBuf drop_old = iron_strbuf_create(128);
    bool any_old = false;
    for (int j = 0; j < entry->impl_count && !any_old; j++)
        any_old = entry->impls[j].is_alive && entry->impls[j].decl &&
                  od_needs_drop(ctx, entry->impls[j].decl);
    if (any_old) {
        iron_strbuf_appendf(sb, "    union {\n");
        for (int j = 0; j < entry->impl_count; j++) {
            Iron_IfaceImpl *impl2 = &entry->impls[j];
            if (!impl2->is_alive || !impl2->decl || !od_needs_drop(ctx, impl2->decl)) continue;
            iron_strbuf_appendf(sb, "        %s m%d;\n",
                                emit_mangle_name(impl2->type_name, ctx->arena), impl2->tag);
        }
        iron_strbuf_appendf(sb, "    } _old_v; bool _has_old = false;\n");
        iron_strbuf_appendf(&drop_old, "if (_has_old) switch (_ot) {\n");
    }
    iron_strbuf_appendf(sb, "    %sswitch (_ot) {\n", row_views ? "if (!_parked) " : "");
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive || !impl2->decl || !od_needs_drop(ctx, impl2->decl)) continue;
        const char *ln = lower_impl_name(ctx, impl2->type_name);
        iron_strbuf_appendf(sb,
            "    case %d: IRON_LENT_GUARD_CHECK(&_sl->%s_items[_oi], sizeof(_sl->%s_items[0])); "
            "_old_v.m%d = _sl->%s_items[_oi]; _has_old = true; break;\n",
            impl2->tag, ln, ln, impl2->tag, ln);
        iron_strbuf_appendf(&drop_old, "    case %d: %s_drop(&_old_v.m%d); break;\n",
                            impl2->tag, emit_mangle_name(impl2->type_name, ctx->arena), impl2->tag);
    }
    if (any_old) iron_strbuf_appendf(&drop_old, "    default: break;\n    }\n");
    iron_strbuf_appendf(sb,
        "    default: break;\n"
        "    }\n");
    /* The element leaves the list for good: what a call was lent a copy of
     * is not the value that lies there next (#2577). */
    Iron_StrBuf recorded = iron_strbuf_create(64);
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!split_impl_recorded(ctx, impl2) || od_needs_drop(ctx, impl2->decl)) continue;
        const char *ln = lower_impl_name(ctx, impl2->type_name);
        iron_strbuf_appendf(&recorded, "    case %d: IRON_LENT_VALUE_ENDS(&_sl->%s_items[_oi], sizeof(_sl->%s_items[0])); break;\n",
                            impl2->tag, ln, ln);
    }
    if (recorded.len > 0)
        iron_strbuf_appendf(sb, "    switch (_ot) {\n%s    default: break;\n    }\n", iron_strbuf_get(&recorded));
    iron_strbuf_free(&recorded);
    iron_strbuf_appendf(sb,
        "    if (_ot == _val.tag) {\n"
        "        switch (_val.tag) {\n");
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive) continue;
        const char *impl_c = emit_c_user_identifier(impl2->type_name, ctx->arena);
        const char *ln = lower_impl_name(ctx, impl2->type_name);
        /* The new value takes the bytes of the old one, among them the text
         * of a String a view may be pinned to (#3081). */
        char row[256], at[264];
        snprintf(row, sizeof(row), "_sl->%s_items[_oi]", ln);
        snprintf(at, sizeof(at), "&%s", row);
        Iron_Type own = { .kind = IRON_TYPE_OBJECT };
        own.object.decl = impl2->decl;
        bool viewed = impl2->decl && emit_may_run_under_view_pin(ctx) &&
                      emit_view_rows_check(NULL, 0, ctx, at, "1", &own, row, 0, 0);
        /* And a view of more elements than a bounded vector in it has once
         * it is written (#3167). */
        Iron_StrBuf left = iron_strbuf_create(128);
        bool shortened = impl2->decl && emit_may_run_under_view_pin(ctx) &&
                         emit_view_left_check(&left, 4, ctx, &own, row, 0);
        iron_strbuf_appendf(sb, "        case %d:%s", impl2->tag, viewed ? "\n" : "");
        /* A call may use an interface value in it where that lies (#2849),
         * and a pointer to an element of a bounded vector in it, or to the
         * value of an optional, ends when the new object has none there
         * (#2848, #2995): as where the row is a place of its own type
         * (`<I>_store_ref`, #3823). */
        const Iron_Type *obj = impl2->decl ? &own : NULL;
        if (iron_type_stores_interface(obj))
            iron_strbuf_appendf(sb, " IRON_RECV_PIN_CHECK_IN(&%s, sizeof(%s));%s", row, row, viewed ? "\n" : "");
        if (viewed) emit_view_rows_check(sb, 3, ctx, at, "1", &own, row, 0, 0);
        if (iface_variant_is_boxed(ctx, iface_mangled, impl2->type_name))
            iron_strbuf_appendf(sb, "%s %s = *_val.data.%s; iron_mem_free(_val.data.%s);",
                                viewed ? "           " : "", row, impl_c, impl_c);
        else
            iron_strbuf_appendf(sb, "%s %s = _val.data.%s;",
                                viewed ? "           " : "", row, impl_c);
        if (iron_type_stores_emptied(obj))
            iron_strbuf_appendf(sb, " IRON_PLACE_WRITTEN(&%s, sizeof(%s));", row, row);
        if (shortened)
            iron_strbuf_appendf(sb,
                "\n            if (atomic_load_explicit(&iron_view_pin_count, memory_order_relaxed)) {\n"
                "%s            }\n           ", iron_strbuf_get(&left));
        iron_strbuf_appendf(sb, " break;\n");
        iron_strbuf_free(&left);
    }
    iron_strbuf_appendf(sb,
        "        default: break;\n"
        "        }\n"
        "        %s"
        "        return;\n"
        "    }\n"
        "    Iron_SplitList_%s__detach(_sl, _ot, _oi);\n"
        "    switch (_val.tag) {\n",
        iron_strbuf_get(&drop_old), iface_mangled);
    /* The element keeps its position, so its entry in the order is written
     * in place: the order index has room for it at any count, and only the
     * new implementor's array may have to grow (#2270). */
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive) continue;
        const char *impl_c = emit_c_user_identifier(impl2->type_name, ctx->arena);
        bool boxed = iface_variant_is_boxed(ctx, iface_mangled, impl2->type_name);
        iron_strbuf_appendf(sb, "    case %d: Iron_SplitList_%s__put_%s(_sl, %s_val.data.%s);",
                            impl2->tag, iface_mangled, impl_c, boxed ? "*" : "", impl_c);
        if (boxed) iron_strbuf_appendf(sb, " iron_mem_free(_val.data.%s);", impl_c);
        iron_strbuf_appendf(sb, "\n        _sl->_order[_i].tag = %d; _sl->_order[_i].idx = _sl->%s_count++; break;\n",
                            impl2->tag, lower_impl_name(ctx, impl2->type_name));
    }
    iron_strbuf_appendf(sb,
        "    default: break;\n"
        "    }\n"
        "    %s"
        "}\n\n",
        iron_strbuf_get(&drop_old));
    iron_strbuf_free(&drop_old);

    /* remove */
    iron_strbuf_appendf(sb,
        "static inline %s Iron_SplitList_%s_remove(Iron_SplitList_%s *_sl, int64_t _i) {\n"
        "    if ((uint64_t)_i >= (uint64_t)_sl->_order_count) iron_panic_index_oob(%s, _i, _sl->_order_count);\n"
        "    IRON_LIST_HANDOUT_CHECK(_sl->_tracked, &_sl->_order[_i], sizeof(*_sl->_order), \"remove\");\n"
        "    uint8_t _ot = _sl->_order[_i].tag;\n"
        "    int64_t _oi = _sl->_order[_i].idx;\n"
        "    %s _out;\n"
        "    iron_mem_set(&_out, 0, sizeof(_out));\n"
        "    switch (_ot) {\n",
        iface_mangled, iface_mangled, iface_mangled,
        split_site(site, sizeof(site), iface_mangled, "remove"), iface_mangled);
    bool any_recorded = false;
    for (int j = 0; j < entry->impl_count && !any_recorded; j++)
        any_recorded = split_impl_recorded(ctx, &entry->impls[j]);
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive) continue;
        const char *impl_c = emit_c_user_identifier(impl2->type_name, ctx->arena);
        const char *ln = lower_impl_name(ctx, impl2->type_name);
        iron_strbuf_appendf(sb, "    case %d: _out = %s_from_%s(_sl->%s_items[_oi]);",
                            impl2->tag, iface_mangled, impl_c, ln);
        if (split_impl_recorded(ctx, impl2))
            iron_strbuf_appendf(sb, " IRON_LENT_VALUE_OUT(&_sl->%s_items[_oi], sizeof(_sl->%s_items[0]));", ln, ln);
        else if (any_recorded)
            iron_strbuf_appendf(sb, " IRON_LENT_VALUE_OUT(NULL, 0);");
        iron_strbuf_appendf(sb, " break;\n");
    }
    iron_strbuf_appendf(sb,
        "    default: break;\n"
        "    }\n"
        "    Iron_SplitList_%s__detach(_sl, _ot, _oi);\n"
        "    IRON_MATCH_SHIFTED(&_sl->_order[_i + 1], &_sl->_order[_i], (size_t)(_sl->_order_count - 1 - _i) * sizeof(*_sl->_order));\n"
        "    iron_mem_move(&_sl->_order[_i], &_sl->_order[_i + 1], (size_t)(_sl->_order_count - 1 - _i) * sizeof(*_sl->_order));\n"
        "    _sl->_order_count--;\n"
        "    _sl->_total_count--;\n"
        "    return _out;\n"
        "}\n\n",
        iface_mangled);
    order_endif(sb, order_optional);
}

/* The walk of a copy whose glue may run code of the program, where that code
 * (or a caller, before the copy) may give an element another implementor
 * (#2970). `src` can be a value of the list taken earlier, whose counts do
 * not show such an assignment, so what is copied is what the order index
 * named when the copy began (`dst._order`), and each element is asked for in
 * the order index as it is now right before it is read. The elements of an
 * implementor are walked in the order of their slots, those with no copy
 * glue first, before any code runs. */
static void split_clone_walk(EmitCtx *ctx, Iron_StrBuf *sb, const char *iface_mangled,
                             Iron_IfaceEntry *entry) {
    for (int with_glue = 0; with_glue < 2; with_glue++) {
        for (int j = 0; j < entry->impl_count; j++) {
            Iron_IfaceImpl *impl2 = &entry->impls[j];
            if (!impl2->is_alive) continue;
            bool glue = impl2->decl && od_needs_copy_fixup(ctx, impl2->decl);
            if (glue != (with_glue == 1)) continue;
            const char *ln = lower_impl_name(ctx, impl2->type_name);
            if (!glue) {
                iron_strbuf_appendf(sb,
                    "    dst.%s_count = 0;\n"
                    "    for (int64_t _k = 0; _k < dst._order_count; _k++) {\n"
                    "        if (dst._order[_k].tag != %d) continue;\n"
                    "        dst.%s_items[dst.%s_count] = src->%s_items[dst._order[_k].idx];\n"
                    "        dst._order[_k].idx = dst.%s_count++;\n"
                    "    }\n",
                    ln, impl2->tag, ln, ln, ln, ln);
                continue;
            }
            iron_strbuf_appendf(sb,
                "    {\n"
                "        int64_t _cap = src->%s_cap, _want = 0, _n = 0;\n"
                "        int64_t *_at = (int64_t *)iron_mem_alloc((size_t)(_cap ? _cap : 1) * sizeof(int64_t));\n"
                "        if (!_at) iron_oom_abort(\"split list copy\");\n"
                "        for (int64_t _s = 0; _s < _cap; _s++) _at[_s] = -1;\n"
                "        for (int64_t _k = 0; _k < dst._order_count; _k++)\n"
                "            if (dst._order[_k].tag == %d) { _at[dst._order[_k].idx] = _k; _want++; }\n"
                "        for (int64_t _s = 0; _n < _want; _s++) {\n"
                "            int64_t _k = _at[_s];\n"
                "            if (_k < 0) continue;\n"
                "            if (!Iron_SplitList_%s_keeps(src, %d, _s, _k, _want)) iron_list_pinned_panic(_from);\n"
                "            dst.%s_items[_n] = src->%s_items[_s];\n"
                "            dst._order[_k].idx = _n;\n"
                "            %s_copied(&dst.%s_items[_n++]);\n"
                "        }\n"
                "        dst.%s_count = _n;\n"
                "        iron_mem_free(_at);\n"
                "    }\n",
                ln, impl2->tag, iface_mangled, impl2->tag, ln, ln,
                emit_mangle_name(impl2->type_name, ctx->arena), ln, ln);
        }
    }
}

void emit_split_collection_for_iface(EmitCtx *ctx, const char *iface_mangled,
                                      Iron_IfaceEntry *entry, bool struct_only) {
    /* A split list declared ahead of its union (an implementor holds it,
     * #1281) is not declared again: its text is built and dropped, the
     * functions below use what it computed. */
    bool declared = shgeti(ctx->emitted_split_structs, iface_mangled) >= 0;
    if (declared && struct_only) return;
    Iron_StrBuf scratch = iron_strbuf_create(64);
    Iron_StrBuf *sb = declared ? &scratch : &ctx->struct_bodies;

    /* Build lowercase interface name for C identifiers */
    char iface_lower[256];
    {
        size_t nl = strlen(entry->iface_name);
        if (nl >= sizeof(iface_lower)) nl = sizeof(iface_lower) - 1;
        for (size_t ci2 = 0; ci2 < nl; ci2++)
            iface_lower[ci2] = (char)((entry->iface_name[ci2] >= 'A' &&
                                        entry->iface_name[ci2] <= 'Z')
                ? entry->iface_name[ci2] + 32
                : entry->iface_name[ci2]);
        iface_lower[nl] = '\0';
    }

    bool has_literal = shgeti(ctx->iface_ordered_lit, iface_mangled) >= 0 ||
                       shgeti(ctx->iface_unordered_lit, iface_mangled) >= 0;
    const IronLIR_Instr *hint = shget(ctx->layout_overrides, iface_mangled);

    /* Phase 48: For each impl type, determine which fields are used
     * across ALL collections of this interface (union semantics). */
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive || !impl2->decl) continue;
        Iron_ObjectDecl *od = impl2->decl;

        int total_fields = od->field_count;
        int used_fields = 0;
        for (int fi = 0; fi < od->field_count; fi++) {
            Iron_Field *f = (Iron_Field *)od->fields[fi];
            bool any_used = iron_layout_is_field_used(&ctx->layout,
                impl2->type_name, f->name);
            if (any_used) used_fields++;
        }

        /* Emit reduced storage typedef if some fields are dead */
        bool elem_assigned = ctx->iface_elem_assigned &&
            shgeti(ctx->iface_elem_assigned, iface_mangled) >= 0;
        /* An implementor with drop or copy work (a String, list or rc
         * field, a hook) keeps its whole struct: the list's clear, copy and
         * free run the type's glue on each stored element, which takes the
         * full struct (the reduced one did not compile there), and a field
         * left out of the storage could never be released. */
        bool owns = od_needs_drop(ctx, od) || od_needs_copy_fixup(ctx, od) ||
                    emit_impl_lent_ends(ctx, impl2);
        if (used_fields < total_fields && used_fields > 0 &&
            has_literal && !elem_assigned && !owns &&
            !split_layout_is_declared(entry) &&
            !split_impl_is_boxed(ctx, iface_mangled, impl2)) {
            const char *im = emit_mangle_name(impl2->type_name, ctx->arena);
            /* One typedef per implementor, shared by the lists of every
             * interface that reduces it: the fields it keeps and their
             * types are one answer for the whole module. */
            Iron_StrBuf stor_scratch = iron_strbuf_create(64);
            Iron_StrBuf *outer_sb = sb;
            if (shgeti(ctx->reduced_storage_types, impl2->type_name) >= 0)
                sb = &stor_scratch;
            iron_strbuf_appendf(sb,
                "/* Phase 48: Reduced storage for %s (%d/%d fields) */\n",
                impl2->type_name, used_fields, total_fields);
            iron_strbuf_appendf(sb, "typedef struct {\n");
            for (int fi = 0; fi < od->field_count; fi++) {
                Iron_Field *f = (Iron_Field *)od->fields[fi];
                bool any_used = iron_layout_is_field_used(&ctx->layout,
                    impl2->type_name, f->name);
                if (!any_used) continue;
                /* Emit field with C type */
                const char *c_type = "int64_t";
                if (f->type_ann) {
                    Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)f->type_ann;
                    if (!ta->is_func && !ta->is_nullable && !ta->is_array) {
                        c_type = emit_annotation_to_c(ta->name, ctx);
                    }
                }
                /* Phase 50: Value range compression -- use narrower type if proven safe */
                const char *narrowed = iron_vr_get_narrowed_type(
                    &ctx->value_range, impl2->type_name, f->name);
                if (narrowed) {
                    c_type = narrowed;
                    if (ctx->report_compression) {
                        fprintf(stderr, "note: compressed %s.%s to %s\n",
                            impl2->type_name, f->name, narrowed);
                    }
                }
                iron_strbuf_appendf(sb, "    %s %s;\n", c_type,
                                    emit_c_user_identifier(f->name, ctx->arena));
            }
            iron_strbuf_appendf(sb, "} %s_Stor;\n\n", im);
            sb = outer_sb;
            iron_strbuf_free(&stor_scratch);
            /* Record that this interface's list stores the reduced struct,
             * and that the typedef exists (when it went into the output:
             * a list declared ahead of its union writes to a scratch
             * buffer here and was recorded then). */
            if (!declared) shput(ctx->reduced_storage_types, impl2->type_name, true);
            {
                char rk[768];
                int rn = snprintf(rk, sizeof(rk), "%s:%s", iface_mangled, impl2->type_name);
                if (rn < 0 || (size_t)rn >= sizeof(rk))
                    iron_oom_abort("emit_split.c:emit_split_collection_for_iface reduced key");
                /* the map keeps the key pointer */
                char *rk_copy = iron_arena_strdup(ctx->arena, rk, (size_t)rn);
                if (!rk_copy) iron_oom_abort("emit_split.c:emit_split_collection_for_iface reduced key");
                shput(ctx->reduced_storage_types, rk_copy, true);
            }
        }
    }

    /* Phase 48-02: Check for common fields.
     * Common field shared arrays only apply when ALL alive implementors
     * use AoS layout.  When any type uses SoA, each type stores its own
     * per-field arrays, so common field factoring doesn't help
     * (the per-type counts would differ from the shared count). */
    bool any_soa = false;
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl_chk = &entry->impls[j];
        if (!impl_chk->is_alive) continue;
        IronLayoutKind lk_chk = split_layout_kind(ctx, iface_mangled, entry, impl_chk,
                                                  hint, false);
        if (lk_chk == IRON_LAYOUT_SOA) { any_soa = true; break; }
    }
    CommonField *common_fields = NULL;
    if (!any_soa && !split_layout_is_declared(entry)) {
        common_fields = iron_layout_get_common_fields(
            &ctx->layout, entry->iface_name);
    }

    /* Array members and their capacity fields, recorded as the struct is
     * emitted, for the clone below. */
    typedef struct { const char *arr; const char *cap; } SlMember;
    SlMember *sl_members = NULL;
#define SL_MEMBER(...) do { \
        char _mb[512]; snprintf(_mb, sizeof(_mb), __VA_ARGS__); \
        char *_cp = strchr(_mb, '|'); if (_cp) *_cp = '\0'; \
        SlMember _m = { iron_arena_strdup(ctx->arena, _mb, strlen(_mb)), \
                        _cp ? iron_arena_strdup(ctx->arena, _cp + 1, strlen(_cp + 1)) : NULL }; \
        arrput(sl_members, _m); \
    } while (0)
    iron_strbuf_appendf(sb, "/* Split collection for %s */\n", iface_mangled);
    iron_strbuf_appendf(sb, "typedef struct {\n");

    /* Phase 50: Arena tracking fields for bulk deallocation */
    iron_strbuf_appendf(sb, "    void **_tracked;\n");
    iron_strbuf_appendf(sb, "    int _tracked_count;\n");
    iron_strbuf_appendf(sb, "    int _tracked_cap;\n");

    /* Phase 48-02: Common field shared arrays (before per-type arrays) */
    if (common_fields && arrlen(common_fields) > 0) {
        iron_strbuf_appendf(sb, "    /* Common fields shared across all implementors */\n");
        for (int cfi = 0; cfi < (int)arrlen(common_fields); cfi++) {
            iron_strbuf_appendf(sb, "    %s *%s_%s;\n",
                common_fields[cfi].c_type, iface_lower,
                emit_c_user_identifier(common_fields[cfi].name, ctx->arena));
            SL_MEMBER("%s_%s|%s_common_cap", iface_lower,
                      emit_c_user_identifier(common_fields[cfi].name, ctx->arena), iface_lower);
        }
        iron_strbuf_appendf(sb, "    int64_t %s_common_count;\n", iface_lower);
        iron_strbuf_appendf(sb, "    int64_t %s_common_cap;\n", iface_lower);
    }

    /* Per-type sub-arrays */
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive) continue;
        const char *im = emit_mangle_name(impl2->type_name, ctx->arena);
        const char *lower_name = lower_impl_name(ctx, impl2->type_name);

        /* A forward declaration has already made the choice and warned. */
        IronLayoutKind lk = split_layout_kind(ctx, iface_mangled, entry, impl2,
                                               hint, !declared);

        if (lk == IRON_LAYOUT_SOA && impl2->decl) {
            /* SoA: emit separate per-field arrays */
            {
                char soa_key_tmp[768];
                snprintf(soa_key_tmp, sizeof(soa_key_tmp), "%s:%s",
                    iface_mangled, impl2->type_name);
                /* Arena-allocate key so it survives block scope */
                const char *soa_key_str = iron_arena_strdup(ctx->arena,
                    soa_key_tmp, strlen(soa_key_tmp));
                if (!soa_key_str) iron_oom_abort("emit_split.c:emit_split_collection_for_iface soa_key");
                shput(ctx->soa_types, soa_key_str, true);
            }
            iron_strbuf_appendf(sb, "    /* SoA layout for %s */\n",
                impl2->type_name);
            Iron_ObjectDecl *od = impl2->decl;
            for (int fi = 0; fi < od->field_count; fi++) {
                Iron_Field *f = (Iron_Field *)od->fields[fi];
                /* Check if this field is used (dead field elimination) */
                bool any_used = iron_layout_is_field_used(&ctx->layout,
                    impl2->type_name, f->name);
                /* Skip common fields if they exist (stored in shared arrays) */
                bool is_common = false;
                if (common_fields) {
                    for (int cfi = 0; cfi < (int)arrlen(common_fields); cfi++) {
                        if (strcmp(common_fields[cfi].name, f->name) == 0 &&
                            common_fields[cfi].position == fi) {
                            is_common = true;
                            break;
                        }
                    }
                }
                if (!any_used) continue;
                if (is_common) continue;
                /* Emit field-specific array */
                const char *c_type = "int64_t";
                if (f->type_ann) {
                    Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)f->type_ann;
                    if (!ta->is_func && !ta->is_nullable && !ta->is_array) {
                        c_type = emit_annotation_to_c(ta->name, ctx);
                    }
                }
                /* Phase 50: Value range compression for SoA field arrays */
                const char *narrowed_soa = iron_vr_get_narrowed_type(
                    &ctx->value_range, impl2->type_name, f->name);
                if (narrowed_soa) c_type = narrowed_soa;
                iron_strbuf_appendf(sb, "    %s *%s_%s;\n",
                    c_type, lower_name, emit_c_user_identifier(f->name, ctx->arena));
                SL_MEMBER("%s_%s|%s_cap", lower_name,
                          emit_c_user_identifier(f->name, ctx->arena), lower_name);
            }
            iron_strbuf_appendf(sb, "    int64_t %s_count;\n", lower_name);
            iron_strbuf_appendf(sb, "    int64_t %s_cap;\n", lower_name);
        } else {
            /* AoS: Use reduced storage type if available, otherwise full struct */
            ptrdiff_t red_idx = emit_split_impl_is_reduced(ctx, iface_mangled, impl2->type_name) ? 0 : -1;
            if (red_idx >= 0) {
                iron_strbuf_appendf(sb, "    %s_Stor *%s_items;\n", im, lower_name);
            } else {
                iron_strbuf_appendf(sb, "    %s *%s_items;\n", im, lower_name);
            }
            SL_MEMBER("%s_items|%s_cap", lower_name, lower_name);
            iron_strbuf_appendf(sb, "    int64_t %s_count;\n", lower_name);
            iron_strbuf_appendf(sb, "    int64_t %s_cap;\n", lower_name);
        }
    }
    /* The order index. When every list literal of the interface is
     * `[I, unordered]` it is kept only if some emitted code uses it
     * (emit_split.h): the member, and each use of it below, is then under
     * `#if IRON_SPLIT_ORDER_<iface>`. A row lent by position reads it. */
    bool order_optional = !split_layout_is_declared(entry) &&
                          emit_split_order_optional(ctx, iface_mangled);
    if (shgeti(ctx->iface_elem_lent, iface_mangled) >= 0)
        emit_split_note_order_use(ctx, iface_mangled);
    /* Every buffer the list can have, for the size of its registry: the
     * order index is the last one. */
    char sl_slots[320];
    if (order_optional)
        snprintf(sl_slots, sizeof(sl_slots), "(%d + IRON_SPLIT_ORDER_%s)",
                 (int)arrlen(sl_members), iface_mangled);
    else
        snprintf(sl_slots, sizeof(sl_slots), "%d", (int)arrlen(sl_members) + 1);
    order_if(sb, iface_mangled, order_optional);
    iron_strbuf_appendf(sb, "    struct { uint8_t tag; int64_t idx; } *_order;\n");
    SL_MEMBER("_order|_order_cap");
    iron_strbuf_appendf(sb, "    int64_t _order_count;\n");
    iron_strbuf_appendf(sb, "    int64_t _order_cap;\n");
    order_endif(sb, order_optional);
    iron_strbuf_appendf(sb, "    uint16_t storage_align;\n    int64_t _total_count;\n");
    iron_strbuf_appendf(sb, "} Iron_SplitList_%s;\n\n", iface_mangled);
    iron_strbuf_free(&scratch);
    sb = &ctx->struct_bodies;
    if (!declared) {
        char *key = iron_arena_strdup(ctx->arena, iface_mangled, strlen(iface_mangled));
        if (!key) iron_oom_abort("emit_split.c:emit_split_collection_for_iface declared");
        shput(ctx->emitted_split_structs, key, true);
    }
    if (struct_only) {
        /* The holder's glue (a list or table of these lists, an enum
         * payload) clones and frees it before the union. */
        iron_strbuf_appendf(sb,
            "static inline Iron_SplitList_%s Iron_SplitList_%s_clone(const Iron_SplitList_%s *src);\n"
            "static inline void Iron_SplitList_%s_free(Iron_SplitList_%s *_sl);\n\n",
            iface_mangled, iface_mangled, iface_mangled, iface_mangled, iface_mangled);
        arrfree(sl_members);
        return;
    }

    /* Where an element of a list of this interface can be given another
     * implementor (`xs[i] = v`: the edit helpers exist and every
     * implementor is stored as whole objects), a list takes a first buffer
     * for every implementor when it takes its first buffer at all. A
     * reader of a pinned list holds a list value taken earlier, and the
     * pin exists once the list has a buffer: with this, no array the
     * reader's value lacks can appear later, and an assignment that moves
     * an element to another implementor either fits in an array the
     * reader has too or grows one and stops at the pin (#2236). A list
     * that is never pushed to costs nothing, and an interface whose
     * elements are never assigned keeps one buffer per implementor in
     * use. An interface whose lists cross a library boundary does this on
     * both sides, whatever each side does with the elements: the side
     * that makes a list does not see the other side's assignment. */
    bool first_all = split_elements_assigned(ctx, iface_mangled, entry);
    for (int j = 0; first_all && j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive) continue;
        char soa_key[768];
        snprintf(soa_key, sizeof(soa_key), "%s:%s", iface_mangled, impl2->type_name);
        if (shgeti(ctx->soa_types, soa_key) >= 0) first_all = false;
    }
    if (first_all) {
        iron_strbuf_appendf(sb,
            "static inline void Iron_SplitList_%s__first(Iron_SplitList_%s *_sl) {\n",
            iface_mangled, iface_mangled);
        for (int j = 0; j < entry->impl_count; j++) {
            Iron_IfaceImpl *impl2 = &entry->impls[j];
            if (!impl2->is_alive) continue;
            const char *im = emit_mangle_name(impl2->type_name, ctx->arena);
            const char *lower_name = lower_impl_name(ctx, impl2->type_name);
            bool reduced = emit_split_impl_is_reduced(ctx, iface_mangled, impl2->type_name);
            iron_strbuf_appendf(sb,
                "    _sl->%s_cap = 8;\n"
                "    _sl->%s_items = (%s%s *)_iron_sl_grow(_sl, %s, 0, _sl->%s_items, "
                "(size_t)8 * sizeof(%s%s));\n",
                lower_name, lower_name, im, reduced ? "_Stor" : "", sl_slots, lower_name,
                im, reduced ? "_Stor" : "");
        }
        iron_strbuf_appendf(sb, "}\n\n");
    }

    /* Push functions per type */
    bool assigned = ctx->iface_elem_assigned &&
                    shgeti(ctx->iface_elem_assigned, iface_mangled) >= 0;
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive) continue;
        const char *im = emit_mangle_name(impl2->type_name, ctx->arena);
        const char *impl_c = emit_c_user_identifier(impl2->type_name, ctx->arena);
        const char *lower_name = lower_impl_name(ctx, impl2->type_name);

        /* Phase 48-02: Check if this type uses SoA layout */
        char soa_key[768];
        snprintf(soa_key, sizeof(soa_key), "%s:%s",
            iface_mangled, impl2->type_name);
        bool type_is_soa = (shgeti(ctx->soa_types, soa_key) >= 0);

        ptrdiff_t red_idx = emit_split_impl_is_reduced(ctx, iface_mangled, impl2->type_name) ? 0 : -1;

        /* Push function always accepts FULL struct (caller pushes concrete object).
         * Where elements can be assigned, the part that puts the value in
         * the slot after the last of its implementor's array is a function
         * of its own, which `set` uses too: the element it gives another
         * implementor keeps its entry in the order (#2270). */
        iron_strbuf_appendf(sb,
            "static inline void Iron_SplitList_%s_%s_%s("
            "Iron_SplitList_%s *_sl, %s _val) {\n",
            iface_mangled, assigned ? "_put" : "push", impl_c,
            iface_mangled, im);

        if (type_is_soa && impl2->decl) {
            /* Phase 48-02: SoA push -- grow and copy each field array */
            Iron_ObjectDecl *od = impl2->decl;

            /* Capacity growth (shared across all field arrays) */
            iron_strbuf_appendf(sb,
                "    if (_sl->%s_count >= _sl->%s_cap) {\n"
                "        int64_t _old_cap = _sl->%s_cap; _sl->%s_cap = _old_cap ? (int64_t)(_sl->%s_cap * 1.5) : 8;\n",
                lower_name, lower_name,
                lower_name, lower_name, lower_name);
            /* Realloc each used non-common field array */
            for (int fi = 0; fi < od->field_count; fi++) {
                Iron_Field *f = (Iron_Field *)od->fields[fi];
                bool any_used = iron_layout_is_field_used(&ctx->layout,
                    impl2->type_name, f->name);
                bool is_common = false;
                if (common_fields) {
                    for (int cfi = 0; cfi < (int)arrlen(common_fields); cfi++) {
                        if (strcmp(common_fields[cfi].name, f->name) == 0 &&
                            common_fields[cfi].position == fi) {
                            is_common = true;
                            break;
                        }
                    }
                }
                if (!any_used || is_common) continue;
                const char *c_type = "int64_t";
                if (f->type_ann) {
                    Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)f->type_ann;
                    if (!ta->is_func && !ta->is_nullable && !ta->is_array) {
                        c_type = emit_annotation_to_c(ta->name, ctx);
                    }
                }
                /* Phase 50: Use narrowed type for realloc sizeof */
                const char *narrowed_r = iron_vr_get_narrowed_type(
                    &ctx->value_range, impl2->type_name, f->name);
                if (narrowed_r) c_type = narrowed_r;
                iron_strbuf_appendf(sb,
                    "        _sl->%s_%s = (%s *)_iron_sl_grow("
                    "_sl, %s, _old_cap, "
                    "_sl->%s_%s, (size_t)_sl->%s_cap * sizeof(%s));\n",
                    lower_name, emit_c_user_identifier(f->name, ctx->arena), c_type, sl_slots,
                    lower_name, emit_c_user_identifier(f->name, ctx->arena),
                    lower_name, c_type);
            }
            iron_strbuf_appendf(sb, "    }\n");

            /* Copy each field to its own array */
            for (int fi = 0; fi < od->field_count; fi++) {
                Iron_Field *f = (Iron_Field *)od->fields[fi];
                bool any_used = iron_layout_is_field_used(&ctx->layout,
                    impl2->type_name, f->name);
                bool is_common = false;
                if (common_fields) {
                    for (int cfi = 0; cfi < (int)arrlen(common_fields); cfi++) {
                        if (strcmp(common_fields[cfi].name, f->name) == 0 &&
                            common_fields[cfi].position == fi) {
                            is_common = true;
                            break;
                        }
                    }
                }
                if (!any_used) continue;
                if (is_common) {
                    /* Common fields pushed to shared array instead */
                    iron_strbuf_appendf(sb,
                        "    /* common field %s -> shared array */\n",
                        f->name);
                    continue;
                }
                /* Phase 50: Narrowing cast for SoA field copy */
                const char *narrowed_sf = iron_vr_get_narrowed_type(
                    &ctx->value_range, impl2->type_name, f->name);
                if (narrowed_sf) {
                    iron_strbuf_appendf(sb,
                        "    _sl->%s_%s[_sl->%s_count] = (%s)_val.%s;\n",
                        lower_name, emit_c_user_identifier(f->name, ctx->arena),
                        lower_name, narrowed_sf,
                        emit_c_user_identifier(f->name, ctx->arena));
                } else {
                    iron_strbuf_appendf(sb,
                        "    _sl->%s_%s[_sl->%s_count] = _val.%s;\n",
                        lower_name, emit_c_user_identifier(f->name, ctx->arena),
                        lower_name, emit_c_user_identifier(f->name, ctx->arena));
                }
            }

            /* Push common fields to shared arrays */
            if (common_fields && arrlen(common_fields) > 0) {
                iron_strbuf_appendf(sb,
                    "    if (_sl->%s_common_count >= _sl->%s_common_cap) {\n"
                    "        int64_t _old_cap = _sl->%s_common_cap; _sl->%s_common_cap = _old_cap ? (int64_t)(_sl->%s_common_cap * 1.5) : 8;\n",
                    iface_lower, iface_lower,
                    iface_lower, iface_lower, iface_lower);
                for (int cfi = 0; cfi < (int)arrlen(common_fields); cfi++) {
                    iron_strbuf_appendf(sb,
                        "        _sl->%s_%s = (%s *)_iron_sl_grow("
                        "_sl, %s, _old_cap, "
                        "_sl->%s_%s, (size_t)_sl->%s_common_cap * sizeof(%s));\n",
                        iface_lower,
                        emit_c_user_identifier(common_fields[cfi].name, ctx->arena),
                        common_fields[cfi].c_type, sl_slots,
                        iface_lower, emit_c_user_identifier(common_fields[cfi].name, ctx->arena),
                        iface_lower, common_fields[cfi].c_type);
                }
                iron_strbuf_appendf(sb, "    }\n");
                for (int cfi = 0; cfi < (int)arrlen(common_fields); cfi++) {
                    iron_strbuf_appendf(sb,
                        "    _sl->%s_%s[_sl->%s_common_count] = _val.%s;\n",
                        iface_lower, emit_c_user_identifier(common_fields[cfi].name, ctx->arena),
                        iface_lower, emit_c_user_identifier(common_fields[cfi].name, ctx->arena));
                }
                iron_strbuf_appendf(sb,
                    "    _sl->%s_common_count++;\n", iface_lower);
            }
        } else {
            /* AoS push (original + reduced storage support) */
            /* Build storage type name */
            char stor_type_buf[512];
            const char *stor_type;
            if (red_idx >= 0) {
                snprintf(stor_type_buf, sizeof(stor_type_buf), "%s_Stor", im);
                stor_type = stor_type_buf;
            } else {
                stor_type = im;
            }
            /* Grow type-specific sub-array */
            iron_strbuf_appendf(sb,
                "    if (_sl->%s_count >= _sl->%s_cap) {\n", lower_name, lower_name);
            /* The first buffer of the list brings one for every
             * implementor (__first above). */
            if (first_all)
                iron_strbuf_appendf(sb,
                    "        if (!_sl->_tracked) Iron_SplitList_%s__first(_sl); else {\n",
                    iface_mangled);
            iron_strbuf_appendf(sb,
                "        int64_t _old_cap = _sl->%s_cap; _sl->%s_cap = _old_cap ? (int64_t)(_sl->%s_cap * 1.5) : 8;\n"
                "        _sl->%s_items = (%s *)_iron_sl_grow("
                "_sl, %s, _old_cap, "
                "_sl->%s_items, (size_t)_sl->%s_cap * sizeof(%s));\n"
                "%s"
                "    }\n",
                lower_name, lower_name, lower_name,
                lower_name, stor_type, sl_slots,
                lower_name, lower_name, stor_type,
                first_all ? "        }\n" : "");

            /* Phase 48: For reduced storage, copy only used fields */
            if (red_idx >= 0 && impl2->decl) {
                Iron_ObjectDecl *od = impl2->decl;
                for (int fi = 0; fi < od->field_count; fi++) {
                    Iron_Field *f = (Iron_Field *)od->fields[fi];
                    bool any_used = iron_layout_is_field_used(&ctx->layout,
                        impl2->type_name, f->name);
                    if (!any_used) continue;
                    /* Phase 50: Narrowing cast for AoS reduced field copy */
                    const char *narrowed_af = iron_vr_get_narrowed_type(
                        &ctx->value_range, impl2->type_name, f->name);
                    if (narrowed_af) {
                        iron_strbuf_appendf(sb,
                            "    _sl->%s_items[_sl->%s_count].%s = (%s)_val.%s;\n",
                            lower_name, lower_name,
                            emit_c_user_identifier(f->name, ctx->arena), narrowed_af,
                            emit_c_user_identifier(f->name, ctx->arena));
                    } else {
                        iron_strbuf_appendf(sb,
                            "    _sl->%s_items[_sl->%s_count].%s = _val.%s;\n",
                            lower_name, lower_name,
                            emit_c_user_identifier(f->name, ctx->arena),
                            emit_c_user_identifier(f->name, ctx->arena));
                    }
                }
            } else {
                /* Store full element */
                iron_strbuf_appendf(sb,
                    "    _sl->%s_items[_sl->%s_count] = _val;\n",
                    lower_name, lower_name);
            }
        }

        if (assigned)
            iron_strbuf_appendf(sb,
                "}\n\n"
                "static inline void Iron_SplitList_%s_push_%s("
                "Iron_SplitList_%s *_sl, %s _val) {\n"
                "    Iron_SplitList_%s__put_%s(_sl, _val);\n",
                iface_mangled, impl_c, iface_mangled, im, iface_mangled, impl_c);

        /* Grow order index */
        order_if(sb, iface_mangled, order_optional);
        iron_strbuf_appendf(sb,
            "    if (_sl->_order_count >= _sl->_order_cap) {\n"
            "        int64_t _old_cap = _sl->_order_cap; _sl->_order_cap = _old_cap ? (int64_t)(_sl->_order_cap * 1.5) : 8;\n"
            "        _sl->_order = _iron_sl_grow("
            "_sl, %s, _old_cap, "
            "_sl->_order, (size_t)_sl->_order_cap * sizeof(*_sl->_order));\n"
            "    }\n"
            "    _sl->_order[_sl->_order_count].tag = %d;\n"
            "    _sl->_order[_sl->_order_count].idx = _sl->%s_count;\n"
            "    _sl->_order_count++;\n",
            sl_slots, impl2->tag, lower_name);
        order_endif(sb, order_optional);
        /* Increment counts */
        iron_strbuf_appendf(sb,
            "    _sl->%s_count++;\n"
            "    _sl->_total_count++;\n"
            "}\n\n",
            lower_name);
    }
    emit_split_edit_helpers(ctx, sb, iface_mangled, entry, order_optional);
    if (shgeti(ctx->iface_elem_lent, iface_mangled) >= 0) {
        iron_strbuf_appendf(sb, "static inline %s %s_project_row(IronIfaceRow *row) { "
            "Iron_SplitList_%s *list = row->list; int64_t i = iron_bounds_idx(row->index, list->_order_count, IRON_SITE); "
            "switch (list->_order[i].tag) {\n", iface_mangled, iface_mangled, iface_mangled);
        for (int j = 0; j < entry->impl_count; j++) {
            Iron_IfaceImpl *impl = &entry->impls[j];
            if (!impl->is_alive) continue;
            iron_strbuf_appendf(sb, "case %d: return (%s){ .tag = IRON_IFACE_REF | %d, "
                ".data._iron_source = &list->%s_items[list->_order[i].idx] };\n",
                impl->tag, iface_mangled, impl->tag, lower_impl_name(ctx, impl->type_name));
        }
        iron_strbuf_appendf(sb, "default: __builtin_trap(); } }\n"
            "static inline void %s_assign_row(IronIfaceRow *row, %s value) { "
            "IRON_RECV_ROW_CHECK(%s_project_row(row).data._iron_source, 1); "
            "Iron_SplitList_%s_set(row->list, row->index, value); }\n",
            iface_mangled, iface_mangled, iface_mangled, iface_mangled);
        /* The address a view of a type match arm is held by (#2019): the
         * value itself, or for an element lent by position its entry in
         * the order of its list (Iron_SplitList_<I>_set parks by it). */
        iron_strbuf_appendf(sb, "static inline const void *%s_view_place(%s *p) { "
            "if (p->tag != IRON_IFACE_ROW) return p; IronIfaceRow *row = p->data._iron_source; "
            "Iron_SplitList_%s *list = row->list; "
            "return &list->_order[iron_bounds_idx(row->index, list->_order_count, IRON_SITE)]; }\n",
            iface_mangled, iface_mangled, iface_mangled);
        iron_strbuf_appendf(sb, "static inline const void *%s_pin_place(%s *p) { "
            "return p->tag == IRON_IFACE_ROW ? %s_project_row(p->data._iron_source).data._iron_source : p; }\n",
            iface_mangled, iface_mangled, iface_mangled);
        /* The same for a receiver pin, which is of the kind of a row for
         * an element lent by position (iron_recv_pin_at, #2316). */
        iron_strbuf_appendf(sb, "static inline const void *%s_pin_row(%s *p, int *row) { "
            "*row = p->tag == IRON_IFACE_ROW; return %s_pin_place(p); }\n",
            iface_mangled, iface_mangled, iface_mangled);
    }
    /* take(): the list moves out and the source is left empty (#174). */
    iron_strbuf_appendf(sb,
        "static inline Iron_SplitList_%s Iron_SplitList_%s_take(Iron_SplitList_%s *_sl) {\n"
        "    Iron_SplitList_%s out = *_sl;\n"
        "    iron_mem_set(_sl, 0, sizeof(*_sl)); _sl->storage_align = out.storage_align;\n"
        "    return out;\n"
        "}\n\n",
        iface_mangled, iface_mangled, iface_mangled, iface_mangled);
    /* copy(): every array is duplicated into the copy's own tracked
     * allocations, then elements with copy glue are fixed up (such
     * implementors are always stored as whole objects, see
     * split_layout_kind). */
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive || !impl2->decl || !od_needs_copy_fixup(ctx, impl2->decl)) continue;
        const char *im = emit_mangle_name(impl2->type_name, ctx->arena);
        emit_ensure_copy_fixup(ctx, im, impl2->decl);
        iron_strbuf_appendf(sb, "static void %s_copied(%s *self);\n", im, im);
    }
    iron_strbuf_appendf(sb,
        "static inline Iron_SplitList_%s Iron_SplitList_%s_copy_buffers(const Iron_SplitList_%s *_src, uint16_t align) {\n"
        "    Iron_SplitList_%s dst = *_src; dst.storage_align = align;\n"
        "    dst._tracked = NULL; dst._tracked_count = 0; dst._tracked_cap = 0;\n",
        iface_mangled, iface_mangled, iface_mangled, iface_mangled);
    for (int mi = 0; mi < (int)arrlen(sl_members); mi++) {
        /* Allocated at the source's capacity; only `count` elements are
         * initialised and copied (every cap field has a matching count). */
        char cnt[512];
        snprintf(cnt, sizeof(cnt), "%s", sl_members[mi].cap);
        size_t cl = strlen(cnt);
        if (cl >= 4 && strcmp(cnt + cl - 4, "_cap") == 0)
            snprintf(cnt + cl - 4, sizeof(cnt) - (cl - 4), "_count");
        bool is_order = order_optional && strcmp(sl_members[mi].arr, "_order") == 0;
        order_if(sb, iface_mangled, is_order);
        iron_strbuf_appendf(sb,
            "    if (_src->%s) {\n"
            "        size_t _cap = (size_t)_src->%s * sizeof(*_src->%s);\n"
            "        size_t _n = (size_t)_src->%s * sizeof(*_src->%s);\n"
            "        dst.%s = _iron_sl_realloc_tracked(&dst._tracked, &dst._tracked_count, "
            "&dst._tracked_cap, %s, dst.storage_align, 0, NULL, _cap ? _cap : 1);\n"
            "        if (!dst.%s) iron_oom_abort(\"split list copy\");\n"
            "        if (_n) iron_mem_copy(dst.%s, _src->%s, _n);\n"
            "    }\n",
            sl_members[mi].arr, sl_members[mi].cap, sl_members[mi].arr,
            cnt, sl_members[mi].arr,
            sl_members[mi].arr, sl_slots, sl_members[mi].arr, sl_members[mi].arr, sl_members[mi].arr);
        order_endif(sb, is_order);
    }
    iron_strbuf_appendf(sb, "    return dst;\n}\n");
    /* The value being copied may be one a function was given, the variable
     * of a loop or a receiver: it shares the arrays and the order index
     * with the list it was taken from and has counts of its own. An
     * element of that list given another implementor (set, allowed while
     * the list is pinned) leaves one array for another, which the shared
     * order index shows and those counts do not (#2970). So where elements
     * can be assigned the order index, never a count, says what is copied.
     * _settle checks that the entries the value reaches are exactly the
     * first `count` slots of each array, which is what _copy_buffers has
     * copied; otherwise it takes each element from the slot its entry
     * names and packs the copy. A push within the capacity before the
     * assignment leaves the reached slots with gaps, so correct counts
     * alone would not do. */
    if (first_all) {
        order_if(sb, iface_mangled, order_optional);
        iron_strbuf_appendf(sb,
            "static inline void Iron_SplitList_%s_settle(Iron_SplitList_%s *dst, const Iron_SplitList_%s *src) {\n"
            "    bool _same = true;\n",
            iface_mangled, iface_mangled, iface_mangled);
        for (int pass = 0; pass < 2; pass++) {
            for (int j = 0; j < entry->impl_count; j++)
                if (entry->impls[j].is_alive)
                    iron_strbuf_appendf(sb, pass ? "    _n%d = 0;\n" : "    int64_t _n%d = 0;\n",
                                        entry->impls[j].tag);
            iron_strbuf_appendf(sb,
                "    for (int64_t _k = 0; _k < dst->_order_count; _k++) {\n"
                "        int64_t _s = dst->_order[_k].idx;\n"
                "        switch (dst->_order[_k].tag) {\n");
            for (int j = 0; j < entry->impl_count; j++) {
                Iron_IfaceImpl *impl2 = &entry->impls[j];
                if (!impl2->is_alive) continue;
                const char *ln = lower_impl_name(ctx, impl2->type_name);
                if (pass == 0)
                    iron_strbuf_appendf(sb,
                        "        case %d: _n%d++; if (_s >= src->%s_count) _same = false; break;\n",
                        impl2->tag, impl2->tag, ln);
                else
                    iron_strbuf_appendf(sb,
                        "        case %d: dst->%s_items[_n%d] = src->%s_items[_s]; dst->_order[_k].idx = _n%d++; break;\n",
                        impl2->tag, ln, impl2->tag, ln, impl2->tag);
            }
            iron_strbuf_appendf(sb, "        default: break;\n        }\n    }\n");
            if (pass == 0) {
                iron_strbuf_appendf(sb, "    if (_same");
                for (int j = 0; j < entry->impl_count; j++)
                    if (entry->impls[j].is_alive)
                        iron_strbuf_appendf(sb, " && _n%d == src->%s_count", entry->impls[j].tag,
                                            lower_impl_name(ctx, entry->impls[j].type_name));
                iron_strbuf_appendf(sb, ") return;\n");
            }
        }
        for (int j = 0; j < entry->impl_count; j++)
            if (entry->impls[j].is_alive)
                iron_strbuf_appendf(sb, "    dst->%s_count = _n%d;\n",
                                    lower_impl_name(ctx, entry->impls[j].type_name), entry->impls[j].tag);
        iron_strbuf_appendf(sb, "}\n");
        /* Whether slot _s of implementor _tag is still an element of the
         * list: the entry at _k names it, or another one does (reverse) and
         * the implementor has not lost elements since the copy began. */
        iron_strbuf_appendf(sb,
            "static inline bool Iron_SplitList_%s_keeps(const Iron_SplitList_%s *src, uint8_t _tag, int64_t _s, int64_t _k, int64_t _want) {\n"
            "    if (_k < src->_order_count && src->_order[_k].tag == _tag && src->_order[_k].idx == _s) return true;\n"
            "    bool _found = false; int64_t _n = 0;\n"
            "    for (int64_t _i = 0; _i < src->_order_count; _i++)\n"
            "        if (src->_order[_i].tag == _tag) { _n++; if (src->_order[_i].idx == _s) _found = true; }\n"
            "    return _found && _n >= _want;\n}\n",
            iface_mangled, iface_mangled);
        order_endif(sb, order_optional);
    }
    iron_strbuf_appendf(sb,
        "static inline void Iron_SplitList_%s_realign(Iron_SplitList_%s *sl, uint16_t align) {\n"
        "    if (!align || sl->storage_align == align) return;\n"
        "    IRON_LIST_PIN_CHECK(sl->_tracked);\n"
        "    Iron_SplitList_%s moved = Iron_SplitList_%s_copy_buffers(sl, align);\n"
        "    _iron_sl_free_all(sl->_tracked, sl->_tracked_count, sl->storage_align);\n"
        "    *sl = moved;\n}\n"
        "static inline Iron_SplitList_%s Iron_SplitList_%s_clone(const Iron_SplitList_%s *src) {\n"
        "    Iron_SplitList_%s dst = Iron_SplitList_%s_copy_buffers(src, src->storage_align);\n",
        iface_mangled, iface_mangled, iface_mangled, iface_mangled, iface_mangled,
        iface_mangled, iface_mangled, iface_mangled, iface_mangled);
    /* Copy glue that may run code of the program (a `copy` block of an
     * implementor, or of a value one holds) reaches the list being copied
     * under its own name (#2009). The arrays are pinned for the walk, and
     * each element is read again where the list keeps it right before its
     * glue runs: the bytes copied above would name what an element the
     * block replaced has released. A list that lost elements under the
     * walk stops the program. */
    bool clone_runs = false;
    for (int j = 0; j < entry->impl_count && !clone_runs; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive || !impl2->decl || !od_needs_copy_fixup(ctx, impl2->decl)) continue;
        Iron_Type it; memset(&it, 0, sizeof it);
        it.kind = IRON_TYPE_OBJECT; it.object.decl = impl2->decl;
        clone_runs = iron_lir_copy_runs_code(ctx->module, &it);
    }
    if (clone_runs)
        iron_strbuf_appendf(sb, "    const void *_from = src->_tracked;\n    iron_list_iter_pin(_from);\n");
    if (first_all) {
        order_if(sb, iface_mangled, order_optional);
        if (!clone_runs)
            iron_strbuf_appendf(sb, "    Iron_SplitList_%s_settle(&dst, src);\n", iface_mangled);
        else
            split_clone_walk(ctx, sb, iface_mangled, entry);
        if (order_optional) iron_strbuf_appendf(sb, clone_runs ? "#else\n" : "#endif\n");
    }
    /* By count: the elements of the interface are never assigned, or the
     * copy was settled above, or the program does not use the order index
     * and so cannot assign one. */
    bool by_count = !first_all || !clone_runs || order_optional;
    for (int j = 0; by_count && j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive || !impl2->decl || !od_needs_copy_fixup(ctx, impl2->decl)) continue;
        const char *im = emit_mangle_name(impl2->type_name, ctx->arena);
        const char *lower_name = lower_impl_name(ctx, impl2->type_name);
        if (clone_runs)
            iron_strbuf_appendf(sb,
                "    for (int64_t _i = 0; _i < dst.%s_count; _i++) {\n"
                "        if (_i >= src->%s_count) iron_list_pinned_panic(_from);\n"
                "        dst.%s_items[_i] = src->%s_items[_i];\n"
                "        %s_copied(&dst.%s_items[_i]);\n"
                "    }\n",
                lower_name, lower_name, lower_name, lower_name, im, lower_name);
        else
            iron_strbuf_appendf(sb,
                "    for (int64_t _i = 0; _i < dst.%s_count; _i++) %s_copied(&dst.%s_items[_i]);\n",
                lower_name, im, lower_name);
    }
    if (first_all && clone_runs) order_endif(sb, order_optional);
    if (clone_runs) iron_strbuf_appendf(sb, "    iron_list_iter_unpin(_from);\n");
    iron_strbuf_appendf(sb, "    return dst;\n}\n\n");
    arrfree(sl_members);
#undef SL_MEMBER

    /* Drop glue of implementors the free function calls: synthesised into
     * lifted_funcs (rendered later), so declare it first. */
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl2 = &entry->impls[j];
        if (!impl2->is_alive || !impl2->decl || !od_needs_drop(ctx, impl2->decl)) continue;
        const char *im = emit_mangle_name(impl2->type_name, ctx->arena);
        emit_ensure_drop(ctx, im, impl2->decl);
        iron_strbuf_appendf(sb, "static void %s_drop(%s *self);\n", im, im);
    }
    /* Free function -- Phase 50: single bulk free via tracked pointer registry */
    iron_strbuf_appendf(sb,
        "static inline void Iron_SplitList_%s_free("
        "Iron_SplitList_%s *_sl) {\n"
        "    IRON_LIST_PIN_CHECK(_sl->_tracked);\n",
        iface_mangled, iface_mangled);
    split_elements_end(ctx, sb, entry);
    /* Each element is dropped before the arrays go (#180), and out of the
     * list's reach (#2009): the list is left as take() leaves it. */
    bool free_walk = false;
    for (int j = 0; j < entry->impl_count && !free_walk; j++)
        free_walk = entry->impls[j].is_alive && entry->impls[j].decl &&
                    od_needs_drop(ctx, entry->impls[j].decl);
    if (!free_walk) {
        iron_strbuf_appendf(sb,
            "    _iron_sl_free_all(_sl->_tracked, _sl->_tracked_count, _sl->storage_align);\n}\n\n");
    } else {
        iron_strbuf_appendf(sb,
            "    Iron_SplitList_%s _walk = *_sl;\n"
            "    iron_mem_set(_sl, 0, sizeof(*_sl)); _sl->storage_align = _walk.storage_align;\n",
            iface_mangled);
        for (int j = 0; j < entry->impl_count; j++) {
            Iron_IfaceImpl *impl2 = &entry->impls[j];
            if (!impl2->is_alive || !impl2->decl || !od_needs_drop(ctx, impl2->decl)) continue;
            const char *im = emit_mangle_name(impl2->type_name, ctx->arena);
            const char *lower_name = lower_impl_name(ctx, impl2->type_name);
            iron_strbuf_appendf(sb,
                "    for (int64_t _i = 0; _i < _walk.%s_count; _i++) %s_drop(&_walk.%s_items[_i]);\n",
                lower_name, im, lower_name);
        }
        iron_strbuf_appendf(sb,
            "    _iron_sl_free_all(_walk._tracked, _walk._tracked_count, _walk.storage_align);\n"
            "    if (_sl->_tracked) iron_glue_changed_panic();\n}\n\n");
    }
    /* free() of the language: the variable is left an empty list, which its
     * scope frees again (#2345). The glue above ends a list for good and
     * does not clear one whose elements have no drop glue. */
    iron_strbuf_appendf(sb,
        "static inline void Iron_SplitList_%s_free_empty(Iron_SplitList_%s *_sl) {\n"
        "    uint16_t _align = _sl->storage_align;\n"
        "    Iron_SplitList_%s_free(_sl);\n"
        "    iron_mem_set(_sl, 0, sizeof(*_sl)); _sl->storage_align = _align;\n}\n\n",
        iface_mangled, iface_mangled, iface_mangled);
}
