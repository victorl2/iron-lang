/* emit_c.c — IR-to-C emission backend for the Iron compiler.
 *
 * Implements iron_lir_emit_c():
 *   1. Include directives
 *   3. Forward declarations (typedef struct Iron_Foo Iron_Foo;)
 *   4. Struct bodies (topologically sorted) + interface vtables
 *   5. Enum definitions
 *   6. Global constants (none in IR path — handled during lowering)
 *   7. Function prototypes
 *   8. Lifted function bodies (lambda_, spawn_, parallel_)
 *   9. Function implementations
 *  10. main() wrapper
 */

#include "lir/emit_c.h"
#include "lir/emit_helpers.h"
#include "lir/shared_change.h"
#include "lir/emit_structs.h"
#include "lir/emit_split.h"
#include "lir/emit_fusion.h"
#include "lir/lir.h"
#include "lir/lir_optimize.h"
#include "hir/stdlib_origin.h"
#include "lir/layout_analysis.h"
#include "lir/value_range.h"
#include "util/strbuf.h"
#include "util/arena.h"
#include "parser/ast.h"
#include "analyzer/types.h"
#include "analyzer/iface_collect.h"
#include "analyzer/list_ownership.h"
#include "diagnostics/diagnostics.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include <stdbool.h>

/* Slots backed by a caller's or closure's storage, named for the debugger
 * through a typed `_ref_<name>` pointer. */
static EmitValueName *g_debug_ref_names;
static bool debug_c_ident(const char *n);
#include <assert.h>
#include <math.h>

/* ── Stack-array tracking helpers ────────────────────────────────────────── */

/* Check if a ValueId is known to be a stack-represented array.
 * Returns the original ARRAY_LIT ValueId, or 0 if not a stack array. */
/* An environment member is a user-chosen capture name, so it uses the same
 * collision-free spelling as every other emitted user identifier. */
/* A spawn result travels through Iron_Handle.result (a void *). Integers,
 * booleans, enums and pointers are cast through intptr_t; everything else
 * (String, objects, floats, nullables, interfaces) is boxed on the heap by
 * the wrapper and unboxed and freed by await. */
static bool spawn_result_fits_pointer(Iron_Type *t) {
    if (!t) return true;
    switch ((int)t->kind) {
    case IRON_TYPE_ENUM:
        /* only a plain C enum: one with payload variants is a struct */
        if (t->enu.decl) {
            for (int i = 0; i < t->enu.decl->variant_count; i++) {
                Iron_EnumVariant *ev = (Iron_EnumVariant *)t->enu.decl->variants[i];
                if (ev && ev->payload_count > 0) return false;
            }
        }
        return true;
    case IRON_TYPE_PTR:
        return t->ptr.is_unchecked;
    case IRON_TYPE_BOOL:
    case IRON_TYPE_RC: case IRON_TYPE_WEAK_RC:
        return true;
    default:
        return iron_type_is_integer(t);
    }
}

static void emit_spawn_publish_result(Iron_StrBuf *out, EmitCtx *ctx, Iron_Type *ret, const char *ret_c) {
    const char *drop = emit_cell_drop_fn(ctx, ret);
    if (drop && strcmp(drop, "NULL") != 0)
        iron_strbuf_appendf(out, "    _h->drop_result = %s;\n", drop);
    if (spawn_result_fits_pointer(ret)) {
        iron_strbuf_appendf(out, "    _h->result = (void *)(intptr_t)_result;\n");
        return;
    }
    iron_strbuf_appendf(out,
        "    _h->boxed_result = true;\n"
        "    %s *_box = (%s *)iron_mem_alloc_aligned(sizeof(%s), _Alignof(%s));\n"
        "    if (!_box) iron_oom_abort(\"spawn result\");\n"
        "    *_box = _result;\n"
        "    _h->result = _box;\n", ret_c, ret_c, ret_c, ret_c);
}

static void emit_iface_wrap_operand(Iron_StrBuf *sb, IronLIR_ValueId vid, IronLIR_Func *fn,
                                    EmitCtx *ctx, IronLIR_BlockId use_block_id, int depth);

static const char *cap_c_name(const char *n, EmitCtx *ctx) {
    return emit_c_user_identifier(n, ctx->arena);
}

/* The env struct `<lambda>_env_t` of a capturing closure, written once into
 * struct_bodies: a var capture is a pointer to the shared slot, a borrowed
 * nocopy capture is a pointer to its sole owning binding, and another val
 * capture is a copy of the value. */
static void emit_closure_env_typedef(EmitCtx *ctx, const char *env_type,
                                     Iron_CaptureEntry *cap_meta, int cap_count) {
    if (shgeti(ctx->mono_registry, (char *)env_type) >= 0) return;
    shput(ctx->mono_registry, (char *)env_type, true);
    /* A var capture points at its shared cell through a typedef of its
     * own, <env>_cell_<name>: the debugger formatters (src/debug) tell it
     * from a captured value that is itself a pointer and show the value. */
    for (int ci = 0; ci < cap_count; ci++) {
        if (!cap_meta[ci].is_mutable) continue;
        const char *field_type = cap_meta[ci].is_heap_handle
                                 ? "Iron_FatPtr"
                                 : cap_meta[ci].type
                                 ? emit_type_to_c(cap_meta[ci].type, ctx)
                                 : "void*";
        iron_strbuf_appendf(&ctx->struct_bodies, "typedef %s %s_cell_%s;\n",
                            field_type, env_type, cap_c_name(cap_meta[ci].name, ctx));
        if (iron_lir_emit_debug_build()) {
            iron_strbuf_appendf(&ctx->struct_bodies,
                "#ifdef _WIN32\nstruct iron_dbg_cell_%s_%s { char marker; };\n"
                "__attribute__((used)) static const struct iron_dbg_cell_%s_%s "
                "iron_dbg_cell_%s_%s = {0};\n#endif\n",
                env_type, cap_c_name(cap_meta[ci].name, ctx), env_type,
                cap_c_name(cap_meta[ci].name, ctx), env_type, cap_c_name(cap_meta[ci].name, ctx));
        }
    }
    iron_strbuf_appendf(&ctx->struct_bodies, "typedef struct {\n");
    for (int ci = 0; ci < cap_count; ci++) {
        const char *field_type = cap_meta[ci].is_heap_handle
                                 ? "Iron_FatPtr"
                                 : cap_meta[ci].type
                                 ? emit_type_to_c(cap_meta[ci].type, ctx)
                                 : "void*";
        /* A captured var is a pointer to its cell type (see above); a
         * borrowed capture (a nocopy value, #613) is a plain pointer. */
        if (cap_meta[ci].is_mutable)
            iron_strbuf_appendf(&ctx->struct_bodies, "    %s_cell_%s *%s;\n", env_type,
                                cap_c_name(cap_meta[ci].name, ctx), cap_c_name(cap_meta[ci].name, ctx));
        else
            iron_strbuf_appendf(&ctx->struct_bodies,
                                cap_meta[ci].is_borrowed ? "    %s const *%s;\n" : "    %s %s;\n",
                                field_type, cap_c_name(cap_meta[ci].name, ctx));
    }
    iron_strbuf_appendf(&ctx->struct_bodies, "} %s;\n\n", env_type);
}

/* A lambda whose closure is never built (it sits in unreachable code, after
 * a return) is still emitted, and its body reads the captures through the
 * env struct that only building the closure declares. Declare the missing
 * ones after all functions are written. The same holds for a spawn or a
 * parallel for that is never started. */
void emit_unbuilt_closure_envs(EmitCtx *ctx, IronLIR_Module *module) {
    for (int i = 0; i < module->func_count; i++) {
        IronLIR_Func *fn = module->funcs[i];
        if (!fn || fn->is_extern || !fn->name ||
            (strncmp(fn->name, "__lambda_", 9) != 0 && strncmp(fn->name, "__spawn_", 8) != 0 &&
             strncmp(fn->name, "__pfor_", 7) != 0) ||
            fn->capture_count <= 0 || !fn->capture_metadata)
            continue;
        Iron_StrBuf sb = iron_strbuf_create(64);
        iron_strbuf_appendf(&sb, "%s_env_t", fn->name);
        const char *env_type = iron_arena_strdup(ctx->arena, iron_strbuf_get(&sb), sb.len);
        iron_strbuf_free(&sb);
        if (!env_type) iron_oom_abort("emit_c.c:emit_unbuilt_closure_envs");
        emit_closure_env_typedef(ctx, env_type, fn->capture_metadata, fn->capture_count);
    }
}

static IronLIR_ValueId get_stack_array_origin(EmitCtx *ctx, IronLIR_ValueId id) {
    if (!ctx->opt_info->stack_array_ids) return IRON_LIR_VALUE_INVALID;
    ptrdiff_t idx = hmgeti(ctx->opt_info->stack_array_ids, id);
    if (idx >= 0) return ctx->opt_info->stack_array_ids[idx].value;
    return IRON_LIR_VALUE_INVALID;
}

/* Register a ValueId as a stack array, with the given origin ARRAY_LIT id. */
static void mark_stack_array(EmitCtx *ctx, IronLIR_ValueId id,
                              IronLIR_ValueId origin) {
    hmput(ctx->opt_info->stack_array_ids, id, origin);
}

/* (resolve_stack_array_origin removed — pre-scan in emit_func_body handles propagation) */

/* ── PARM-02 mutable-reference params ────────────────────────────────────── */

/* Synthetic var parameter IDs denote addresses supplied by the caller. */
static bool vid_is_var_param(IronLIR_Func *fn, IronLIR_ValueId vid) {
    if (!fn || !fn->param_is_var) return false;
    if (vid < 1 || vid > (IronLIR_ValueId)fn->param_count) return false;
    if (vid < (IronLIR_ValueId)arrlen(fn->value_table) && fn->value_table[vid])
        return false; /* backed instruction — not a synthetic param id */
    return fn->param_is_var[vid - 1];
}

/* ── Phase 22 READ-08: sret RVO eligibility predicate ───────────────────── */

/* emit_func_use_sret: returns true iff fn is readonly AND returns a fixed-size
 * array (IRON_TYPE_ARRAY with size >= 0 — covers both [T; N] strict and
 * [T; <=N] bounded; Phase 23 Plan 23-02 confirmed is_bounded approach:
 * no IRON_TYPE_BVEC kind added; predicate body UNCHANGED since bounded
 * vectors also have size >= 0 — see comment in is_readonly_compatible_type).
 *
 * Used at BOTH function-decl and call-site emission for symmetric ABI
 * (RESEARCH Pitfall 6: asymmetric transformation produces C compile errors
 * "too many/few arguments" or "incompatible type"). */
static bool emit_func_use_sret(const IronLIR_Func *fn) {
    return fn && fn->is_readonly && fn->return_type &&
           fn->return_type->kind == IRON_TYPE_ARRAY &&
           fn->return_type->array.size >= 0;
}

/* emit_find_lir_func_by_name: look up an IronLIR_Func in the module by its
 * IR name. Used by the IRON_LIR_CALL handler to determine whether a callee
 * is sret-eligible (requires callee metadata — existing call emission
 * doesn't need this). Returns NULL if not found (extern callee — use standard
 * ABI). */
static IronLIR_Func *emit_find_lir_func_by_name(const EmitCtx *ctx,
                                                        const char *name) {
    if (!ctx || !ctx->module || !name) return NULL;
    for (int i = 0; i < ctx->module->func_count; i++) {
        if (ctx->module->funcs[i] && ctx->module->funcs[i]->name &&
            strcmp(ctx->module->funcs[i]->name, name) == 0) {
            return ctx->module->funcs[i];
        }
    }
    return NULL;
}

/* An indirect call can still point directly at a named function in LIR. */
static const char *emit_direct_callee_name(IronLIR_Func *fn, const IronLIR_Instr *call) {
    if (call->call.func_decl) return call->call.func_decl->name;
    IronLIR_ValueId value = call->call.func_ptr;
    if (value == IRON_LIR_VALUE_INVALID || value >= (IronLIR_ValueId)arrlen(fn->value_table))
        return NULL;
    IronLIR_Instr *ref = fn->value_table[value];
    return ref && ref->kind == IRON_LIR_FUNC_REF ? ref->func_ref.func_name : NULL;
}

/* Emit a Float constant as a C floating-point literal cast to its C type.
 * %.17g round-trips every IEEE-754 double but prints integral values
 * without a decimal point ("1"), and an inlined `1 / 3` is then integer
 * division in C. Force a floating literal and wrap it in the target type so
 * Float32 arithmetic stays single precision. inf/nan have no portable
 * literal, so emit constant expressions. */
static void emit_float_literal(Iron_StrBuf *sb, double v, const char *ctype) {
    if (isnan(v)) {
        iron_strbuf_appendf(sb, "((%s)(0.0/0.0))", ctype);
        return;
    }
    if (isinf(v)) {
        iron_strbuf_appendf(sb, "((%s)(%s1.0/0.0))", ctype, v > 0 ? "" : "-");
        return;
    }
    char buf[40];
    snprintf(buf, sizeof(buf), "%.17g", v);
    bool is_floating = strpbrk(buf, ".eE") != NULL;
    iron_strbuf_appendf(sb, "((%s)%s%s)", ctype, buf, is_floating ? "" : ".0");
}

/* Forward declaration -- emit_instr and emit_expr_to_buf are mutually recursive.
 * emit_expr_to_buf is non-static: also called from emit_fusion.c. */
/* CAST between T and T? (inserted by hir_to_lir for implicit wrapping and
 * by hir_lower for a null-checked binding):
 *   T  -> T?  (Opt){ .value = v, .has_value = true }
 *   T? -> T   v.value
 * Returns false for any other cast. */
/* ── Interface type tests and narrowing views (#179) ──────────────────────
 * An interface value is a tagged union over its live implementors. `x is T`
 * compares the tag (or the set of tags whose implementor also implements
 * interface T); on a concrete value the answer is a constant. A binding
 * narrowed by such a test is read through a view: the payload for an
 * object type, or the same payload re-tagged for another interface. Views
 * never run copy or drop glue. */
static bool iface_impl_alive(Iron_IfaceEntry *e, const char *type_name) {
    for (int j = 0; e && j < e->impl_count; j++)
        if (e->impls[j].is_alive && strcmp(e->impls[j].type_name, type_name) == 0)
            return true;
    return false;
}

static bool iface_variant_is_indirect(EmitCtx *ctx, const char *iface_c,
                                      const char *type_name) {
    char key[512];
    snprintf(key, sizeof(key), "%s:%s", iface_c, type_name);
    return ctx->indirect_variants && shgeti(ctx->indirect_variants, key) >= 0;
}

/* An object given where a parameter has an interface type is converted for
 * the call. For an implementor the interface value keeps behind a pointer
 * the conversion allocates a cell, and the callee is only lent the value:
 * it copies what it keeps and drops nothing. The cell is therefore the
 * caller's to free once the call has returned (#2280). The converted value
 * is held in a temporary declared ahead of the call's statement. */
typedef struct {
    const char *type_c;   /* the C type of the converted value */
    const char *cell;     /* the path of the cell in it: `data.T`, `value.data.T` */
    int arg;
} EmitLentCell;

static void emit_insert_text(Iron_StrBuf *sb, size_t at, const char *text, size_t n) {
    if (at > sb->len || n == 0) return;
    size_t tail = sb->len - at;
    char *keep = (char *)malloc(tail + 1);
    if (!keep) iron_oom_abort("emit_c.c:emit_insert_text");
    memcpy(keep, sb->data + at, tail);
    sb->len = at;
    sb->data[sb->len] = '\0';
    iron_strbuf_append(sb, text, n);
    iron_strbuf_append(sb, keep, tail);
    free(keep);
}

static IronLIR_Instr *emit_def_instr(IronLIR_Func *fn, IronLIR_ValueId vid);
static void emit_read_place(Iron_StrBuf *sb, EmitCtx *ctx, Iron_Type *type,
                            IronLIR_ValueId pointer);

/* The same conversion reaches a call as a value of its own when the
 * parameter is an optional of the interface (`func f(s: Shape?)`) or the
 * key of a table of interface values (`m.has(k)`): a cast of the object,
 * made for this argument alone. Its cell is the caller's to free as well
 * when the call only reads the argument. */
static bool emit_arg_lent_cast(EmitCtx *ctx, IronLIR_Func *fn, IronLIR_ValueId arg,
                               const char **type_c, const char **cell) {
    IronLIR_Instr *in = emit_def_instr(fn, arg);
    if (!in || in->kind != IRON_LIR_CAST || !ctx->iface_reg) return false;
    Iron_Type *dst = in->cast.target_type;
    Iron_Type *src = emit_get_value_type(fn, in->cast.value);
    if (!dst || !src || src->kind != IRON_TYPE_OBJECT || !src->object.decl ||
        !src->object.decl->name) return false;
    bool opt = dst->kind == IRON_TYPE_NULLABLE;
    Iron_Type *it = opt ? dst->nullable.inner : dst;
    if (!it || it->kind != IRON_TYPE_INTERFACE || !it->interface.decl ||
        !it->interface.decl->name) return false;
    const char *iface_c = emit_mangle_name(it->interface.decl->name, ctx->arena);
    if (!iface_variant_is_indirect(ctx, iface_c, src->object.decl->name)) return false;
    /* The cast is this argument's alone. */
    int uses = 0;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Operands ops = iron_lir_operands(blk->instrs[ii]);
            IronLIR_ValueId v;
            while (iron_lir_next_operand(&ops, &v)) if (v == arg) uses++;
        }
    }
    if (uses != 1) return false;
    Iron_StrBuf cp = iron_strbuf_create(48);
    iron_strbuf_appendf(&cp, "%sdata.%s", opt ? "value." : "",
                        emit_c_user_identifier(src->object.decl->name, ctx->arena));
    *cell = iron_arena_strdup(ctx->arena, iron_strbuf_get(&cp), cp.len);
    iron_strbuf_free(&cp);
    if (!*cell) iron_oom_abort("emit_c.c:emit_arg_lent_cast");
    *type_c = emit_type_to_c(dst, ctx);
    return true;
}

/* The interface whose generated dispatcher a C name is
 * (`Iron_<interface>_<method>`), and the signature of the method. Where an
 * interface's name continues another's (`Feed` and `Feed_x`), the method
 * tells them apart: the rest of the name is a method of the interface. The
 * first interface whose name starts the callee's is the answer when no
 * signature is found, as it was before. */
static Iron_IfaceEntry *emit_dispatcher_of(EmitCtx *ctx, const char *c_name,
                                           Iron_FuncDecl **sig) {
    if (sig) *sig = NULL;
    if (!ctx->iface_reg || !c_name || strncmp(c_name, "Iron_", 5) != 0) return NULL;
    Iron_IfaceEntry *first = NULL;
    for (int ri = 0; ri < (int)shlen(ctx->iface_reg->map); ri++) {
        Iron_IfaceEntry *ent = &ctx->iface_reg->map[ri].value;
        size_t nl = strlen(ent->iface_name);
        bool starts = true;
        for (size_t ci = 0; ci < nl && starts; ci++) {
            char ch = ent->iface_name[ci];
            if (ch >= 'A' && ch <= 'Z') ch = (char)(ch + ('a' - 'A'));
            if (c_name[5 + ci] != ch) starts = false;
        }
        if (!starts || c_name[5 + nl] != '_') continue;
        if (!first) first = ent;
        const char *mname = c_name + 5 + nl + 1;
        for (int mi = 0; ent->iface_decl && mi < ent->iface_decl->method_count; mi++) {
            Iron_FuncDecl *ms = (Iron_FuncDecl *)ent->iface_decl->method_sigs[mi];
            if (!ms || ms->kind != IRON_NODE_FUNC_DECL || !ms->name ||
                strcmp(ms->name, mname) != 0) continue;
            if (sig) *sig = ms;
            return ent;
        }
    }
    return first;
}

/* A method of a table that reads the key it is given and keeps nothing of
 * it (iron_runtime.h: has, get, lend, lookup, get_or and remove look the
 * key up; put and add take it). */
static bool emit_hash_call_lends_key(const char *c_name) {
    if (!c_name || (strncmp(c_name, "Iron_Map_", 9) != 0 && strncmp(c_name, "Iron_Set_", 9) != 0))
        return false;
    static const char *const lends[] = { "_has", "_get", "_lend", "_lookup", "_get_or",
                                         "_remove", NULL };
    size_t n = strlen(c_name);
    for (int i = 0; lends[i]; i++) {
        size_t l = strlen(lends[i]);
        if (n > l && strcmp(c_name + n - l, lends[i]) == 0) return true;
    }
    return false;
}

/* An element read out of a split list (#180) is a borrowed interface
 * value: a boxed implementor points at the element in the list's storage
 * (boxed implementors are always stored whole, see split_layout_kind)
 * rather than copying it into a new box that nothing frees; an inline one
 * is copied. The element lvalue is emitted between open and close. */
static void emit_split_elem_read_open(Iron_StrBuf *sb, EmitCtx *ctx,
                                      const char *iface_c, Iron_IfaceImpl *impl) {
    if (iface_variant_is_indirect(ctx, iface_c, impl->type_name))
        iron_strbuf_appendf(sb, "((%s){ .tag = %d, .data.%s = &(",
                            iface_c, impl->tag,
                            emit_c_user_identifier(impl->type_name, ctx->arena));
    else
        iron_strbuf_appendf(sb, "%s_from_%s(", iface_c,
                            emit_c_user_identifier(impl->type_name, ctx->arena));
}

static void emit_split_elem_read_close(Iron_StrBuf *sb, EmitCtx *ctx,
                                       const char *iface_c, Iron_IfaceImpl *impl) {
    iron_strbuf_appendf(sb, "%s", iface_variant_is_indirect(ctx, iface_c, impl->type_name)
                                  ? ") })" : ")");
}

/* Whether some code of the program assigns an element of a list of the
 * interface `iface_c` where it is (`xs[i] = v`, or the element given to a
 * `var` parameter or to a method that changes it): the fact that decides
 * whether the list has an assignment helper at all
 * (emit_prescan_split_collections, Iron_SplitList_<I>_set). Without one,
 * nothing replaces an element of a list that a loop has pinned: what takes
 * one out or moves one stops at the pin. */
static bool emit_iface_elements_assigned(EmitCtx *ctx, const char *iface_c) {
    return ctx->iface_elem_assigned && shgeti(ctx->iface_elem_assigned, iface_c) >= 0;
}

/* Whether `<I>_borrowed_value` exists (emit_structs.c): the interface has
 * elements lent by their position or assigned where they lie, the two ways
 * a borrowed interface value comes to be a descriptor of its place. */
static bool emit_iface_has_borrowed_value(EmitCtx *ctx, const char *iface_c) {
    return (ctx->iface_elem_lent && shgeti(ctx->iface_elem_lent, iface_c) >= 0) ||
           emit_iface_elements_assigned(ctx, iface_c);
}

/* The variable of a `for` loop over a list of interface values is a copy
 * of the element (#2218). An inline implementor is copied by the read; one
 * kept in its column was read where it sits, and an assignment of another
 * element that changes its implementor moves the last element of the
 * column into the slot it leaves and may give the freed slot to the value
 * it appends (Iron_SplitList_<I>_set), so the variable, and the binding of
 * a type match on it, went on to read a different object. Such a read
 * (index.for_element_copy) copies the bytes of the element into a slot of
 * the loop, `_fc<id>`, and the interface value points there. The copy owns
 * nothing, like the variable of any other loop: the element is held for
 * the round (`$round_hold`), so what the copy names stays until the round
 * ends. */
static bool emit_split_read_copies(EmitCtx *ctx, IronLIR_Instr *get, const char *iface_c,
                                   Iron_IfaceImpl *impl) {
    return get && get->kind == IRON_LIR_GET_INDEX && get->index.for_element_copy &&
           emit_iface_elements_assigned(ctx, iface_c) &&
           iface_variant_is_indirect(ctx, iface_c, impl->type_name);
}

/* Whether the hold of the round that reads the element `get` is told what
 * the variable reads (`_fcp<id>`, `_fcn<id>`): the copy of an implementor
 * kept in its column, or the variable's own bytes for an implementor that
 * lies in the interface value (#2327). */
static bool emit_split_round_slot(EmitCtx *ctx, IronLIR_Instr *get, const char *iface_c,
                                  Iron_IfaceEntry *entry) {
    return get && get->kind == IRON_LIR_GET_INDEX && get->index.for_element_copy && entry &&
           emit_iface_elements_assigned(ctx, iface_c);
}

/* A round that starts while a method is running on its element (#2473).
 * The receiver of such a method is the element where it lies, pinned for
 * the call, and the method goes on changing it under the round: with plain
 * stores through `self`, in the functions it hands `self` to. An
 * implementor kept in its column is read where it is by such a round
 * (emit_split_read_copy). One that lies in the interface value was copied
 * into the variable, which went on naming what the method released (a
 * String, the buffer of a list) and showed the numbers the round started
 * with, where the same program with a larger implementor showed the ones
 * the method left.
 *
 * So the read of the element notes, for an implementor that lies in the
 * interface value, whether the element is the receiver of a method right
 * now (`_fr<id>`) and where it lies (`_fd<id>`, an interface value that
 * refers to the element: IRON_IFACE_REF, the form a `var` parameter is
 * given), and every read of the variable in such a round is a read of the
 * element (`<I>_read_ref(&_fd<id>)`, emit_round_var_read): the variable is
 * the element, as it is for the column. The receiver pin of the method
 * outlasts the round and stops whatever would move or replace the element
 * (IRON_RECV_ROW_CHECK in `_set`), so the address stays good.
 *
 * Whether the read `get` of implementor `impl` takes part: the round is
 * held, some code lends an element of such a list by its address (only
 * then does a method run on an element where it lies, and only then does
 * the hold name the variable, iron_lir_prune_round_holds), the implementor
 * lies in the interface value, and it is stored
 * whole (one kept by field or with fields left out is not lent by its
 * position, so no method runs on it where it lies). */
static bool emit_split_reads_in_place(EmitCtx *ctx, IronLIR_Instr *get, const char *iface_c,
                                      Iron_IfaceImpl *impl) {
    if (!get || get->kind != IRON_LIR_GET_INDEX || !get->index.for_element_copy ||
        !ctx->iface_elem_lent || shgeti(ctx->iface_elem_lent, iface_c) < 0 || !impl->is_alive ||
        iface_variant_is_indirect(ctx, iface_c, impl->type_name))
        return false;
    char soa_key[768];
    snprintf(soa_key, sizeof(soa_key), "%s:%s", iface_c, impl->type_name);
    if (ctx->soa_types && shgeti(ctx->soa_types, soa_key) >= 0) return false;
    return !emit_split_impl_is_reduced(ctx, iface_c, impl->type_name);
}

/* Whether the loop of the element read `get` has the two slots: some
 * implementor of `entry` is read in place by a round under its method. */
static bool emit_split_round_in_place(EmitCtx *ctx, IronLIR_Instr *get, const char *iface_c,
                                      Iron_IfaceEntry *entry) {
    for (int j = 0; entry && j < entry->impl_count; j++)
        if (emit_split_reads_in_place(ctx, get, iface_c, &entry->impls[j])) return true;
    return false;
}

/* The element read whose round the slot `slot` is the variable of, when
 * that round may read its element in place: the third operand of the hold
 * of the round (`$round_hold(element, key, variable)`). NULL: none. */
static IronLIR_Instr *emit_round_var_element(EmitCtx *ctx, IronLIR_ValueId slot) {
    ptrdiff_t at = ctx->round_var_elements ? hmgeti(ctx->round_var_elements, slot) : -1;
    return at < 0 ? NULL : ctx->round_var_elements[at].value;
}

/* `<value> = <the interface value of the copy of `elem`>;`, and the copy
 * is noted for the hold of the round (`_fcp<id>`, `_fcn<id>`), which is
 * told of it so that a method that changes the element where it is leaves
 * the copy as it left the element (IRON_ROUND_REFRESH). An element that is
 * the receiver of such a method right now is read where it is: the method
 * goes on changing it under the round, and its receiver pin stops whatever
 * would move or replace the element. */
static void emit_split_read_copy(Iron_StrBuf *sb, EmitCtx *ctx, IronLIR_Instr *get,
                                 const char *iface_c, Iron_IfaceImpl *impl, const char *elem) {
    const char *impl_c = emit_c_user_identifier(impl->type_name, ctx->arena);
    unsigned id = (unsigned)get->id;
    iron_strbuf_appendf(sb, "if (iron_recv_row_is_pinned(&%s)) ", elem);
    emit_val(sb, get->id);
    iron_strbuf_appendf(sb, " = ((%s){ .tag = %d, .data.%s = &%s }); else { ",
                        iface_c, impl->tag, impl_c, elem);
    iron_strbuf_appendf(sb, "_fc%u.%s = %s; _fcp%u = &_fc%u; _fcn%u = sizeof(_fc%u.%s); ",
                        id, impl_c, elem, id, id, id, id, impl_c);
    emit_val(sb, get->id);
    iron_strbuf_appendf(sb, " = ((%s){ .tag = %d, .data.%s = &_fc%u.%s }); }\n",
                        iface_c, impl->tag, impl_c, id, impl_c);
}

/* The slots of those copies, one per loop, declared before any label of
 * the function so that no jump crosses them: a union of the implementors
 * that are kept in their columns. */
static void emit_split_read_copy_slots(Iron_StrBuf *sb, EmitCtx *ctx, IronLIR_Func *fn) {
    if (!ctx->iface_reg) return;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind != IRON_LIR_GET_INDEX || !in->index.for_element_copy ||
                in->id == IRON_LIR_VALUE_INVALID || !in->type ||
                in->type->kind != IRON_TYPE_INTERFACE || !in->type->interface.decl)
                continue;
            const char *iface_c = emit_mangle_name(in->type->interface.decl->name, ctx->arena);
            if (!emit_iface_elements_assigned(ctx, iface_c)) continue;
            Iron_IfaceEntry *entry = NULL;
            for (int ri = 0; ri < (int)shlen(ctx->iface_reg->map) && !entry; ri++)
                if (strcmp(emit_mangle_name(ctx->iface_reg->map[ri].value.iface_name, ctx->arena),
                           iface_c) == 0)
                    entry = &ctx->iface_reg->map[ri].value;
            bool open = false;
            for (int j = 0; entry && j < entry->impl_count; j++) {
                Iron_IfaceImpl *impl = &entry->impls[j];
                if (!impl->is_alive || !iface_variant_is_indirect(ctx, iface_c, impl->type_name))
                    continue;
                if (!open) {
                    emit_indent(sb, 1);
                    iron_strbuf_appendf(sb, "union {");
                    open = true;
                }
                iron_strbuf_appendf(sb, " %s %s;", emit_mangle_name(impl->type_name, ctx->arena),
                                    emit_c_user_identifier(impl->type_name, ctx->arena));
            }
            if (open)
                iron_strbuf_appendf(sb, " } _fc%u; (void)_fc%u;\n", (unsigned)in->id, (unsigned)in->id);
            /* What the hold of the round is told the variable reads: the
             * copy above, or the variable's own bytes (`_fcp` is NULL and
             * `_fcn` their size) for an implementor that lies in the
             * interface value (#2327). */
            if (entry) {
                emit_indent(sb, 1);
                iron_strbuf_appendf(sb, "void *_fcp%u = NULL; size_t _fcn%u = 0; "
                                        "(void)_fcp%u; (void)_fcn%u;\n",
                                    (unsigned)in->id, (unsigned)in->id,
                                    (unsigned)in->id, (unsigned)in->id);
            }
            /* The element where it lies, for a round that starts under a
             * method running on it (#2473). */
            if (emit_split_round_in_place(ctx, in, iface_c, entry)) {
                emit_indent(sb, 1);
                iron_strbuf_appendf(sb, "%s _fd%u; bool _fr%u = false; (void)_fd%u; (void)_fr%u;\n",
                                    iface_c, (unsigned)in->id, (unsigned)in->id,
                                    (unsigned)in->id, (unsigned)in->id);
            }
        }
    }
}

/* `Iron_J Iron_J_view_Iron_I(const Iron_I *p)`: the payload of *p as a J.
 * Emitted once into lifted_funcs. */
static const char *emit_ensure_iface_view(EmitCtx *ctx, Iron_IfaceEntry *from,
                                          Iron_IfaceEntry *to) {
    const char *fc = emit_mangle_name(from->iface_name, ctx->arena);
    const char *tc = emit_mangle_name(to->iface_name, ctx->arena);
    char name[512];
    snprintf(name, sizeof(name), "%s_view_%s", tc, fc);
    for (int i = 0; i < (int)arrlen(ctx->emitted_drops); i++)
        if (strcmp(ctx->emitted_drops[i], name) == 0)
            return iron_arena_strdup(ctx->arena, name, strlen(name));
    char *nm = iron_arena_strdup(ctx->arena, name, strlen(name));
    if (!nm) iron_oom_abort("emit_c.c:emit_ensure_iface_view");
    arrput(ctx->emitted_drops, nm);
    Iron_StrBuf *sb = &ctx->lifted_funcs;
    iron_strbuf_appendf(sb, "static inline %s %s(const %s *p) {\n"
                            "    %s r;\n    iron_mem_set(&r, 0, sizeof(r));\n"
                            "    switch (p->tag) {\n", tc, nm, fc, tc);
    for (int j = 0; j < from->impl_count; j++) {
        Iron_IfaceImpl *im = &from->impls[j];
        if (!im->is_alive || !iface_impl_alive(to, im->type_name)) continue;
        bool fi = iface_variant_is_indirect(ctx, fc, im->type_name);
        bool ti = iface_variant_is_indirect(ctx, tc, im->type_name);
        const char *impl_c = emit_c_user_identifier(im->type_name, ctx->arena);
        const char *src_expr = fi ? (ti ? "p->data.%s" : "*p->data.%s")
                                  : (ti ? "(void *)&p->data.%s" : "p->data.%s");
        char srcbuf[256];
        snprintf(srcbuf, sizeof(srcbuf), src_expr, impl_c);
        iron_strbuf_appendf(sb, "    case %s_TAG_%s: r.tag = %s_TAG_%s; r.data.%s = %s; break;\n",
                            fc, impl_c, tc, impl_c, impl_c, srcbuf);
    }
    iron_strbuf_appendf(sb, "    default: break;\n    }\n    return r;\n}\n\n");
    return nm;
}

/* Emit the Bool value of `x is T` for the `$is:<O|I>:<Name>` pseudo-call. */
/* A copy of `lv` (a C lvalue of type `t`) that gets its own owner: the
 * copy fixup its type needs, if any. */
void emit_copy_fixup_lvalue(Iron_StrBuf *sb, int ind, EmitCtx *ctx,
                            Iron_Type *t, const char *lv) {
    if (!t) return;
    if (t->kind == IRON_TYPE_STRING) {
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "iron_string_retain(&%s);\n", lv);
    } else if (t->kind == IRON_TYPE_FUNC) {
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "iron_closure_retain(%s);\n", lv);
    } else if (t->kind == IRON_TYPE_RC) {
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "iron_rc_retain((void *)%s);\n", lv);
    } else if (t->kind == IRON_TYPE_WEAK_RC) {
        /* A weak handle copied out of a map, a filter, a slice or fill
         * holds its own weak count, which its new owner releases. */
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "iron_weak_rc_retain((void *)%s);\n", lv);
    } else if (t->kind == IRON_TYPE_NULLABLE && t->nullable.inner &&
               (t->nullable.inner->kind == IRON_TYPE_STRING ||
                t->nullable.inner->kind == IRON_TYPE_RC ||
                t->nullable.inner->kind == IRON_TYPE_WEAK_RC)) {
        /* `String?`, `shared T?`, `weak T?`: the present value takes its
         * own count, as the drop releases one (emit_cell_drop_fn). */
        const Iron_Type *in = t->nullable.inner;
        emit_indent(sb, ind);
        if (in->kind == IRON_TYPE_STRING)
            iron_strbuf_appendf(sb, "if (%s.has_value) iron_string_retain(&%s.value);\n", lv, lv);
        else
            iron_strbuf_appendf(sb, "if (%s.has_value) %s((void *)%s.value);\n", lv,
                                in->kind == IRON_TYPE_RC ? "iron_rc_retain" : "iron_weak_rc_retain",
                                lv);
    } else if (t->kind == IRON_TYPE_OBJECT && t->object.decl &&
               od_needs_copy_fixup(ctx, t->object.decl)) {
        const char *c = emit_type_to_c(t, ctx);
        emit_ensure_copy_fixup(ctx, c, t->object.decl);
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "%s_copied(&%s);\n", c, lv);
    } else if (t->kind == IRON_TYPE_INTERFACE && iface_needs_glue(ctx, t, true)) {
        emit_ensure_iface_glue(ctx, t, false);
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "%s_copied(&%s);\n", emit_type_to_c(t, ctx), lv);
    } else if (t->kind == IRON_TYPE_ARRAY && t->array.size < 0 && !t->array.is_bounded) {
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "%s = %s_clone(&%s);\n", lv, emit_type_to_c(t, ctx), lv);
    } else if (t->kind == IRON_TYPE_ARRAY && t->array.is_bounded && bvec_needs_glue(ctx, t, true)) {
        emit_ensure_bvec_glue(ctx, t, false);
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "%s_copied(&%s);\n", emit_type_to_c(t, ctx), lv);
    } else if (t->kind == IRON_TYPE_NULLABLE && optional_needs_glue(ctx, t, true)) {
        emit_ensure_optional_glue(ctx, t, false);
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "%s_copied(&%s);\n", emit_type_to_c(t, ctx), lv);
    } else if (t->kind == IRON_TYPE_ENUM && enum_needs_glue(ctx, t, true)) {
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "%s_copied(&%s);\n", emit_type_to_c(t, ctx), lv);
    } else if (t->kind == IRON_TYPE_TUPLE && tuple_needs_glue(ctx, t, true)) {
        emit_ensure_tuple_glue(ctx, t, false);
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "%s_copied(&%s);\n", emit_type_to_c(t, ctx), lv);
    }
}

/* Destroy `lv` (a C lvalue of type `t`) that its owner is letting go of:
 * the drop glue its type needs, if any (the mirror of
 * emit_copy_fixup_lvalue). Emits nothing for types without glue. */
void emit_drop_lvalue(Iron_StrBuf *sb, int ind, EmitCtx *ctx, Iron_Type *t, const char *lv) {
    if (!t) return;
    if (t->kind == IRON_TYPE_NULLABLE && t->nullable.inner &&
        (t->nullable.inner->kind == IRON_TYPE_STRING ||
         t->nullable.inner->kind == IRON_TYPE_RC ||
         t->nullable.inner->kind == IRON_TYPE_WEAK_RC)) {
        /* `String?`, `shared T?`, `weak T?`: the present value's count,
         * which emit_copy_fixup_lvalue took (#1247: a closure capturing a
         * `shared T?` retained it and its env drop never released it). */
        const Iron_Type *in = t->nullable.inner;
        emit_indent(sb, ind);
        if (in->kind == IRON_TYPE_STRING)
            iron_strbuf_appendf(sb, "if (%s.has_value) iron_string_release(&%s.value);\n", lv, lv);
        else
            iron_strbuf_appendf(sb, "if (%s.has_value) %s((void *)%s.value);\n", lv,
                                in->kind == IRON_TYPE_RC ? "iron_rc_release" : "iron_weak_rc_release",
                                lv);
    } else if (t->kind == IRON_TYPE_OBJECT && t->object.decl && od_needs_drop(ctx, t->object.decl)) {
        const char *c = emit_type_to_c(t, ctx);
        emit_ensure_drop(ctx, c, t->object.decl);
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "%s_drop(&%s);\n", c, lv);
    } else if (t->kind == IRON_TYPE_INTERFACE && iface_needs_glue(ctx, t, false)) {
        emit_ensure_iface_glue(ctx, t, true);
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "%s_drop(&%s);\n", emit_type_to_c(t, ctx), lv);
    } else if (t->kind == IRON_TYPE_ARRAY && t->array.is_bounded && bvec_needs_glue(ctx, t, false)) {
        emit_ensure_bvec_glue(ctx, t, true);
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "%s_drop(&%s);\n", emit_type_to_c(t, ctx), lv);
    } else if (t->kind == IRON_TYPE_NULLABLE && optional_needs_glue(ctx, t, false)) {
        emit_ensure_optional_glue(ctx, t, true);
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "%s_drop(&%s);\n", emit_type_to_c(t, ctx), lv);
    } else if (t->kind == IRON_TYPE_ENUM && enum_needs_glue(ctx, t, false)) {
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "%s_drop(&%s);\n", emit_type_to_c(t, ctx), lv);
    } else if (t->kind == IRON_TYPE_TUPLE && tuple_needs_glue(ctx, t, false)) {
        emit_ensure_tuple_glue(ctx, t, true);
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "%s_drop(&%s);\n", emit_type_to_c(t, ctx), lv);
    }
}

/* End the value in `lv` (a C lvalue of type `t`) that owns what it holds:
 * emit_drop_lvalue and the kinds it leaves to the `$drop` glue of a slot
 * (a String, a function value, a `shared` or `weak` handle, a list). */
static void emit_end_owned_lvalue(Iron_StrBuf *sb, int ind, EmitCtx *ctx, Iron_Type *t,
                                  const char *lv) {
    if (!t) return;
    if (t->kind == IRON_TYPE_STRING) {
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "iron_string_release(&%s);\n", lv);
    } else if (t->kind == IRON_TYPE_FUNC) {
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "iron_closure_release(%s);\n", lv);
    } else if (t->kind == IRON_TYPE_RC) {
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "iron_rc_release((void *)%s);\n", lv);
    } else if (t->kind == IRON_TYPE_WEAK_RC) {
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "iron_weak_rc_release((void *)%s);\n", lv);
    } else if (t->kind == IRON_TYPE_ARRAY && t->array.size < 0 && !t->array.is_bounded) {
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "%s_free(&%s);\n", emit_type_to_c(t, ctx), lv);
    } else {
        emit_drop_lvalue(sb, ind, ctx, t, lv);
    }
}

/* C spelling of a storage alignment, including the target cache line. */
static const char *list_align_c(uint16_t align, char buf[16]) {
    if (align == IRON_ALIGN_CACHELINE) return "IRON_CACHELINE";
    snprintf(buf, 16, "%u", (unsigned)align);
    return buf;
}

static void emit_list_alignment(Iron_StrBuf *sb, IronLIR_ValueId id, const Iron_Type *type, int ind) {
    if (!type || type->kind != IRON_TYPE_ARRAY || !type->array.storage_align) return;
    char buf[16];
    emit_indent(sb, ind);
    emit_val(sb, id);
    iron_strbuf_appendf(sb, ".storage_align = %s;\n", list_align_c(type->array.storage_align, buf));
}

/* The layout of a list just made with _create(): that of the list it was
 * derived from (`src`, a C expression, for a slice or a filter), or else
 * the one its type asks for. Lists that cannot hold columns have none. */
static void emit_new_list_layout(Iron_StrBuf *sb, int ind, EmitCtx *ctx,
                                 IronLIR_ValueId result, const Iron_Type *rt,
                                 const char *src) {
    emit_list_alignment(sb, result, rt, ind);
    if (!emit_list_has_columns(ctx, rt)) return;
    if (!src && rt->array.layout_hint != 1) return;
    emit_indent(sb, ind);
    emit_val(sb, result);
    if (src) iron_strbuf_appendf(sb, ".soa = (%s).soa;\n", src);
    else     iron_strbuf_appendf(sb, ".soa = true;\n");
}

/* The callback has the same parameter ABI as an ordinary Iron function.
 * A column list lends a gathered element, just as an indexed call does. */
static void emit_hof_element(Iron_StrBuf *sb, IronLIR_Func *fn, EmitCtx *ctx,
                             IronLIR_ValueId list, Iron_Type *lt, const char *items,
                             bool lend) {
    if (emit_list_has_columns(ctx, lt)) {
        if (lend) {
            iron_strbuf_appendf(sb, "(");
            emit_expr_to_buf(sb, list, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ".soa ? (%s[]){", emit_type_to_c(lt->array.elem, ctx));
        }
        iron_strbuf_appendf(sb, "%s_read(", emit_type_to_c(lt, ctx));
        emit_expr_to_buf(sb, list, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ", _i)");
        if (!lend) return;
        iron_strbuf_appendf(sb, "} : ");
    }
    if (lend) iron_strbuf_appendf(sb, "&");
    emit_expr_to_buf(sb, list, fn, ctx, ctx->current_block_id, 0);
    iron_strbuf_appendf(sb, ".%s[_i]", items);
    if (lend && emit_list_has_columns(ctx, lt)) iron_strbuf_appendf(sb, ")");
}

/* map / filter / forEach / reduce on a flat list, as an inline loop typed
 * by the lambda (#192). The runtime's Iron_List_<T>_map exists only for
 * numeric lists and can only produce a list of the same T; here the
 * result list takes the lambda's return type, a kept filter element is a
 * copy with its own owner, and any element type works. Returns false
 * when the call is not one of these. */
static bool emit_inline_list_hof(Iron_StrBuf *sb, int ind, IronLIR_Func *fn,
                                 EmitCtx *ctx, IronLIR_Instr *instr,
                                 const char *fname, bool is_hoisted) {
    if (!fname || strncmp(fname, "Iron_List_", 10) != 0 || instr->call.arg_count < 1)
        return false;
    const char *suffix = strrchr(fname, '_');
    if (!suffix) return false;
    enum { M_MAP, M_FILTER, M_FOREACH, M_REDUCE, M_SUM } m;
    int nargs = instr->call.arg_count;
    if (strcmp(suffix, "_map") == 0 && nargs >= 2) m = M_MAP;
    else if (strcmp(suffix, "_filter") == 0 && nargs >= 2) m = M_FILTER;
    else if (strcmp(suffix, "_forEach") == 0 && nargs >= 2) m = M_FOREACH;
    else if (strcmp(suffix, "_reduce") == 0 && nargs >= 3) m = M_REDUCE;
    else if (strcmp(suffix, "_sum") == 0) m = M_SUM;
    else return false;
    IronLIR_ValueId self_arg = instr->call.args[0];
    Iron_Type *lt = emit_get_value_type(fn, self_arg);
    if (!lt || lt->kind != IRON_TYPE_ARRAY || !lt->array.elem ||
        lt->array.elem->kind == IRON_TYPE_INTERFACE)
        return false;
    /* A bounded vector (or fixed-size array) keeps its elements inline in
     * data[0 .. len); a list's live in its buffer, items[0 .. count). The
     * runtime's Iron_List_<T>_sum covers lists; only vectors need the loop. */
    bool is_bvec = lt->array.is_bounded;
    if (m == M_SUM && !is_bvec) return false;
    const char *f_items = is_bvec ? "data" : "items";
    const char *f_count = is_bvec ? "len" : "count";
    if (get_stack_array_origin(ctx, self_arg) != IRON_LIR_VALUE_INVALID) return false;
    if (ctx->split_collection_ids && hmgeti(ctx->split_collection_ids, self_arg) >= 0)
        return false;
    Iron_Type *et = lt->array.elem;
    const char *et_c = emit_type_to_c(et, ctx);
    unsigned id = (unsigned)instr->id;
    if (m == M_SUM) {
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", et_c);
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = 0;\n");
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "for (int64_t _i = 0; _i < ");
        emit_expr_to_buf(sb, self_arg, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ".%s; _i++) ", f_count);
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " += ");
        if (emit_list_has_columns(ctx, lt)) {
            iron_strbuf_appendf(sb, "%s_read(", emit_type_to_c(lt, ctx));
            emit_expr_to_buf(sb, self_arg, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ", _i);\n ");
        } else {
            emit_expr_to_buf(sb, self_arg, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ".%s[_i];\n", f_items);
        }
        return true;
    }
    bool lend_element = iron_type_lent_part(et) != NULL;
    const char *ref = lend_element ? " const *" : "";
    IronLIR_ValueId fn_arg = instr->call.args[m == M_REDUCE ? 2 : 1];
    if (m == M_MAP || m == M_FILTER) {
        Iron_Type *rt = instr->type;
        Iron_Type *ret = (rt && rt->kind == IRON_TYPE_ARRAY && rt->array.elem) ? rt->array.elem : et;
        const char *rt_c = rt ? emit_type_to_c(rt, ctx) : emit_type_to_c(lt, ctx);
        const char *ret_c = emit_type_to_c(ret, ctx);
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", rt_c);
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = %s_create();\n", rt_c);
        if (m == M_FILTER && !is_bvec && emit_list_has_columns(ctx, lt)) {
            Iron_StrBuf src = iron_strbuf_create(64);
            emit_expr_to_buf(&src, self_arg, fn, ctx, ctx->current_block_id, 0);
            emit_new_list_layout(sb, ind, ctx, instr->id, rt, iron_strbuf_get(&src));
            iron_strbuf_free(&src);
        } else {
            emit_new_list_layout(sb, ind, ctx, instr->id, rt, NULL);
        }
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "{\n");
        emit_indent(sb, ind + 1);
        if (m == M_MAP)
            iron_strbuf_appendf(sb, "typedef %s (*_HofFn%u)(void *, %s%s);\n", ret_c, id, et_c, ref);
        else
            iron_strbuf_appendf(sb, "typedef bool (*_HofFn%u)(void *, %s%s);\n", id, et_c, ref);
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb, "_HofFn%u _hof_fn%u; iron_mem_copy(&_hof_fn%u, &", id, id, id);
        emit_expr_to_buf(sb, fn_arg, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ".fn, sizeof(_hof_fn%u));\n", id);
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb, "for (int64_t _i = 0; _i < ");
        emit_expr_to_buf(sb, self_arg, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ".%s; _i++) {\n", f_count);
        if (m == M_MAP) {
            emit_indent(sb, ind + 2);
            iron_strbuf_appendf(sb, "%s _r = _hof_fn%u(", ret_c, id);
            emit_expr_to_buf(sb, fn_arg, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ".env, ");
            emit_hof_element(sb, fn, ctx, self_arg, lt, f_items, lend_element);
            iron_strbuf_appendf(sb, ");\n");
            emit_indent(sb, ind + 2);
            iron_strbuf_appendf(sb, "%s_push(&", rt_c);
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, ", _r);\n");
        } else {
            emit_indent(sb, ind + 2);
            iron_strbuf_appendf(sb, "if (_hof_fn%u(", id);
            emit_expr_to_buf(sb, fn_arg, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ".env, ");
            emit_hof_element(sb, fn, ctx, self_arg, lt, f_items, lend_element);
            iron_strbuf_appendf(sb, ")) {\n");
            emit_indent(sb, ind + 3);
            iron_strbuf_appendf(sb, "%s _k = ", et_c);
            emit_hof_element(sb, fn, ctx, self_arg, lt, f_items, false);
            iron_strbuf_appendf(sb, ";\n");
            emit_copy_fixup_lvalue(sb, ind + 3, ctx, et, "_k");
            emit_indent(sb, ind + 3);
            iron_strbuf_appendf(sb, "%s_push(&", rt_c);
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, ", _k);\n");
            emit_indent(sb, ind + 2);
            iron_strbuf_appendf(sb, "}\n");
        }
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb, "}\n");
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "}\n");
        return true;
    }
    if (m == M_FOREACH) {
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "{\n");
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb, "typedef void (*_HofFn%u)(void *, %s%s);\n", id, et_c, ref);
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb, "_HofFn%u _hof_fn%u; iron_mem_copy(&_hof_fn%u, &", id, id, id);
        emit_expr_to_buf(sb, fn_arg, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ".fn, sizeof(_hof_fn%u));\n", id);
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb, "for (int64_t _i = 0; _i < ");
        emit_expr_to_buf(sb, self_arg, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ".%s; _i++) _hof_fn%u(", f_count, id);
        emit_expr_to_buf(sb, fn_arg, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ".env, ");
        emit_hof_element(sb, fn, ctx, self_arg, lt, f_items, lend_element);
        iron_strbuf_appendf(sb, ");\n");
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "}\n");
        return true;
    }
    /* reduce: the accumulator has the init value's type (the result type). */
    Iron_Type *at = instr->type ? instr->type : et;
    const char *at_c = emit_type_to_c(at, ctx);
    emit_indent(sb, ind);
    if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", at_c);
    emit_val(sb, instr->id);
    iron_strbuf_appendf(sb, " = ");
    emit_expr_to_buf(sb, instr->call.args[1], fn, ctx, ctx->current_block_id, 0);
    iron_strbuf_appendf(sb, ";\n");
    /* The result is a value of its own, whatever its type: the accumulator
     * starts as a copy of the initial value with its own owner (the
     * initial value stays with the caller, also when the list is empty and
     * the copy is the result), and each step ends the accumulator it
     * replaces. That was done for String only (#862): a list, a map or an
     * object that owns storage leaked every intermediate value, and over
     * an empty list the result and the initial value freed one buffer
     * (#1841). */
    char acc_lv[32];
    snprintf(acc_lv, sizeof(acc_lv), "%s", emit_vname(instr->id));
    emit_copy_fixup_lvalue(sb, ind, ctx, at, acc_lv);
    emit_indent(sb, ind);
    iron_strbuf_appendf(sb, "{\n");
    emit_indent(sb, ind + 1);
    iron_strbuf_appendf(sb, "typedef %s (*_HofFn%u)(void *, %s%s, %s%s);\n", at_c, id,
                        at_c, iron_type_lent_part(at) ? " const *" : "", et_c, ref);
    emit_indent(sb, ind + 1);
    iron_strbuf_appendf(sb, "_HofFn%u _hof_fn%u; iron_mem_copy(&_hof_fn%u, &", id, id, id);
    emit_expr_to_buf(sb, fn_arg, fn, ctx, ctx->current_block_id, 0);
    iron_strbuf_appendf(sb, ".fn, sizeof(_hof_fn%u));\n", id);
    emit_indent(sb, ind + 1);
    iron_strbuf_appendf(sb, "for (int64_t _i = 0; _i < ");
    emit_expr_to_buf(sb, self_arg, fn, ctx, ctx->current_block_id, 0);
    iron_strbuf_appendf(sb, ".%s; _i++) {\n", f_count);
    emit_indent(sb, ind + 2);
    iron_strbuf_appendf(sb, "%s _acc%u = _hof_fn%u(", at_c, id, id);
    emit_expr_to_buf(sb, fn_arg, fn, ctx, ctx->current_block_id, 0);
    iron_strbuf_appendf(sb, ".env, ");
    if (iron_type_lent_part(at)) iron_strbuf_appendf(sb, "&");
    emit_val(sb, instr->id);
    iron_strbuf_appendf(sb, ", ");
    emit_hof_element(sb, fn, ctx, self_arg, lt, f_items, lend_element);
    iron_strbuf_appendf(sb, ");\n");
    emit_end_owned_lvalue(sb, ind + 2, ctx, at, acc_lv);
    emit_indent(sb, ind + 2);
    emit_val(sb, instr->id);
    iron_strbuf_appendf(sb, " = _acc%u;\n", id);
    emit_indent(sb, ind + 1);
    iron_strbuf_appendf(sb, "}\n");
    emit_indent(sb, ind);
    iron_strbuf_appendf(sb, "}\n");
    return true;
}

static void emit_type_test(Iron_StrBuf *sb, IronLIR_Instr *instr, IronLIR_Func *fn,
                           EmitCtx *ctx, const char *gname,
                           IronLIR_BlockId use_block_id, int depth) {
    bool target_is_iface = gname[4] == 'I';
    const char *tname = gname + 6;
    IronLIR_ValueId v = instr->call.args[0];
    Iron_Type *vt = emit_get_value_type(fn, v);
    bool nullable = vt && vt->kind == IRON_TYPE_NULLABLE;
    Iron_Type *base = nullable ? vt->nullable.inner : vt;
    if (!base || !ctx->iface_reg) { iron_strbuf_appendf(sb, "false"); return; }
    if (base->kind == IRON_TYPE_OBJECT && base->object.decl && base->object.decl->name) {
        /* A concrete value: known now. */
        bool yes;
        if (target_is_iface) {
            Iron_IfaceEntry *te = iron_iface_lookup(ctx->iface_reg, tname);
            yes = iface_impl_alive(te, base->object.decl->name);
            if (!yes && te)
                for (int j = 0; j < te->impl_count; j++)
                    if (strcmp(te->impls[j].type_name, base->object.decl->name) == 0) yes = true;
        } else {
            yes = strcmp(base->object.decl->name, tname) == 0;
        }
        iron_strbuf_appendf(sb, "%s", yes ? "true" : "false");
        return;
    }
    if (base->kind != IRON_TYPE_INTERFACE || !base->interface.decl) {
        iron_strbuf_appendf(sb, "false");
        return;
    }
    Iron_IfaceEntry *ie = iron_iface_lookup(ctx->iface_reg, base->interface.decl->name);
    Iron_IfaceEntry *te = target_is_iface ? iron_iface_lookup(ctx->iface_reg, tname) : NULL;
    const char *ic = emit_mangle_name(base->interface.decl->name, ctx->arena);
    iron_strbuf_appendf(sb, "(");
    if (nullable) {
        emit_expr_to_buf(sb, v, fn, ctx, use_block_id, depth + 1);
        iron_strbuf_appendf(sb, ".has_value && (");
    }
    bool any = false;
    for (int j = 0; ie && j < ie->impl_count; j++) {
        Iron_IfaceImpl *im = &ie->impls[j];
        if (!im->is_alive) continue;
        bool match = target_is_iface ? iface_impl_alive(te, im->type_name)
                                     : strcmp(im->type_name, tname) == 0;
        if (!match) continue;
        if (any) iron_strbuf_appendf(sb, " || ");
        emit_expr_to_buf(sb, v, fn, ctx, use_block_id, depth + 1);
        iron_strbuf_appendf(sb, "%s.tag == %s_TAG_%s", nullable ? ".value" : "",
                            ic, emit_c_user_identifier(im->type_name, ctx->arena));
        any = true;
    }
    if (!any) iron_strbuf_appendf(sb, "false");
    if (nullable) iron_strbuf_appendf(sb, ")");
    iron_strbuf_appendf(sb, ")");
}

static bool emit_optional_cast(Iron_StrBuf *sb, IronLIR_Instr *instr,
                               IronLIR_Func *fn, EmitCtx *ctx,
                               IronLIR_BlockId use_block_id, int depth) {
    Iron_Type *dst = instr->cast.target_type;
    Iron_Type *src = emit_get_value_type(fn, instr->cast.value);
    if (!dst || !src) return false;
    /* Narrowing views of an interface value (#179). */
    {
        bool snull = src->kind == IRON_TYPE_NULLABLE;
        Iron_Type *sb2 = snull ? src->nullable.inner : src;
        if (sb2 && sb2->kind == IRON_TYPE_INTERFACE && sb2->interface.decl &&
            ctx->iface_reg) {
            const char *ic = emit_mangle_name(sb2->interface.decl->name, ctx->arena);
            if (dst->kind == IRON_TYPE_OBJECT && dst->object.decl && dst->object.decl->name) {
                /* An implementor never constructed has no member in the
                 * union; a view of it sits in code that never runs. */
                Iron_IfaceEntry *se = iron_iface_lookup(ctx->iface_reg, sb2->interface.decl->name);
                if (se && !iface_impl_alive(se, dst->object.decl->name)) {
                    iron_strbuf_appendf(sb, "((%s){0})", emit_type_to_c(dst, ctx));
                    return true;
                }
                bool ind = iface_variant_is_indirect(ctx, ic, dst->object.decl->name);
                iron_strbuf_appendf(sb, "(%s(", ind ? "*" : "");
                emit_expr_to_buf(sb, instr->cast.value, fn, ctx, use_block_id, depth + 1);
                iron_strbuf_appendf(sb, ")%s.data.%s)", snull ? ".value" : "",
                                    emit_c_user_identifier(dst->object.decl->name,
                                                           ctx->arena));
                return true;
            }
            if (dst->kind == IRON_TYPE_INTERFACE && dst->interface.decl &&
                dst->interface.decl != sb2->interface.decl) {
                Iron_IfaceEntry *fe = iron_iface_lookup(ctx->iface_reg, sb2->interface.decl->name);
                Iron_IfaceEntry *te = iron_iface_lookup(ctx->iface_reg, dst->interface.decl->name);
                if (fe && te) {
                    const char *vn = emit_ensure_iface_view(ctx, fe, te);
                    iron_strbuf_appendf(sb, "%s(&(", vn);
                    emit_expr_to_buf(sb, instr->cast.value, fn, ctx, use_block_id, depth + 1);
                    iron_strbuf_appendf(sb, ")%s)", snull ? ".value" : "");
                    return true;
                }
            }
        }
    }
    if (dst->kind == IRON_TYPE_NULLABLE && src->kind != IRON_TYPE_NULLABLE) {
        const char *opt_c = emit_type_to_c(dst, ctx);
        iron_strbuf_appendf(sb, "((%s){ .value = ", opt_c);
        /* A concrete implementor stored in an interface optional is wrapped
         * into the interface's union first. */
        Iron_Type *din = dst->nullable.inner;
        bool wrap = din && din->kind == IRON_TYPE_INTERFACE && din->interface.decl &&
                    src->kind == IRON_TYPE_OBJECT && src->object.decl && src->object.decl->name;
        if (wrap)
            iron_strbuf_appendf(sb, "%s_from_%s(",
                                emit_mangle_name(din->interface.decl->name, ctx->arena),
                                emit_c_user_identifier(src->object.decl->name, ctx->arena));
        if (wrap) emit_iface_wrap_operand(sb, instr->cast.value, fn, ctx, use_block_id, depth + 1);
        else emit_expr_to_buf(sb, instr->cast.value, fn, ctx, use_block_id, depth + 1);
        if (wrap) iron_strbuf_appendf(sb, ")");
        iron_strbuf_appendf(sb, ", .has_value = true })");
        return true;
    }
    if (src->kind == IRON_TYPE_NULLABLE && dst->kind != IRON_TYPE_NULLABLE) {
        iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, instr->cast.value, fn, ctx, use_block_id, depth + 1);
        iron_strbuf_appendf(sb, ").value");
        return true;
    }
    /* A concrete implementor converted to its interface: the value handed
     * to a slot the emitter cannot see the type of (a Map value, a channel
     * element, a lock's content), wrapped into the interface's union. */
    if (dst->kind == IRON_TYPE_INTERFACE && dst->interface.decl &&
        src->kind == IRON_TYPE_OBJECT && src->object.decl && src->object.decl->name) {
        iron_strbuf_appendf(sb, "%s_from_%s(",
                            emit_mangle_name(dst->interface.decl->name, ctx->arena),
                            emit_c_user_identifier(src->object.decl->name, ctx->arena));
        emit_iface_wrap_operand(sb, instr->cast.value, fn, ctx, use_block_id, depth + 1);
        iron_strbuf_appendf(sb, ")");
        return true;
    }
    return false;
}

void emit_expr_to_buf(Iron_StrBuf *sb, IronLIR_ValueId vid,
                       IronLIR_Func *fn, EmitCtx *ctx,
                       IronLIR_BlockId use_block_id, int depth);

/* The operand of `<Iface>_from_<Impl>(...)`: a heap or arena value is a fat
 * pointer here, though it is used like a stack value (manual 6.2), so the
 * object is copied out of its allocation into the interface value. */
static void emit_iface_wrap_operand(Iron_StrBuf *sb, IronLIR_ValueId vid, IronLIR_Func *fn,
                                    EmitCtx *ctx, IronLIR_BlockId use_block_id, int depth) {
    /* `self` of a method that takes its receiver by pointer: the object
     * it points to is what is converted. */
    if (fn->is_mut_receiver_method && vid == 1) {
        emit_read_place(sb, ctx, emit_get_value_type(fn, vid), vid);
        return;
    }
    if (emit_val_is_any_fat_ptr(fn, vid)) {
        const char *pt = emit_fat_ptr_pointee_type_c(fn, vid, ctx);
        if (pt) {
            iron_strbuf_appendf(sb, "(*((%s *)(", pt);
            emit_expr_to_buf(sb, vid, fn, ctx, use_block_id, depth);
            iron_strbuf_appendf(sb, ").addr))");
            return;
        }
    }
    emit_expr_to_buf(sb, vid, fn, ctx, use_block_id, depth);
}

/* A value stored into an element of type `elem` held inline (a fixed or
 * bounded vector's data): an implementor is wrapped into the interface's
 * union. */
static void emit_inline_elem_value(Iron_StrBuf *sb, const Iron_Type *elem, IronLIR_ValueId vid,
                                   IronLIR_Func *fn, EmitCtx *ctx,
                                   IronLIR_BlockId use_block_id) {
    Iron_Type *vt = emit_get_value_type(fn, vid);
    if (elem && elem->kind == IRON_TYPE_INTERFACE && elem->interface.decl &&
        vt && vt->kind == IRON_TYPE_OBJECT && vt->object.decl && vt->object.decl->name) {
        iron_strbuf_appendf(sb, "%s_from_%s(",
                            emit_mangle_name(elem->interface.decl->name, ctx->arena),
                            emit_c_user_identifier(vt->object.decl->name, ctx->arena));
        emit_iface_wrap_operand(sb, vid, fn, ctx, use_block_id, 0);
        iron_strbuf_appendf(sb, ")");
        return;
    }
    emit_expr_to_buf(sb, vid, fn, ctx, use_block_id, 0);
}

/* ── Arena handle helpers (Phase 28 arena codegen fix) ────────────────────── */

/* Emit an `Iron_Arena_RT *` handle expression for `arena_val`.
 * Stack-bound arenas (val a = Arena.with_capacity(...)) ARE the handle —
 * their C local has type Iron_Arena_RT * (emit_helpers.c Arena mapping).
 * Heap-bound arenas (val a = heap Arena.new(...)) are Iron_FatPtr locals
 * whose .addr slot holds the handle — unwrap with the same
 * *(Iron_Arena_RT **)(...).addr form the arena FREE arm uses. */
static void emit_arena_handle_to_buf(Iron_StrBuf *sb, IronLIR_ValueId arena_val,
                                     IronLIR_Func *fn, EmitCtx *ctx) {
    if (emit_val_is_any_fat_ptr(fn, arena_val)) {
        iron_strbuf_appendf(sb, "*((Iron_Arena_RT **)(");
        emit_expr_to_buf(sb, arena_val, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ").addr)");
    } else {
        emit_expr_to_buf(sb, arena_val, fn, ctx, ctx->current_block_id, 0);
    }
}

/* ── 2026-07 remediation (§3.6 non-transitive containment) ─────────────────
 * A heap/arena-allocated value (an Iron_FatPtr C local) may legally
 * initialize a PLAIN object-typed field: policies are non-transitive
 * (RC-LAYOUT.md §3 / POL-10 — the outer value's policy governs only its own
 * struct memory), and policy annotations on field types are deliberately
 * NOT v4 surface (E0273/E0297, pinned by v4-fail heap_in_type /
 * rc_in_type_annotation). So the field is a by-value struct slot and the
 * construct-site is where the fat pointer meets it. Emitting the fat ptr
 * verbatim produced invalid C (`.buf = _v3` with _v3 : Iron_FatPtr into an
 * Iron_Buffer slot — 3.6 rc_holds_heap / stack_holds_heap). Adapt with a
 * deref-copy `(*((T *)_vN.addr))`: the container holds its own copy (its
 * memory, its policy) while the source allocation keeps its own lifetime —
 * container drop does NOT free the heap value; the value's own
 * `defer free` / free does (exactly the .expected contract of both
 * fixtures). Non-fat values pass through unchanged. */
/* True when object field index `idx` is declared as a PLAIN by-value slot
 * (a bare named type — not a pointer/func/array/tuple/weak-rc annotation).
 * Pointer-typed fields keep verbatim fat-ptr emission (their C slot IS
 * Iron_FatPtr); only by-value slots need the deref-copy adaptation. */
static bool emit_object_field_is_value_slot(Iron_ObjectDecl *od, int idx) {
    if (!od || idx < 0 || idx >= od->field_count || !od->fields) return false;
    Iron_Field *f = (Iron_Field *)od->fields[idx];
    if (!f || !f->type_ann || f->type_ann->kind != IRON_NODE_TYPE_ANNOTATION)
        return false;
    Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)f->type_ann;
    return !ta->is_pointer && !ta->is_func && !ta->is_array &&
           !ta->is_tuple && !ta->is_weak_rc && !ta->is_rc;
}

/* The value of `obj.field = value`: a concrete implementor assigned to a
 * field of interface type is wrapped into the interface's tagged union, as
 * a store to an interface slot is (#727: it was stored as it is, which the
 * C compiler rejects). */
static void emit_set_field_value(Iron_StrBuf *sb, IronLIR_Func *fn, EmitCtx *ctx,
                                 IronLIR_Instr *instr) {
    Iron_Type *ot = emit_get_value_type(fn, instr->field.object);
    if (ot && ot->kind == IRON_TYPE_PTR) ot = ot->ptr.pointee;
    if (ot && ot->kind == IRON_TYPE_RC) ot = ot->rc.inner;
    Iron_Type *vt = emit_get_value_type(fn, instr->field.value);
    if (ot && ot->kind == IRON_TYPE_OBJECT && ot->object.decl && instr->field.field &&
        vt && vt->kind == IRON_TYPE_OBJECT && vt->object.decl && vt->object.decl->name) {
        Iron_ObjectDecl *od = ot->object.decl;
        for (int i = 0; i < od->field_count; i++) {
            Iron_Field *f = (Iron_Field *)od->fields[i];
            if (!f || !f->name || strcmp(f->name, instr->field.field) != 0) continue;
            Iron_Type *ft = f->resolved_type ? f->resolved_type : f->field_type_cached;
            if (ft && ft->kind == IRON_TYPE_INTERFACE && ft->interface.decl) {
                iron_strbuf_appendf(sb, "%s_from_%s(",
                                    emit_mangle_name(ft->interface.decl->name, ctx->arena),
                                    emit_c_user_identifier(vt->object.decl->name, ctx->arena));
                emit_iface_wrap_operand(sb, instr->field.value, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ")");
                return;
            }
            break;
        }
    }
    emit_expr_to_buf(sb, instr->field.value, fn, ctx, ctx->current_block_id, 0);
}

static void emit_construct_field_value(Iron_StrBuf *sb, IronLIR_Func *fn,
                                       EmitCtx *ctx, IronLIR_ValueId vid,
                                       bool field_is_value_slot,
                                       const Iron_Field *field,
                                       IronLIR_BlockId use_block_id,
                                       int depth) {
    /* A concrete implementor stored in an interface-typed field is wrapped
     * into the interface's tagged union. */
    Iron_Type *ft = field ? (field->resolved_type ? field->resolved_type
                                                  : field->field_type_cached) : NULL;
    Iron_Type *vt = emit_get_value_type(fn, vid);
    if (ft && vt && ft->kind == IRON_TYPE_INTERFACE && ft->interface.decl &&
        vt->kind == IRON_TYPE_OBJECT && vt->object.decl && vt->object.decl->name) {
        iron_strbuf_appendf(sb, "%s_from_%s(",
                            emit_mangle_name(ft->interface.decl->name, ctx->arena),
                            emit_c_user_identifier(vt->object.decl->name, ctx->arena));
        emit_iface_wrap_operand(sb, vid, fn, ctx, use_block_id, depth);
        iron_strbuf_appendf(sb, ")");
        return;
    }
    if (field_is_value_slot && emit_val_is_any_fat_ptr(fn, vid)) {
        const char *pt = emit_fat_ptr_pointee_type_c(fn, vid, ctx);
        if (pt) {
            iron_strbuf_appendf(sb, "(*((%s *)(", pt);
            emit_expr_to_buf(sb, vid, fn, ctx, use_block_id, depth);
            iron_strbuf_appendf(sb, ").addr))");
            return;
        }
    }
    emit_expr_to_buf(sb, vid, fn, ctx, use_block_id, depth);
}

/* Component i of a tuple construct: a concrete implementor in an
 * interface-typed component is wrapped into the interface's tagged union,
 * as for an object field (`val t: (Shape, Int) = (Sq(2), 5)`). */
static void emit_tuple_component_value(Iron_StrBuf *sb, IronLIR_Func *fn, EmitCtx *ctx,
                                       const IronLIR_Instr *instr, int i,
                                       IronLIR_BlockId use_block_id, int depth) {
    IronLIR_ValueId vid = instr->construct.field_vals[i];
    const Iron_Type *tt = instr->construct.type;
    Iron_Type *ct = tt && i < tt->tuple.elem_count ? tt->tuple.elem_types[i] : NULL;
    Iron_Type *vt = emit_get_value_type(fn, vid);
    if (ct && vt && ct->kind == IRON_TYPE_INTERFACE && ct->interface.decl &&
        vt->kind == IRON_TYPE_OBJECT && vt->object.decl && vt->object.decl->name) {
        iron_strbuf_appendf(sb, "%s_from_%s(",
                            emit_mangle_name(ct->interface.decl->name, ctx->arena),
                            emit_c_user_identifier(vt->object.decl->name, ctx->arena));
        emit_iface_wrap_operand(sb, vid, fn, ctx, use_block_id, depth);
        iron_strbuf_appendf(sb, ")");
        return;
    }
    emit_expr_to_buf(sb, vid, fn, ctx, use_block_id, depth);
}

/* ── Phase 37: value-TYPE-driven pointer classification for field access ────
 * Two field-access gaps closed (4.3 / 4.11 fixtures):
 *   - `*unchecked T` values reaching the STATEMENT-form GET_FIELD/SET_FIELD
 *     arms (the inline-expression arm at emit_expr_to_buf already handled
 *     them) are bare C `T*` locals — field access must use `->`.
 *   - CHECKED-pointer-typed values with no revealing producer instruction
 *     (function parameters have NULL value_table entries by design; LOADs of
 *     checked-ptr allocas carry only the type) are Iron_FatPtr C locals —
 *     field access must unwrap `.addr` exactly like the HEAP_ALLOC/ADDR_OF
 *     cases emit_val_is_any_fat_ptr covers.
 * NOTE: the parameter GENERATION-CHECK gap (see 4.11 polymorphic_dispatch
 * header, item 2 — a parameter's gen source is caller-dependent) is NOT
 * addressed here; the deref itself is merely made well-formed. */
static bool emit_val_is_unchecked_ptr_typed(IronLIR_Func *fn,
                                            IronLIR_ValueId vid) {
    Iron_Type *t = emit_get_value_type(fn, vid);
    return t && t->kind == IRON_TYPE_PTR && t->ptr.is_unchecked;
}
static bool emit_val_is_checked_ptr_typed(IronLIR_Func *fn,
                                          IronLIR_ValueId vid) {
    Iron_Type *t = emit_get_value_type(fn, vid);
    return t && t->kind == IRON_TYPE_PTR && !t->ptr.is_unchecked;
}
/* The address a call argument lends: the ADDR_OF behind a checked pointer
 * given to a `*T` parameter, or behind the optional built around it for a
 * `?*T` parameter (*optional is set). The place it names decides whether
 * the call pins a list and gives the pointer its own generation. */
static IronLIR_Instr *emit_lent_addr_arg(IronLIR_Func *fn, IronLIR_ValueId av,
                                         bool *optional) {
    *optional = false;
    IronLIR_Instr *ad = NULL;
    if (emit_val_is_checked_ptr_typed(fn, av)) {
        ad = emit_def_instr(fn, av);
    } else {
        Iron_Type *t = emit_get_value_type(fn, av);
        IronLIR_Instr *cast = emit_def_instr(fn, av);
        if (!t || t->kind != IRON_TYPE_NULLABLE || !t->nullable.inner ||
            t->nullable.inner->kind != IRON_TYPE_PTR || t->nullable.inner->ptr.is_unchecked ||
            !cast || cast->kind != IRON_LIR_CAST ||
            !emit_val_is_checked_ptr_typed(fn, cast->cast.value))
            return NULL;
        ad = emit_def_instr(fn, cast->cast.value);
        *optional = true;
    }
    return ad && ad->kind == IRON_LIR_ADDR_OF ? ad : NULL;
}
static const char *emit_checked_ptr_pointee_type_c(IronLIR_Func *fn,
                                                   IronLIR_ValueId vid,
                                                   EmitCtx *ctx) {
    Iron_Type *t = emit_get_value_type(fn, vid);
    if (t && t->kind == IRON_TYPE_PTR && !t->ptr.is_unchecked && t->ptr.pointee)
        return emit_type_to_c(t->ptr.pointee, ctx);
    return NULL;
}

/* Returns true when argument slot `i` of the LIR call `instr` targets an
 * arena.iron stub (Iron_arena_* — see ir_emit_arena_stub_glue in
 * emit_structs.c) whose parameter i expects the surface `Arena` handle.
 * The generic heap-pointer deref in the CALL arms deliberately skips EXTERN
 * callees (callee_ir_name stays NULL for them), so a heap-bound arena
 * receiver (Iron_FatPtr) would otherwise be passed raw to a glue function
 * that takes Iron_Arena_RT * — an incompatible-type C error. Keyed narrowly
 * on the stub name prefix + the resolved param type so no non-arena call
 * path changes behavior. */
static bool emit_call_param_is_arena(EmitCtx *ctx, IronLIR_Func *fn,
                                     IronLIR_Instr *instr, int i) {
    const char *nm = NULL;
    if (instr->call.func_decl) {
        nm = instr->call.func_decl->name;
    } else {
        IronLIR_ValueId fp = instr->call.func_ptr;
        if (fp != IRON_LIR_VALUE_INVALID &&
            fp < (IronLIR_ValueId)arrlen(fn->value_table) &&
            fn->value_table[fp] &&
            fn->value_table[fp]->kind == IRON_LIR_FUNC_REF) {
            nm = fn->value_table[fp]->func_ref.func_name;
        }
    }
    if (!nm || strncmp(nm, "arena_", 6) != 0) return false;
    IronLIR_Func *cf = emit_find_ir_func(ctx, nm);
    if (!cf || i >= cf->param_count) return false;
    Iron_Type *pt = cf->params[i].type;
    return pt && pt->kind == IRON_TYPE_OBJECT && pt->object.decl &&
           pt->object.decl->name &&
           strcmp(pt->object.decl->name, "Arena") == 0;
}

/* ── Capture-field assignment helper ─────────────────────────────────────── */

/* Emit the RHS of a capture field assignment, handling the stack-array case.
 *
 * When a small array literal is captured, the LIR value is a stack-repr array
 * (elem_type _vN[] = {...}; int64_t _vN_len = N;).  The env/ctx struct field
 * is declared as Iron_List_elem_type (the full runtime list struct).  A plain
 * `_env->field = _vN;` is a type error in C.  Instead we emit:
 *     _env->field = (Iron_List_int64_t){ .items = _vN, .count = _vN_len };
 * For non-array captures the call degenerates to just emitting the value name.
 *
 * cap_type is the Iron_Type of the capture (from CaptureEntry.type); may be NULL.
 */
/* A `val` capture whose env field is a copy the env owns: fixed up when
 * the env is filled and dropped with the env. Strings, closures and rc
 * handles are counted at the same places by their own calls; these are the
 * types that hold such values inline. A tuple was missing here (#1785): the
 * env held a bitwise copy of `(String, Int)` whose string the enclosing
 * function released at its end, and the closure or the task then read and
 * released freed memory. */
static bool capture_env_owns_copy(const Iron_Type *t) {
    if (!t) return false;
    return t->kind == IRON_TYPE_OBJECT || t->kind == IRON_TYPE_INTERFACE ||
           t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_ENUM ||
           t->kind == IRON_TYPE_TUPLE ||
           (t->kind == IRON_TYPE_ARRAY && t->array.is_bounded);
}

/* A spawned body's env owns a share of each captured string (#182):
 * released after the body ran, before the env block is freed. */
/* A val capture a spawned task must keep alive: an rc handle, or a Mutex,
 * Channel, RWLock or Arena, which the owning block destroys at its end
 * while a task that was never awaited may still use it (manual 7.1).
 * A weak handle counts too (#1785): the block that made it releases its
 * weak count at its end, and with the last strong handle gone that freed
 * the control block the task was about to upgrade.
 * Returns the kind: 'r' rc, 'k' weak rc, 'm' Mutex, 'c' Channel,
 * 'w' RWLock, 'a' Arena. */
static char spawn_shared_capture(const Iron_CaptureEntry *cap) {
    if (cap->is_mutable || cap->is_heap_handle || !cap->type) return 0;
    const Iron_Type *t = cap->type;
    if (t->kind == IRON_TYPE_RC) return 'r';
    if (t->kind == IRON_TYPE_WEAK_RC) return 'k';
    if (t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name) return 0;
    const char *n = t->object.decl->name;
    if (strcmp(n, "Arena") == 0) return 'a';
    if (!t->object.elem) return 0;
    if (strcmp(n, "Mutex") == 0) return 'm';
    if (strcmp(n, "Channel") == 0) return 'c';
    if (strcmp(n, "RWLock") == 0) return 'w';
    return 0;
}

static void emit_spawn_env_string_releases(Iron_StrBuf *sb, EmitCtx *ctx,
                                           const Iron_CaptureEntry *caps, int count) {
    for (int ci = 0; ci < count; ci++) {
        char shared = spawn_shared_capture(&caps[ci]);
        if (shared) {
            /* the task's reference, taken in emit_spawn_env_cell_retains */
            const char *f = cap_c_name(caps[ci].name, ctx);
            const char *esc = shared == 'm' || shared == 'c' || shared == 'w'
                ? emit_elem_c_escaped(ctx, caps[ci].type->object.elem) : NULL;
            if (shared == 'r') iron_strbuf_appendf(sb, "    iron_rc_release((void *)_e->%s);\n", f);
            else if (shared == 'k') iron_strbuf_appendf(sb, "    iron_weak_rc_release((void *)_e->%s);\n", f);
            else if (shared == 'a') iron_strbuf_appendf(sb, "    iron_arena_rt_destroy(_e->%s);\n", f);
            else if (shared == 'm') iron_strbuf_appendf(sb, "    Iron_Mutex_%s_destroy(&_e->%s);\n", esc, f);
            else if (shared == 'c') iron_strbuf_appendf(sb, "    Iron_Channel_%s_destroy(&_e->%s);\n", esc, f);
            else iron_strbuf_appendf(sb, "    Iron_RWLock_%s_destroy(&_e->%s);\n", esc, f);
            continue;
        }
        if (caps[ci].is_mutable && caps[ci].is_boxed) {
            /* the env's share of a captured var's cell (taken when the
             * task started, see emit_spawn_env_cell_retains) */
            bool cl = caps[ci].type && caps[ci].type->kind == IRON_TYPE_FUNC;
            iron_strbuf_appendf(sb, "    %s(_e->%s);\n",
                                cl ? "iron_cell_release_closure" : "iron_cell_release",
                                cap_c_name(caps[ci].name, ctx));
            continue;
        }
        if (caps[ci].is_mutable || !caps[ci].type) continue;
        if (caps[ci].type->kind == IRON_TYPE_STRING)
            iron_strbuf_appendf(sb, "    iron_string_release(&_e->%s);\n", cap_c_name(caps[ci].name, ctx));
        else if (caps[ci].type->kind == IRON_TYPE_FUNC)
            iron_strbuf_appendf(sb, "    iron_closure_release(_e->%s);\n", cap_c_name(caps[ci].name, ctx));
    }
}

/* A spawned task can outlive the block of a `var` it reads (a spawn that is
 * never awaited always may): like a closure env (#210), its env takes a
 * share of the var's cell, released when the task's env is freed. Without
 * it the block's end freed the cell while the task still read it. */
static void emit_spawn_env_cell_retains(Iron_StrBuf *sb, EmitCtx *ctx, int ind, unsigned env_id,
                                        const Iron_CaptureEntry *caps, int count) {
    for (int ci = 0; ci < count; ci++) {
        char shared = spawn_shared_capture(&caps[ci]);
        if (shared) {
            const char *f = cap_c_name(caps[ci].name, ctx);
            emit_indent(sb, ind);
            if (shared == 'r')
                iron_strbuf_appendf(sb, "iron_rc_retain((void *)_env_%u->%s);\n", env_id, f);
            else if (shared == 'k')
                iron_strbuf_appendf(sb, "iron_weak_rc_retain((void *)_env_%u->%s);\n", env_id, f);
            else if (shared == 'a')
                iron_strbuf_appendf(sb, "iron_arena_rt_retain(_env_%u->%s);\n", env_id, f);
            else if (shared == 'm')
                iron_strbuf_appendf(sb, "Iron_mutex_retain(_env_%u->%s);\n", env_id, f);
            else if (shared == 'c')
                iron_strbuf_appendf(sb, "Iron_channel_retain(_env_%u->%s);\n", env_id, f);
            else
                iron_strbuf_appendf(sb, "Iron_RWLock_%s_retain(_env_%u->%s);\n",
                                    emit_elem_c_escaped(ctx, caps[ci].type->object.elem), env_id, f);
            continue;
        }
        if (!caps[ci].is_mutable || !caps[ci].is_boxed) continue;
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "iron_cell_retain(_env_%u->%s);\n", env_id,
                            cap_c_name(caps[ci].name, ctx));
    }
}

/* ASCII case-insensitive string equality. */
static bool emit_ascii_caseeq(const char *a, const char *b) {
    for (; *a && *b; a++, b++) {
        char x = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char y = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (x != y) return false;
    }
    return *a == *b;
}

/* The value a `val` capture stores into an environment. Scalar copy
 * coalescing may hand the capture the variable's slot in place of a load
 * from it; a read-only parameter's slot is not declared (the parameter
 * stands for it), so name the parameter. */
static void emit_capture_val(Iron_StrBuf *sb, IronLIR_ValueId cap_vid, EmitCtx *ctx) {
    if (ctx->param_alias_ids) {
        ptrdiff_t pa = hmgeti(ctx->param_alias_ids, cap_vid);
        if (pa >= 0) {
            emit_val(sb, ctx->param_alias_ids[pa].value);
            return;
        }
    }
    emit_val(sb, cap_vid);
}

static void emit_capture_rhs(Iron_StrBuf *sb, IronLIR_ValueId cap_vid,
                              Iron_CaptureEntry *cap, EmitCtx *ctx) {
    /* Check if this is a stack-array value */
    IronLIR_ValueId sa_origin = get_stack_array_origin(ctx, cap_vid);
    if (sa_origin != IRON_LIR_VALUE_INVALID &&
        cap->type && cap->type->kind == IRON_TYPE_ARRAY) {
        /* Build the Iron_List struct type name, e.g. Iron_List_int64_t */
        Iron_Type *arr_type = cap->type; /* already [T] */
        const char *list_type = emit_type_to_c(arr_type, ctx);
        /* Emit compound-literal: (Iron_List_T){ .items = _vN, .count = _vN_len } */
        iron_strbuf_appendf(sb, "(%s){ .items = ", list_type);
        emit_val(sb, cap_vid);
        iron_strbuf_appendf(sb, ", .count = ");
        emit_val(sb, cap_vid);
        iron_strbuf_appendf(sb, "_len }");
    } else {
        emit_capture_val(sb, cap_vid, ctx);
    }
}

/* DIV-01 constant-divisor fast path (2026-07 remediation): when a division's
 * divisor is a compile-time CONST_INT, the b==0 / b==-1 outcomes are decidable
 * here, so the emitter can bypass the iron_idiv64/iron_udiv64 runtime helper:
 *   - b constant nonzero, != -1 → raw C `/` / `%` (cannot trap: b != 0, and
 *     INT64_MIN / b is representable for every b outside {0, -1})
 *   - b constant == -1 (signed) → the helper's wrap-safe forms verbatim:
 *     DIV: (int64_t)(0u - (uint64_t)a)   MOD: 0
 *   - b constant == 0 → keep the helper (guaranteed clean panic at runtime)
 * Runtime-valued divisors always keep the guarded helper. Returns true and
 * fills *out when vid's producer is a visible CONST_INT. */
static bool emit_divisor_const_int(IronLIR_Func *fn, IronLIR_ValueId vid,
                                   int64_t *out) {
    if (vid == IRON_LIR_VALUE_INVALID) return false;
    if (vid >= (IronLIR_ValueId)arrlen(fn->value_table)) return false;
    IronLIR_Instr *p = fn->value_table[vid];
    if (!p || p->kind != IRON_LIR_CONST_INT) return false;
    if (out) *out = p->const_int.value;
    return true;
}

/* ── Module-global slot helpers (2026-07 remediation) ─────────────────────── */

/* When vid is a per-function GLOBAL SLOT alloca (alloca.global_name set by
 * hir_to_lir's get_global_slot), returns the global's surface name; else NULL.
 * The slot is emitted as `<ctype> *_vN = &Iron_g_<name>;`, so:
 *   LOAD  through it reads  `*_vN`  (the static's current value),
 *   STORE through it writes `*_vN = ...`,
 *   self_by_addr / args_by_addr call args pass `_vN` verbatim (it already IS
 *   the static's address — prefixing `&` would yield T**). */
static const char *emit_vid_global_slot(IronLIR_Func *fn, IronLIR_ValueId vid) {
    if (vid == IRON_LIR_VALUE_INVALID) return NULL;
    if ((ptrdiff_t)vid >= arrlen(fn->value_table)) return NULL;
    IronLIR_Instr *in = fn->value_table[vid];
    if (!in || in->kind != IRON_LIR_ALLOCA) return NULL;
    return in->alloca.global_name;
}

static const char *emit_local_decl_type(IronLIR_Func *fn, IronLIR_Instr *instr,
                                        Iron_Type *t, EmitCtx *ctx);
static Iron_Type *emit_value_c_type(IronLIR_Func *fn, IronLIR_Instr *instr);

/* The C type of a value's local declared at the function entry. A heap or
 * arena allocation is an Iron_FatPtr handle whatever its object type. */
static const char *emit_hoisted_decl_type(IronLIR_Func *fn, IronLIR_Instr *in,
                                          EmitCtx *ctx) {
    if (in->kind == IRON_LIR_HEAP_ALLOC || in->kind == IRON_LIR_ARENA_ALLOC)
        return emit_debug_fatptr(ctx, emit_type_to_c(in->type, ctx));
    if (in->kind == IRON_LIR_ADDR_OF)
        return emit_debug_fatptr(ctx, emit_fat_ptr_pointee_type_c(fn, in->id, ctx));
    return emit_local_decl_type(fn, in, emit_value_c_type(fn, in), ctx);
}

/* The C type of the local holding instr's value. A LOAD of an rc, heap or
 * arena slot holds what the slot holds (a pointer or an Iron_FatPtr handle,
 * not the object), and a LOAD of a global slot is typed from the global.
 * The declaration at the definition site and a declaration hoisted to the
 * function entry (the value is used in an earlier block, or inside a
 * structured loop) must agree. */
static Iron_Type *emit_value_c_type(IronLIR_Func *fn, IronLIR_Instr *instr) {
    if (instr->kind != IRON_LIR_LOAD) return instr->type;
    Iron_Type *load_c_type = instr->type;
    IronLIR_ValueId ptr = instr->load.ptr;
    IronLIR_Instr *slot = (ptr != IRON_LIR_VALUE_INVALID &&
                           ptr < (IronLIR_ValueId)arrlen(fn->value_table))
                          ? fn->value_table[ptr] : NULL;
    if (!slot || slot->kind != IRON_LIR_ALLOCA || !slot->alloca.alloc_type)
        return load_c_type;
    /* Alloca holds a pointer: use the alloca's RC type for C type */
    if (slot->alloca.alloc_type->kind == IRON_TYPE_RC)
        load_c_type = slot->alloca.alloc_type;
    /* heap / arena binding slot: the load reads the Iron_FatPtr handle */
    if (emit_slot_is_heap_handle(fn, ptr, instr->type))
        load_c_type = slot->alloca.alloc_type;
    /* Module-global slot: the load copies the static's value */
    if (slot->alloca.global_name)
        load_c_type = slot->alloca.alloc_type;
    return load_c_type;
}

/* C identifier of the file-scope static backing module global `name`.
 * Distinct `Iron_g_` prefix so a global named e.g. `Color` cannot collide
 * with the `Iron_Color` typedef. Arena-owned. */
static const char *emit_global_static_name(EmitCtx *ctx, const char *name) {
    const char *c_name = emit_c_user_identifier(name, ctx->arena);
    size_t len = 7 /* "Iron_g_" */ + strlen(c_name) + 1;
    char *s = (char *)iron_arena_alloc(ctx->arena, len, 1);
    if (!s) iron_oom_abort("emit_c.c:emit_global_static_name");
    snprintf(s, len, "Iron_g_%s", c_name);
    return s;
}

/* A C string literal of `s` (Iron decodes escapes, so `s` holds raw bytes). */
static void emit_c_string_literal(Iron_StrBuf *sb, const char *s, size_t n) {
    iron_strbuf_appendf(sb, "\"");
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        switch (ch) {
            case '\n': iron_strbuf_appendf(sb, "\\n");  break;
            case '\r': iron_strbuf_appendf(sb, "\\r");  break;
            case '\t': iron_strbuf_appendf(sb, "\\t");  break;
            case '\\': iron_strbuf_appendf(sb, "\\\\"); break;
            case '"':  iron_strbuf_appendf(sb, "\\\""); break;
            case '?':  iron_strbuf_appendf(sb, "\\?");  break;  /* no trigraphs */
            default:
                if (ch < 0x20 || ch == 0x7f) iron_strbuf_appendf(sb, "\\%03o", ch);
                else iron_strbuf_appendf(sb, "%c", (int)ch);
                break;
        }
    }
    iron_strbuf_appendf(sb, "\"");
}

/* The initializer of an Iron_String whose bytes are static data: the heap
 * layout, marked interned (never counted, never freed). A text of 23
 * bytes or less is written this way too and not inline: the bytes of an
 * inline string live in each copy of the value, so `"abc".bytes()` was a
 * view into whichever temporary held the copy, dead when a function
 * returned the view (#2714). `c_text` is the text already escaped for C,
 * or NULL to escape `text` here. The count of characters is the one
 * iron_string_from_cstr would cache. A short text is padded with zero
 * bytes to the size of the inline buffer, so that a reader of whole
 * words finds as many bytes behind a short string as it always did. */
static void emit_static_string(Iron_StrBuf *sb, const char *text, size_t n, const char *c_text) {
    uint32_t cp = 0;
    for (size_t i = 0; i < n; cp++) {
        unsigned char ch = (unsigned char)text[i];
        i += (ch & 0x80) == 0x00 ? 1 : (ch & 0xE0) == 0xC0 ? 2 : (ch & 0xF0) == 0xE0 ? 3 : 4;
    }
    iron_strbuf_appendf(sb, "{ .heap = { .data = (char *)");
    if (c_text) iron_strbuf_appendf(sb, "\"%s\"", c_text);
    else emit_c_string_literal(sb, text, n);
    if (n < 23) {
        iron_strbuf_appendf(sb, " \"");
        for (size_t i = n; i < 23; i++) iron_strbuf_appendf(sb, "\\0");
        iron_strbuf_appendf(sb, "\"");
    }
    iron_strbuf_appendf(sb, ", .byte_length = %zuu, .codepoint_count = %uu, .flags = 0x03 } }", n, cp);
}

/* The C constant for one element of a constant global of Iron type `t`. */
static void emit_gconst_value(Iron_StrBuf *sb, EmitCtx *ctx, const Iron_Type *t,
                              const IronLIR_GConst *c) {
    switch (c->kind) {
    case IRON_LIR_GCONST_BOOL:
        iron_strbuf_appendf(sb, "%s", c->i ? "true" : "false");
        return;
    case IRON_LIR_GCONST_STRING: {
        /* An Iron_String constant: a heap string marked interned (never
         * counted, never freed) that points at static bytes, whatever its
         * length (see emit_static_string). */
        emit_static_string(sb, c->s, c->slen, NULL);
        return;
    }
    case IRON_LIR_GCONST_FLOAT:
    case IRON_LIR_GCONST_INT:
        break;
    }
    const char *ct = emit_type_to_c(t, ctx);
    if (t->kind == IRON_TYPE_FLOAT || t->kind == IRON_TYPE_FLOAT32 ||
        t->kind == IRON_TYPE_FLOAT64) {
        double f = c->kind == IRON_LIR_GCONST_FLOAT ? c->f : (double)c->i;
        iron_strbuf_appendf(sb, "(%s)%a", ct, f);   /* hex float: exact */
        return;
    }
    iron_strbuf_appendf(sb, "(%s)UINT64_C(%llu)", ct, (unsigned long long)(uint64_t)c->i);
}

void emit_module_global_decl(Iron_StrBuf *sb, EmitCtx *ctx, const IronLIR_Global *g) {
    const char *ct = emit_type_to_c(g->type, ctx);
    const char *nm = emit_global_static_name(ctx, g->name);
    if (g->is_library_decl) {
        /* Defined in the library's archive, which initializes and drops it. */
        iron_strbuf_appendf(sb, "extern %s %s; /* library global '%s' (%s) */\n",
                            ct, nm, g->name, g->is_mutable ? "var" : "val");
        return;
    }
    /* A `pub` global of a library archive is linked by name by the programs
     * that use the stub (#1612). They declare it `extern T`, whatever its
     * initializer, so its definition is not `const` either. */
    bool exported = g->is_pub && iron_lir_archive_abi();
    const char *storage = exported ? "" : "static ";
    const char *konst = exported ? "" : "static const ";
    if (!g->is_const) {
        iron_strbuf_appendf(sb, "%s%s %s; /* module global '%s' (%s) */\n",
                            storage, ct, nm, g->name, g->is_mutable ? "var" : "val");
        return;
    }
    const Iron_Type *t = g->type;
    if (t->kind != IRON_TYPE_ARRAY) {
        iron_strbuf_appendf(sb, "%s%s %s = ", konst, ct, nm);
        emit_gconst_value(sb, ctx, t, &g->const_vals[0]);
        iron_strbuf_appendf(sb, "; /* module global '%s' (val, constant) */\n", g->name);
        return;
    }
    const Iron_Type *et = t->array.elem;
    const char *ect = emit_type_to_c(et, ctx);
    if (t->array.is_bounded && t->array.size >= 0) {
        /* Fixed array / bounded vector in its inline form (emit_type_to_c's
         * test): Iron_BVec { len, data[N] }. */
        iron_strbuf_appendf(sb, "%s%s %s = { .len = %d, .data = {", konst, ct, nm,
                            g->const_count);
        for (int i = 0; i < g->const_count; i++) {
            iron_strbuf_appendf(sb, i ? ", " : " ");
            emit_gconst_value(sb, ctx, et, &g->const_vals[i]);
        }
        iron_strbuf_appendf(sb, " } }; /* module global '%s' (val, constant) */\n", g->name);
        return;
    }
    /* List: the elements in a static const array, the list header pointing
     * at them (a `val` list is never grown, shrunk, written or freed). */
    char abuf[16];
    const char *align = list_align_c(t->array.storage_align, abuf);
    if (g->const_count > 0) {
        if (t->array.storage_align) iron_strbuf_appendf(sb, "_Alignas(%s) ", align);
        iron_strbuf_appendf(sb, "static const %s %s__items[%d] = {", ect, nm, g->const_count);
        for (int i = 0; i < g->const_count; i++) {
            iron_strbuf_appendf(sb, i ? ", " : " ");
            emit_gconst_value(sb, ctx, et, &g->const_vals[i]);
        }
        iron_strbuf_appendf(sb, " };\n");
        iron_strbuf_appendf(sb, "%s%s %s = { .items = (%s *)%s__items, "
                                ".count = %d, .capacity = %d, .storage_align = %s }; "
                                "/* module global '%s' (val, constant) */\n",
                            konst, ct, nm, ect, nm, g->const_count, g->const_count, align, g->name);
    } else {
        iron_strbuf_appendf(sb, "%s%s %s = { .items = NULL, .count = 0, "
                                ".capacity = 0, .storage_align = %s }; /* module global '%s' (val, constant) */\n",
                            konst, ct, nm, align, g->name);
    }
}

/* ── Pointer-receiver argument emission ────────────────────────────────────── */

void emit_expr_to_buf(Iron_StrBuf *sb, IronLIR_ValueId vid,
                       IronLIR_Func *fn, EmitCtx *ctx,
                       IronLIR_BlockId use_block_id, int depth);

/* The instruction that defines `vid` in the current function's blocks.
 * fn->value_table can alias a promoted slot's LOAD to the stored value (the
 * SSA pass does this for interface-array slots), which hides that the
 * value is a load of a binding. Code that needs the binding's storage (a
 * pointer receiver, a field write) asks this map for the real definition.
 * Rebuilt at the start of each emit_func_body. */
static IronLIR_Instr **g_def_instrs;
static ptrdiff_t       g_def_instrs_len;

static void emit_build_def_instrs(IronLIR_Func *fn) {
    free(g_def_instrs);
    g_def_instrs = NULL;
    g_def_instrs_len = arrlen(fn->value_table);
    if (g_def_instrs_len <= 0) return;
    g_def_instrs = (IronLIR_Instr **)calloc((size_t)g_def_instrs_len,
                                            sizeof(IronLIR_Instr *));
    if (!g_def_instrs) iron_oom_abort("emit_c.c:emit_build_def_instrs");
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in && in->id != IRON_LIR_VALUE_INVALID &&
                (ptrdiff_t)in->id < g_def_instrs_len)
                g_def_instrs[in->id] = in;
        }
    }
}

static IronLIR_Instr *emit_def_instr(IronLIR_Func *fn, IronLIR_ValueId vid) {
    if (vid == IRON_LIR_VALUE_INVALID || (ptrdiff_t)vid >= arrlen(fn->value_table))
        return NULL;
    if (g_def_instrs && (ptrdiff_t)vid < g_def_instrs_len && g_def_instrs[vid])
        return g_def_instrs[vid];
    return fn->value_table[vid];
}

/* Emit a C expression that is a POINTER to the storage `vid` names, for a
 * call whose target takes its receiver by pointer (self_by_addr). The point
 * is to never hand the callee the address of a temporary copy: a mutating
 * method must write into the binding, field, capture or pointee the source
 * program named. Handles, in order:
 *   - the enclosing pointer-receiver method's own `self` (already `T *`)
 *   - a module-global slot (already the static's address)
 *   - a var-capture alias slot (`_e->x` is the pointer; val captures live
 *     inline in the env, so `&_e->x`)
 *   - a plain alloca (`&_vN`)
 *   - a LOAD from a value-typed alloca (recurse on the slot)
 *   - rc / heap / arena pointees (`T *` verbatim, or `((T *)fat.addr)`)
 *   - a GET_FIELD chain (`&((*<lvalue>).field)` / `&(ptr->field)`)
 * and otherwise falls back to `&<expr>`, which is the old behavior. */
static bool emit_vid_is_storage_path(IronLIR_Func *fn, IronLIR_ValueId vid);

/* A CAST from T? to T: reading the payload of a null-checked binding. */
/* A narrowing view of an interface binding (#179): a CAST from I or I? to
 * one of I's implementors. Reports the implementor's name and whether the
 * source is an optional. */
static bool emit_is_iface_object_view(IronLIR_Func *fn, IronLIR_Instr *in,
                                      const char **out_iface, const char **out_impl,
                                      bool *out_nullable) {
    if (!in || in->kind != IRON_LIR_CAST || !in->cast.target_type) return false;
    Iron_Type *dst = in->cast.target_type;
    if (dst->kind != IRON_TYPE_OBJECT || !dst->object.decl || !dst->object.decl->name)
        return false;
    Iron_Type *src = emit_get_value_type(fn, in->cast.value);
    bool snull = src && src->kind == IRON_TYPE_NULLABLE;
    if (snull) src = src->nullable.inner;
    if (!src || src->kind != IRON_TYPE_INTERFACE || !src->interface.decl) return false;
    if (out_iface) *out_iface = src->interface.decl->name;
    if (out_impl) *out_impl = dst->object.decl->name;
    if (out_nullable) *out_nullable = snull;
    return true;
}

static bool emit_is_optional_unwrap(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (!in || in->kind != IRON_LIR_CAST || !in->cast.target_type ||
        in->cast.target_type->kind == IRON_TYPE_NULLABLE) return false;
    if (emit_is_iface_object_view(fn, in, NULL, NULL, NULL)) return false;
    Iron_Type *src = emit_get_value_type(fn, in->cast.value);
    return src && src->kind == IRON_TYPE_NULLABLE;
}

/* `v[i]` on a View / ViewMut: the element at v.ptr[i], checked against
 * v.len unless the bounds pass proved the check redundant. Writes `V.ptr[idx]`
 * (the caller adds ` = value` or uses it as an expression). */
static void emit_view_elem(Iron_StrBuf *sb, IronLIR_Func *fn, EmitCtx *ctx,
                           IronLIR_Instr *instr, IronLIR_BlockId bid, int depth) {
    emit_expr_to_buf(sb, instr->index.array, fn, ctx, bid, depth);
    if (instr->index.bounds_elide) {
        iron_strbuf_appendf(sb, ".ptr[");
        emit_expr_to_buf(sb, instr->index.index, fn, ctx, bid, depth);
        iron_strbuf_appendf(sb, "]");
        return;
    }
    iron_strbuf_appendf(sb, ".ptr[iron_bounds_idx(");
    emit_expr_to_buf(sb, instr->index.index, fn, ctx, bid, depth);
    iron_strbuf_appendf(sb, ", ");
    emit_expr_to_buf(sb, instr->index.array, fn, ctx, bid, depth);
    iron_strbuf_appendf(sb, ".len, IRON_SITE)]");
}

/* The index of GET_INDEX `in` into a list with columns, checked like any
 * other element access: `count_of` receives the list expression. */
static void emit_column_index(Iron_StrBuf *sb, IronLIR_Func *fn, EmitCtx *ctx,
                              IronLIR_Instr *in, IronLIR_BlockId block,
                              const char *count_expr) {
    if (in->index.bounds_elide) {
        emit_expr_to_buf(sb, in->index.index, fn, ctx, block, 0);
        return;
    }
    iron_strbuf_appendf(sb, in->index.bounds_unchecked ? "IRON_UNCHECKED_IDX("
                                                        : "iron_bounds_idx(");
    emit_expr_to_buf(sb, in->index.index, fn, ctx, block, 0);
    iron_strbuf_appendf(sb, ", ");
    if (count_expr) {
        iron_strbuf_appendf(sb, "%s", count_expr);
    } else {
        emit_expr_to_buf(sb, in->index.array, fn, ctx, block, 0);
        iron_strbuf_appendf(sb, ".count");
    }
    iron_strbuf_appendf(sb, ", IRON_SITE)");
}

/* `&ps[i].field` for a list with columns: the address inside the field's
 * column (or inside the element, for a list holding whole elements). A
 * dotted name reaches into the member it starts with (`_base.x`). */
static void emit_receiver_addr(Iron_StrBuf *sb, IronLIR_Func *fn, EmitCtx *ctx,
                               IronLIR_ValueId vid, IronLIR_BlockId use_block_id);

static const char *column_object(EmitCtx *ctx, Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_OBJECT || !ctx->soa_object_types) return NULL;
    const char *name = emit_type_to_c(t, ctx);
    return shgeti(ctx->soa_object_types, name) >= 0 ? name : NULL;
}

/* A lent SoA row is materialized from its columns at the point of a value read. */
static void emit_read_place(Iron_StrBuf *sb, EmitCtx *ctx, Iron_Type *type,
                            IronLIR_ValueId pointer) {
    const char *row = column_object(ctx, type);
    if (row) iron_strbuf_appendf(sb, "Iron_List_%s_read_ref(", row);
    else iron_strbuf_appendf(sb, "(*");
    emit_val(sb, pointer);
    iron_strbuf_appendf(sb, ")");
}

static bool emit_lent_row_field(Iron_StrBuf *sb, IronLIR_Func *fn, EmitCtx *ctx,
                                IronLIR_ValueId obj, const char *field, IronLIR_BlockId block) {
    Iron_Type *t = emit_get_value_type(fn, obj);
    bool pointer = t && t->kind == IRON_TYPE_PTR;
    const char *name = column_object(ctx, pointer ? t->ptr.pointee : t);
    if (!name || !field) return false;
    IronLIR_Instr *in = emit_def_instr(fn, obj);
    IronLIR_Instr *slot = in && in->kind == IRON_LIR_LOAD ? emit_def_instr(fn, in->load.ptr) : in;
    bool ref_slot = slot && slot->kind == IRON_LIR_ALLOCA &&
                    (slot->alloca.reference_param || hmgeti(ctx->capture_alias_map, slot->id) >= 0);
    if (!pointer && !ref_slot && !(fn->is_mut_receiver_method && obj == 1)) return false;
    const char *dot = strchr(field, '.');
    const char *head = dot ? iron_arena_strdup(ctx->arena, field, (size_t)(dot - field)) : field;
    if (dot) iron_strbuf_appendf(sb, "&((*");
    iron_strbuf_appendf(sb, "Iron_List_%s_ref_%s(", name, emit_c_user_identifier(head, ctx->arena));
    if (pointer) {
        iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, obj, fn, ctx, block, 0);
        iron_strbuf_appendf(sb, t->ptr.is_unchecked ? ")" : ").addr");
    } else {
        emit_receiver_addr(sb, fn, ctx, obj, block);
    }
    iron_strbuf_appendf(sb, ")");
    if (dot) iron_strbuf_appendf(sb, ").%s)", emit_c_user_member_path(dot + 1, ctx->arena));
    return true;
}

static bool emit_column_field_addr(Iron_StrBuf *sb, IronLIR_Func *fn,
                                    EmitCtx *ctx, IronLIR_ValueId obj,
                                    const char *field, IronLIR_BlockId block) {
    if (emit_lent_row_field(sb, fn, ctx, obj, field, block)) return true;
    IronLIR_Instr *in = emit_def_instr(fn, obj);
    if (!in || in->kind != IRON_LIR_GET_INDEX || !field) return false;
    if (ctx->split_collection_ids &&
        hmgeti(ctx->split_collection_ids, in->index.array) >= 0) return false;
    Iron_Type *at = emit_get_value_type(fn, in->index.array);
    if (!emit_list_has_columns(ctx, at)) return false;
    /* a list kept as a C array on the stack has no header */
    if (get_stack_array_origin(ctx, in->index.array) != IRON_LIR_VALUE_INVALID) return false;
    const char *dot = strchr(field, '.');
    int head = dot ? (int)(dot - field) : (int)strlen(field);
    const char *head_raw = iron_arena_strdup(ctx->arena, field, (size_t)head);
    if (!head_raw) iron_oom_abort("emit_c.c:emit_column_field_addr");
    const char *head_c = emit_c_user_identifier(head_raw, ctx->arena);
    if (dot) iron_strbuf_appendf(sb, "&((*");
    iron_strbuf_appendf(sb, "%s_field_%s(", emit_type_to_c(at, ctx), head_c);
    emit_expr_to_buf(sb, in->index.array, fn, ctx, block, 0);
    iron_strbuf_appendf(sb, ", ");
    emit_column_index(sb, fn, ctx, in, block, NULL);
    iron_strbuf_appendf(sb, ")");
    if (dot) iron_strbuf_appendf(sb, ").%s)",
                                 emit_c_user_member_path(dot + 1, ctx->arena));
    return true;
}

static void emit_place_addr(Iron_StrBuf *sb, IronLIR_Func *fn, EmitCtx *ctx,
                            IronLIR_ValueId vid, IronLIR_BlockId use_block_id, bool pointer_slot) {
    {
        /* The payload of a null-checked T? binding is addressed inside the
         * binding's own storage, so a mutating call or field write reaches
         * the binding rather than an unwrapped copy. */
        IronLIR_Instr *uw = emit_def_instr(fn, vid);
        /* A narrowed interface binding: address the implementor's payload
         * inside the binding (a boxed payload is already a pointer). */
        const char *vi_iface = NULL, *vi_impl = NULL;
        bool vi_null = false;
        if (emit_is_iface_object_view(fn, uw, &vi_iface, &vi_impl, &vi_null) &&
            emit_vid_is_storage_path(fn, uw->cast.value)) {
            Iron_IfaceEntry *ve = ctx->iface_reg ? iron_iface_lookup(ctx->iface_reg, vi_iface) : NULL;
            if (ve && !iface_impl_alive(ve, vi_impl)) {
                /* never constructed: unreachable code */
                iron_strbuf_appendf(sb, "((%s *)NULL)", emit_mangle_name(vi_impl, ctx->arena));
                return;
            }
            iron_strbuf_appendf(sb, "%s_ref_%s(", emit_mangle_name(vi_iface, ctx->arena),
                                emit_c_user_identifier(vi_impl, ctx->arena));
            if (vi_null) iron_strbuf_appendf(sb, "&(");
            emit_receiver_addr(sb, fn, ctx, uw->cast.value, use_block_id);
            iron_strbuf_appendf(sb, vi_null ? ")->value)" : ")");
            return;
        }
        if (emit_is_optional_unwrap(fn, uw) && uw->cast.target_type->kind == IRON_TYPE_RC) {
            /* The optional stores the rc handle. Its value already points to
             * the object, including when the optional is a field or capture. */
            emit_expr_to_buf(sb, vid, fn, ctx, use_block_id, 0);
            return;
        }
        if (emit_is_optional_unwrap(fn, uw) &&
            emit_vid_is_storage_path(fn, uw->cast.value)) {
            iron_strbuf_appendf(sb, "&((*");
            emit_receiver_addr(sb, fn, ctx, uw->cast.value, use_block_id);
            iron_strbuf_appendf(sb, ").value)");
            return;
        }
    }
    if (fn->is_mut_receiver_method && vid == 1) {
        emit_val(sb, vid);
        return;
    }
    if (emit_vid_global_slot(fn, vid)) {
        emit_val(sb, vid);
        return;
    }
    IronLIR_Instr *in = emit_def_instr(fn, vid);
    if (in && in->kind == IRON_LIR_ALLOCA && in->alloca.source_param) {
        /* (Not const here: the runtime's view makers take a plain pointer,
         * and a view of a parameter that is not `var` is read-only.) */
        iron_strbuf_appendf(sb, "((%s *)_iron_src_%u)", emit_type_to_c(in->alloca.alloc_type, ctx),
                            (unsigned)in->alloca.reference_param);
        return;
    }
    if (in && in->kind == IRON_LIR_ALLOCA && in->alloca.reference_param) {
        emit_val(sb, in->alloca.reference_param);
        return;
    }
    if (in && in->kind == IRON_LIR_ALLOCA && ctx->param_alias_ids) {
        /* A read-only parameter's alias slot is not declared: address the
         * parameter itself (the mutating receiver's self is already a
         * pointer). */
        ptrdiff_t pa = hmgeti(ctx->param_alias_ids, vid);
        if (pa >= 0) {
            IronLIR_ValueId pv = ctx->param_alias_ids[pa].value;
            if (!(fn->is_mut_receiver_method && pv == 1)) iron_strbuf_appendf(sb, "&");
            emit_val(sb, pv);
            return;
        }
    }
    if (in && in->kind == IRON_LIR_ALLOCA) {
        /* Split-loop body: the loop variable's slot is dead storage; the
         * per-branch item variable is the element. */
        if (ctx->in_split_loop &&
            ctx->split_loop_var_alloca != IRON_LIR_VALUE_INVALID &&
            vid == ctx->split_loop_var_alloca) {
            iron_strbuf_appendf(sb, "&");
            emit_val(sb, ctx->split_loop_item_vid);
            return;
        }
        if (ctx->capture_alias_map) {
            ptrdiff_t ca_idx = hmgeti(ctx->capture_alias_map, vid);
            if (ca_idx >= 0) {
                int ci = ctx->capture_alias_map[ca_idx].value;
                Iron_CaptureEntry *cap = &ctx->current_captures[ci];
                if (cap->is_heap_handle && cap->type) {
                    iron_strbuf_appendf(sb, "((%s *)(%s_e->%s).addr)",
                                        emit_type_to_c(cap->type, ctx),
                                        cap->is_mutable ? "*" : "", cap_c_name(cap->name, ctx));
                    return;
                }
                iron_strbuf_appendf(sb, "%s_e->%s",
                                    cap->is_mutable || cap->is_borrowed ? "" : "&",
                                    cap_c_name(cap->name, ctx));
                return;
            }
        }
        /* The variable of a round that started under a method running on
         * its element is the element where it lies (#2473): a place
         * inside the variable (a list of a narrowed variable given to a
         * built-in by its address, the view of a type match arm) is that
         * place of the element. `_fd` refers to the element in the form
         * a `var` parameter of interface type is given, which whatever
         * addresses a part through an interface value understands
         * (`<I>_ref_<T>`, `<I>_read_ref`). */
        IronLIR_Instr *rel = ctx->round_var_raw ? NULL : emit_round_var_element(ctx, vid);
        if (rel) {
            iron_strbuf_appendf(sb, "(_fr%u ? &_fd%u : &", (unsigned)rel->id, (unsigned)rel->id);
            emit_val(sb, vid);
            iron_strbuf_appendf(sb, ")");
            return;
        }
        iron_strbuf_appendf(sb, "&");
        emit_val(sb, vid);
        return;
    }
    if (in && in->kind == IRON_LIR_LOAD) {
        IronLIR_ValueId p = in->load.ptr;
        /* Split-loop body: the loop variable's slot is dead storage; the
         * per-branch item variable is the element. */
        if (ctx->in_split_loop &&
            ctx->split_loop_var_alloca != IRON_LIR_VALUE_INVALID &&
            p == ctx->split_loop_var_alloca) {
            iron_strbuf_appendf(sb, "&");
            emit_val(sb, ctx->split_loop_item_vid);
            return;
        }
        IronLIR_Instr *pin = (p != IRON_LIR_VALUE_INVALID &&
                              (ptrdiff_t)p < arrlen(fn->value_table))
                             ? fn->value_table[p] : NULL;
        if (pin && pin->kind == IRON_LIR_ALLOCA && pin->alloca.alloc_type &&
            pin->alloca.alloc_type->kind != IRON_TYPE_RC &&
            pin->alloca.alloc_type->kind != IRON_TYPE_WEAK_RC &&
            pin->alloca.alloc_type->kind != IRON_TYPE_PTR) {
            emit_receiver_addr(sb, fn, ctx, p, use_block_id);
            return;
        }
    }
    {
        /* A receiver reached through a pointer value (`p.m()`, p: *T):
         * the pointee is the storage. */
        Iron_Type *pvt = emit_get_value_type(fn, vid);
        if (!pointer_slot && pvt && pvt->kind == IRON_TYPE_PTR && pvt->ptr.pointee &&
            (pvt->ptr.pointee->kind == IRON_TYPE_OBJECT ||
             pvt->ptr.pointee->kind == IRON_TYPE_INTERFACE) &&
            !(in && in->kind == IRON_LIR_ALLOCA)) {
            if (pvt->ptr.is_unchecked) {
                emit_expr_to_buf(sb, vid, fn, ctx, use_block_id, 0);
            } else {
                iron_strbuf_appendf(sb, "((%s *)(", emit_type_to_c(pvt->ptr.pointee, ctx));
                emit_expr_to_buf(sb, vid, fn, ctx, use_block_id, 0);
                iron_strbuf_appendf(sb, ").addr)");
            }
            return;
        }
    }
    /* (A load of a heap binding's slot is its Iron_FatPtr handle too: the
     * slot is never promoted to SSA, so the load is not the allocation.) */
    if (emit_val_is_heap_ptr(fn, vid) || emit_val_is_heap_fat_ptr(fn, vid)) {
        if (emit_val_is_heap_fat_ptr(fn, vid)) {
            const char *pointee = emit_fat_ptr_pointee_type_c(fn, vid, ctx);
            iron_strbuf_appendf(sb, "((%s *)(", pointee ? pointee : "void");
            emit_expr_to_buf(sb, vid, fn, ctx, use_block_id, 0);
            iron_strbuf_appendf(sb, ").addr)");
            return;
        }
        emit_expr_to_buf(sb, vid, fn, ctx, use_block_id, 0);
        return;
    }
    if (in && in->kind == IRON_LIR_GET_INDEX) {
        const char *iface = hmget(ctx->split_collection_ids, in->index.array);
        if (iface && shgeti(ctx->iface_elem_lent, iface) >= 0) {
            iron_strbuf_appendf(sb, "&(%s){ .tag = IRON_IFACE_ROW, .data._iron_source = &(IronIfaceRow){ ", iface);
            emit_receiver_addr(sb, fn, ctx, in->index.array, use_block_id);
            iron_strbuf_appendf(sb, ", ");
            emit_expr_to_buf(sb, in->index.index, fn, ctx, use_block_id, 0);
            iron_strbuf_appendf(sb, " } }");
            return;
        }
    }
    if (in && in->kind == IRON_LIR_GET_INDEX &&
        !(ctx->split_collection_ids &&
          hmgeti(ctx->split_collection_ids, in->index.array) >= 0)) {
        /* An element of a bounded vector held in storage (a slot, a field
         * reached through a pointer): the vector is a value struct, so a
         * loaded copy of it is not where the element lives; address it
         * inside the vector's own storage. */
        Iron_Type *at = emit_get_value_type(fn, in->index.array);
        if (emit_list_has_columns(ctx, at) &&
            get_stack_array_origin(ctx, in->index.array) == IRON_LIR_VALUE_INVALID) {
            /* A whole-row loan resolves each access through its backing columns. */
            char b[32], cnt[64];
            snprintf(b, sizeof(b), "_sb%u", (unsigned)in->id);
            snprintf(cnt, sizeof(cnt), "%s_l->count", b);
            iron_strbuf_appendf(sb, "(%s_l = ", b);
            emit_receiver_addr(sb, fn, ctx, in->index.array, use_block_id);
            iron_strbuf_appendf(sb, ", %s_i = ", b);
            emit_column_index(sb, fn, ctx, in, use_block_id, cnt);
            iron_strbuf_appendf(sb, ", %s_l->soa ? (%s_src = *%s_l, %s = %s_read(%s_src, %s_i), "
                                "iron_row_lend(&%s_ref, &%s, &%s_src, %s_i)) : (void *)&%s_l->items[%s_i])",
                                b, b, b, b, emit_type_to_c(at, ctx), b, b, b, b, b, b, b, b);
            struct EmitSoaBorrow sbw = { in->id, IRON_LIR_VALUE_INVALID };
            arrput(ctx->soa_borrows, sbw);
            return;
        }
        if (at && at->kind == IRON_TYPE_ARRAY && at->array.is_bounded &&
            emit_vid_is_storage_path(fn, in->index.array)) {
            /* Where a call reads or writes through the address
             * (place_addr_checked), the index is checked here against the
             * length in storage: the element read this address stands for
             * is not emitted when nothing else uses its value, and its
             * check went with it (an index past the end handed to a `var`
             * parameter or used as a receiver wrote outside the vector,
             * #2322). */
            bool raw = ctx->place_addr_checked <= 0 ||
                       (in->index.bounds_elide && !in->index.bounds_unchecked);
            iron_strbuf_appendf(sb, "&((*");
            emit_receiver_addr(sb, fn, ctx, in->index.array, use_block_id);
            iron_strbuf_appendf(sb, ").data[%s", raw ? "" :
                                in->index.bounds_unchecked ? "IRON_UNCHECKED_IDX("
                                                           : "iron_bounds_idx(");
            emit_expr_to_buf(sb, in->index.index, fn, ctx, use_block_id, 0);
            if (!raw) {
                iron_strbuf_appendf(sb, ", (int64_t)(*");
                emit_receiver_addr(sb, fn, ctx, in->index.array, use_block_id);
                iron_strbuf_appendf(sb, ").len, IRON_SITE)");
            }
            iron_strbuf_appendf(sb, "])");
            return;
        }
        /* `xs[i].m()` with a pointer receiver: address the element in the
         * array's storage. The element value may have been materialized
         * into a temporary (always under --no-optimize); force its indexing
         * expression back out instead of taking the temporary's address. */
        IronLIR_ValueId saved = ctx->force_inline_vid;
        ctx->force_inline_vid = vid;
        iron_strbuf_appendf(sb, "&(");
        emit_expr_to_buf(sb, vid, fn, ctx, use_block_id, 0);
        iron_strbuf_appendf(sb, ")");
        ctx->force_inline_vid = saved;
        return;
    }
    if (in && in->kind == IRON_LIR_GET_FIELD && in->field.field) {
        if (emit_column_field_addr(sb, fn, ctx, in->field.object,
                                   in->field.field, use_block_id)) return;
        IronLIR_ValueId obj = in->field.object;
        bool obj_is_fat = emit_val_is_any_fat_ptr(fn, obj) ||
                          emit_val_is_checked_ptr_typed(fn, obj);
        bool obj_is_ptr = !obj_is_fat &&
                          (emit_val_is_heap_ptr(fn, obj) ||
                           emit_val_is_unchecked_ptr_typed(fn, obj));
        const char *field_c = emit_c_user_member_path(in->field.field, ctx->arena);
        iron_strbuf_appendf(sb, "&(");
        if (obj_is_fat) {
            const char *pointee = emit_fat_ptr_pointee_type_c(fn, obj, ctx);
            if (!pointee) pointee = emit_checked_ptr_pointee_type_c(fn, obj, ctx);
            iron_strbuf_appendf(sb, "((%s *)", pointee ? pointee : "void");
            emit_expr_to_buf(sb, obj, fn, ctx, use_block_id, 0);
            iron_strbuf_appendf(sb, ".addr)->%s", field_c);
        } else if (obj_is_ptr) {
            emit_expr_to_buf(sb, obj, fn, ctx, use_block_id, 0);
            iron_strbuf_appendf(sb, "->%s", field_c);
        } else {
            iron_strbuf_appendf(sb, "(*");
            emit_receiver_addr(sb, fn, ctx, obj, use_block_id);
            iron_strbuf_appendf(sb, ").%s", field_c);
        }
        iron_strbuf_appendf(sb, ")");
        return;
    }
    iron_strbuf_appendf(sb, "&");
    emit_expr_to_buf(sb, vid, fn, ctx, use_block_id, 0);
}

static void emit_receiver_addr(Iron_StrBuf *sb, IronLIR_Func *fn, EmitCtx *ctx,
                               IronLIR_ValueId vid, IronLIR_BlockId use_block_id) {
    emit_place_addr(sb, fn, ctx, vid, use_block_id, false);
}

/* True when `vid` names storage emit_receiver_addr can address without
 * falling back to `&<expr>`: a LOAD from a value-typed alloca, or a
 * GET_FIELD chain rooted in one (or in a pointer). */
/* ── Pointer provenance (#540, #542, #537) ─────────────────────────────
 * The generation a pointer to a place carries says what the place lives in:
 *   - a local: the scope that owns it (emit_scope_gen)
 *   - a global: static storage (IRON_STACK_GEN_INIT, never dangles)
 *   - a field or inline element of a value: the value's own place
 *   - a field reached through a checked pointer, a heap or arena handle:
 *     that pointer's generation, so `&h.field` dies with h and `&p.f`
 *     with whatever p points into
 *   - a field of an rc object: the object's generation (iron_rc_ptr_gen),
 *     which dies with the last strong handle
 *   - a field of the receiver of a pointer-receiver method: the receiver's
 *     generation (emit_self_gen) */
static const char *emit_scope_gen(IronLIR_Func *fn, int scope_id) {
    /* A slot of an inner block whose markers were pruned (no `&` of its
     * locals made it need one) belongs to the nearest live scope; such a
     * slot is never addressed, so the function's own scope is right. */
    static char buf[4][32];
    static int k;
    bool live = false;
    if (scope_id > 0) {
        for (int bi = 0; bi < fn->block_count && !live; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind == IRON_LIR_SCOPE_ENTER && in->scope.id == scope_id) { live = true; break; }
            }
        }
    }
    k = (k + 1) % 4;
    if (live)
        snprintf(buf[k], sizeof(buf[k]), "_iron_sg%d", scope_id);
    else
        snprintf(buf[k], sizeof(buf[k]), "%s", fn->takes_local_addr ? "_iron_sg0" : "_iron_fg");
    return buf[k];
}

static const char *emit_self_gen(IronLIR_Func *fn) {
    if (fn->needs_self_gen) return "_iron_self_gen";
    return fn->takes_local_addr ? "_iron_sg0" : "_iron_fg";
}

/* An rc receiver of a pointer-receiver method call that the callee could
 * release while it runs (#544): a handle read out of a field, a list, a
 * global or a binding a closure can reassign. The call keeps it alive by
 * holding a reference of its own. A parameter, a `val` binding, a plain
 * local slot and a temporary already hold one that outlives the call. */
static bool emit_rc_receiver_needs_pin(IronLIR_Func *fn, IronLIR_ValueId v, int depth) {
    Iron_Type *t = emit_get_value_type(fn, v);
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (depth > 16 || !t || t->kind != IRON_TYPE_RC) return false;
    IronLIR_Instr *d = emit_def_instr(fn, v);
    if (!d) return false;                                  /* a parameter */
    switch ((int)d->kind) {
    case IRON_LIR_GET_FIELD:
    case IRON_LIR_GET_INDEX:
        return true;
    case IRON_LIR_LOAD: {
        IronLIR_Instr *a = emit_def_instr(fn, d->load.ptr);
        if (!a || a->kind != IRON_LIR_ALLOCA) return true;
        return a->alloca.global_name != NULL || a->alloca.is_boxed;
    }
    case IRON_LIR_CAST:
        return emit_rc_receiver_needs_pin(fn, d->cast.value, depth + 1);
    default:
        return false;
    }
}

/* A growable list of interface values: kept as a split list
 * (Iron_SplitList_<Iface>, c_names.c), which has no `items`. */
static bool emit_type_is_split_list(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_ARRAY && t->array.size < 0 && !t->array.is_bounded &&
           t->array.elem && t->array.elem->kind == IRON_TYPE_INTERFACE &&
           t->array.elem->interface.decl;
}

/* The growable list whose element place `v` is in (a field or inline
 * element of one included), or INVALID (#543). */
static IronLIR_ValueId emit_elem_list(EmitCtx *ctx, IronLIR_Func *fn, IronLIR_ValueId v, int depth) {
    IronLIR_Instr *d = emit_def_instr(fn, v);
    if (!d || depth > 32) return IRON_LIR_VALUE_INVALID;
    if (d->kind == IRON_LIR_GET_INDEX) {
        Iron_Type *at = emit_get_value_type(fn, d->index.array);
        if (!at || at->kind != IRON_TYPE_ARRAY) return IRON_LIR_VALUE_INVALID;
        if (at->array.elem && at->array.elem->kind == IRON_TYPE_INTERFACE) {
            const char *iface = hmget(ctx->split_collection_ids, d->index.array);
            if (!iface || shgeti(ctx->iface_elem_lent, iface) < 0) return IRON_LIR_VALUE_INVALID;
        }
        if (at->array.size < 0 && !at->array.is_bounded) return d->index.array;
        return emit_elem_list(ctx, fn, d->index.array, depth + 1);
    }
    if (d->kind == IRON_LIR_GET_FIELD) {
        Iron_Type *ot = emit_get_value_type(fn, d->field.object);
        if (!ot || ot->kind == IRON_TYPE_PTR || ot->kind == IRON_TYPE_RC) return IRON_LIR_VALUE_INVALID;
        if (emit_val_is_any_fat_ptr(fn, d->field.object)) return IRON_LIR_VALUE_INVALID;
        return emit_elem_list(ctx, fn, d->field.object, depth + 1);
    }
    if (emit_is_optional_unwrap(fn, d) || emit_is_iface_object_view(fn, d, NULL, NULL, NULL))
        return emit_elem_list(ctx, fn, d->cast.value, depth + 1);
    return IRON_LIR_VALUE_INVALID;
}

/* Whether place `v` lies in the payload of a narrowed binding (a `T?`
 * known not to be null, an interface value known to hold one implementor)
 * whose slot can change afterwards: assigning null, another value or
 * another implementor leaves a pointer into the payload looking at a
 * destroyed or different value. A slot that is stored once and not shared
 * with a closure cannot change. */
static bool emit_place_in_changeable_narrowed(IronLIR_Func *fn, EmitCtx *ctx,
                                              IronLIR_ValueId v, int depth) {
    IronLIR_Instr *d = emit_def_instr(fn, v);
    if (!d || depth > 32) return false;
    if (d->kind == IRON_LIR_GET_FIELD) {
        Iron_Type *ot = emit_get_value_type(fn, d->field.object);
        if (!ot || ot->kind == IRON_TYPE_PTR || ot->kind == IRON_TYPE_RC) return false;
        if (emit_val_is_any_fat_ptr(fn, d->field.object)) return false;
        return emit_place_in_changeable_narrowed(fn, ctx, d->field.object, depth + 1);
    }
    if (d->kind == IRON_LIR_GET_INDEX) {
        Iron_Type *at = emit_get_value_type(fn, d->index.array);
        if (!at || at->kind != IRON_TYPE_ARRAY || (at->array.size < 0 && !at->array.is_bounded))
            return false;
        return emit_place_in_changeable_narrowed(fn, ctx, d->index.array, depth + 1);
    }
    if (!(emit_is_optional_unwrap(fn, d) || emit_is_iface_object_view(fn, d, NULL, NULL, NULL)))
        return false;
    IronLIR_Instr *src = emit_def_instr(fn, d->cast.value);
    if (!src) return false;                    /* a parameter: a copy of this frame */
    if (src->kind != IRON_LIR_LOAD)
        return emit_place_in_changeable_narrowed(fn, ctx, d->cast.value, depth + 1);
    IronLIR_ValueId slot = src->load.ptr;
    IronLIR_Instr *a = emit_def_instr(fn, slot);
    if (!a || a->kind != IRON_LIR_ALLOCA) return true;
    /* (The whole value is only ever written by a store to the slot: no
     * pointer assigns through to its pointee.) */
    if (a->alloca.global_name || a->alloca.is_boxed) return true;
    if (ctx->capture_alias_map && hmgeti(ctx->capture_alias_map, slot) >= 0) return true;
    int stores = 0;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind == IRON_LIR_STORE && in->store.ptr == slot) stores++;
            if (in->kind == IRON_LIR_CALL && in->call.args_by_addr) {
                for (int ai = 0; ai < in->call.arg_count; ai++)
                    if (in->call.args[ai] == slot && in->call.args_by_addr[ai]) return true;
            }
        }
    }
    return stores > 1;
}

/* What holds the place `v` when it is not (inside) a local: the checked
 * pointer or heap/arena handle it is reached through (*kind = 1) or the rc
 * handle (*kind = 2); INVALID otherwise. A field or element passed to a
 * `var` parameter by address must stay where it is for the call. */
static IronLIR_ValueId emit_place_holder(IronLIR_Func *fn, IronLIR_ValueId v, int *kind, int depth) {
    IronLIR_Instr *d = emit_def_instr(fn, v);
    *kind = 0;
    if (!d || depth > 32) return IRON_LIR_VALUE_INVALID;
    IronLIR_ValueId obj;
    if (d->kind == IRON_LIR_GET_FIELD) obj = d->field.object;
    else if (d->kind == IRON_LIR_GET_INDEX) {
        Iron_Type *at = emit_get_value_type(fn, d->index.array);
        if (!at || at->kind != IRON_TYPE_ARRAY || (at->array.size < 0 && !at->array.is_bounded))
            return IRON_LIR_VALUE_INVALID;
        obj = d->index.array;
    } else if (emit_is_optional_unwrap(fn, d) || emit_is_iface_object_view(fn, d, NULL, NULL, NULL)) {
        obj = d->cast.value;
    } else {
        return IRON_LIR_VALUE_INVALID;
    }
    Iron_Type *ot = emit_get_value_type(fn, obj);
    if (ot && ot->kind == IRON_TYPE_RC) { *kind = 2; return obj; }
    if (emit_val_is_any_fat_ptr(fn, obj) || emit_val_is_checked_ptr_typed(fn, obj)) {
        *kind = 1;
        return obj;
    }
    return emit_place_holder(fn, obj, kind, depth + 1);
}

static void emit_split_self_lvalue(Iron_StrBuf *sb, IronLIR_Func *fn,
                                   EmitCtx *ctx, IronLIR_ValueId self_arg);
/* Keep the storage that holds the place `v` where it is for the call
 * `instr`, whose argument `i` reaches `v` by address: the buffer of the
 * list it is in is pinned (3), the heap, arena or pointed-to value it is in
 * has its generation pinned (1), the shared object it is in is retained
 * (2). Returns the kind for the release after the call, 0 when the place
 * is in storage that stays (a local, a global). */
static int emit_pin_place_storage(Iron_StrBuf *sb, int ind, IronLIR_Func *fn, EmitCtx *ctx,
                                  const IronLIR_Instr *instr, int i, IronLIR_ValueId v) {
    IronLIR_ValueId lv = emit_elem_list(ctx, fn, v, 0);
    if (lv != IRON_LIR_VALUE_INVALID) {
        if (get_stack_array_origin(ctx, lv) != IRON_LIR_VALUE_INVALID) return 0;
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "const void *_vpb%u_%d = (const void *)", (unsigned)instr->id, i);
        if (ctx->split_collection_ids && hmgeti(ctx->split_collection_ids, lv) >= 0) {
            /* (A list of interface values: the registry of its buffers.) */
            emit_split_self_lvalue(sb, fn, ctx, lv);
            iron_strbuf_appendf(sb, "._tracked");
        } else {
            iron_strbuf_appendf(sb, "(");
            emit_expr_to_buf(sb, lv, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ").items");
        }
        iron_strbuf_appendf(sb, "; iron_list_iter_pin(_vpb%u_%d);\n", (unsigned)instr->id, i);
        return 3;
    }
    int hk = 0;
    IronLIR_ValueId hv = emit_place_holder(fn, v, &hk, 0);
    if (!hv && emit_val_is_any_fat_ptr(fn, v)) {
        hv = v;
        hk = 1;
    }
    if (hv == IRON_LIR_VALUE_INVALID) return 0;
    emit_indent(sb, ind);
    if (hk == 1) {
        iron_strbuf_appendf(sb, "uint64_t _vpg%u_%d = (", (unsigned)instr->id, i);
        emit_expr_to_buf(sb, hv, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ").gen; iron_gen_pin(_vpg%u_%d);\n", (unsigned)instr->id, i);
    } else {
        iron_strbuf_appendf(sb, "void *_vpr%u_%d = (void *)(", (unsigned)instr->id, i);
        emit_expr_to_buf(sb, hv, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, "); iron_rc_retain(_vpr%u_%d);\n", (unsigned)instr->id, i);
    }
    return hk;
}

static void emit_place_gen(Iron_StrBuf *sb, IronLIR_Func *fn, EmitCtx *ctx,
                           IronLIR_ValueId vid, int depth);
/* Whether a call hands generations to its callee's var parameters: some
 * var argument whose callee may read it (var_nogen_mask). A call that hands
 * none leaves iron_stk.var_gens NULL, which every callee prologue clears. */
static bool emit_call_hands_var_gens(const IronLIR_Instr *instr) {
    if (!instr->call.var_scopes) return false;
    for (int i = 0; i < instr->call.arg_count; i++) {
        if (instr->call.var_scopes[i] < 0) continue;
        if (i >= 64 || !((instr->call.var_nogen_mask >> i) & 1)) return true;
    }
    return false;
}
/* The scope stamped on the ADDR_OF being emitted (addr_of.scope_id). */
/* The type of the view a `$match_view` call sets the pointer of: the
 * reference slot of the function that names the call's value (#2019). NULL
 * when there is none. */
static Iron_Type *emit_type_view_type(IronLIR_Func *fn, IronLIR_ValueId ptr) {
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind != IRON_LIR_ALLOCA || in->alloca.reference_param != ptr) continue;
            Iron_Type *t = in->alloca.alloc_type;
            const Iron_Type *v = t && t->kind == IRON_TYPE_NULLABLE ? t->nullable.inner : t;
            return v && v->kind == IRON_TYPE_INTERFACE ? t : NULL;
        }
    }
    return NULL;
}

/* How often `v` is an operand of an instruction of `fn`. */
static int emit_count_uses(IronLIR_Func *fn, IronLIR_ValueId v) {
    int n = 0;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Operands ops = iron_lir_operands(blk->instrs[ii]);
            IronLIR_ValueId o;
            while (iron_lir_next_operand(&ops, &o))
                if (o == v) n++;
        }
    }
    return n;
}

/* The second operand of `$match_view(variable, element)` (#2192) names the
 * element a `for` variable copied, for its address: the view writes the
 * place out where it is taken (the entry in the order of a list of
 * interface values, the element in the storage of a list, an array or a
 * view). The read of the element, and the load of an array of fixed size
 * read for it alone, would be a copy nothing uses, of the whole array on
 * every round: they are not emitted. The same for a view that was left
 * holding nothing (`$match_alias`), which does not look at the element. */
/* The element of a list of interface values that the hold with key `key`
 * is on (`$match_hold(place, key, given)`, #2033), or NULL: `place` is the
 * read of the element, `xs[i]` or `xs.get(i)` on a list kept in columns
 * (emit_note_held_elements, emit_split_element_read), and the third
 * operand marks the hold as one of this kind: hir_to_lir.c stored the
 * value the operation is given in the key and gives it the key's bytes. */
/* The guard of an element of a list of interface values that an
 * operation, or a round of a `for` loop, reads a copy of (#2320,
 * iron_lent_guard): the element where the list keeps it, in the array of
 * its implementor, for each implementor that is or holds a part the keep
 * of a lent value does not keep (emit_impl_lent_unkept). `key` is the key
 * of the hold on the element. With `inline_only`, only the implementors
 * the read copies by value: one kept in its column is read where it is,
 * or through a copy that is made again when a method changed the element
 * (IRON_ROUND_REFRESH). Nothing is written for an interface with no such
 * implementor. */
static void emit_lent_guard_element(Iron_StrBuf *sb, EmitCtx *ctx, IronLIR_Func *fn,
                                    const Iron_Type *it, IronLIR_ValueId list,
                                    IronLIR_ValueId index, IronLIR_ValueId key, bool inline_only,
                                    bool copy, int ind) {
    Iron_IfaceEntry *e = it && it->kind == IRON_TYPE_INTERFACE && it->interface.decl
                         ? iron_iface_lookup(ctx->iface_reg, it->interface.decl->name) : NULL;
    if (!e) return;
    const char *ic = emit_type_to_c((Iron_Type *)it, ctx);
    Iron_StrBuf arms = iron_strbuf_create(128);
    Iron_StrBuf ls = iron_strbuf_create(64), xs = iron_strbuf_create(64), ks = iron_strbuf_create(64);
    emit_expr_to_buf(&ls, list, fn, ctx, ctx->current_block_id, 0);
    emit_expr_to_buf(&xs, index, fn, ctx, ctx->current_block_id, 0);
    emit_receiver_addr(&ks, fn, ctx, key, ctx->current_block_id);
    for (int j = 0; j < e->impl_count; j++) {
        Iron_IfaceImpl *im = &e->impls[j];
        if (!emit_impl_lent_unkept(ctx, im)) continue;
        if (inline_only && iface_variant_is_indirect(ctx, ic, im->type_name)) continue;
        /* Kept whole in the array of its implementor: a reduced object
         * and one kept field by field own nothing that is released. */
        char soa_key[768];
        snprintf(soa_key, sizeof(soa_key), "%s:%s", ic, im->type_name);
        if ((ctx->soa_types && shgeti(ctx->soa_types, soa_key) >= 0) ||
            emit_split_impl_is_reduced(ctx, ic, im->type_name))
            continue;
        const char *ln = emit_c_lower_user_identifier(im->type_name, ctx->arena);
        for (int k = 0; k < ind + 1; k++) iron_strbuf_appendf(&arms, "    ");
        iron_strbuf_appendf(&arms,
            "case %d: iron_lent_guard_object((const void *)%s, (const void *)&(%s).%s_items[(%s)._order[%s].idx], "
            "sizeof((%s).%s_items[0]));%s",
            im->tag, iron_strbuf_get(&ks), iron_strbuf_get(&ls), ln, iron_strbuf_get(&ls),
            iron_strbuf_get(&xs), iron_strbuf_get(&ls), ln, copy ? "" : " break;\n");
        /* The operation reads a copy the function keeps, which nothing
         * makes again: the element is not changed where the list keeps it
         * while the operation runs (#2391). */
        if (copy && !emit_impl_lent_single(ctx, im))
            iron_strbuf_appendf(&arms, " break;\n");
        else if (copy)
            iron_strbuf_appendf(&arms,
                " iron_lent_copy_guard((const void *)%s, (const void *)&(%s).%s_items[(%s)._order[%s].idx], "
                "sizeof((%s).%s_items[0])); break;\n",
                iron_strbuf_get(&ks), iron_strbuf_get(&ls), ln, iron_strbuf_get(&ls),
                iron_strbuf_get(&xs), iron_strbuf_get(&ls), ln);
    }
    if (arms.len > 0) {
        emit_split_note_order_use(ctx, ic);
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "switch ((%s)._order[%s].tag) {\n%s", iron_strbuf_get(&ls),
                            iron_strbuf_get(&xs), iron_strbuf_get(&arms));
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb, "default: break;\n");
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "}\n");
    }
    iron_strbuf_free(&arms);
    iron_strbuf_free(&ls);
    iron_strbuf_free(&xs);
    iron_strbuf_free(&ks);
}

static IronLIR_Instr *emit_held_split_element(EmitCtx *ctx, IronLIR_Func *fn, IronLIR_ValueId key) {
    ptrdiff_t at = ctx->held_split_keys ? hmgeti(ctx->held_split_keys, key) : -1;
    return at >= 0 ? emit_def_instr(fn, ctx->held_split_keys[at].value) : NULL;
}

/* Whether `in` reads an element of a list of interface values by its
 * position: `xs[i]`, or `xs.get(i)`, which the emitter writes out the same
 * way. `*list` and `*index` are the list value and the position. */
static bool emit_split_element_read(EmitCtx *ctx, IronLIR_Func *fn, IronLIR_Instr *in,
                                    IronLIR_ValueId *list, IronLIR_ValueId *index) {
    if (!in) return false;
    if (in->kind == IRON_LIR_GET_INDEX) {
        *list = in->index.array;
        *index = in->index.index;
    } else if (in->kind == IRON_LIR_CALL && !in->call.func_decl && in->call.arg_count == 2) {
        IronLIR_Instr *ref = emit_def_instr(fn, in->call.func_ptr);
        const char *name = ref && ref->kind == IRON_LIR_FUNC_REF && ref->func_ref.func_name
                           ? emit_resolve_func_c_name(ctx, ref->func_ref.func_name) : NULL;
        size_t n = name ? strlen(name) : 0;
        if (n < 14 || strncmp(name, "Iron_List_", 10) != 0 || strcmp(name + n - 4, "_get") != 0)
            return false;
        *list = in->call.args[0];
        *index = in->call.args[1];
    } else {
        return false;
    }
    return emit_type_is_split_list(emit_get_value_type(fn, *list));
}

static void emit_note_held_elements(EmitCtx *ctx, IronLIR_Func *fn) {
    hmfree(ctx->held_split_keys);
    ctx->held_split_keys = NULL;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind != IRON_LIR_CALL || in->call.func_decl || in->call.arg_count != 3) continue;
            /* (With a result it yields a lent value, #2088.) */
            if (iron_lir_hold_yields(fn, in)) continue;
            IronLIR_Instr *ref = emit_def_instr(fn, in->call.func_ptr);
            if (!ref || ref->kind != IRON_LIR_FUNC_REF || !ref->func_ref.func_name ||
                strcmp(ref->func_ref.func_name, "$match_hold") != 0)
                continue;
            IronLIR_Instr *el = emit_def_instr(fn, in->call.args[0]);
            IronLIR_Instr *key = emit_def_instr(fn, in->call.args[1]);
            IronLIR_ValueId lv = IRON_LIR_VALUE_INVALID, iv = IRON_LIR_VALUE_INVALID;
            if (!key || key->kind != IRON_LIR_ALLOCA || !emit_split_element_read(ctx, fn, el, &lv, &iv))
                continue;
            /* The read that only names the element of a `for` variable
             * (`__for_list[__for_at]`, hir_to_lir.c) is not emitted: the
             * hold writes the entry out where it is taken, as the view
             * of such a variable does (emit_note_view_places). The load
             * of the list is: the hold names the list by it. */
            if (el->kind == IRON_LIR_GET_INDEX && el->id != in->call.args[2] &&
                emit_count_uses(fn, el->id) == 1) {
                hmput(ctx->view_place_only, el->id, true);
            }
            /* An interface whose values release nothing has no hold,
             * unless they can hold an object declared nocopy: the
             * element is then recorded for the operation (#2391). */
            if (!iface_needs_glue(ctx, key->alloca.alloc_type, false) &&
                !emit_type_lent_single(ctx, key->alloca.alloc_type))
                continue;
            hmput(ctx->held_split_keys, key->id, el->id);
        }
    }
}

static void emit_note_view_places(EmitCtx *ctx, IronLIR_Func *fn) {
    hmfree(ctx->view_place_only);
    ctx->view_place_only = NULL;
    if (!fn->has_type_view) return;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind != IRON_LIR_CALL || in->call.func_decl || in->call.arg_count != 2) continue;
            IronLIR_Instr *ref = emit_def_instr(fn, in->call.func_ptr);
            if (!ref || ref->kind != IRON_LIR_FUNC_REF || !ref->func_ref.func_name ||
                (strcmp(ref->func_ref.func_name, "$match_view") != 0 &&
                 strcmp(ref->func_ref.func_name, "$match_alias") != 0))
                continue;
            IronLIR_Instr *el = emit_def_instr(fn, in->call.args[1]);
            if (!el || el->kind != IRON_LIR_GET_INDEX || emit_count_uses(fn, el->id) != 1) continue;
            hmput(ctx->view_place_only, el->id, true);
            IronLIR_Instr *arr = emit_def_instr(fn, el->index.array);
            if (arr && arr->kind == IRON_LIR_LOAD && emit_count_uses(fn, arr->id) == 1)
                hmput(ctx->view_place_only, arr->id, true);
        }
    }
}

/* The slot that names a round of a `for` loop (`$round_hold(element, key, variable)`,
 * #2218) is not written out where the hold is not: for an interface whose
 * list elements no code of the program assigns. Called after
 * emit_note_view_places, which starts the set. */
static void emit_note_round_keys(EmitCtx *ctx, IronLIR_Func *fn) {
    hmfree(ctx->round_var_elements);
    ctx->round_var_elements = NULL;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind != IRON_LIR_CALL || in->call.func_decl || (in->call.arg_count != 3 && in->call.arg_count != 2)) continue;
            IronLIR_Instr *ref = emit_def_instr(fn, in->call.func_ptr);
            if (!ref || ref->kind != IRON_LIR_FUNC_REF || !ref->func_ref.func_name ||
                strcmp(ref->func_ref.func_name, "$round_hold") != 0)
                continue;
            IronLIR_Instr *key = emit_def_instr(fn, in->call.args[1]);
            Iron_Type *kt = key && key->kind == IRON_LIR_ALLOCA ? key->alloca.alloc_type : NULL;
            if (!kt || kt->kind != IRON_TYPE_INTERFACE || !kt->interface.decl) continue;
            /* The variable of a round that may read its element in place
             * (#2473), by its slot. */
            IronLIR_Instr *el = emit_def_instr(fn, in->call.args[0]);
            IronLIR_Instr *var = in->call.arg_count == 3 ? emit_def_instr(fn, in->call.args[2]) : NULL;
            if (var && var->kind == IRON_LIR_ALLOCA && ctx->iface_reg &&
                emit_split_round_in_place(ctx, el, emit_type_to_c(kt, ctx),
                                          iron_iface_lookup(ctx->iface_reg, kt->interface.decl->name)))
                hmput(ctx->round_var_elements, var->id, el);
            if (emit_iface_elements_assigned(ctx, emit_type_to_c(kt, ctx))) continue;
            hmput(ctx->view_place_only, key->id, true);
        }
    }
}

/* The `$round_hold(element, key[, variable])` call of `fn` whose key is
 * `key` (#2218), or NULL. */
static IronLIR_Instr *emit_round_hold_of_key(IronLIR_Func *fn, IronLIR_ValueId key) {
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind != IRON_LIR_CALL || in->call.func_decl || in->call.arg_count < 2 ||
                in->call.args[1] != key)
                continue;
            IronLIR_Instr *ref = emit_def_instr(fn, in->call.func_ptr);
            if (ref && ref->kind == IRON_LIR_FUNC_REF && ref->func_ref.func_name &&
                strcmp(ref->func_ref.func_name, "$round_hold") == 0)
                return in;
        }
    }
    return NULL;
}

/* Whether the view `view` (`$match_view(variable, element)`, #2192) of a
 * `for` variable over a list of interface values is left to the round of
 * its loop (#2493): the arm reads the variable and holds nothing.
 *
 * Such a loop keeps its variable for the round where the program assigns
 * an element of a list of that interface (`$round_hold`, #2218): the value
 * the round started with is parked when its element is assigned and lives
 * until the round ends, which is after the arm, and the variable goes on
 * naming it. A hold of the arm's own could only go by the element's entry
 * in the order of the list, and that is a hold of whatever the entry has
 * when the arm starts: once the round replaced its own element it is
 * another value, of another implementor, and a view that followed it
 * there read it as the type the arm matched.
 *
 * Where no code of this build assigns such an element the round holds
 * nothing (emit_iface_elements_assigned), and only a library can replace
 * the element: the arm keeps the hold it had, by the entry, which the
 * library's Iron_SplitList_<I>_set parks for. */
static bool emit_view_left_to_round(EmitCtx *ctx, IronLIR_Func *fn, IronLIR_Instr *view) {
    if (!view || view->kind != IRON_LIR_CALL || view->call.arg_count != 2) return false;
    IronLIR_Instr *el = emit_def_instr(fn, view->call.args[1]);
    if (!el || el->kind != IRON_LIR_GET_INDEX) return false;
    Iron_Type *lt = emit_get_value_type(fn, el->index.array);
    if (!emit_type_is_split_list(lt) || !lt->array.elem ||
        lt->array.elem->kind != IRON_TYPE_INTERFACE || !lt->array.elem->interface.decl)
        return false;
    return emit_iface_elements_assigned(ctx, emit_type_to_c(lt->array.elem, ctx));
}

/* Whether the pointer `ptr` of a type match view is set by `$match_alias`:
 * the view of a `for` variable whose arm releases nothing. */
static bool emit_view_is_alias(IronLIR_Func *fn, IronLIR_ValueId ptr) {
    IronLIR_Instr *c = emit_def_instr(fn, ptr);
    if (!c || c->kind != IRON_LIR_CALL || c->call.func_decl) return false;
    IronLIR_Instr *r = emit_def_instr(fn, c->call.func_ptr);
    return r && r->kind == IRON_LIR_FUNC_REF && r->func_ref.func_name &&
           strcmp(r->func_ref.func_name, "$match_alias") == 0;
}

/* Mark the interfaces whose values some arm of a type match views
 * (Iron_IfaceEntry.viewed), before any type or glue is emitted: every
 * question about the drop glue of such an interface, or of a type that
 * holds one, has the same answer for the whole of the program. */
void emit_mark_viewed_ifaces(EmitCtx *ctx, IronLIR_Module *module) {
    if (!ctx->iface_reg) return;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (!fn || !fn->has_type_view) continue;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind != IRON_LIR_ALLOCA || !in->alloca.reference_param ||
                    !emit_def_instr(fn, in->alloca.reference_param))
                    continue;
                /* A view that holds nothing (prune_match_views) needs no
                 * release to look for it. */
                if (emit_view_is_alias(fn, in->alloca.reference_param)) continue;
                const Iron_Type *t = in->alloca.alloc_type;
                if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
                if (!t || t->kind != IRON_TYPE_INTERFACE || !t->interface.decl ||
                    !t->interface.decl->name)
                    continue;
                Iron_IfaceEntry *e = iron_iface_lookup(ctx->iface_reg, t->interface.decl->name);
                if (e) e->viewed = true;
            }
        }
    }
}

static int g_addr_scope;

/* The generation of the storage behind `obj` when a field or inline element
 * of obj is addressed. */
static void emit_container_gen(Iron_StrBuf *sb, IronLIR_Func *fn, EmitCtx *ctx,
                               IronLIR_ValueId obj, int depth) {
    if (fn->is_mut_receiver_method && obj == 1) {
        iron_strbuf_appendf(sb, "%s", emit_self_gen(fn));
        return;
    }
    Iron_Type *ot = emit_get_value_type(fn, obj);
    if (emit_val_is_any_fat_ptr(fn, obj) ||
        (ot && ot->kind == IRON_TYPE_PTR && !ot->ptr.is_unchecked)) {
        iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, obj, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ").gen");
        return;
    }
    if (ot && ot->kind == IRON_TYPE_RC) {
        iron_strbuf_appendf(sb, "iron_rc_ptr_gen((void *)(");
        emit_expr_to_buf(sb, obj, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, "))");
        return;
    }
    emit_place_gen(sb, fn, ctx, obj, depth + 1);
}

static void emit_place_gen(Iron_StrBuf *sb, IronLIR_Func *fn, EmitCtx *ctx,
                           IronLIR_ValueId vid, int depth) {
    IronLIR_Instr *in = emit_def_instr(fn, vid);
    if (depth > 32) {
        iron_strbuf_appendf(sb, "%s", emit_scope_gen(fn, g_addr_scope));
        return;
    }
    if (!in) {
        /* A parameter: a by-value parameter is a local copy of this frame;
         * a pointer-receiver method's self is the caller's storage. */
        if (fn->is_mut_receiver_method && vid == 1)
            iron_strbuf_appendf(sb, "%s", emit_self_gen(fn));
        else
            iron_strbuf_appendf(sb, "%s", emit_scope_gen(fn, g_addr_scope));
        return;
    }
    if (emit_val_is_heap_fat_ptr(fn, vid)) {
        /* A heap or arena binding (its loads are typed as the value): the
         * place is the allocation. */
        iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, vid, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ").gen");
        return;
    }
    if (emit_is_optional_unwrap(fn, in) || emit_is_iface_object_view(fn, in, NULL, NULL, NULL)) {
        emit_place_gen(sb, fn, ctx, in->cast.value, depth + 1);
        return;
    }
    switch ((int)in->kind) {
    case IRON_LIR_ALLOCA:
        /* A `var` a closure captured lives in a counted cell, in the frame
         * that declared it and in the lambda alike: the pointer lives as
         * long as the cell (it dangled as soon as the lambda returned). */
        if (in->alloca.reference_param && emit_def_instr(fn, in->alloca.reference_param)) {
            /* The view of a type match arm (#2019). While it is at the
             * subject the place is the subject's, read as the type the arm
             * matched: a pointer to it is good until the subject takes
             * another value or the arm ends, whichever is first, which is
             * the generation the view keeps for its pointers (#2024; the
             * subject's own generation outlives both). Once the subject
             * was replaced the place is the parked value, which lives
             * until the arm ends: the scope of the view. */
            IronLIR_Instr *vc = emit_def_instr(fn, in->alloca.reference_param);
            if (vc->kind == IRON_LIR_CALL && (vc->call.arg_count == 1 || vc->call.arg_count == 2)) {
                const char *arm_gen = emit_scope_gen(fn, g_addr_scope);
                const char *vn = emit_vname(in->alloca.reference_param);
                iron_strbuf_appendf(sb, "((const void *)%s == (const void *)", vn);
                emit_receiver_addr(sb, fn, ctx, vc->call.args[0], ctx->current_block_id);
                iron_strbuf_appendf(sb, " ? iron_match_view_gen(&%s_vg) : %s)",
                                    emit_vname(in->alloca.reference_param), arm_gen);
                return;
            }
        }
        if (in->alloca.reference_param && !emit_def_instr(fn, in->alloca.reference_param)) {
            iron_strbuf_appendf(sb, "(_iron_var_gens ? _iron_var_gens[%u] : %s)",
                                (unsigned)in->alloca.reference_param - 1, emit_scope_gen(fn, g_addr_scope));
            return;
        }
        if (in->alloca.is_boxed && !in->alloca.global_name) {
            iron_strbuf_appendf(sb, "iron_cell_ptr_gen((void *)%s_box)", emit_vname(vid));
            return;
        }
        if (ctx->capture_alias_map) {
            ptrdiff_t ca_idx = hmgeti(ctx->capture_alias_map, vid);
            if (ca_idx >= 0) {
                Iron_CaptureEntry *cap = &ctx->current_captures[ctx->capture_alias_map[ca_idx].value];
                if (cap->is_mutable && cap->is_boxed && !cap->is_heap_handle) {
                    iron_strbuf_appendf(sb, "iron_cell_ptr_gen((void *)_e->%s)",
                                        cap_c_name(cap->name, ctx));
                    return;
                }
            }
        }
        iron_strbuf_appendf(sb, "%s", in->alloca.global_name ? "IRON_STACK_GEN_INIT"
                                                             : emit_scope_gen(fn, g_addr_scope));
        return;
    case IRON_LIR_LOAD: {
        IronLIR_Instr *slot = emit_def_instr(fn, in->load.ptr);
        if (slot && slot->kind == IRON_LIR_ALLOCA) {
            emit_place_gen(sb, fn, ctx, in->load.ptr, depth + 1);
            return;
        }
        break;
    }
    case IRON_LIR_GET_FIELD:
        emit_container_gen(sb, fn, ctx, in->field.object, depth);
        return;
    case IRON_LIR_GET_INDEX: {
        Iron_Type *at = emit_get_value_type(fn, in->index.array);
        if (at && at->kind == IRON_TYPE_ARRAY && (at->array.size >= 0 || at->array.is_bounded)) {
            emit_container_gen(sb, fn, ctx, in->index.array, depth);
            return;
        }
        break;
    }
    default:
        break;
    }
    iron_strbuf_appendf(sb, "%s", emit_scope_gen(fn, g_addr_scope));
}

static bool emit_vid_is_storage_path(IronLIR_Func *fn, IronLIR_ValueId vid) {
    IronLIR_Instr *in = emit_def_instr(fn, vid);
    if (!in) return false;
    if (emit_is_optional_unwrap(fn, in) ||
        emit_is_iface_object_view(fn, in, NULL, NULL, NULL))
        return emit_vid_is_storage_path(fn, in->cast.value);
    if (in->kind == IRON_LIR_GET_INDEX) {
        /* A dynamic list's elements live in its heap buffer (shared by
         * every copy of the list header); a bounded vector's elements live
         * inside the vector, so they are storage when the vector is. */
        Iron_Type *at = emit_get_value_type(fn, in->index.array);
        /* A view's elements live in the storage it was made from, which
         * every copy of the view names: a field stored through `m[i]` goes
         * there, not into a loaded copy of the element (#2296). */
        if (at && at->kind == IRON_TYPE_VIEW) return true;
        if (!at || at->kind != IRON_TYPE_ARRAY) return false;
        if (at->array.size >= 0 && !at->array.is_bounded) return true;
        if (at->array.is_bounded) return emit_vid_is_storage_path(fn, in->index.array);
        return at->array.size < 0;
    }
    if (in->kind == IRON_LIR_LOAD) {
        IronLIR_ValueId p = in->load.ptr;
        IronLIR_Instr *pin = (p != IRON_LIR_VALUE_INVALID &&
                              (ptrdiff_t)p < arrlen(fn->value_table))
                             ? fn->value_table[p] : NULL;
        return pin && pin->kind == IRON_LIR_ALLOCA && pin->alloca.alloc_type &&
               pin->alloca.alloc_type->kind != IRON_TYPE_RC &&
               pin->alloca.alloc_type->kind != IRON_TYPE_WEAK_RC &&
               pin->alloca.alloc_type->kind != IRON_TYPE_PTR;
    }
    if (in->kind == IRON_LIR_GET_FIELD && in->field.field) {
        IronLIR_ValueId obj = in->field.object;
        if (emit_val_is_any_fat_ptr(fn, obj) || emit_val_is_heap_ptr(fn, obj) ||
            emit_val_is_checked_ptr_typed(fn, obj) ||
            emit_val_is_unchecked_ptr_typed(fn, obj))
            return true;
        if (fn->is_mut_receiver_method && obj == 1) return true;
        return emit_vid_is_storage_path(fn, obj);
    }
    return false;
}

/* The storage a mutating split-collection operation (push / pop) works
 * on. The receiver value may be a materialized copy of the binding (always
 * under --no-optimize), so address the binding itself: popping from the
 * copy left the original collection unchanged. */
static void emit_split_self_lvalue(Iron_StrBuf *sb, IronLIR_Func *fn,
                                   EmitCtx *ctx, IronLIR_ValueId self_arg) {
    iron_strbuf_appendf(sb, "(*");
    emit_receiver_addr(sb, fn, ctx, self_arg, ctx->current_block_id);
    iron_strbuf_appendf(sb, ")");
}

/* True when every STORE into `slot` stores a freshly produced value (a
 * CONSTRUCT or a CALL result) and there is at least one such store. */
static bool emit_slot_owns_stored_values(IronLIR_Func *fn, IronLIR_ValueId slot) {
    bool any = false;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (!in || in->kind != IRON_LIR_STORE || in->store.ptr != slot) continue;
            IronLIR_Instr *v = emit_def_instr(fn, in->store.value);
            if (!v || (v->kind != IRON_LIR_CONSTRUCT && v->kind != IRON_LIR_CALL))
                return false;
            any = true;
        }
    }
    return any;
}

/* Emit `list.contains(v)` / `list.sort()` inline when `instr` is a call to
 * Iron_List_<T>_contains / _sort on a dynamic list. Returns false when the
 * call is something else. */
static bool emit_list_contains_or_sort(Iron_StrBuf *sb, IronLIR_Instr *instr,
                                       IronLIR_Func *fn, EmitCtx *ctx,
                                       int ind, bool is_hoisted) {
    if (instr->call.arg_count < 1) return false;
    IronLIR_ValueId fp = instr->call.func_ptr;
    if (fp == IRON_LIR_VALUE_INVALID || fp >= (IronLIR_ValueId)arrlen(fn->value_table) ||
        !fn->value_table[fp] || fn->value_table[fp]->kind != IRON_LIR_FUNC_REF)
        return false;
    const char *name = fn->value_table[fp]->func_ref.func_name;
    if (!name || strncmp(name, "Iron_List_", 10) != 0) return false;
    size_t n = strlen(name);
    bool is_contains = n > 9 && strcmp(name + n - 9, "_contains") == 0;
    bool is_sort = n > 5 && strcmp(name + n - 5, "_sort") == 0;
    if (!is_contains && !is_sort) return false;
    Iron_Type *lt = emit_get_value_type(fn, instr->call.args[0]);
    if (!lt || lt->kind != IRON_TYPE_ARRAY || !lt->array.elem ||
        lt->array.is_bounded) return false;
    Iron_Type *et = lt->array.elem;
    const char *list_c = emit_type_to_c(lt, ctx);
    const char *elem_c = emit_type_to_c(et, ctx);
    bool is_str = et->kind == IRON_TYPE_STRING;

    emit_indent(sb, ind);
    if (is_contains) {
        if (!is_hoisted) iron_strbuf_appendf(sb, "bool ");
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = false;\n");
    }
    emit_indent(sb, ind);
    iron_strbuf_appendf(sb, "{\n");
    emit_indent(sb, ind + 1);
    iron_strbuf_appendf(sb, "%s *_ls = ", list_c);
    emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
    iron_strbuf_appendf(sb, ";\n");
    if (is_sort) {
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb,
            "if (_ls->count > 1) iron_sort(_ls->items, (size_t)_ls->count, sizeof(%s), "
            "iron_sort_cmp_%s);\n", elem_c, elem_c);
    } else {
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb, "%s _lv = ", elem_c);
        emit_expr_to_buf(sb, instr->call.args[1], fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb, "for (int64_t _li = 0; _li < _ls->count; _li++) {\n");
        emit_indent(sb, ind + 2);
        /* A `T?` element equals the probe when both are null or both hold
         * equal values. */
        bool is_opt = et->kind == IRON_TYPE_NULLABLE && et->nullable.inner;
        bool opt_str = is_opt && et->nullable.inner->kind == IRON_TYPE_STRING;
        if (opt_str)
            iron_strbuf_appendf(sb,
                "if (_ls->items[_li].has_value == _lv.has_value && (!_lv.has_value || "
                "iron_string_equals(&_ls->items[_li].value, &_lv.value))) { ");
        else if (is_opt)
            iron_strbuf_appendf(sb,
                "if (_ls->items[_li].has_value == _lv.has_value && (!_lv.has_value || "
                "_ls->items[_li].value == _lv.value)) { ");
        else if (is_str)
            iron_strbuf_appendf(sb, "if (iron_string_equals(&_ls->items[_li], &_lv)) { ");
        else
            iron_strbuf_appendf(sb, "if (_ls->items[_li] == _lv) { ");
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = true; break; }\n");
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb, "}\n");
    }
    emit_indent(sb, ind);
    iron_strbuf_appendf(sb, "}\n");
    return true;
}

/* An element that keeps an enum or an interface value inside itself can
 * be, or hold, a place an arm or a call has a hold on (#1994): a string, a
 * list, a map and a function value keep what they own elsewhere, and that
 * is released where it is. */
static bool elem_holds_place(const Iron_Type *t) {
    return t && (t->kind == IRON_TYPE_ENUM || t->kind == IRON_TYPE_OBJECT ||
                 t->kind == IRON_TYPE_TUPLE || t->kind == IRON_TYPE_NULLABLE ||
                 t->kind == IRON_TYPE_INTERFACE ||
                 (t->kind == IRON_TYPE_ARRAY && (t->array.size >= 0 || t->array.is_bounded)));
}

/* `bv.<method>(...)` on a bounded vector [T; <=N] for the methods the
 * push / len interception does not cover. The receiver is an Iron_BVec
 * struct ({ data[N], len }); calling the Iron_List_* runtime on it was a C
 * type error and clear() emitted nothing. Returns false for other calls. */
static bool emit_bvec_method(Iron_StrBuf *sb, IronLIR_Instr *instr,
                             IronLIR_Func *fn, EmitCtx *ctx,
                             int ind, bool is_hoisted) {
    if (instr->call.arg_count < 1) return false;
    IronLIR_ValueId fp = instr->call.func_ptr;
    if (fp == IRON_LIR_VALUE_INVALID || fp >= (IronLIR_ValueId)arrlen(fn->value_table) ||
        !fn->value_table[fp] || fn->value_table[fp]->kind != IRON_LIR_FUNC_REF)
        return false;
    const char *name = fn->value_table[fp]->func_ref.func_name;
    if (!name || strncmp(name, "Iron_List_", 10) != 0) return false;
    Iron_Type *bt = emit_get_value_type(fn, instr->call.args[0]);
    if (!bt || bt->kind != IRON_TYPE_ARRAY || !bt->array.is_bounded ||
        bt->array.size < 0 || !bt->array.elem) return false;
    const char *m = strrchr(name, '_');
    if (!m) return false;
    m++;
    static const char *const k_methods[] = {
        "pop", "clear", "remove", "insert", "reverse", "contains", "sort", NULL
    };
    bool known = false;
    for (int i = 0; k_methods[i]; i++) if (strcmp(m, k_methods[i]) == 0) known = true;
    if (!known) return false;

    int N = bt->array.size;
    const char *bv_c = emit_type_to_c(bt, ctx);
    const char *elem_c = emit_type_to_c(bt->array.elem, ctx);
    bool has_result = instr->type && instr->type->kind != IRON_TYPE_VOID;
    /* A hoisted result is declared already: `_vN;` alone was an unused
     * expression statement (clang warned on the generated C). */
    if (has_result && (!is_hoisted || strcmp(m, "contains") == 0)) {
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, strcmp(m, "contains") == 0 ? " = false;\n" : ";\n");
    }
    emit_indent(sb, ind);
    iron_strbuf_appendf(sb, "{\n");
    emit_indent(sb, ind + 1);
    iron_strbuf_appendf(sb, "%s *_bv = ", bv_c);
    /* A vector that is an element of another bounded vector: the index is
     * checked where the address is made, after the operands have run. One
     * of them may have shortened the outer vector, and the method would
     * work on a slot that holds no vector (#2483). */
    ctx->place_addr_checked++;
    emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
    ctx->place_addr_checked--;
    iron_strbuf_appendf(sb, ";\n");
    emit_indent(sb, ind + 1);
    /* An element that leaves its slot, or whose slot takes another element,
     * is an interface value replaced where it is: it may not be the
     * receiver of a running method, and the pointers made into its payload
     * end (#2105). */
    bool ends_payloads = iron_type_stores_interface(bt->array.elem);
    /* The elements are kept inline and a hold on one goes by its address
     * (an interface value lent to an operation, #2023; the element a
     * `for` arm reads, #2019): an element that moves inside the vector
     * takes its holds along, and one that is handed out may not be held
     * (#2045). `reverse()` is #2020. */
    bool held_places = iron_type_stores_held_place(bt->array.elem);
    /* An element that is or holds a part the keep of a lent value does not
     * keep, in a vector inside a value an operation was given a copy of:
     * handing it out is the same move (#2320). */
    bool lent_part = emit_type_lent_unkept(ctx, bt->array.elem);
    /* With an object that has a `drop` block in it, also in the element a
     * round of a `for` loop keeps (#2382): what is handed out is dropped
     * by whoever takes it, under the round. */
    const char *lent_check = emit_type_drop_part(ctx, bt->array.elem) ? "IRON_LENT_HANDOUT_CHECK"
                                                                       : "IRON_LENT_PART_HANDOUT_CHECK";
    if (strcmp(m, "pop") == 0) {
        iron_strbuf_appendf(sb,
            "if (_bv->len <= 0) iron_panic_bvec_oob(IRON_SITE, -1, _bv->len);\n");
        emit_indent(sb, ind + 1);
        if (held_places) {
            iron_strbuf_appendf(sb, "IRON_HANDOUT_CHECK(&_bv->data[_bv->len - 1], sizeof(%s), "
                                    "\"pop\");\n", elem_c);
            emit_indent(sb, ind + 1);
        }
        if (lent_part) {
            iron_strbuf_appendf(sb, "%s(&_bv->data[_bv->len - 1], sizeof(%s), "
                                    "\"pop\");\n", lent_check, elem_c);
            emit_indent(sb, ind + 1);
        }
        if (ends_payloads) {
iron_strbuf_appendf(sb, "IRON_RECV_PIN_CHECK_IN(&_bv->data[_bv->len - 1], sizeof(%s)); "
                                    "IRON_PAYLOAD_REPLACED(&_bv->data[_bv->len - 1]);\n", elem_c);
            emit_indent(sb, ind + 1);
        }
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = _bv->data[--_bv->len];\n");
    } else if (strcmp(m, "clear") == 0) {
        /* The elements end with the clear, as a list's do (#1785): only
         * the length was reset, so the strings, handles and objects of a
         * cleared vector were never released and their drop blocks never
         * ran. */
        if (ends_payloads) {
            iron_strbuf_appendf(sb, "IRON_RECV_PIN_CHECK_IN(_bv, sizeof(*_bv)); IRON_PAYLOAD_REPLACED(_bv);\n");
            emit_indent(sb, ind + 1);
        }
        if (bvec_needs_glue(ctx, bt, false)) {
            emit_ensure_bvec_glue(ctx, bt, true);
            iron_strbuf_appendf(sb, "%s_drop(_bv);\n", bv_c);
            emit_indent(sb, ind + 1);
        }
        iron_strbuf_appendf(sb, "_bv->len = 0;\n");
    } else if (strcmp(m, "remove") == 0) {
        iron_strbuf_appendf(sb, "int64_t _bi = ");
        emit_expr_to_buf(sb, instr->call.args[1], fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb,
            ";\n");
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb,
            "if ((uint64_t)_bi >= (uint64_t)_bv->len) "
            "iron_panic_bvec_oob(IRON_SITE, _bi, _bv->len);\n");
        if (ends_payloads) {
            emit_indent(sb, ind + 1);
            iron_strbuf_appendf(sb, "IRON_RECV_PIN_CHECK_IN(&_bv->data[_bi], "
                                    "(size_t)(_bv->len - _bi) * sizeof(%s)); "
                                    "iron_payload_replaced(&_bv->data[_bi], "
                                    "(size_t)(_bv->len - _bi) * sizeof(%s));\n", elem_c, elem_c);
        }
        if (held_places) {
            emit_indent(sb, ind + 1);
            iron_strbuf_appendf(sb, "IRON_HANDOUT_CHECK(&_bv->data[_bi], sizeof(%s), "
                                    "\"remove\");\n", elem_c);
        }
        if (lent_part) {
            emit_indent(sb, ind + 1);
            iron_strbuf_appendf(sb, "%s(&_bv->data[_bi], sizeof(%s), "
                                    "\"remove\");\n", lent_check, elem_c);
        }
        emit_indent(sb, ind + 1);
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = _bv->data[_bi];\n");
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb,
            "iron_mem_move(&_bv->data[_bi], &_bv->data[_bi + 1], "
            "(size_t)(_bv->len - _bi - 1) * sizeof(%s));\n", elem_c);
        /* (The guard on an element that holds a part nothing keeps
         * follows it as a hold does, #2390.) */
        if (held_places || lent_part) {
            emit_indent(sb, ind + 1);
            iron_strbuf_appendf(sb,
                "IRON_MATCH_SHIFTED(&_bv->data[_bi + 1], &_bv->data[_bi], "
                "(size_t)(_bv->len - _bi - 1) * sizeof(%s));\n", elem_c);
        }
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb, "_bv->len--;\n");
    } else if (strcmp(m, "insert") == 0) {
        iron_strbuf_appendf(sb, "int64_t _bi = ");
        emit_expr_to_buf(sb, instr->call.args[1], fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb, "%s _bx = ", elem_c);
        emit_inline_elem_value(sb, bt->array.elem, instr->call.args[2], fn, ctx,
                               ctx->current_block_id);
        iron_strbuf_appendf(sb, ";\n");
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb,
            "if (_bv->len >= %d) iron_panic_bvec_oob(IRON_SITE, _bv->len, %d);\n",
            N, N);
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb,
            "if ((uint64_t)_bi > (uint64_t)_bv->len) "
            "iron_panic_bvec_oob(IRON_SITE, _bi, _bv->len + 1);\n");
        if (ends_payloads) {
            emit_indent(sb, ind + 1);
            iron_strbuf_appendf(sb, "IRON_RECV_PIN_CHECK_IN(&_bv->data[_bi], "
                                    "(size_t)(_bv->len - _bi) * sizeof(%s)); "
                                    "iron_payload_replaced(&_bv->data[_bi], "
                                    "(size_t)(_bv->len - _bi) * sizeof(%s));\n", elem_c, elem_c);
        }
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb,
            "iron_mem_move(&_bv->data[_bi + 1], &_bv->data[_bi], "
            "(size_t)(_bv->len - _bi) * sizeof(%s));\n", elem_c);
        if (held_places || lent_part) {
            emit_indent(sb, ind + 1);
            iron_strbuf_appendf(sb,
                "IRON_MATCH_SHIFTED(&_bv->data[_bi], &_bv->data[_bi + 1], "
                "(size_t)(_bv->len - _bi) * sizeof(%s));\n", elem_c);
        }
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb, "_bv->data[_bi] = _bx; _bv->len++;\n");
    } else if (strcmp(m, "reverse") == 0) {
        if (ends_payloads) {
            iron_strbuf_appendf(sb, "IRON_RECV_PIN_CHECK_IN(_bv, sizeof(*_bv)); IRON_PAYLOAD_REPLACED(_bv);\n");
            emit_indent(sb, ind + 1);
        }
        /* The elements change places inside the vector: what is held in
         * one follows it (#2020). Only an element kept inline can be, or
         * hold, a held place. */
        if (elem_holds_place(bt->array.elem) || lent_part) {
            iron_strbuf_appendf(sb, "IRON_MATCH_REVERSED(_bv->data, (size_t)_bv->len, sizeof(%s));\n", elem_c);
            emit_indent(sb, ind + 1);
        }
        iron_strbuf_appendf(sb,
            "for (int64_t _i = 0, _j = _bv->len - 1; _i < _j; _i++, _j--) { "
            "%s _t = _bv->data[_i]; _bv->data[_i] = _bv->data[_j]; _bv->data[_j] = _t; }\n",
            elem_c);
    } else if (strcmp(m, "sort") == 0) {
        if (ends_payloads) {
            iron_strbuf_appendf(sb, "IRON_RECV_PIN_CHECK_IN(_bv, sizeof(*_bv)); IRON_PAYLOAD_REPLACED(_bv);\n");
            emit_indent(sb, ind + 1);
        }
        iron_strbuf_appendf(sb,
            "if (_bv->len > 1) iron_sort(_bv->data, (size_t)_bv->len, sizeof(%s), "
            "iron_sort_cmp_%s);\n", elem_c, elem_c);
    } else { /* contains */
        iron_strbuf_appendf(sb, "%s _bx = ", elem_c);
        emit_expr_to_buf(sb, instr->call.args[1], fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb, "for (int64_t _i = 0; _i < _bv->len; _i++) { if (");
        if (bt->array.elem->kind == IRON_TYPE_STRING)
            iron_strbuf_appendf(sb, "iron_string_equals(&_bv->data[_i], &_bx)");
        else
            iron_strbuf_appendf(sb, "_bv->data[_i] == _bx");
        iron_strbuf_appendf(sb, ") { ");
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = true; break; } }\n");
    }
    emit_indent(sb, ind);
    iron_strbuf_appendf(sb, "}\n");
    return true;
}

/* `s.byte_at(i)`, `s.byte_at_or(i, d)`, `s.byte_len()` and `s.len()` on a named string: the
 * by-address inline accessors of iron_runtime.h, so a scanning loop reads
 * the string where it lives. The by-value Iron_string_* forms are inline
 * too, but clang re-materializes the by-value copy on every iteration. A
 * string operand that is emitted as an expression (inline eligible) is
 * not an lvalue and keeps the by-value call. */
static bool emit_inline_string_accessor(Iron_StrBuf *sb, IronLIR_Instr *instr,
                                        IronLIR_Func *fn, EmitCtx *ctx,
                                        int ind, bool is_hoisted) {
    if (instr->call.func_decl || instr->call.arg_count < 1 ||
        instr->call.self_by_addr) return false;
    if (!instr->type || instr->type->kind == IRON_TYPE_VOID) return false;
    IronLIR_ValueId fp = instr->call.func_ptr;
    if (fp == IRON_LIR_VALUE_INVALID || fp >= (IronLIR_ValueId)arrlen(fn->value_table) ||
        !fn->value_table[fp] || fn->value_table[fp]->kind != IRON_LIR_FUNC_REF)
        return false;
    const char *name = fn->value_table[fp]->func_ref.func_name;
    if (!name) return false;
    name = emit_resolve_func_c_name(ctx, name);
    if (!name) return false;
    const char *pform = NULL;
    if (strcmp(name, "Iron_string_byte_at") == 0 && instr->call.arg_count == 2)
        pform = "iron_string_byte_at_p";
    else if (strcmp(name, "Iron_string_byte_at_or") == 0 && instr->call.arg_count == 3)
        pform = "iron_string_byte_at_or_p";
    else if (strcmp(name, "Iron_string_byte_len") == 0 && instr->call.arg_count == 1)
        pform = "iron_string_byte_len_p";
    else if (strcmp(name, "Iron_string_len") == 0 && instr->call.arg_count == 1)
        pform = "iron_string_len_p";
    if (!pform) return false;
    IronLIR_ValueId a0 = instr->call.args[0];
    Iron_Type *st = emit_get_value_type(fn, a0);
    if (!st || st->kind != IRON_TYPE_STRING) return false;
    if (a0 == ctx->force_inline_vid ||
        (ctx->inline_eligible && hmgeti(ctx->inline_eligible, a0) >= 0) ||
        iron_vr_get_local_narrowed_type(&ctx->value_range, fn, a0))
        return false;
    emit_indent(sb, ind);
    if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
    emit_val(sb, instr->id);
    iron_strbuf_appendf(sb, " = %s(&", pform);
    emit_val(sb, a0);
    for (int ai = 1; ai < instr->call.arg_count; ai++) {
        iron_strbuf_appendf(sb, ", ");
        emit_expr_to_buf(sb, instr->call.args[ai], fn, ctx, ctx->current_block_id, 0);
    }
    iron_strbuf_appendf(sb, ");\n");
    return true;
}

/* True when `in` produces a growable list of interface values. Such a value
 * is an Iron_SplitList_<Iface> in C whatever produced it, so its methods,
 * indexing and loops go to the split list. The payload of a null-checked
 * `[Iface]?` is a CAST (#1563); a merge of two lists is a PHI. An ALLOCA is
 * a slot, not a value: it is tracked from what is stored to it. */
static bool emit_instr_yields_split_list(const IronLIR_Instr *in) {
    if (in->kind != IRON_LIR_CALL && in->kind != IRON_LIR_GET_FIELD &&
        in->kind != IRON_LIR_LOAD && in->kind != IRON_LIR_GET_INDEX &&
        in->kind != IRON_LIR_CAST && in->kind != IRON_LIR_PHI &&
        in->kind != IRON_LIR_PTR_LOAD && in->kind != IRON_LIR_AWAIT)
        return false;
    return in->id != IRON_LIR_VALUE_INVALID &&
           in->type && in->type->kind == IRON_TYPE_ARRAY &&
           in->type->array.size < 0 && !in->type->array.is_bounded &&
           in->type->array.elem &&
           in->type->array.elem->kind == IRON_TYPE_INTERFACE &&
           in->type->array.elem->interface.decl;
}

/* `xs.len()` on a dynamic list: `(int64_t)(<receiver address>)->count`, the
 * receiver addressed exactly as the out-of-line Iron_List_<T>_len call would
 * receive it (self_by_addr). Returns false for any other call. */
static bool emit_inline_list_len(Iron_StrBuf *sb, IronLIR_Instr *instr,
                                 IronLIR_Func *fn, EmitCtx *ctx,
                                 int ind, bool is_hoisted) {
    if (instr->call.arg_count != 1 || !instr->call.self_by_addr ||
        instr->call.func_decl) return false;
    if (!instr->type || instr->type->kind == IRON_TYPE_VOID) return false;
    IronLIR_ValueId fp = instr->call.func_ptr;
    if (fp == IRON_LIR_VALUE_INVALID || fp >= (IronLIR_ValueId)arrlen(fn->value_table) ||
        !fn->value_table[fp] || fn->value_table[fp]->kind != IRON_LIR_FUNC_REF)
        return false;
    const char *name = fn->value_table[fp]->func_ref.func_name;
    if (!name || strncmp(name, "Iron_List_", 10) != 0) return false;
    size_t nl = strlen(name);
    if (nl < 14 || strcmp(name + nl - 4, "_len") != 0) return false;
    Iron_Type *rt = emit_get_value_type(fn, instr->call.args[0]);
    if (!rt || rt->kind != IRON_TYPE_ARRAY || rt->array.is_bounded ||
        rt->array.size >= 0) return false;
    /* The C name must be the list type of this receiver, so an object
     * method that happens to be called Iron_List_..._len never matches. */
    const char *lt = emit_type_to_c(rt, ctx);
    if (!lt || strncmp(name, lt, strlen(lt)) != 0 || strlen(lt) + 4 != nl) return false;
    emit_indent(sb, ind);
    if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
    emit_val(sb, instr->id);
    iron_strbuf_appendf(sb, " = (int64_t)(");
    emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
    iron_strbuf_appendf(sb, ")->count;\n");
    return true;
}

/* ── Expression inlining recursive helper ─────────────────────────────────── */

/* Recursively build a C expression string for vid.
 * If vid is inline-eligible (single-use pure, same block), reconstructs the
 * producing instruction as a sub-expression. Otherwise emits `_vN`.
 * Always parenthesizes compound expressions for safety. */
/* The drop of the value inside a mutable capture cell (#210): a thunk
 * `static void __cell_drop_<TypeC>(void *p)` in struct_bodies, or "NULL"
 * when the value needs no destruction. */
const char *emit_cell_drop_fn(EmitCtx *ctx, Iron_Type *t) {
    if (!t) return "NULL";
    const char *tc = emit_type_to_c(t, ctx);
    char body[512];
    body[0] = '\0';
    char proto[256];
    proto[0] = '\0';
    if (t->kind == IRON_TYPE_STRING) {
        snprintf(body, sizeof(body), "iron_string_release((Iron_String *)p);");
    } else if (t->kind == IRON_TYPE_NULLABLE && t->nullable.inner &&
               t->nullable.inner->kind == IRON_TYPE_STRING) {
        snprintf(body, sizeof(body),
                 "if (((%s *)p)->has_value) iron_string_release(&((%s *)p)->value);", tc, tc);
    } else if (t->kind == IRON_TYPE_FUNC) {
        snprintf(body, sizeof(body), "iron_closure_release(*(Iron_Closure *)p);");
    } else if (t->kind == IRON_TYPE_RC) {
        snprintf(body, sizeof(body), "iron_rc_release(*(void **)p);");
    } else if (t->kind == IRON_TYPE_WEAK_RC) {
        snprintf(body, sizeof(body), "iron_weak_rc_release(*(void **)p);");
    } else if (t->kind == IRON_TYPE_NULLABLE && t->nullable.inner &&
               t->nullable.inner->kind == IRON_TYPE_RC) {
        snprintf(body, sizeof(body),
                 "if (((%s *)p)->has_value) iron_rc_release((void *)((%s *)p)->value);", tc, tc);
    } else if (t->kind == IRON_TYPE_ARRAY && t->array.size < 0 && !t->array.is_bounded) {
        snprintf(body, sizeof(body), "%s_free((%s *)p);", tc, tc);
    } else if (t->kind == IRON_TYPE_ARRAY && t->array.is_bounded &&
               bvec_needs_glue(ctx, t, false)) {
        emit_ensure_bvec_glue(ctx, t, true);
        snprintf(proto, sizeof(proto), "static void %s_drop(%s *self);\n", tc, tc);
        snprintf(body, sizeof(body), "%s_drop((%s *)p);", tc, tc);
    } else if (t->kind == IRON_TYPE_NULLABLE && optional_needs_glue(ctx, t, false)) {
        emit_ensure_optional_glue(ctx, t, true);
        snprintf(proto, sizeof(proto), "static void %s_drop(%s *self);\n", tc, tc);
        snprintf(body, sizeof(body), "%s_drop((%s *)p);", tc, tc);
    } else if (t->kind == IRON_TYPE_ENUM && enum_needs_glue(ctx, t, false)) {
        snprintf(body, sizeof(body), "%s_drop((%s *)p);", tc, tc);
    } else if (t->kind == IRON_TYPE_TUPLE && tuple_needs_glue(ctx, t, false)) {
        /* A tuple that owns something: a map's value `([Int], Int)` (the
         * table dropped it as plain bytes and leaked the list). */
        emit_ensure_tuple_glue(ctx, t, true);
        snprintf(proto, sizeof(proto), "static void %s_drop(%s *self);\n", tc, tc);
        snprintf(body, sizeof(body), "%s_drop((%s *)p);", tc, tc);
    } else if (t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
               strcmp(t->object.decl->name, "Box") == 0 && t->object.elem) {
        /* A Box owns its heap cell: a map value overwritten by put. */
        emit_ensure_box(ctx, t->object.elem);
        snprintf(proto, sizeof(proto), "static void %s_free(%s *box);\n", tc, tc);
        snprintf(body, sizeof(body), "%s_free((%s *)p);", tc, tc);
    } else if (t->kind == IRON_TYPE_OBJECT && t->object.decl &&
               od_needs_drop(ctx, t->object.decl)) {
        emit_ensure_drop(ctx, tc, t->object.decl);
        snprintf(proto, sizeof(proto), "static void %s_drop(%s *self);\n", tc, tc);
        snprintf(body, sizeof(body), "%s_drop((%s *)p);", tc, tc);
    } else if (t->kind == IRON_TYPE_INTERFACE && iface_needs_glue(ctx, t, false)) {
        emit_ensure_iface_glue(ctx, t, true);
        snprintf(proto, sizeof(proto), "static void %s_drop(%s *self);\n", tc, tc);
        snprintf(body, sizeof(body), "%s_drop((%s *)p);", tc, tc);
    } else {
        return "NULL";
    }
    char name[300];
    /* `weak rc T` renders like `rc T` but releases with the weak count. */
    snprintf(name, sizeof(name), "__cell_drop_%s%s",
             t->kind == IRON_TYPE_WEAK_RC ? "weak_" : "", tc);
    /* `rc T` renders as `Iron_T*`: keep the thunk name an identifier. */
    for (char *q = name; *q; q++) if (*q == '*' || *q == ' ') *q = '_';
    if (shgeti(ctx->cell_drop_fns, name) < 0) {
        char *key = iron_arena_strdup(ctx->arena, name, strlen(name));
        if (!key) iron_oom_abort("emit_c.c:emit_cell_drop_fn");
        shput(ctx->cell_drop_fns, key, 1);
        iron_strbuf_appendf(&ctx->struct_bodies,
                            "%sstatic void %s(void *p) { %s }\n\n", proto, name, body);
    }
    return iron_arena_strdup(ctx->arena, name, strlen(name));
}

/* String ordering: `<`, `<=`, `>`, `>=` on two strings compare their
 * bytes through iron_string_compare; the C operator would compare the
 * struct. Emits `(iron_string_compare(&l, &r) OP 0)` and returns true, or
 * emits nothing and returns false when the operands are not strings. */
static bool emit_string_ordering(Iron_StrBuf *sb, IronLIR_Instr *instr,
                                 const char *op, IronLIR_Func *fn, EmitCtx *ctx,
                                 IronLIR_BlockId use_block_id, int depth) {
    Iron_Type *lty = emit_get_value_type(fn, instr->binop.left);
    if (!lty || lty->kind != IRON_TYPE_STRING) return false;
    iron_strbuf_appendf(sb, "(iron_string_compare(&(");
    emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth + 1);
    iron_strbuf_appendf(sb, "), &(");
    emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth + 1);
    iron_strbuf_appendf(sb, ")) %s 0)", op);
    return true;
}

/* `==` / `!=` where an operand is a nullable pointer or handle (`?*T`,
 * `?*unchecked T`, `shared T?`, `weak T?`). Such a value is an
 * Iron_Optional_<T> struct, which C cannot compare. Two nullables are equal
 * when both are null or both hold the same pointer; a nullable equals a
 * plain pointer when it holds that pointer. `.value` never decides the
 * result when a side is null. Operands are printed more than once, which is
 * safe because emit_expr_to_buf prints a temporary or a pure inline
 * expression (the tuple case relies on the same). Emits the comparison and
 * returns true, or emits nothing and returns false for any other operand
 * types (#1564). */
static bool emit_optional_equality(Iron_StrBuf *sb, IronLIR_Instr *instr, bool negate,
                                   IronLIR_Func *fn, EmitCtx *ctx,
                                   IronLIR_BlockId use_block_id, int depth) {
    Iron_Type *lty = emit_get_value_type(fn, instr->binop.left);
    Iron_Type *rty = emit_get_value_type(fn, instr->binop.right);
    if (!lty || !rty) return false;
    bool lopt = lty->kind == IRON_TYPE_NULLABLE && lty->nullable.inner;
    bool ropt = rty->kind == IRON_TYPE_NULLABLE && rty->nullable.inner;
    if (!lopt && !ropt) return false;
    if (lty->kind == IRON_TYPE_NULL || rty->kind == IRON_TYPE_NULL) return false;
    const Iron_Type *inner = lopt ? lty->nullable.inner : rty->nullable.inner;
    if (inner->kind != IRON_TYPE_PTR && inner->kind != IRON_TYPE_RC &&
        inner->kind != IRON_TYPE_WEAK_RC) return false;
    bool fat = inner->kind == IRON_TYPE_PTR && !inner->ptr.is_unchecked;
    IronLIR_ValueId l = instr->binop.left, r = instr->binop.right;
    iron_strbuf_appendf(sb, negate ? "(!(" : "(");
    if (lopt && ropt) {
        /* (L).has_value == (R).has_value && (!(L).has_value || EQ) */
        iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, l, fn, ctx, use_block_id, depth + 1);
        iron_strbuf_appendf(sb, ").has_value == (");
        emit_expr_to_buf(sb, r, fn, ctx, use_block_id, depth + 1);
        iron_strbuf_appendf(sb, ").has_value && (!(");
        emit_expr_to_buf(sb, l, fn, ctx, use_block_id, depth + 1);
        iron_strbuf_appendf(sb, ").has_value || ");
    } else {
        /* (N).has_value && (EQ) for the nullable side N */
        iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, lopt ? l : r, fn, ctx, use_block_id, depth + 1);
        iron_strbuf_appendf(sb, ").has_value && (");
    }
    /* EQ: iron_fatptr_equal for a checked pointer, C `==` otherwise. */
    iron_strbuf_appendf(sb, fat ? "iron_fatptr_equal((" : "((");
    emit_expr_to_buf(sb, l, fn, ctx, use_block_id, depth + 1);
    iron_strbuf_appendf(sb, lopt ? ").value" : ")");
    iron_strbuf_appendf(sb, fat ? ", (" : " == (");
    emit_expr_to_buf(sb, r, fn, ctx, use_block_id, depth + 1);
    iron_strbuf_appendf(sb, ropt ? ").value" : ")");
    iron_strbuf_appendf(sb, "))");
    iron_strbuf_appendf(sb, negate ? "))" : ")");
    return true;
}

/* An enum payload value in a construction: a concrete object going into
 * an interface-typed payload is wrapped in the interface union (#261). */
static void emit_enum_payload_value(Iron_StrBuf *sb, IronLIR_Func *fn, EmitCtx *ctx,
                                    IronLIR_Instr *instr, int pi,
                                    IronLIR_BlockId use_block_id, int depth) {
    IronLIR_ValueId vid = instr->construct.field_vals[1 + pi];
    Iron_Type *et = instr->construct.type;
    Iron_Type *pt = NULL;
    if (et && et->kind == IRON_TYPE_ENUM && et->enu.variant_payload_types) {
        int vi = -1;
        IronLIR_ValueId tag_vid = instr->construct.field_vals[0];
        IronLIR_Instr *tag_in = (tag_vid != IRON_LIR_VALUE_INVALID &&
                                 tag_vid < (IronLIR_ValueId)arrlen(fn->value_table))
                                ? fn->value_table[tag_vid] : NULL;
        if (tag_in && tag_in->kind == IRON_LIR_CONST_INT) vi = (int)tag_in->const_int.value;
        if (vi >= 0 && et->enu.variant_payload_types[vi]) pt = et->enu.variant_payload_types[vi][pi];
    }
    Iron_Type *vt = emit_get_value_type(fn, vid);
    if (pt && pt->kind == IRON_TYPE_INTERFACE && pt->interface.decl &&
        vt && vt->kind == IRON_TYPE_OBJECT && vt->object.decl && vt->object.decl->name) {
        iron_strbuf_appendf(sb, "%s_from_%s(",
                            emit_mangle_name(pt->interface.decl->name, ctx->arena),
                            emit_c_user_identifier(vt->object.decl->name, ctx->arena));
        emit_iface_wrap_operand(sb, vid, fn, ctx, use_block_id, depth);
        iron_strbuf_appendf(sb, ")");
        return;
    }
    emit_expr_to_buf(sb, vid, fn, ctx, use_block_id, depth);
}

/* A float converted to an integer type goes through the saturating
 * helpers of iron_runtime.h (iron_f2i_*): the plain C cast is undefined
 * for NaN and for values outside the target's range. NULL for any other
 * conversion. */
static const char *emit_float_to_int_helper(IronLIR_Func *fn, IronLIR_Instr *instr,
                                            EmitCtx *ctx) {
    Iron_Type *st = emit_get_value_type(fn, instr->cast.value);
    Iron_Type *dt = instr->cast.target_type;
    if (!st || !dt || !iron_type_is_float(st) || !iron_type_is_integer(dt)) return NULL;
    const char *c = emit_type_to_c(dt, ctx);
    static const char *const names[][2] = {
        {"int8_t", "iron_f2i_i8"},   {"int16_t", "iron_f2i_i16"},
        {"int32_t", "iron_f2i_i32"}, {"int64_t", "iron_f2i_i64"},
        {"uint8_t", "iron_f2i_u8"},  {"uint16_t", "iron_f2i_u16"},
        {"uint32_t", "iron_f2i_u32"}, {"uint64_t", "iron_f2i_u64"},
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (strcmp(c, names[i][0]) == 0) return names[i][1];
    return NULL;
}

/* `<<` / `>>` through the defined-shift helpers of iron_runtime.h. A
 * constant count inside the width keeps the plain operator (on unsigned
 * bits for <<). */
static void emit_shift_expr(Iron_StrBuf *sb, IronLIR_Instr *instr, IronLIR_Func *fn,
                            EmitCtx *ctx, IronLIR_BlockId use_block_id, int depth) {
    bool shl = instr->kind == IRON_LIR_SHL;
    const char *cty = emit_type_to_c(instr->type, ctx);
    const char *sfx = "i64"; int width = 64; const char *ucty = "uint64_t";
    if (strcmp(cty, "int32_t") == 0) { sfx = "i32"; width = 32; ucty = "uint32_t"; }
    else if (strcmp(cty, "uint64_t") == 0) { sfx = "u64"; }
    /* A narrower type: the plain operator only for a count inside its own
     * width (`x >> 33` on a uint32_t is undefined C and printed garbage);
     * any other count goes through the 64-bit helper on the widened value,
     * whose result truncated to the type is the defined one (0, or the
     * sign for a signed `>>`). */
    else if (strcmp(cty, "uint32_t") == 0) width = 32;
    else if (strcmp(cty, "int16_t") == 0 || strcmp(cty, "uint16_t") == 0) width = 16;
    else if (strcmp(cty, "int8_t") == 0 || strcmp(cty, "uint8_t") == 0) width = 8;
    int64_t k = 0;
    if (emit_divisor_const_int(fn, instr->binop.right, &k) && k >= 0 && k < width) {
        if (shl) {
            iron_strbuf_appendf(sb, "((%s)((%s)", cty, ucty);
            emit_expr_to_buf(sb, instr->binop.left, fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, " << %lld))", (long long)k);
        } else {
            iron_strbuf_appendf(sb, "(");
            emit_expr_to_buf(sb, instr->binop.left, fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, " >> %lld)", (long long)k);
        }
        return;
    }
    iron_strbuf_appendf(sb, "iron_%s_%s(", shl ? "shl" : "shr", sfx);
    emit_expr_to_buf(sb, instr->binop.left, fn, ctx, use_block_id, depth+1);
    iron_strbuf_appendf(sb, ", ");
    /* The helpers take the count as int64_t: a UInt64 count of 2^63 or more
     * arrived negative and panicked as a negative shift. */
    Iron_Type *kt = emit_get_value_type(fn, instr->binop.right);
    bool ucount = kt && (kt->kind == IRON_TYPE_UINT64 || kt->kind == IRON_TYPE_UINT);
    if (ucount) iron_strbuf_appendf(sb, "iron_shift_count_u64(");
    emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
    if (ucount) iron_strbuf_appendf(sb, ")");
    iron_strbuf_appendf(sb, ", IRON_SITE)");
}

/* The GET_FIELD reads a boxed slot of a recursive enum payload (field path
 * "data.Variant._N" with slot N boxed): the C field is a pointer to the value.
 * Both the statement and the inlined expression forms dereference it. */
static bool emit_field_is_boxed_payload(IronLIR_Func *fn, IronLIR_Instr *instr) {
    bool needs_deref = false;
    if (instr->field.field) {
        const char *last_dot = strrchr(instr->field.field, '.');
        if (last_dot && last_dot[1] == '_' && last_dot[2] >= '0' && last_dot[2] <= '9') {
            const char *data_pos = strstr(instr->field.field, "data.");
            if (data_pos) {
                const char *vname_start = data_pos + 5; /* skip "data." */
                const char *vname_end = strchr(vname_start, '.');
                if (vname_end) {
                    int slot_idx = atoi(last_dot + 2);
                    /* Resolve the object's enum type through LOAD/ALLOCA */
                    Iron_Type *obj_enum_type = NULL;
                    IronLIR_ValueId obj_vid = instr->field.object;
                    /* First try direct type */
                    Iron_Type *direct_t = emit_get_value_type(fn, obj_vid);
                    if (direct_t && direct_t->kind == IRON_TYPE_ENUM) {
                        obj_enum_type = direct_t;
                    } else if (obj_vid != IRON_LIR_VALUE_INVALID &&
                               obj_vid < (IronLIR_ValueId)arrlen(fn->value_table) &&
                               fn->value_table[obj_vid] &&
                               fn->value_table[obj_vid]->kind == IRON_LIR_LOAD) {
                        /* LOAD from ALLOCA: look at the alloca type */
                        IronLIR_ValueId ptr = fn->value_table[obj_vid]->load.ptr;
                        if (ptr != IRON_LIR_VALUE_INVALID &&
                            ptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                            fn->value_table[ptr] &&
                            fn->value_table[ptr]->kind == IRON_LIR_ALLOCA) {
                            Iron_Type *at = fn->value_table[ptr]->alloca.alloc_type;
                            if (at && at->kind == IRON_TYPE_ENUM) obj_enum_type = at;
                        }
                    }
                    if (obj_enum_type && obj_enum_type->enu.decl &&
                        obj_enum_type->enu.payload_is_boxed) {
                        Iron_EnumDecl *ged = obj_enum_type->enu.decl;
                        size_t vname_len = (size_t)(vname_end - vname_start);
                        char vname[128];
                        if (vname_len < sizeof(vname)) {
                            memcpy(vname, vname_start, vname_len);
                            vname[vname_len] = '\0';
                            for (int vi = 0; vi < ged->variant_count; vi++) {
                                /* PROT-03 row 34 (AUDIT-01 M-severity):
                                 * loop-bound + non-NULL assert before the
                                 * Iron_EnumVariant cast from a void**
                                 * variants array. */
                                assert(vi >= 0 && vi < ged->variant_count);
                                assert(ged->variants[vi] != NULL);
                                Iron_EnumVariant *gev = (Iron_EnumVariant *)ged->variants[vi];
                                if (strcmp(gev->name, vname) == 0) {
                                    if (obj_enum_type->enu.payload_is_boxed[vi] &&
                                        slot_idx < gev->payload_count &&
                                        obj_enum_type->enu.payload_is_boxed[vi][slot_idx]) {
                                        needs_deref = true;
                                    }
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    return needs_deref;
}

void emit_expr_to_buf(Iron_StrBuf *sb, IronLIR_ValueId vid,
                       IronLIR_Func *fn, EmitCtx *ctx,
                       IronLIR_BlockId use_block_id, int depth) {
    bool bare_cmp = depth == 0 && ctx->bare_cond;
    ctx->bare_cond = false;
    bool narrow_wrapped = ctx->narrow_wrapped;
    ctx->narrow_wrapped = false;
    if (vid == IRON_LIR_VALUE_INVALID) {
        iron_strbuf_appendf(sb, "_v_invalid");
        return;
    }

    bool forced = (vid == ctx->force_inline_vid);

    /* Step 1: Check inline eligibility */
    if (!forced && (!ctx->inline_eligible || hmgeti(ctx->inline_eligible, vid) < 0)) {
        /* P7 changes storage width, never the width of an Iron expression.
         * Restore the semantic type at the read, BEFORE C promotions apply
         * to arithmetic, shifts, negation, or unsigned complement. Casting
         * only the result is too late (e.g. int32_t x; int64_t y = x*x).
         * Inline LOADs recurse here through their alloca; non-inline LOADs
         * and arithmetic temporaries are handled here directly. Address-
         * observable slots are excluded from narrowing by the analysis. */
        if (iron_vr_get_local_narrowed_type(&ctx->value_range, fn, vid)) {
            IronLIR_Instr *value = fn->value_table[vid];
            Iron_Type *type = value->kind == IRON_LIR_ALLOCA
                                ? value->alloca.alloc_type : value->type;
            iron_strbuf_appendf(sb, "((%s)", emit_type_to_c(type, ctx));
            emit_val(sb, vid);
            iron_strbuf_appendf(sb, ")");
            return;
        }
        emit_val(sb, vid);
        return;
    }

    /* Step 2: Block-boundary check — prefer inlining within same block.
     * However, if the value IS inline-eligible (its declaration was suppressed),
     * we MUST inline it regardless of block boundary, since emit_val would
     * reference an undeclared variable. This is safe because inline-eligible
     * values have exactly one use and passed ordering-hazard checks. */
    if (ctx->value_block && !forced) {
        ptrdiff_t vb_idx = hmgeti(ctx->value_block, vid);
        if (vb_idx < 0 || (IronLIR_BlockId)ctx->value_block[vb_idx].value != use_block_id) {
            /* Only bail out if the value has a declaration (not inline-eligible) */
            if (!ctx->inline_eligible || hmgeti(ctx->inline_eligible, vid) < 0) {
                emit_val(sb, vid);
                return;
            }
            /* Otherwise: value is inline-eligible with no declaration — must inline */
        }
    }

    /* Step 3: Stack-array exclusion */
    if (ctx->opt_info->stack_array_ids &&
        hmgeti(ctx->opt_info->stack_array_ids, vid) >= 0) {
        emit_val(sb, vid);
        return;
    }

    /* Step 4: Look up the producing instruction */
    if (vid >= (IronLIR_ValueId)arrlen(fn->value_table) || fn->value_table[vid] == NULL) {
        emit_val(sb, vid);
        return;
    }
    IronLIR_Instr *instr = fn->value_table[vid];

    /* Step 4b: Never inline CALL — emit_expr_to_buf doesn't handle array
     * parameter splitting or other call-specific emit logic. */
    if (instr->kind == IRON_LIR_CALL) {
        emit_val(sb, vid);
        return;
    }

    /* Step 5: Deep-expression anchor comment */
    if (depth > 3) {
        iron_strbuf_appendf(sb, "/* %s */ ", emit_vname(vid));
    }

    /* Step 5b: C computes 8 and 16 bit arithmetic in int, so an inlined
     * result is not wrapped to its width until it is stored: `(a + a) < 0`
     * with a = 100 : Int8 compared 200, and `~u % 4` with u = 221 : UInt8
     * took -222 % 4 (#342). Truncate the inlined result to its type. */
    /* The same holds for 32 bit values computed by a 64-bit helper
     * (iron_idiv64, iron_shl_i64, ...): `~(31 / d)` on UInt32 complemented
     * the int64_t quotient. */
    if (!narrow_wrapped && instr->type &&
        (instr->type->kind == IRON_TYPE_INT8 || instr->type->kind == IRON_TYPE_INT16 ||
         instr->type->kind == IRON_TYPE_UINT8 || instr->type->kind == IRON_TYPE_UINT16 ||
         instr->type->kind == IRON_TYPE_INT32 || instr->type->kind == IRON_TYPE_UINT32)) {
        switch ((int)instr->kind) {
        case IRON_LIR_ADD: case IRON_LIR_SUB: case IRON_LIR_MUL:
        case IRON_LIR_DIV: case IRON_LIR_NEG: case IRON_LIR_BNOT:
        case IRON_LIR_SHL: case IRON_LIR_MOD: case IRON_LIR_SHR:
            iron_strbuf_appendf(sb, "((%s)", emit_type_to_c(instr->type, ctx));
            ctx->narrow_wrapped = true;
            emit_expr_to_buf(sb, vid, fn, ctx, use_block_id, depth);
            iron_strbuf_appendf(sb, ")");
            return;
        default:
            break;
        }
    }

    /* Step 6: Build expression based on instruction kind */
    switch ((int)(instr->kind)) {

    /* Binary ops */
    case IRON_LIR_ADD:
        iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, " + ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, ")");
        break;
    case IRON_LIR_SUB:
        iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, " - ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, ")");
        break;
    case IRON_LIR_MUL:
        iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, " * ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, ")");
        break;
    case IRON_LIR_DIV: {
        /* Mirror the statement-form DIV: integer division goes through the
         * DIV-01 checked helper even when textually inlined into a consumer
         * expression, so the panic guard cannot be optimized away by
         * inlining. Floats keep the raw operator. Constant nonzero divisors
         * take the emit_divisor_const_int fast path (same semantics, no
         * helper call). */
        const char *div_cty = emit_type_to_c(instr->type, ctx);
        bool div_is_unsigned = strcmp(div_cty, "uint64_t") == 0;
        int64_t div_k = 0;
        if (strcmp(div_cty, "double") == 0 || strcmp(div_cty, "float") == 0) {
            iron_strbuf_appendf(sb, "(");
            emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, " / ");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, ")");
        } else if (emit_divisor_const_int(fn, instr->binop.right, &div_k) &&
                   div_k != 0 && (div_is_unsigned || div_k != -1)) {
            iron_strbuf_appendf(sb, "(");
            emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, " / ");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, ")");
        } else if (!div_is_unsigned &&
                   emit_divisor_const_int(fn, instr->binop.right, &div_k) &&
                   div_k == -1) {
            /* iron_idiv64's b==-1 arm verbatim: INT64_MIN-safe negate. */
            iron_strbuf_appendf(sb, "((int64_t)(0u - (uint64_t)");
            emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, "))");
        } else {
            iron_strbuf_appendf(sb, "%s(",
                                div_is_unsigned ? "iron_udiv64"
                                                : "iron_idiv64");
            emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, ", ");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, ", IRON_SITE)");
        }
        break;
    }
    case IRON_LIR_MOD: {
        const char *mod_cty = emit_type_to_c(instr->type, ctx);
        bool mod_is_unsigned = strcmp(mod_cty, "uint64_t") == 0;
        int64_t mod_k = 0;
        if (strcmp(mod_cty, "double") == 0 || strcmp(mod_cty, "float") == 0) {
            /* C has no `%` on floats: the remainder truncated toward zero,
             * like the integer one, is fmod (manual 3.2). */
            iron_strbuf_appendf(sb, "%s(", strcmp(mod_cty, "float") == 0
                                ? "__builtin_fmodf" : "__builtin_fmod");
            emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, ", ");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, ")");
        } else if (emit_divisor_const_int(fn, instr->binop.right, &mod_k) &&
                   mod_k != 0 && (mod_is_unsigned || mod_k != -1)) {
            iron_strbuf_appendf(sb, "(");
            emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, " %% ");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, ")");
        } else if (!mod_is_unsigned &&
                   emit_divisor_const_int(fn, instr->binop.right, &mod_k) &&
                   mod_k == -1) {
            /* iron_imod64's b==-1 arm verbatim: result is 0. */
            iron_strbuf_appendf(sb, "((int64_t)0)");
        } else {
            iron_strbuf_appendf(sb, "%s(",
                                mod_is_unsigned ? "iron_umod64"
                                                : "iron_imod64");
            emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, ", ");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, ", IRON_SITE)");
        }
        break;
    }
    /* Comparisons are parenthesized at every depth: the statement emitter
     * passes depth 0 for its operands, so `(a == 6) != (b == 3)` came out
     * as `true != b == 3`, which C reads as `(true != b) == 3` (#336). Only
     * the top comparison of a branch condition goes bare (bare_cond). */
    case IRON_LIR_EQ: {
        if (emit_optional_equality(sb, instr, false, fn, ctx, use_block_id, depth)) break;
        /* Phase 59 01d: tuple equality — element-wise && of primitive
         * comparisons or iron_string_equals() for string elements. The
         * typechecker has already guaranteed matching arity + types.
         * Phase 59 P05: also handle plain `String == String` via
         * iron_string_equals() rather than the broken pointer-compare
         * `==` that the previous fall-through emitted. */
        Iron_Type *lty = emit_get_value_type(fn, instr->binop.left);
        if (lty && lty->kind == IRON_TYPE_TUPLE) {
            if (!bare_cmp) iron_strbuf_appendf(sb, "(");
            iron_strbuf_appendf(sb, "(");
            int nc = lty->tuple.elem_count;
            for (int i = 0; i < nc; i++) {
                if (i > 0) iron_strbuf_appendf(sb, " && ");
                const Iron_Type *et = lty->tuple.elem_types[i];
                bool is_string = et && et->kind == IRON_TYPE_STRING;
                if (is_string) {
                    iron_strbuf_appendf(sb, "iron_string_equals(&(");
                    emit_expr_to_buf(sb, instr->binop.left, fn, ctx, use_block_id, depth+1);
                    iron_strbuf_appendf(sb, ").v%d, &(", i);
                    emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
                    iron_strbuf_appendf(sb, ").v%d)", i);
                } else {
                    iron_strbuf_appendf(sb, "(");
                    emit_expr_to_buf(sb, instr->binop.left, fn, ctx, use_block_id, depth+1);
                    iron_strbuf_appendf(sb, ").v%d == (", i);
                    emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
                    iron_strbuf_appendf(sb, ").v%d", i);
                }
            }
            iron_strbuf_appendf(sb, ")");
            if (!bare_cmp) iron_strbuf_appendf(sb, ")");
            break;
        }
        if (lty && lty->kind == IRON_TYPE_ENUM && lty->enu.decl &&
            lty->enu.decl->has_payloads) {
            /* A tagged union: <Enum>_eq compares tag and payload; against a
             * unit variant of an enum without one, the tags decide. */
            bool full = iron_type_enum_has_equality(lty);
            if (full) iron_strbuf_appendf(sb, "%s_eq(", emit_type_to_c(lty, ctx));
            else iron_strbuf_appendf(sb, "((");
            emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, full ? ", " : ").tag == (");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, full ? ")" : ").tag)");
            break;
        }
        if (lty && lty->kind == IRON_TYPE_STRING) {
            iron_strbuf_appendf(sb, "iron_string_equals(&(");
            emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, "), &(");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, "))");
            break;
        }
        if (lty && lty->kind == IRON_TYPE_PTR && !lty->ptr.is_unchecked) {
            /* Checked pointers are 16-byte Iron_FatPtr values, so C cannot
             * compare them as structs. Identity includes the generation: a
             * stale snapshot is not the same pointer as a later allocation
             * that reused its address (#707). */
            iron_strbuf_appendf(sb, "iron_fatptr_equal(");
            emit_expr_to_buf(sb, instr->binop.left, fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, ", ");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, ")");
            break;
        }
        if (!bare_cmp) iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, " == ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
        if (!bare_cmp) iron_strbuf_appendf(sb, ")");
        break;
    }
    case IRON_LIR_NEQ: {
        if (emit_optional_equality(sb, instr, true, fn, ctx, use_block_id, depth)) break;
        /* Phase 59 01d: tuple inequality — !(elementwise ==).
         * Phase 59 P05: handle plain String != String via iron_string_equals. */
        Iron_Type *lty = emit_get_value_type(fn, instr->binop.left);
        if (lty && lty->kind == IRON_TYPE_TUPLE) {
            if (!bare_cmp) iron_strbuf_appendf(sb, "(");
            iron_strbuf_appendf(sb, "!(");
            int nc = lty->tuple.elem_count;
            for (int i = 0; i < nc; i++) {
                if (i > 0) iron_strbuf_appendf(sb, " && ");
                const Iron_Type *et = lty->tuple.elem_types[i];
                bool is_string = et && et->kind == IRON_TYPE_STRING;
                if (is_string) {
                    iron_strbuf_appendf(sb, "iron_string_equals(&(");
                    emit_expr_to_buf(sb, instr->binop.left, fn, ctx, use_block_id, depth+1);
                    iron_strbuf_appendf(sb, ").v%d, &(", i);
                    emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
                    iron_strbuf_appendf(sb, ").v%d)", i);
                } else {
                    iron_strbuf_appendf(sb, "(");
                    emit_expr_to_buf(sb, instr->binop.left, fn, ctx, use_block_id, depth+1);
                    iron_strbuf_appendf(sb, ").v%d == (", i);
                    emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
                    iron_strbuf_appendf(sb, ").v%d", i);
                }
            }
            iron_strbuf_appendf(sb, ")");
            if (!bare_cmp) iron_strbuf_appendf(sb, ")");
            break;
        }
        if (lty && lty->kind == IRON_TYPE_ENUM && lty->enu.decl &&
            lty->enu.decl->has_payloads) {
            bool full = iron_type_enum_has_equality(lty);
            if (full) iron_strbuf_appendf(sb, "(!%s_eq(", emit_type_to_c(lty, ctx));
            else iron_strbuf_appendf(sb, "(((");
            emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, full ? ", " : ").tag != (");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, full ? "))" : ").tag))");
            break;
        }
        if (lty && lty->kind == IRON_TYPE_STRING) {
            iron_strbuf_appendf(sb, "(!iron_string_equals(&(");
            emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, "), &(");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, ")))");
            break;
        }
        if (lty && lty->kind == IRON_TYPE_PTR && !lty->ptr.is_unchecked) {
            iron_strbuf_appendf(sb, "(!iron_fatptr_equal(");
            emit_expr_to_buf(sb, instr->binop.left, fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, ", ");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, "))");
            break;
        }
        if (!bare_cmp) iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, " != ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
        if (!bare_cmp) iron_strbuf_appendf(sb, ")");
        break;
    }
    case IRON_LIR_LT:
        if (emit_string_ordering(sb, instr, "<", fn, ctx, use_block_id, depth)) break;
        if (!bare_cmp) iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, " < ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
        if (!bare_cmp) iron_strbuf_appendf(sb, ")");
        break;
    case IRON_LIR_LTE:
        if (emit_string_ordering(sb, instr, "<=", fn, ctx, use_block_id, depth)) break;
        if (!bare_cmp) iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, " <= ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
        if (!bare_cmp) iron_strbuf_appendf(sb, ")");
        break;
    case IRON_LIR_GT:
        if (emit_string_ordering(sb, instr, ">", fn, ctx, use_block_id, depth)) break;
        if (!bare_cmp) iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, " > ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
        if (!bare_cmp) iron_strbuf_appendf(sb, ")");
        break;
    case IRON_LIR_GTE:
        if (emit_string_ordering(sb, instr, ">=", fn, ctx, use_block_id, depth)) break;
        if (!bare_cmp) iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, " >= ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
        if (!bare_cmp) iron_strbuf_appendf(sb, ")");
        break;
    case IRON_LIR_AND:
        iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, " && ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, ")");
        break;
    case IRON_LIR_OR:
        iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, " || ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, ")");
        break;

    /* Bitwise binary ops */
    case IRON_LIR_SHL:
    case IRON_LIR_SHR:
        emit_shift_expr(sb, instr, fn, ctx, use_block_id, depth);
        break;
    case IRON_LIR_BAND:
        iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, " & ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, ")");
        break;
    case IRON_LIR_BOR:
        iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, " | ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, ")");
        break;
    case IRON_LIR_BXOR:
        iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, instr->binop.left,  fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, " ^ ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, ")");
        break;

    /* Unary ops. The operand is parenthesized: an inlined comparison
     * (`x == 1`) under `!` read as `(!x) == 1` (#333). */
    case IRON_LIR_NEG:
        iron_strbuf_appendf(sb, "(-(");
        emit_expr_to_buf(sb, instr->unop.operand, fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, "))");
        break;
    case IRON_LIR_NOT:
        iron_strbuf_appendf(sb, "(!(");
        emit_expr_to_buf(sb, instr->unop.operand, fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, "))");
        break;
    case IRON_LIR_BNOT:
        iron_strbuf_appendf(sb, "(~(");
        emit_expr_to_buf(sb, instr->unop.operand, fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, "))");
        break;

    /* Constants */
    case IRON_LIR_CONST_INT:
        /* INT64_MIN as -9223372036854775807LL - 1: the token
         * 9223372036854775808LL does not fit in long long (clang warns and
         * reads it as unsigned). */
        if (instr->const_int.value == INT64_MIN)
            iron_strbuf_appendf(sb, "((%s)(-9223372036854775807LL - 1))",
                                emit_type_to_c(instr->type, ctx));
        else
            iron_strbuf_appendf(sb, "((%s)%lldLL)",
                                emit_type_to_c(instr->type, ctx),
                                (long long)instr->const_int.value);
        break;
    case IRON_LIR_CONST_FLOAT:
        emit_float_literal(sb, instr->const_float.value,
                           emit_type_to_c(instr->type, ctx));
        break;
    case IRON_LIR_CONST_BOOL:
        iron_strbuf_appendf(sb, "%s", instr->const_bool.value ? "true" : "false");
        break;
    case IRON_LIR_CONST_NULL: {
        /* A null typed as T? is an empty optional, not a pointer. A typed
         * null also stands for "no value yet" (the incoming value of a loop
         * phi before the first iteration: the variable of a `for` nested in
         * another loop), so it takes the zero of its C type, as the
         * statement form below does: NULL for a pointer, 0 for a scalar,
         * {0} for a struct such as Iron_String. */
        Iron_Type *nt = instr->type;
        bool untyped = !nt || nt->kind == IRON_TYPE_NULL ||
                       nt->kind == IRON_TYPE_VOID || nt->kind == IRON_TYPE_ERROR ||
                       (nt->kind == IRON_TYPE_WEAK_RC && nt->weak_rc.inner &&
                        nt->weak_rc.inner->kind == IRON_TYPE_NULL);
        const char *c_type = untyped ? "void*" : emit_type_to_c(nt, ctx);
        if (untyped || strchr(c_type, '*')) {
            iron_strbuf_appendf(sb, "NULL");
        } else if (iron_type_is_integer(nt) || iron_type_is_float(nt) ||
                   nt->kind == IRON_TYPE_BOOL) {
            iron_strbuf_appendf(sb, "0");
        } else {
            iron_strbuf_appendf(sb, "((%s){0})", c_type);
        }
        break;
    }

    /* LOAD: pass through to the stored value (alloca variable) */
    case IRON_LIR_LOAD: {
        /* Split-loop body: the loop variable's slot is dead storage there;
         * the per-branch item carries the element. */
        if (ctx->in_split_loop &&
            ctx->split_loop_var_alloca != IRON_LIR_VALUE_INVALID &&
            instr->load.ptr == ctx->split_loop_var_alloca) {
            emit_val(sb, ctx->split_loop_item_vid);
            break;
        }
        /* Check for param alias — inline as the param value */
        if (ctx->param_alias_ids) {
            ptrdiff_t pa_idx = hmgeti(ctx->param_alias_ids, instr->load.ptr);
            if (pa_idx >= 0) {
                emit_val(sb, ctx->param_alias_ids[pa_idx].value);
                break;
            }
        }
        /* Stack array load: can't inline as expression, fall back */
        if (get_stack_array_origin(ctx, instr->load.ptr) != IRON_LIR_VALUE_INVALID) {
            emit_val(sb, vid);
            break;
        }
        /* Interface alloca load: emit the LOAD result variable (not the alloca),
         * because the STORE applies wrapping that must be preserved */
        {
            IronLIR_Instr *ptr_instr2 = (instr->load.ptr < (IronLIR_ValueId)arrlen(fn->value_table))
                                       ? fn->value_table[instr->load.ptr] : NULL;
            if (ptr_instr2 && ptr_instr2->type &&
                ptr_instr2->type->kind == IRON_TYPE_INTERFACE) {
                emit_val(sb, vid);
                break;
            }
        }
        /* Module-global slot: inline as a deref of the pointer alias so the
         * read/write always hits the file-scope static (`(*_vN)`). */
        if (emit_vid_global_slot(fn, instr->load.ptr)) {
            iron_strbuf_appendf(sb, "(*");
            emit_val(sb, instr->load.ptr);
            iron_strbuf_appendf(sb, ")");
            break;
        }
        /* Regular load: inline as the alloca variable directly */
        emit_expr_to_buf(sb, instr->load.ptr, fn, ctx, use_block_id, depth+1);
        break;
    }

    /* CAST */
    case IRON_LIR_CAST: {
        if (emit_optional_cast(sb, instr, fn, ctx, use_block_id, depth)) break;
        const char *src_t = emit_type_to_c(instr->type, ctx);  /* type of input is cast.value's type */
        const char *dst_t = emit_type_to_c(instr->cast.target_type, ctx);
        (void)src_t; /* comment just uses type names — keep dst */
        const char *f2i = emit_float_to_int_helper(fn, instr, ctx);
        if (f2i) {
            iron_strbuf_appendf(sb, "%s(", f2i);
            emit_expr_to_buf(sb, instr->cast.value, fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, ")");
            break;
        }
        iron_strbuf_appendf(sb, "(/* cast */ (%s)", dst_t);
        emit_expr_to_buf(sb, instr->cast.value, fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, ")");
        break;
    }

    /* GET_FIELD */
    case IRON_LIR_GET_FIELD: {
        const char *field_c = emit_c_user_member_path(instr->field.field, ctx->arena);
        /* `ps[i].field` of a list that may hold columns reads the field's
         * column; the element is not gathered for one field. (An element
         * already held in a temporary is read from the temporary.) */
        if (ctx->soa_object_types && (hmgeti(ctx->inline_eligible, instr->field.object) >= 0 ||
            !emit_def_instr(fn, instr->field.object) ||
            emit_def_instr(fn, instr->field.object)->kind != IRON_LIR_GET_INDEX)) {
            Iron_StrBuf col = iron_strbuf_create(128);
            if (emit_column_field_addr(&col, fn, ctx, instr->field.object,
                                       instr->field.field, use_block_id)) {
                iron_strbuf_appendf(sb, "(*%s)", iron_strbuf_get(&col));
                iron_strbuf_free(&col);
                break;
            }
            iron_strbuf_free(&col);
        }
        /* .count of a split collection is ._total_count, as in the
         * statement form (inlined when the LIR passes left the read in an
         * expression). */
        if (instr->field.field && strcmp(instr->field.field, "count") == 0 &&
            ctx->split_collection_ids &&
            hmgeti(ctx->split_collection_ids, instr->field.object) >= 0) {
            emit_val(sb, instr->field.object);
            iron_strbuf_appendf(sb, "._total_count");
            break;
        }
        /* Phase 23 VEC-01: bounded vector .count in expression context → .len */
        {
            Iron_Type *bvec_expr_t = emit_get_value_type(fn, instr->field.object);
            if (instr->field.field && strcmp(instr->field.field, "count") == 0 &&
                bvec_expr_t && bvec_expr_t->kind == IRON_TYPE_ARRAY &&
                bvec_expr_t->array.is_bounded) {
                iron_strbuf_appendf(sb, "(int64_t)");
                emit_expr_to_buf(sb, instr->field.object, fn, ctx, use_block_id, depth+1);
                iron_strbuf_appendf(sb, ".len");
                break;
            }
        }
        /* Stack array .count is a special case — emits as _vN_len */
        if (get_stack_array_origin(ctx, instr->field.object) != IRON_LIR_VALUE_INVALID &&
            instr->field.field && strcmp(instr->field.field, "count") == 0) {
            emit_val(sb, instr->field.object);
            iron_strbuf_appendf(sb, "_len");
            break;
        }
        /* Type-name namespace access: Math.PI, Log.DEBUG, etc.
         * The object is a FUNC_REF (type name), not a runtime instance.
         * Emit Iron_TypeName_FieldName so the #define in the module header
         * resolves to the correct compile-time constant. */
        if (emit_val_is_type_ref(fn, instr->field.object)) {
            IronLIR_Instr *ref = fn->value_table[instr->field.object];
            const char *type_c = emit_resolve_func_c_name(ctx, ref->func_ref.func_name);
            const char *static_field_c = emit_c_static_member_identifier(
                type_c, instr->field.field, ctx->arena);
            iron_strbuf_appendf(sb, "%s_%s", type_c, static_field_c);
            break;
        }
        bool obj_is_fat_ptr = emit_val_is_any_fat_ptr(fn, instr->field.object);
        bool obj_is_ptr = !obj_is_fat_ptr && emit_val_is_heap_ptr(fn, instr->field.object);
        /* Phase 33 OQ-02 (Plan 33-07): field access through a `*unchecked T`
         * value (e.g. `Box.unwrap()` result `s.a`) lowers to bare C `T*` (8B),
         * so the field reference must use `->`, not `.`. */
        if (!obj_is_fat_ptr && !obj_is_ptr) {
            Iron_Type *fo_t = emit_get_value_type(fn, instr->field.object);
            if (fo_t && fo_t->kind == IRON_TYPE_PTR && fo_t->ptr.is_unchecked)
                obj_is_ptr = true;
        }
        /* Phase 37 (4.11): checked-ptr-typed value with no revealing
         * producer (parameter / load) — an Iron_FatPtr C local. */
        if (!obj_is_fat_ptr && !obj_is_ptr &&
            emit_val_is_checked_ptr_typed(fn, instr->field.object))
            obj_is_fat_ptr = true;
        if (obj_is_fat_ptr) {
            /* Phase 21 Pitfall 1: heap binding OR addr-of result is Iron_FatPtr;
             * must cast .addr to reach the pointee fields. Works for both
             * IRON_LIR_HEAP_ALLOC (_vN = heap T) and IRON_LIR_ADDR_OF (_vN = &t). */
            const char *obj_type = emit_fat_ptr_pointee_type_c(fn, instr->field.object, ctx);
            if (!obj_type)
                obj_type = emit_checked_ptr_pointee_type_c(fn, instr->field.object, ctx);
            iron_strbuf_appendf(sb, "((%s *)", obj_type ? obj_type : "void");
            emit_expr_to_buf(sb, instr->field.object, fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, ".addr)->%s", field_c);
        } else if (emit_field_is_boxed_payload(fn, instr)) {
            /* a boxed recursive payload: the slot holds a pointer (the
             * statement form dereferenced it, this one passed the pointer) */
            iron_strbuf_appendf(sb, "(*(");
            emit_expr_to_buf(sb, instr->field.object, fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, "%s%s))", obj_is_ptr ? "->" : ".", field_c);
        } else {
            emit_expr_to_buf(sb, instr->field.object, fn, ctx, use_block_id, depth+1);
            iron_strbuf_appendf(sb, "%s%s", obj_is_ptr ? "->" : ".", field_c);
        }
        break;
    }

    /* GET_INDEX */
    case IRON_LIR_GET_INDEX: {
        /* Split collection GET_INDEX can't be inlined (needs switch statement) */
        if (ctx->split_collection_ids &&
            hmgeti(ctx->split_collection_ids, instr->index.array) >= 0) {
            emit_val(sb, vid);
            break;
        }
        IronLIR_ValueId sa_origin = get_stack_array_origin(ctx, instr->index.array);
        if (sa_origin != IRON_LIR_VALUE_INVALID) {
            /* LIST-01: stack array — the runtime length lives in the companion
             * <arr>_len variable (see the .count special case). iron_bounds_idx
             * returns the index after checking, so the guard composes inside
             * this inlined expression. bounds_elide → raw index (proved
             * redundant by run_bounds_check_elimination). */
            emit_expr_to_buf(sb, instr->index.array, fn, ctx, use_block_id, depth+1);
            if (instr->index.bounds_unchecked) {
                /* UNCHK-IDX: author-declared unchecked site — raw in normal
                 * builds, guard kept under --debug-build (macro decides). */
                iron_strbuf_appendf(sb, "[IRON_UNCHECKED_IDX(");
                emit_expr_to_buf(sb, instr->index.index, fn, ctx, use_block_id, depth+1);
                iron_strbuf_appendf(sb, ", ");
                emit_val(sb, instr->index.array);
                iron_strbuf_appendf(sb, "_len, IRON_SITE)]");
            } else if (instr->index.bounds_elide) {
                iron_strbuf_appendf(sb, "[");
                emit_expr_to_buf(sb, instr->index.index, fn, ctx, use_block_id, depth+1);
                iron_strbuf_appendf(sb, "]");
            } else {
                iron_strbuf_appendf(sb, "[iron_bounds_idx(");
                emit_expr_to_buf(sb, instr->index.index, fn, ctx, use_block_id, depth+1);
                iron_strbuf_appendf(sb, ", ");
                emit_val(sb, instr->index.array);
                iron_strbuf_appendf(sb, "_len, IRON_SITE)]");
            }
        } else {
            /* Check direct array type — also handles parameter values (NULL in value_table) */
            Iron_Type *arr_t_expr = emit_get_value_type(fn, instr->index.array);
            if (emit_list_has_columns(ctx, arr_t_expr)) {
                iron_strbuf_appendf(sb, "%s_read(", emit_type_to_c(arr_t_expr, ctx));
                emit_expr_to_buf(sb, instr->index.array, fn, ctx, use_block_id, depth + 1);
                iron_strbuf_appendf(sb, ", ");
                if (!instr->index.bounds_elide) iron_strbuf_appendf(sb,
                    instr->index.bounds_unchecked ? "IRON_UNCHECKED_IDX(" : "iron_bounds_idx(");
                emit_expr_to_buf(sb, instr->index.index, fn, ctx, use_block_id, depth + 1);
                if (!instr->index.bounds_elide) {
                    iron_strbuf_appendf(sb, ", ");
                    emit_expr_to_buf(sb, instr->index.array, fn, ctx, use_block_id, depth + 1);
                    iron_strbuf_appendf(sb, ".count, IRON_SITE)");
                }
                iron_strbuf_appendf(sb, ")");
                break;
            }
            bool use_bvec_expr = (arr_t_expr && arr_t_expr->kind == IRON_TYPE_ARRAY &&
                                  arr_t_expr->array.is_bounded);
            bool use_direct = (arr_t_expr && arr_t_expr->kind == IRON_TYPE_ARRAY && !use_bvec_expr);
            if (arr_t_expr && arr_t_expr->kind == IRON_TYPE_VIEW) {
                emit_view_elem(sb, fn, ctx, instr, use_block_id, depth + 1);
            } else if (use_bvec_expr) {
                /* Phase 23 VEC-01: bounded vector inline index in expression context.
                 * Use .data[] (not .items[] — bvec struct has no items field).
                 * LIST-01: guard against len via iron_bounds_idx. */
                emit_expr_to_buf(sb, instr->index.array, fn, ctx, use_block_id, depth+1);
                if (instr->index.bounds_unchecked) {
                    /* UNCHK-IDX: raw in normal builds, guarded in debug. */
                    iron_strbuf_appendf(sb, ".data[IRON_UNCHECKED_IDX(");
                    emit_expr_to_buf(sb, instr->index.index, fn, ctx, use_block_id, depth+1);
                    iron_strbuf_appendf(sb, ", (int64_t)");
                    emit_expr_to_buf(sb, instr->index.array, fn, ctx, use_block_id, depth+1);
                    iron_strbuf_appendf(sb, ".len, IRON_SITE)]");
                } else if (instr->index.bounds_elide) {
                    iron_strbuf_appendf(sb, ".data[");
                    emit_expr_to_buf(sb, instr->index.index, fn, ctx, use_block_id, depth+1);
                    iron_strbuf_appendf(sb, "]");
                } else {
                    iron_strbuf_appendf(sb, ".data[iron_bounds_idx(");
                    emit_expr_to_buf(sb, instr->index.index, fn, ctx, use_block_id, depth+1);
                    iron_strbuf_appendf(sb, ", (int64_t)");
                    emit_expr_to_buf(sb, instr->index.array, fn, ctx, use_block_id, depth+1);
                    iron_strbuf_appendf(sb, ".len, IRON_SITE)]");
                }
            } else if (use_direct) {
                /* LIST-01: dynamic List direct .items path — guard against count. */
                emit_expr_to_buf(sb, instr->index.array, fn, ctx, use_block_id, depth+1);
                if (instr->index.bounds_unchecked) {
                    /* UNCHK-IDX: raw in normal builds, guarded in debug. */
                    iron_strbuf_appendf(sb, ".items[IRON_UNCHECKED_IDX(");
                    emit_expr_to_buf(sb, instr->index.index, fn, ctx, use_block_id, depth+1);
                    iron_strbuf_appendf(sb, ", (int64_t)");
                    emit_expr_to_buf(sb, instr->index.array, fn, ctx, use_block_id, depth+1);
                    iron_strbuf_appendf(sb, ".count, IRON_SITE)]");
                } else if (instr->index.bounds_elide) {
                    iron_strbuf_appendf(sb, ".items[");
                    emit_expr_to_buf(sb, instr->index.index, fn, ctx, use_block_id, depth+1);
                    iron_strbuf_appendf(sb, "]");
                } else {
                    iron_strbuf_appendf(sb, ".items[iron_bounds_idx(");
                    emit_expr_to_buf(sb, instr->index.index, fn, ctx, use_block_id, depth+1);
                    iron_strbuf_appendf(sb, ", (int64_t)");
                    emit_expr_to_buf(sb, instr->index.array, fn, ctx, use_block_id, depth+1);
                    iron_strbuf_appendf(sb, ".count, IRON_SITE)]");
                }
            } else {
                /* Fall back — too complex to inline */
                emit_val(sb, vid);
            }
        }
        break;
    }

    /* CONSTRUCT */
    case IRON_LIR_CONSTRUCT: {
        const char *c_type = emit_type_to_c(instr->construct.type, ctx);
        /* Type name for comment */
        const char *type_name = c_type;
        if (instr->construct.type && instr->construct.type->kind == IRON_TYPE_OBJECT &&
            instr->construct.type->object.decl) {
            type_name = instr->construct.type->object.decl->name;
        }
        iron_strbuf_appendf(sb, "/* %s */ (%s){", type_name, c_type);
        /* ADT enum with payloads */
        if (instr->construct.type &&
            instr->construct.type->kind == IRON_TYPE_ENUM &&
            instr->construct.type->enu.decl &&
            instr->construct.type->enu.decl->has_payloads) {
            Iron_EnumDecl *adt_ed = instr->construct.type->enu.decl;
            const char *adt_mangled = instr->construct.type->enu.mangled_name
                ? instr->construct.type->enu.mangled_name
                : emit_mangle_name(adt_ed->name, ctx->arena);
            int variant_idx = 0;
            if (instr->construct.field_count > 0) {
                IronLIR_ValueId tag_vid = instr->construct.field_vals[0];
                if (tag_vid < (IronLIR_ValueId)arrlen(fn->value_table)) {
                    IronLIR_Instr *tag_instr = fn->value_table[tag_vid];
                    if (tag_instr && tag_instr->kind == IRON_LIR_CONST_INT) {
                        variant_idx = (int)tag_instr->const_int.value;
                    }
                }
            }
            if (variant_idx < 0 || variant_idx >= adt_ed->variant_count) variant_idx = 0;
            /* PROT-03 row 25 (AUDIT-01 M-severity): Iron_EnumVariant is a
             * sub-struct stored in a void** array. The loop bound
             * variant_count and the parser's allocation protocol guarantee
             * every entry is a non-NULL Iron_EnumVariant; the explicit
             * runtime asserts catch any future regression that violates the
             * invariant in Debug builds. */
            assert(variant_idx >= 0 && variant_idx < adt_ed->variant_count);
            assert(adt_ed->variants[variant_idx] != NULL);
            Iron_EnumVariant *adt_ev = (Iron_EnumVariant *)adt_ed->variants[variant_idx];
            const char *variant_c = emit_c_user_identifier(adt_ev->name, ctx->arena);
            iron_strbuf_appendf(sb, " .tag = %s_TAG_%s", adt_mangled, variant_c);
            int payload_count = instr->construct.field_count - 1;
            if (payload_count > 0 && adt_ev->payload_count > 0) {
                iron_strbuf_appendf(sb, ", .data.%s = {", variant_c);
                for (int pi = 0; pi < payload_count; pi++) {
                    if (pi > 0) iron_strbuf_appendf(sb, ", ");
                    else iron_strbuf_appendf(sb, " ");
                    iron_strbuf_appendf(sb, "._%d = ", pi);
                    emit_enum_payload_value(sb, fn, ctx, instr, pi, use_block_id, depth+1);
                }
                iron_strbuf_appendf(sb, " }");
            }
        } else if (instr->construct.type &&
            instr->construct.type->kind == IRON_TYPE_OBJECT &&
            instr->construct.type->object.decl) {
            Iron_ObjectDecl *od = instr->construct.type->object.decl;
            int field_start = 0;
            if (od->extends_name) {
                if (instr->construct.field_count > 0) {
                    iron_strbuf_appendf(sb, " ._base = ");
                    emit_expr_to_buf(sb, instr->construct.field_vals[0], fn, ctx, use_block_id, depth+1);
                    field_start = 1;
                    if (instr->construct.field_count > 1) iron_strbuf_appendf(sb, ",");
                }
            }
            int od_field_idx = 0;
            int effective_field_count = instr->construct.field_count;
            if (effective_field_count > od->field_count + field_start) {
                effective_field_count = od->field_count + field_start;
            }
            for (int i = field_start; i < effective_field_count; i++) {
                if (i > field_start) iron_strbuf_appendf(sb, ",");
                bool value_slot = false;
                Iron_Field *cf = NULL;
                if (od_field_idx < od->field_count) {
                    Iron_Field *f = (Iron_Field *)od->fields[od_field_idx];
                    cf = f;
                    value_slot = emit_object_field_is_value_slot(od, od_field_idx);
                    od_field_idx++;
                    iron_strbuf_appendf(sb, " .%s = ",
                                        emit_c_user_identifier(f->name, ctx->arena));
                } else {
                    iron_strbuf_appendf(sb, " ");
                }
                /* §3.6 non-transitive: heap/arena fat-ptr into a plain
                 * by-value field → deref-copy (see emit_construct_field_value). */
                emit_construct_field_value(sb, fn, ctx,
                                           instr->construct.field_vals[i],
                                           value_slot, cf, use_block_id, depth+1);
            }
        /* Phase 59 01d: tuple construct — designated init with v0/v1/... */
        } else if (instr->construct.type &&
            instr->construct.type->kind == IRON_TYPE_TUPLE) {
            for (int i = 0; i < instr->construct.field_count; i++) {
                if (i > 0) iron_strbuf_appendf(sb, ",");
                iron_strbuf_appendf(sb, " .v%d = ", i);
                emit_tuple_component_value(sb, fn, ctx, instr, i, use_block_id, depth+1);
            }
        } else {
            for (int i = 0; i < instr->construct.field_count; i++) {
                if (i > 0) iron_strbuf_appendf(sb, ", ");
                else iron_strbuf_appendf(sb, " ");
                emit_expr_to_buf(sb, instr->construct.field_vals[i], fn, ctx, use_block_id, depth+1);
            }
        }
        iron_strbuf_appendf(sb, " }");
        break;
    }

    /* CALL (pure calls only — must be in inline_eligible to reach here) */
    case IRON_LIR_CALL: {
        {
            IronLIR_ValueId tfp = instr->call.func_ptr;
            const char *tn = (!instr->call.func_decl && tfp != IRON_LIR_VALUE_INVALID &&
                              tfp < (IronLIR_ValueId)arrlen(fn->value_table) &&
                              fn->value_table[tfp] &&
                              fn->value_table[tfp]->kind == IRON_LIR_FUNC_REF)
                             ? fn->value_table[tfp]->func_ref.func_name : NULL;
            if (tn && strncmp(tn, "$is:", 4) == 0 && instr->call.arg_count == 1) {
                emit_type_test(sb, instr, fn, ctx, tn, use_block_id, depth);
                break;
            }
        }
        /* Get callee name for comment */
        const char *callee_c = NULL;
        const char *callee_short = "call";
        if (instr->call.func_decl) {
            if (instr->call.func_decl->is_extern && instr->call.func_decl->extern_c_name) {
                callee_c = instr->call.func_decl->extern_c_name;
            } else {
                callee_c = emit_mangle_func_name(instr->call.func_decl->name, ctx->arena);
            }
            callee_short = instr->call.func_decl->name;
        } else {
            IronLIR_ValueId fptr = instr->call.func_ptr;
            if (fptr != IRON_LIR_VALUE_INVALID &&
                fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                fn->value_table[fptr] != NULL &&
                fn->value_table[fptr]->kind == IRON_LIR_FUNC_REF) {
                const char *ir_name = fn->value_table[fptr]->func_ref.func_name;
                callee_c = emit_resolve_func_c_name(ctx, ir_name);
                callee_short = ir_name;
            }
        }
        if (!callee_c) {
            /* Can't inline indirect call with unknown target */
            emit_val(sb, vid);
            break;
        }
        iron_strbuf_appendf(sb, "/* %s */ %s(", callee_short, callee_c);
        for (int i = 0; i < instr->call.arg_count; i++) {
            if (i > 0) iron_strbuf_appendf(sb, ", ");
            /* PARM-02: by-addr arg (callee `var` param) — arg is the
             * caller binding's alloca; render its address. Module-global
             * slot: already the static's address — verbatim. */
            if (instr->call.args_by_addr && instr->call.args_by_addr[i]) {
                ctx->place_addr_checked++;
                emit_receiver_addr(sb, fn, ctx, instr->call.args[i], use_block_id);
                ctx->place_addr_checked--;
                continue;
            }
            if (instr->call.self_through_handle && i == 0) {
                iron_strbuf_appendf(sb, "(*");
                emit_expr_to_buf(sb, instr->call.args[i], fn, ctx, use_block_id, depth + 1);
                iron_strbuf_appendf(sb, ")");
                continue;
            }
            /* Interface wrapping: if arg is concrete but callee is interface dispatch */
            IronLIR_ValueId arg_id = instr->call.args[i];
            Iron_Type *arg_type = (arg_id < (IronLIR_ValueId)arrlen(fn->value_table) &&
                                   fn->value_table[arg_id])
                                  ? fn->value_table[arg_id]->type : NULL;
            bool did_wrap = false;
            /* (A dispatcher is generated, never a function of the module:
             * a user function whose name starts with an interface's, such
             * as `parse_or_zero` next to `interface Parse`, had its object
             * arguments wrapped into the interface, #672.) */
            if (arg_type && arg_type->kind == IRON_TYPE_OBJECT &&
                arg_type->object.decl && ctx->iface_reg &&
                !(callee_short && emit_find_ir_func(ctx, callee_short))) {
                /* Check if callee is an interface dispatch function */
                for (int ri = 0; ri < (int)shlen(ctx->iface_reg->map); ri++) {
                    Iron_IfaceEntry *ent = &ctx->iface_reg->map[ri].value;
                    const char *im = emit_mangle_name(ent->iface_name, ctx->arena);
                    size_t imlen = strlen(im);
                    if (callee_c && strncmp(callee_c, im, imlen) == 0 &&
                        callee_c[imlen] == '_') {
                        /* This is an interface dispatch call — wrap the arg */
                        iron_strbuf_appendf(sb, "%s_from_%s(",
                            im, emit_c_user_identifier(arg_type->object.decl->name, ctx->arena));
                        emit_iface_wrap_operand(sb, arg_id, fn, ctx, use_block_id, depth+1);
                        iron_strbuf_appendf(sb, ")");
                        did_wrap = true;
                        break;
                    }
                }
            }
            /* Interface wrapping for USER functions: the callee's parameter
             * is interface-typed (`init(g: Game)`, `func run(g: Game)`) and
             * the argument is a concrete implementor. Mirrors the statement-
             * form CALL arm, which already did this; the inline path only
             * handled generated dispatchers. */
            if (!did_wrap && arg_type && arg_type->kind == IRON_TYPE_OBJECT &&
                arg_type->object.decl && arg_type->object.decl->name &&
                ctx->iface_reg && callee_short) {
                IronLIR_Func *cf = emit_find_ir_func(ctx, callee_short);
                if (cf && i < cf->param_count) {
                    Iron_Type *pt = cf->params[i].type;
                    if (pt && pt->kind == IRON_TYPE_INTERFACE &&
                        pt->interface.decl && pt->interface.decl->name) {
                        iron_strbuf_appendf(sb, "%s_from_%s(",
                            emit_mangle_name(pt->interface.decl->name, ctx->arena),
                            emit_c_user_identifier(arg_type->object.decl->name, ctx->arena));
                        emit_iface_wrap_operand(sb, arg_id, fn, ctx, use_block_id, depth+1);
                        iron_strbuf_appendf(sb, ")");
                        did_wrap = true;
                    }
                }
            }
            /* Arena stub receiver/arg: unwrap a heap-bound (fat-ptr) arena to
             * its Iron_Arena_RT * handle — see emit_call_param_is_arena. */
            if (!did_wrap && emit_val_is_any_fat_ptr(fn, arg_id) &&
                emit_call_param_is_arena(ctx, fn, instr, i)) {
                iron_strbuf_appendf(sb, "*((Iron_Arena_RT **)(");
                emit_expr_to_buf(sb, arg_id, fn, ctx, use_block_id, depth+1);
                iron_strbuf_appendf(sb, ").addr)");
                did_wrap = true;
            }
            if (!did_wrap) {
                emit_expr_to_buf(sb, arg_id, fn, ctx, use_block_id, depth+1);
            }
        }
        iron_strbuf_appendf(sb, ")");
        break;
    }

    /* IS_NULL / IS_NOT_NULL */
    case IRON_LIR_IS_NULL:
        iron_strbuf_appendf(sb, "(!");
        emit_expr_to_buf(sb, instr->null_check.value, fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, ".has_value)");
        break;
    case IRON_LIR_IS_NOT_NULL:
        iron_strbuf_appendf(sb, "(");
        emit_expr_to_buf(sb, instr->null_check.value, fn, ctx, use_block_id, depth+1);
        iron_strbuf_appendf(sb, ".has_value)");
        break;

    /* FUNC_REF */
    case IRON_LIR_FUNC_REF:
        iron_strbuf_appendf(sb, "%s",
                            emit_resolve_func_c_name(ctx, instr->func_ref.func_name));
        break;

    /* MAKE_CLOSURE / SLICE — complex multi-statement patterns, fall back */
    case IRON_LIR_MAKE_CLOSURE:
    case IRON_LIR_SLICE:
    /* -Wswitch-enum opt-out: expression-form emitter handles the operator
     * subset that can appear in a rvalue context; instruction kinds that
     * materialize via a named temporary (terminators, allocas, stores,
     * etc.) fall back to printing the value id, which the caller already
     * emitted as a separate statement earlier in emit_instr. */
    default:
        emit_val(sb, vid);
        break;
    }
}

/* emit_fused_chain moved to emit_fusion.c (Phase 52, Plan 03) */


static const char *emit_local_decl_type(IronLIR_Func *fn,
                                        IronLIR_Instr *instr,
                                        Iron_Type *declared_type,
                                        EmitCtx *ctx) {
    const char *narrowed = iron_vr_get_local_narrowed_type(
        &ctx->value_range, fn, instr->id);
    if (narrowed) return narrowed;
    if (declared_type && declared_type->kind == IRON_TYPE_PTR && !declared_type->ptr.is_unchecked &&
        declared_type->ptr.pointee)
        return emit_debug_fatptr(ctx, emit_type_to_c(declared_type->ptr.pointee, ctx));
    if (fn && instr && emit_val_is_any_fat_ptr(fn, instr->id)) {
        const char *pc = emit_fat_ptr_pointee_type_c(fn, instr->id, ctx);
        if (pc) return emit_debug_fatptr(ctx, pc);
    }
    return emit_type_to_c(declared_type, ctx);
}

/* Is `instr` a call of a list method whose runtime body bounds-checks
 * (pop, remove, insert, set, get)? Such a body has no source span, so the
 * call records the Iron line for its panic (iron_list_call_line). */
static bool emit_call_is_checked_list_method(IronLIR_Func *fn, EmitCtx *ctx,
                                             IronLIR_Instr *instr) {
    if (instr->kind != IRON_LIR_CALL) return false;
    IronLIR_ValueId fp = instr->call.func_ptr;
    if (fp == IRON_LIR_VALUE_INVALID || fp >= (IronLIR_ValueId)arrlen(fn->value_table) ||
        !fn->value_table[fp] || fn->value_table[fp]->kind != IRON_LIR_FUNC_REF)
        return false;
    const char *name = emit_resolve_func_c_name(ctx, fn->value_table[fp]->func_ref.func_name);
    if (!name || (strncmp(name, "Iron_List_", 10) != 0 &&
                  strncmp(name, "Iron_SplitList_", 15) != 0))
        return false;
    const char *u = strrchr(name, '_');
    return u && (strcmp(u, "_pop") == 0 || strcmp(u, "_remove") == 0 ||
                 strcmp(u, "_insert") == 0 || strcmp(u, "_set") == 0 ||
                 strcmp(u, "_get") == 0);
}

/* --debug (#388): a list method whose bounds check runs in the runtime
 * (`xs.pop()`, `xs.remove(i)`, `xs.insert(i, v)`, `xs.set(i, v)`,
 * `xs.get(i)`) is preceded by the same check at the call site, which runs
 * the debug trap in the Iron function (iron_dbg_list_check_* in
 * iron_runtime.h): every debugger stops on the Iron line, and continuing
 * runs the runtime's usual panic. The call is rewritten in place into
 * `(iron_dbg_list_check_<m>((self)->count, ..., IRON_SITE), call)`; the
 * receiver and the index are plain expressions (calls are never inlined
 * into an argument), so reading them twice is harmless. */
typedef struct {
    const char *method;   /* "pop", "index" or "insert"; NULL: no check */
    bool split;           /* Iron_SplitList_ (count in _order_count) */
    size_t call_at;       /* where `name(` starts in the buffer */
    size_t arg_at[2], arg_end[2];
} EmitDebugListCall;

static const char *emit_debug_list_method(IronLIR_Func *fn, EmitCtx *ctx,
                                          IronLIR_Instr *instr, bool *split) {
    if (!emit_call_is_checked_list_method(fn, ctx, instr)) return NULL;
    const char *name = emit_resolve_func_c_name(
        ctx, fn->value_table[instr->call.func_ptr]->func_ref.func_name);
    const char *u = strrchr(name, '_');
    *split = strncmp(name, "Iron_SplitList_", 15) == 0;
    if (strcmp(u, "_pop") == 0) return instr->call.arg_count == 1 ? "pop" : NULL;
    if (instr->call.arg_count < 2) return NULL;
    if (strcmp(u, "_insert") == 0) return "insert";
    return "index";
}

static void emit_debug_list_check(Iron_StrBuf *sb, const EmitDebugListCall *d, int argc) {
    if (!d->method || d->call_at == (size_t)-1 || d->call_at > sb->len) return;
    int need = strcmp(d->method, "pop") == 0 ? 1 : 2;
    if (argc < need) return;
    for (int i = 0; i < need; i++)
        if (d->arg_at[i] < d->call_at || d->arg_end[i] < d->arg_at[i] ||
            d->arg_end[i] > sb->len) return;
    size_t call_len = sb->len - d->call_at;
    char *call = (char *)malloc(call_len + 1);
    if (!call) iron_oom_abort("emit_c.c:emit_debug_list_check");
    memcpy(call, sb->data + d->call_at, call_len);
    call[call_len] = '\0';
    const char *count = d->split ? "_order_count" : "count";
    sb->len = d->call_at;
    sb->data[sb->len] = '\0';
    iron_strbuf_appendf(sb, "(iron_dbg_list_check_%s((", d->method);
    iron_strbuf_append(sb, call + (d->arg_at[0] - d->call_at), d->arg_end[0] - d->arg_at[0]);
    iron_strbuf_appendf(sb, ")->%s, ", count);
    if (need == 2) {
        iron_strbuf_appendf(sb, "(int64_t)(");
        iron_strbuf_append(sb, call + (d->arg_at[1] - d->call_at), d->arg_end[1] - d->arg_at[1]);
        iron_strbuf_appendf(sb, "), ");
    }
    iron_strbuf_appendf(sb, "IRON_SITE), ");
    iron_strbuf_append(sb, call, call_len);
    iron_strbuf_appendf(sb, ")");
    free(call);
}

static bool g_emit_line_directives;

/* Before an interface list's edit helper (emit_split.c): record the Iron
 * line of the call, so the helper's bounds panic names it in every build
 * mode (#418), and under --debug run the same check as a statement of its
 * own, so the debug trap stops on this line; `method` is "index" or
 * "insert". */
static void emit_debug_split_check(Iron_StrBuf *sb, IronLIR_Func *fn, EmitCtx *ctx, int ind,
                                   const char *method, IronLIR_ValueId list,
                                   IronLIR_ValueId index) {
    emit_indent(sb, ind);
    iron_strbuf_appendf(sb, "iron_list_call_site(IRON_SITE);\n");
    if (!g_emit_line_directives) return;
    emit_indent(sb, ind);
    iron_strbuf_appendf(sb, "iron_dbg_list_check_%s((", method);
    emit_receiver_addr(sb, fn, ctx, list, ctx->current_block_id);
    iron_strbuf_appendf(sb, ")->_order_count, (int64_t)(");
    emit_expr_to_buf(sb, index, fn, ctx, ctx->current_block_id, 0);
    iron_strbuf_appendf(sb, "), IRON_SITE);\n");
}

static const IronLIR_Func *g_line_fn;   /* function the next two describe */
static unsigned g_line_fn_first;        /* its first line (entry block) */
static unsigned g_line_fn_last;         /* the line of its last statement so far */
static void emit_line_directive(Iron_StrBuf *sb, unsigned line, const char *file);
/* A fire-and-forget spawn discards the body's result: call the lifted
 * function with its own signature (a call through `void (*)(void *)` is
 * undefined behavior) and drop the value it returns. Writes the call into
 * `out`; `arg` is the env expression or NULL. Glue the drop needs is
 * ensured before anything is written to lifted_funcs by the caller. */
static void emit_ff_spawn_call(Iron_StrBuf *out, EmitCtx *ctx, const char *func_name,
                               const char *c_func_name, const char *arg) {
    IronLIR_Func *lifted_fn = NULL;
    for (int fi = 0; fi < ctx->module->func_count; fi++) {
        if (ctx->module->funcs[fi]->name &&
            strcmp(ctx->module->funcs[fi]->name, func_name) == 0) {
            lifted_fn = ctx->module->funcs[fi];
            break;
        }
    }
    Iron_Type *rt = lifted_fn ? lifted_fn->return_type : NULL;
    if (!rt || rt->kind == IRON_TYPE_VOID) {
        iron_strbuf_appendf(out, "    %s(%s);\n", c_func_name, arg ? arg : "");
        return;
    }
    const char *drop_fn = emit_cell_drop_fn(ctx, rt);
    iron_strbuf_appendf(out, "    %s _r = %s(%s);\n", emit_type_to_c(rt, ctx), c_func_name,
                        arg ? arg : "");
    if (drop_fn && strcmp(drop_fn, "NULL") != 0)
        iron_strbuf_appendf(out, "    %s(&_r);\n", drop_fn);
    else
        iron_strbuf_appendf(out, "    (void)_r;\n");
}

/* Length of the well-formed UTF-8 sequence at p (1 to 4 bytes), or 0 when
 * p does not start one. */
static size_t utf8_seq_len(const unsigned char *p, size_t avail) {
    unsigned char c = p[0];
    size_t n;
    unsigned int cp;
    if (c < 0x80) return 1;
    if (c >= 0xC2 && c <= 0xDF) { n = 2; cp = c & 0x1F; }
    else if (c >= 0xE0 && c <= 0xEF) { n = 3; cp = c & 0x0F; }
    else if (c >= 0xF0 && c <= 0xF4) { n = 4; cp = c & 0x07; }
    else return 0;
    if (avail < n) return 0;
    for (size_t k = 1; k < n; k++) {
        if ((p[k] & 0xC0) != 0x80) return 0;
        cp = (cp << 6) | (p[k] & 0x3F);
    }
    if ((n == 3 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) ||
        (n == 4 && (cp < 0x10000 || cp > 0x10FFFF)))
        return 0;
    return n;
}

/* Is `get` the element read of a `for` loop over its list? Lowering
 * (hir_to_lir.c) gives such a loop the blocks for_pre -> for_header ->
 * for_body: for_pre reads the list's `.count`, the header branches to the
 * body, and the first index read of that list in the body is the loop's. */
static bool emit_get_index_is_for_read(IronLIR_Func *fn, IronLIR_Instr *get) {
    IronLIR_Block *body = NULL;
    for (int bi = 0; bi < fn->block_count && !body; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind != IRON_LIR_GET_INDEX || in->index.array != get->index.array) continue;
            if (in == get) body = blk;
            break;   /* only the first read of the list in a block */
        }
    }
    if (!body || !body->label || strncmp(body->label, "for_body", 8) != 0) return false;
    for (int hi = 0; hi < fn->block_count; hi++) {
        IronLIR_Block *hdr = fn->blocks[hi];
        IronLIR_Instr *ht = hdr->instr_count > 0 ? hdr->instrs[hdr->instr_count - 1] : NULL;
        if (!ht || ht->kind != IRON_LIR_BRANCH || ht->branch.then_block != body->id) continue;
        for (int pi = 0; pi < fn->block_count; pi++) {
            IronLIR_Block *pre = fn->blocks[pi];
            IronLIR_Instr *pt = pre->instr_count > 0 ? pre->instrs[pre->instr_count - 1] : NULL;
            if (!pre->label || strncmp(pre->label, "for_pre", 7) != 0 ||
                !pt || pt->kind != IRON_LIR_JUMP || pt->jump.target != hdr->id)
                continue;
            for (int ii = 0; ii < pre->instr_count; ii++) {
                IronLIR_Instr *in = pre->instrs[ii];
                if (in->kind == IRON_LIR_GET_FIELD && in->field.field &&
                    strcmp(in->field.field, "count") == 0 &&
                    in->field.object == get->index.array)
                    return true;
            }
        }
    }
    return false;
}

/* Whether the hold keyed by the slot `key` yields the value its operation
 * is given (#2088): its start and its end then take and let go the copy of
 * a variant kept behind a pointer. */
static bool emit_hold_takes(IronLIR_Func *fn, IronLIR_ValueId key) {
    for (int bi = 0; bi < fn->block_count; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++)
            if (iron_lir_hold_yield_key(fn, fn->blocks[bi]->instrs[ii]) == key) return true;
    return false;
}

static void emit_instr_inner(Iron_StrBuf *sb, IronLIR_Instr *instr,
                IronLIR_Func *fn, EmitCtx *ctx);

/* Whether instr stores an interface value (or a concrete one into an
 * interface slot): the storage it overwrites may be the receiver of a
 * method call in progress (#650). */
static bool emit_stores_iface(IronLIR_Func *fn, IronLIR_Instr *instr) {
    IronLIR_ValueId v = IRON_LIR_VALUE_INVALID, dst = IRON_LIR_VALUE_INVALID;
    if (instr->kind == IRON_LIR_STORE) { v = instr->store.value; dst = instr->store.ptr; }
    else if (instr->kind == IRON_LIR_SET_FIELD) v = instr->field.value;
    else if (instr->kind == IRON_LIR_SET_INDEX) v = instr->index.value;
    else return false;
    Iron_Type *vt = emit_get_value_type(fn, v);
    if (vt && vt->kind == IRON_TYPE_INTERFACE) return true;
    if (dst != IRON_LIR_VALUE_INVALID) {
        IronLIR_Instr *d = emit_def_instr(fn, dst);
        Iron_Type *dt = (d && d->kind == IRON_LIR_ALLOCA) ? d->alloca.alloc_type : NULL;
        if (dt && dt->kind == IRON_TYPE_INTERFACE) return true;
    }
    return false;
}

/* Whether the bytes a function without a body is given the address of may
 * hold the flag of an optional a call has pinned (#2336): a value that
 * stores one, or a list, a map, a set or a box of such values, which the
 * runtime changes where they are (`reverse()`, an element set or moved). */
static bool emit_type_reaches_optional(const Iron_Type *t, int depth) {
    if (!t || depth > 8) return true;
    if (t->kind == IRON_TYPE_PTR) return emit_type_reaches_optional(t->ptr.pointee, depth + 1);
    if (t->kind == IRON_TYPE_RC) return emit_type_reaches_optional(t->rc.inner, depth + 1);
    if (t->kind == IRON_TYPE_NULLABLE) return true;
    if (t->kind == IRON_TYPE_ARRAY) return emit_type_reaches_optional(t->array.elem, depth + 1);
    if (t->kind == IRON_TYPE_OBJECT && (t->object.elem || t->object.elem2)) {
        if (t->object.elem && emit_type_reaches_optional(t->object.elem, depth + 1)) return true;
        return t->object.elem2 && emit_type_reaches_optional(t->object.elem2, depth + 1);
    }
    return iron_type_stores_optional(t);
}

/* Whether `instr` may leave null an optional place that a call running
 * above it has pinned: a store of a value that is or holds an optional
 * anywhere but in a local nothing else reaches, and a call of a function
 * without a body (the runtime, a foreign function) that is given the
 * address of bytes that may hold one. Calls of functions with a body look
 * at the pins after their own writes. */
static bool emit_may_null_optional(IronLIR_Func *fn, EmitCtx *ctx, IronLIR_Instr *instr) {
    switch ((int)instr->kind) {
    case IRON_LIR_STORE:
    case IRON_LIR_SET_FIELD:
    case IRON_LIR_SET_INDEX:
        return iron_lir_store_may_null_optional(fn, instr);
    case IRON_LIR_PTR_STORE:
        return iron_type_stores_optional(emit_get_value_type(fn, instr->ptr_store.value));
    case IRON_LIR_AWAIT:
    case IRON_LIR_PARALLEL_FOR:
        /* What another task wrote is seen from here on: the pins are
         * those of the thread, and the task that ended checked its own. */
        return true;
    case IRON_LIR_CALL: {
        IronLIR_Instr *ref = emit_def_instr(fn, instr->call.func_ptr);
        const char *name = instr->call.func_decl ? instr->call.func_decl->name
                         : ref && ref->kind == IRON_LIR_FUNC_REF ? ref->func_ref.func_name : NULL;
        if (!name || name[0] == '$') return false;   /* a function value has a body; glue is no call */
        /* A method of a bounded vector, written out where it is called
         * (emit_bvec_method): `pop()`, `remove(i)` and `clear()` lower the
         * length (#2483); `insert`, `reverse()` and `sort` move the
         * elements, and with them the flags and lengths kept in them. */
        if (strncmp(name, "Iron_List_", 10) == 0 && instr->call.arg_count >= 1) {
            Iron_Type *bt = emit_get_value_type(fn, instr->call.args[0]);
            if (bt && bt->kind == IRON_TYPE_ARRAY && bt->array.is_bounded) {
                const char *m = strrchr(name, '_');
                m = m ? m + 1 : name;
                if (strcmp(m, "pop") == 0 || strcmp(m, "remove") == 0 || strcmp(m, "clear") == 0)
                    return true;
                if (strcmp(m, "insert") == 0 || strcmp(m, "reverse") == 0 || strcmp(m, "sort") == 0)
                    return iron_type_stores_optional(bt->array.elem);
                return false;
            }
        }
        bool reaches = false;
        for (int i = 0; i < instr->call.arg_count && !reaches; i++) {
            bool by_addr = (instr->call.self_by_addr && i == 0) || instr->call.self_through_handle ||
                           (instr->call.args_by_addr && instr->call.args_by_addr[i]);
            Iron_Type *at = emit_get_value_type(fn, instr->call.args[i]);
            /* A handle, a pointer and a view give the callee the bytes
             * they name however they are passed. */
            if (!by_addr && at && at->kind != IRON_TYPE_PTR && at->kind != IRON_TYPE_RC &&
                !(at->kind == IRON_TYPE_NULLABLE && at->nullable.inner &&
                  (at->nullable.inner->kind == IRON_TYPE_PTR || at->nullable.inner->kind == IRON_TYPE_RC)))
                continue;
            if (at && at->kind == IRON_TYPE_NULLABLE && !by_addr) at = at->nullable.inner;
            reaches = emit_type_reaches_optional(at, 0);
        }
        if (!reaches) return false;
        for (int i = 0; ctx->module && i < ctx->module->func_count; i++) {
            IronLIR_Func *cf = ctx->module->funcs[i];
            if (cf->name && strcmp(cf->name, name) == 0)
                return cf->is_extern || cf->block_count == 0;
        }
        return true;
    }
    default:
        return false;
    }
}

/* Keep whole-row descriptors live through the call that borrows them. */
static void emit_end_row_refs(Iron_StrBuf *sb, IronLIR_Instr *instr,
                              EmitCtx *ctx, ptrdiff_t lent_before) {
    for (ptrdiff_t i = 0; i < arrlen(ctx->soa_borrows); ) {
        struct EmitSoaBorrow *b = &ctx->soa_borrows[i];
        bool settle = false;
        if (i >= lent_before) {
            /* lent while emitting this instruction */
            if (instr->kind == IRON_LIR_ADDR_OF && instr->id != IRON_LIR_VALUE_INVALID) {
                b->ptr = instr->id;
            } else {
                settle = true;
            }
        } else if (b->ptr != IRON_LIR_VALUE_INVALID) {
            bool used = false;
            if (instr->kind == IRON_LIR_CALL) {
                for (int a = 0; a < instr->call.arg_count; a++)
                    if (instr->call.args[a] == b->ptr) used = true;
                if (instr->call.func_ptr == b->ptr) used = true;
                settle = used;
            } else if (iron_lir_instr_uses_value(instr, b->ptr)) {
                /* wrapped (`?*T`, a cast) on its way to the call */
                if (instr->id != IRON_LIR_VALUE_INVALID) b->ptr = instr->id;
                else settle = true;
            }
        } else {
            settle = true;
        }
        if (!settle) { i++; continue; }
        emit_indent(sb, ctx->indent);
        iron_strbuf_appendf(sb, "iron_row_end(&_sb%u_ref);\n", (unsigned)b->vid);
        arrdel(ctx->soa_borrows, i);
    }
}

/* The ` = ` of an assignment statement on the line that starts at `t` and
 * ends at `end` (NULL: the end of the text): the first one outside every
 * bracket and string. An ` = ` inside the arguments of a call (a designated
 * initializer of an object built there) is not the statement's. */
static const char *emit_top_level_assign(const char *t, const char *end) {
    int depth = 0;
    for (const char *c = t; *c && (!end || c < end); c++) {
        if (*c == '"' || *c == '\'') {
            char q = *c;
            for (c++; *c && (!end || c < end) && *c != q; c++)
                if (*c == '\\' && c[1]) c++;
            if (!*c || (end && c >= end)) return NULL;
            continue;
        }
        if (*c == '(' || *c == '[' || *c == '{') depth++;
        else if (*c == ')' || *c == ']' || *c == '}') depth--;
        else if (depth == 0 && c[0] == ' ' && c[1] == '=' && c[2] == ' ') return c;
    }
    return NULL;
}

void emit_instr(Iron_StrBuf *sb, IronLIR_Instr *instr,
                IronLIR_Func *fn, EmitCtx *ctx) {
    bool list_site = emit_call_is_checked_list_method(fn, ctx, instr);
    ptrdiff_t lent_before = arrlen(ctx->soa_borrows);
    bool pin_check = emit_stores_iface(fn, instr);
    /* The key of a hold (hir_to_lir.c, `__held_at`) is a slot of this
     * function that is written once, with the value an operation is
     * given (#2033): no method runs on it and no pointer is made into it. */
    IronLIR_Instr *store_to = instr->kind == IRON_LIR_STORE ? emit_def_instr(fn, instr->store.ptr) : NULL;
    bool hold_key = store_to && store_to->kind == IRON_LIR_ALLOCA && store_to->alloca.name_hint &&
                    strcmp(store_to->alloca.name_hint, "__held_at") == 0;
    if (!hold_key && (pin_check || iron_lir_store_replaces_iface(fn, instr))) {
        /* Replacing an interface value whose payload a running method is
         * using as its receiver panics (iron_recv_pin): check the address of
         * the assignment's target before the assignment. */
        Iron_StrBuf tmp = iron_strbuf_create(256);
        emit_instr_inner(&tmp, instr, fn, ctx);
        const char *text = iron_strbuf_get(&tmp);
        const char *assign = NULL;
        for (const char *ln = text; ln && *ln; ) {
            const char *nl = strchr(ln, '\n');
            const char *t = ln;
            while (*t == ' ') t++;
            if (*t != '#') {
                const char *eq = emit_top_level_assign(t, nl);
                /* not a declaration (`Type name = ...`) */
                const char *w = t;
                while (*w && (isalnum((unsigned char)*w) || *w == '_')) w++;
                bool decl = w > t && *w == ' ' && w < (eq ? eq : w);
                if (eq && (!nl || eq < nl) && !decl) assign = ln;
            }
            ln = nl ? nl + 1 : NULL;
        }
        if (assign) {
            const char *t = assign;
            while (*t == ' ') t++;
            const char *eq = emit_top_level_assign(t, strchr(t, '\n'));
            iron_strbuf_appendf(sb, "%.*s", (int)(assign - text), text);
            emit_indent(sb, ctx->indent);
            if (pin_check)
                iron_strbuf_appendf(sb, "IRON_RECV_PIN_CHECK(&(%.*s));\n", (int)(eq - t), t);
            else
                /* A place that holds an interface value, or one written
                 * with a concrete object: the same check for a value a
                 * running method is using anywhere in the bytes written
                 * (before, such a write went unnoticed and the method read
                 * the new value as its own type). */
                iron_strbuf_appendf(sb, "IRON_RECV_PIN_CHECK_IN(&(%.*s), sizeof(%.*s));\n",
                                    (int)(eq - t), t, (int)(eq - t), t);
            /* The pointers made into the payload of an interface value in
             * the target end before it takes the new value (#2105). */
            emit_indent(sb, ctx->indent);
            iron_strbuf_appendf(sb, "IRON_PAYLOAD_REPLACED(&(%.*s));\n", (int)(eq - t), t);
            iron_strbuf_appendf(sb, "%s", assign);
        } else {
            iron_strbuf_appendf(sb, "%s", text);
        }
        iron_strbuf_free(&tmp);
    } else {
        emit_instr_inner(sb, instr, fn, ctx);  /* records the site after IRON_SITE */
    }
    if (list_site) {
        emit_indent(sb, ctx->indent);
        iron_strbuf_appendf(sb, "iron_list_call_line = 0;\n");
    }
    /* A write that may leave null an optional place whose value a call is
     * using where it is (#2336): look at the pins once it is done. */
    if (!hold_key && emit_may_null_optional(fn, ctx, instr)) {
        emit_indent(sb, ctx->indent);
        iron_strbuf_appendf(sb, "IRON_OPT_PIN_CHECK();\n");
    }
    if (arrlen(ctx->soa_borrows) > 0) emit_end_row_refs(sb, instr, ctx, lent_before);
    /* --debug: a local declared up front takes the function's first line
     * (below). What follows it outside any instruction, such as the phi
     * copies that end the entry block, belongs to the statement before
     * it: without this they would take the first line too, and stepping
     * would go back to it (7, 8, 7, 8 into a loop). */
    if (g_emit_line_directives && instr->kind == IRON_LIR_ALLOCA && g_line_fn == fn &&
        g_line_fn_last > 0 && instr->span.filename && instr->span.line > 0 &&
        sb->len > 0 && iron_strbuf_get(sb)[sb->len - 1] == '\n') {
        emit_line_directive(sb, g_line_fn_last, instr->span.filename);
    }
}

/* --debug: a constant the optimizer placed ahead of its statement (a
 * `false` for an `and` after a loop, emitted before the loop): its own
 * line would put that later statement's line in the middle of earlier
 * code, where a breakpoint on it stopped too soon and stepping visited it
 * early. True when neither the line before it nor the next instruction's
 * in its block is the constant's. */
static bool emit_const_moved(IronLIR_Func *fn, EmitCtx *ctx, IronLIR_Instr *instr) {
    if (instr->kind < IRON_LIR_CONST_INT || instr->kind > IRON_LIR_CONST_NULL) return false;
    if ((unsigned)instr->span.line == g_line_fn_last) return false;
    IronLIR_Block *b = NULL;
    for (int bi = 0; bi < fn->block_count; bi++)
        if (fn->blocks[bi]->id == ctx->current_block_id) { b = fn->blocks[bi]; break; }
    if (!b) return false;
    int i = 0;
    while (i < b->instr_count && b->instrs[i] != instr) i++;
    for (i++; i < b->instr_count; i++) {
        IronLIR_Instr *n = b->instrs[i];
        if (n->kind == IRON_LIR_ALLOCA || n->span.line <= 0) continue;
        if (n->kind >= IRON_LIR_CONST_INT && n->kind <= IRON_LIR_CONST_NULL &&
            n->span.line == instr->span.line) continue;
        return n->span.line != instr->span.line;
    }
    return false;
}

static IronLIR_Block *emit_block_by_id(IronLIR_Func *fn, IronLIR_BlockId id) {
    for (int bi = 0; bi < fn->block_count; bi++)
        if (fn->blocks[bi]->id == id) return fn->blocks[bi];
    return NULL;
}

/* --debug: the code that runs a function's exit (the jumps between its
 * deferred statements, the return of the value computed before them)
 * carried the `return` statement's line: stepping out of a deferred
 * statement went back to the `return` line before the next one. It takes
 * the line of what ran before it. */
static bool emit_in_return_exit(IronLIR_Func *fn, EmitCtx *ctx) {
    IronLIR_Block *b = emit_block_by_id(fn, ctx->current_block_id);
    if (b && b->label && strncmp(b->label, "return_exit", 11) == 0) return true;
    /* The drops that run just before the return (after the deferred
     * statements) are the closing brace's too, not the return's line. */
    if (b && b->label && strncmp(b->label, "drop_cleanup", 12) == 0 && b->instr_count > 0) {
        IronLIR_Instr *t = b->instrs[b->instr_count - 1];
        IronLIR_Block *tb = t->kind == IRON_LIR_JUMP ? emit_block_by_id(fn, t->jump.target) : NULL;
        return tb && tb->label && strncmp(tb->label, "return_exit", 11) == 0;
    }
    return false;
}

/* --debug: a jump (the end of an if's branch, of a deferred statement, of
 * a loop's pass) carried the if's, the return's or the loop's line, so
 * stepping out of a branch went back to the `if` line. It takes the line
 * of the last statement of its block, or in a block of its own (an empty
 * merge) the line of where it goes. */
static unsigned emit_target_line(IronLIR_Func *fn, IronLIR_BlockId target);

/* A block that only moves values and jumps (an if's merge: the loads of
 * its phis): it runs as part of where it goes. */
static bool emit_block_passthrough(IronLIR_Block *b) {
    if (!b || b->instr_count == 0 || b->instrs[b->instr_count - 1]->kind != IRON_LIR_JUMP)
        return false;
    for (int i = 0; i < b->instr_count - 1; i++) {
        int k = b->instrs[i]->kind;
        if (k != IRON_LIR_LOAD && k != IRON_LIR_STORE && k != IRON_LIR_ALLOCA) return false;
        if (k != IRON_LIR_ALLOCA && b->instrs[i]->span.line > 0) return false;
    }
    return true;
}

static unsigned emit_jump_line(IronLIR_Func *fn, EmitCtx *ctx, IronLIR_Instr *instr) {
    IronLIR_Block *b = emit_block_by_id(fn, ctx->current_block_id);
    if (emit_block_passthrough(b))
        return emit_target_line(fn, b->instrs[b->instr_count - 1]->jump.target);
    for (int i = b ? b->instr_count - 1 : -1; i >= 0; i--) {
        IronLIR_Instr *n = b->instrs[i];
        if (n == instr || n->kind == IRON_LIR_JUMP || n->kind == IRON_LIR_ALLOCA) continue;
        /* (a constant may have been placed here from a later statement) */
        if (n->kind >= IRON_LIR_CONST_INT && n->kind <= IRON_LIR_CONST_NULL) continue;
        if (n->span.line > 0) return (unsigned)n->span.line;
    }
    return emit_target_line(fn, instr->jump.target);
}

static unsigned emit_target_line(IronLIR_Func *fn, IronLIR_BlockId target) {
    IronLIR_Block *t = emit_block_by_id(fn, target);
    for (int depth = 0; t && depth < 8; depth++) {
        IronLIR_Block *next = NULL;
        for (int i = 0; i < t->instr_count; i++) {
            IronLIR_Instr *n = t->instrs[i];
            if (n->kind == IRON_LIR_ALLOCA) continue;
            if (n->kind == IRON_LIR_JUMP) { next = emit_block_by_id(fn, n->jump.target); break; }
            if (n->span.line > 0) return (unsigned)n->span.line;
        }
        t = next;
    }
    return 0;
}

static bool emit_exit_glue(IronLIR_Func *fn, EmitCtx *ctx) {
    IronLIR_Block *b = emit_block_by_id(fn, ctx->current_block_id);
    return b && b->label && strncmp(b->label, "return_exit", 11) == 0;
}

static void emit_line_directive(Iron_StrBuf *sb, unsigned line, const char *file) {
    iron_strbuf_appendf(sb, "#line %u \"", line);
    for (const char *c = file; *c; c++) {
        if (*c == '\\' || *c == '"') iron_strbuf_appendf(sb, "\\%c", *c);
        else iron_strbuf_appendf(sb, "%c", *c);
    }
    iron_strbuf_appendf(sb, "\"\n");
}

static void emit_instr_inner(Iron_StrBuf *sb, IronLIR_Instr *instr,
                IronLIR_Func *fn, EmitCtx *ctx) {
    int ind = ctx->indent;

    /* Expression inlining: skip emission of inlineable values — they will be
     * reconstructed inline at their single use site by emit_expr_to_buf().
     * Exception: CALL instructions are never inlined (Step 4b prevents it),
     * so their declarations must not be suppressed. */
    if (instr->id != IRON_LIR_VALUE_INVALID &&
        ctx->inline_eligible &&
        hmgeti(ctx->inline_eligible, instr->id) >= 0 &&
        instr->kind != IRON_LIR_CALL) {
        return;  /* deferred to use site */
    }
    /* The element a `for` variable's view is held at is named for its
     * address alone, written out where the view is taken. */
    if (instr->id != IRON_LIR_VALUE_INVALID && ctx->view_place_only &&
        hmgeti(ctx->view_place_only, instr->id) >= 0)
        return;

    /* Runtime panics (index out of bounds, division by zero, a missing map
     * key) report `IRON_SITE`, which names the Iron source line of the
     * instruction rather than the generated C. Redefined whenever the line,
     * the function or the output buffer changes. */
    if (instr->span.filename && instr->span.line > 0 && sb->len > 0 &&
        iron_strbuf_get(sb)[sb->len - 1] == '\n' &&
        (ctx->site_sb != (const void *)sb || ctx->site_fn != (const void *)fn ||
         ctx->site_line != instr->span.line ||
         !ctx->site_file || strcmp(ctx->site_file, instr->span.filename) != 0)) {
        iron_strbuf_appendf(sb, "#undef IRON_SITE\n#define IRON_SITE \"");
        for (const char *c = instr->span.filename; *c; c++) {
            if (*c == '\\' || *c == '"') iron_strbuf_appendf(sb, "\\%c", *c);
            else iron_strbuf_appendf(sb, "%c", *c);
        }
        iron_strbuf_appendf(sb, "\", %u\n", (unsigned)instr->span.line);
        ctx->site_sb = sb;
        ctx->site_fn = fn;
        ctx->site_file = instr->span.filename;
        ctx->site_line = instr->span.line;
    }
    /* --debug: every instruction restates its Iron line (a `#line` also
     * numbers the C lines after it, which belong to the same instruction
     * only until the next one). */
    if (g_emit_line_directives && (instr->span.line == 0 || !instr->span.filename) &&
        instr->kind != IRON_LIR_ALLOCA && g_line_fn == fn && fn->end_file &&
        sb->len > 0 && iron_strbuf_get(sb)[sb->len - 1] == '\n' &&
        (instr->kind == IRON_LIR_JUMP ||
         emit_block_passthrough(emit_block_by_id(fn, ctx->current_block_id)))) {
        /* A jump or a merge's loads without a line of their own would take
         * the line of whatever C came before them (see emit_jump_line). */
        unsigned l = emit_jump_line(fn, ctx, instr);
        if (l) emit_line_directive(sb, l, fn->end_file);
    }
    if (g_emit_line_directives && instr->span.filename && instr->span.line > 0 &&
        sb->len > 0 && iron_strbuf_get(sb)[sb->len - 1] == '\n') {
        /* Locals are declared up front, in the entry block, with the line
         * of the statement that introduces them; an initialized one would
         * make the debugger visit that later line before the function
         * starts. They take the function's first line. */
        unsigned line = (unsigned)instr->span.line;
        if (g_line_fn != fn) {
            g_line_fn = fn;
            g_line_fn_first = line;
            g_line_fn_last = 0;
            IronLIR_Block *entry = fn->block_count > 0 ? fn->blocks[0] : NULL;
            for (int i = 0; entry && i < entry->instr_count; i++) {
                unsigned l = (unsigned)entry->instrs[i]->span.line;
                if (l > 0 && l < g_line_fn_first) g_line_fn_first = l;
            }
        }
        if (instr->kind == IRON_LIR_ALLOCA) line = g_line_fn_first;
        else if (emit_in_return_exit(fn, ctx) && fn->end_line > 0)
            line = fn->end_line;     /* the return itself: on the closing brace */
        else if (instr->kind == IRON_LIR_JUMP && emit_jump_line(fn, ctx, instr))
            line = emit_jump_line(fn, ctx, instr);
        else if (instr->kind != IRON_LIR_ALLOCA &&
                 emit_block_passthrough(emit_block_by_id(fn, ctx->current_block_id)) &&
                 emit_jump_line(fn, ctx, instr))
            line = emit_jump_line(fn, ctx, instr);
        else if ((emit_const_moved(fn, ctx, instr) || emit_exit_glue(fn, ctx)) &&
                 g_line_fn_last > 0)
            line = g_line_fn_last;   /* belongs to the statement before it */
        else g_line_fn_last = line;
        emit_line_directive(sb, line, instr->span.filename);
    }
    if (emit_call_is_checked_list_method(fn, ctx, instr)) {
        emit_indent(sb, ctx->indent);
        iron_strbuf_appendf(sb, "iron_list_call_site(IRON_SITE);\n");
    }

    /* For backward-referenced values (hoisted to entry), emit as assignment
     * without the type prefix to avoid C redefinition errors. */
    bool is_hoisted = (ctx->phi_hoisted &&
                       hmgeti(ctx->phi_hoisted, instr->id) >= 0);

    switch (instr->kind) {

    /* ── Constants ──────────────────────────────────────────────────────── */

    case IRON_LIR_CONST_INT:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ",
            emit_local_decl_type(fn, instr, instr->type, ctx));
        emit_val(sb, instr->id);
        if (instr->const_int.value == INT64_MIN)
            iron_strbuf_appendf(sb, " = (%s)(-9223372036854775807LL - 1);\n",
                                emit_type_to_c(instr->type, ctx));
        else
            iron_strbuf_appendf(sb, " = (%s)%lldLL;\n",
                                emit_type_to_c(instr->type, ctx),
                                (long long)instr->const_int.value);
        break;

    case IRON_LIR_CONST_FLOAT:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = ");
        emit_float_literal(sb, instr->const_float.value,
                           emit_type_to_c(instr->type, ctx));
        iron_strbuf_appendf(sb, ";\n");
        break;

    case IRON_LIR_CONST_BOOL:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "bool ");
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = %s;\n",
                            instr->const_bool.value ? "true" : "false");
        break;

    case IRON_LIR_CONST_STRING: {
        const char *sv = instr->const_str.value ? instr->const_str.value : "";
        /* The literal's byte length: it may hold zero bytes (`\0`, `\x00`,
         * #453), so strlen is only the fallback for constants built
         * without one. */
        size_t slen = instr->const_str.len ? instr->const_str.len : strlen(sv);
        /* Escape the literal for C source embedding: the value holds raw
         * bytes (newlines, quotes, control bytes, zero bytes), each
         * control byte written through a C escape. Octal escapes are always three digits, so a
         * following digit cannot extend them. The escaped text is also
         * the interning key, so literals with zero bytes stay distinct. */
        Iron_StrBuf esc = iron_strbuf_create(slen * 2 + 8);
        for (size_t i = 0; i < slen; i++) {
            unsigned char ch = (unsigned char)sv[i];
            switch (ch) {
                case '\n': iron_strbuf_appendf(&esc, "\\n");  break;
                case '\r': iron_strbuf_appendf(&esc, "\\r");  break;
                case '\t': iron_strbuf_appendf(&esc, "\\t");  break;
                case '\\': iron_strbuf_appendf(&esc, "\\\\"); break;
                case '"':  iron_strbuf_appendf(&esc, "\\\""); break;
                default:
                    if (ch < 0x20 || ch == 0x7f) {
                        iron_strbuf_appendf(&esc, "\\%03o", ch);
                    } else if (ch >= 0x80) {
                        /* A valid UTF-8 sequence is copied as is; a byte
                         * that does not start one (`\xFF`) is escaped, so
                         * the C file stays valid UTF-8. */
                        size_t n = utf8_seq_len((const unsigned char *)sv + i, slen - i);
                        if (n == 0) {
                            iron_strbuf_appendf(&esc, "\\%03o", ch);
                        } else {
                            iron_strbuf_append(&esc, sv + i, n);
                            i += n - 1;
                        }
                    } else {
                        iron_strbuf_append_char(&esc, (char)ch);
                    }
                    break;
            }
        }
        const char *esc_text = iron_strbuf_get(&esc);
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "Iron_String ");
        emit_val(sb, instr->id);
        /* Each distinct literal has one getter, and every use calls it.
         *
         * A literal of 23 bytes or less is static data: the getter returns
         * a constant that points at the bytes (#2714). The checker takes
         * a view of a literal as a view of something that never ends
         * (ROOT_STATIC in view_check.c), also through a call the literal
         * is given to, and that holds only when no copy of the value
         * carries the bytes in itself.
         *
         * A longer one is interned once (#202): a static holds the
         * interned value behind an atomic guard. Interning is idempotent,
         * so threads racing on first use just both take the slow path
         * once. */
        {
            ptrdiff_t li = shgeti(ctx->literal_cache, esc_text);
            int lit_idx;
            if (li >= 0) {
                lit_idx = ctx->literal_cache[li].value;
            } else if (slen <= 23) {
                lit_idx = ctx->literal_cache_count++;
                char *key = iron_arena_strdup(ctx->arena, esc_text, strlen(esc_text));
                if (!key) iron_oom_abort("emit_c.c:literal cache key");
                shput(ctx->literal_cache, key, lit_idx);
                Iron_StrBuf *lf = &ctx->struct_bodies;   /* before every function */
                iron_strbuf_appendf(lf,
                    "static inline Iron_String _iron_lit_%d_get(void) {\n"
                    "    return (Iron_String)", lit_idx);
                emit_static_string(lf, sv, slen, esc_text);
                iron_strbuf_appendf(lf, ";\n}\n\n");
            } else {
                lit_idx = ctx->literal_cache_count++;
                char *key = iron_arena_strdup(ctx->arena, esc_text, strlen(esc_text));
                if (!key) iron_oom_abort("emit_c.c:literal cache key");
                shput(ctx->literal_cache, key, lit_idx);
                Iron_StrBuf *lf = &ctx->struct_bodies;   /* before every function */
                iron_strbuf_appendf(lf,
                    "static Iron_String _iron_lit_%d;\n"
                    "static _Atomic int _iron_lit_%d_ready;\n"
                    "static inline Iron_String _iron_lit_%d_get(void) {\n"
                    "    if (atomic_load_explicit(&_iron_lit_%d_ready, memory_order_acquire) == 2) {\n"
                    "        IRON_HB_AFTER(&_iron_lit_%d_ready);\n"
                    "        return _iron_lit_%d;\n"
                    "    }\n"
                    "    Iron_String s = iron_string_from_literal(\"",
                    lit_idx, lit_idx, lit_idx, lit_idx, lit_idx, lit_idx);
                iron_strbuf_append(lf, esc_text, strlen(esc_text));
                iron_strbuf_appendf(lf,
                    "\", %zu);\n"
                    "    int expect = 0;\n"
                    "    if (atomic_compare_exchange_strong(&_iron_lit_%d_ready, &expect, 1)) {\n"
                    "        _iron_lit_%d = s;\n"
                    "        IRON_HB_BEFORE(&_iron_lit_%d_ready);\n"
                    "        atomic_store_explicit(&_iron_lit_%d_ready, 2, memory_order_release);\n"
                    "    }\n"
                    "    return s;\n"
                    "}\n\n", slen, lit_idx, lit_idx, lit_idx, lit_idx);
            }
            iron_strbuf_appendf(sb, " = _iron_lit_%d_get();\n", lit_idx);
        }
        iron_strbuf_free(&esc);
        break;
    }

    case IRON_LIR_CONST_NULL: {
        /* A null constant typed as a value (the SSA pass uses these as the
         * "no value on this path" input of a phi) must be a zero of that
         * type: emitted as `void* NULL` it could not flow into, for
         * example, a String phi under --no-optimize. Pointer-shaped C types
         * get NULL, scalars 0, structs {0}; an untyped null stays void*. */
        emit_indent(sb, ind);
        Iron_Type *nt = instr->type;
        bool untyped = !nt || nt->kind == IRON_TYPE_NULL ||
                       nt->kind == IRON_TYPE_VOID || nt->kind == IRON_TYPE_ERROR;
        /* `weak rc null` keeps the IRON_TYPE_NULL sentinel as its payload
         * type when nothing rebinds it; as a C type that is `void**`, which
         * cannot be assigned to the `T*` it flows into. */
        if (!untyped && nt->kind == IRON_TYPE_WEAK_RC && nt->weak_rc.inner &&
            nt->weak_rc.inner->kind == IRON_TYPE_NULL)
            untyped = true;
        const char *c_type = untyped ? "void*" : emit_type_to_c(nt, ctx);
        const char *zero;
        if (untyped || strchr(c_type, '*')) {
            zero = "NULL";
        } else if (iron_type_is_integer(nt) || iron_type_is_float(nt) ||
                   nt->kind == IRON_TYPE_BOOL) {
            zero = "0";
        } else {
            zero = "{0}";
        }
        if (g_emit_line_directives && instr->const_null.synthetic_receiver &&
            strcmp(zero, "{0}") == 0) {
            if (!is_hoisted) {
                iron_strbuf_appendf(sb, "%s ", c_type);
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, "; ");
            }
            iron_strbuf_appendf(sb, "IRON_DEBUG_ZERO_RECEIVER(");
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, ");\n");
            break;
        }
        if (!is_hoisted) {
            iron_strbuf_appendf(sb, "%s ", c_type);
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, " = %s;\n", zero);
        } else if (strcmp(zero, "{0}") == 0) {
            /* A hoisted declaration cannot take an initializer list here:
             * assign a compound literal instead. */
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, " = (%s){0};\n", c_type);
        } else {
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, " = %s;\n", zero);
        }
        break;
    }

    /* ── Arithmetic ─────────────────────────────────────────────────────── */

    case IRON_LIR_ADD:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ",
            emit_local_decl_type(fn, instr, instr->type, ctx));
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = ");
        emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, " + ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        break;

    case IRON_LIR_SUB:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ",
            emit_local_decl_type(fn, instr, instr->type, ctx));
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = ");
        emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, " - ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        break;

    case IRON_LIR_MUL:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ",
            emit_local_decl_type(fn, instr, instr->type, ctx));
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = ");
        emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, " * ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        break;

    case IRON_LIR_DIV: {
        /* Integer division routes through the DIV-01 checked runtime helper
         * (panic on b == 0, wrap on INT64_MIN / -1); float division keeps the
         * raw C operator for IEEE inf/nan semantics. Constant nonzero
         * divisors bypass the helper (emit_divisor_const_int — the outcome is
         * decidable at compile time, semantics identical). */
        const char *div_cty = emit_type_to_c(instr->type, ctx);
        bool div_is_float = strcmp(div_cty, "double") == 0 ||
                            strcmp(div_cty, "float") == 0;
        bool div_is_unsigned = strcmp(div_cty, "uint64_t") == 0;
        int64_t div_k = 0;
        bool div_k_const = !div_is_float &&
                           emit_divisor_const_int(fn, instr->binop.right, &div_k);
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", div_cty);
        emit_val(sb, instr->id);
        if (div_is_float ||
            (div_k_const && div_k != 0 && (div_is_unsigned || div_k != -1))) {
            iron_strbuf_appendf(sb, " = ");
            emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, " / ");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ";\n");
        } else if (div_k_const && !div_is_unsigned && div_k == -1) {
            /* iron_idiv64's b==-1 arm verbatim: INT64_MIN-safe negate. */
            iron_strbuf_appendf(sb, " = (int64_t)(0u - (uint64_t)");
            emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ");\n");
        } else {
            iron_strbuf_appendf(sb, " = %s(",
                                div_is_unsigned ? "iron_udiv64"
                                                : "iron_idiv64");
            emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ", ");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ", IRON_SITE);\n");
        }
        break;
    }

    case IRON_LIR_MOD: {
        const char *mod_cty = emit_type_to_c(instr->type, ctx);
        bool mod_is_float = strcmp(mod_cty, "double") == 0 ||
                            strcmp(mod_cty, "float") == 0;
        bool mod_is_unsigned = strcmp(mod_cty, "uint64_t") == 0;
        int64_t mod_k = 0;
        bool mod_k_const = !mod_is_float &&
                           emit_divisor_const_int(fn, instr->binop.right, &mod_k);
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", mod_cty);
        emit_val(sb, instr->id);
        if (mod_is_float) {
            iron_strbuf_appendf(sb, " = %s(", strcmp(mod_cty, "float") == 0
                                ? "__builtin_fmodf" : "__builtin_fmod");
            emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ", ");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ");\n");
        } else if (mod_k_const && mod_k != 0 && (mod_is_unsigned || mod_k != -1)) {
            iron_strbuf_appendf(sb, " = ");
            emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, " %% ");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ";\n");
        } else if (mod_k_const && !mod_is_unsigned && mod_k == -1) {
            /* iron_imod64's b==-1 arm verbatim: result is 0. */
            iron_strbuf_appendf(sb, " = (int64_t)0;\n");
        } else {
            iron_strbuf_appendf(sb, " = %s(",
                                mod_is_unsigned ? "iron_umod64"
                                                : "iron_imod64");
            emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ", ");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ", IRON_SITE);\n");
        }
        break;
    }

    /* ── Comparison ─────────────────────────────────────────────────────── */

    case IRON_LIR_EQ: {
        /* Phase 59 01d: tuple equality at statement level.
         * Phase 59 P05: also handle plain `String == String` via
         * iron_string_equals(). */
        Iron_Type *lty = emit_get_value_type(fn, instr->binop.left);
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "bool ");
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = ");
        if (emit_optional_equality(sb, instr, false, fn, ctx, ctx->current_block_id, 0)) {
            iron_strbuf_appendf(sb, ";\n");
            break;
        }
        if (lty && lty->kind == IRON_TYPE_TUPLE) {
            iron_strbuf_appendf(sb, "(");
            int nc = lty->tuple.elem_count;
            for (int i = 0; i < nc; i++) {
                if (i > 0) iron_strbuf_appendf(sb, " && ");
                const Iron_Type *et = lty->tuple.elem_types[i];
                bool is_string = et && et->kind == IRON_TYPE_STRING;
                if (is_string) {
                    iron_strbuf_appendf(sb, "iron_string_equals(&(");
                    emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ").v%d, &(", i);
                    emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ").v%d)", i);
                } else {
                    iron_strbuf_appendf(sb, "(");
                    emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ").v%d == (", i);
                    emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ").v%d", i);
                }
            }
            iron_strbuf_appendf(sb, ")");
        } else if (lty && lty->kind == IRON_TYPE_ENUM && lty->enu.decl &&
                   lty->enu.decl->has_payloads) {
            bool full = iron_type_enum_has_equality(lty);
            if (full) iron_strbuf_appendf(sb, "%s_eq(", emit_type_to_c(lty, ctx));
            else iron_strbuf_appendf(sb, "((");
            emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, full ? ", " : ").tag == (");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, full ? ")" : ").tag)");
        } else if (lty && lty->kind == IRON_TYPE_STRING) {
            iron_strbuf_appendf(sb, "iron_string_equals(&(");
            emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, "), &(");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, "))");
        } else if (lty && lty->kind == IRON_TYPE_PTR && !lty->ptr.is_unchecked) {
            iron_strbuf_appendf(sb, "iron_fatptr_equal(");
            emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ", ");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ")");
        } else {
            emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, " == ");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
        }
        iron_strbuf_appendf(sb, ";\n");
        break;
    }

    case IRON_LIR_NEQ: {
        Iron_Type *lty = emit_get_value_type(fn, instr->binop.left);
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "bool ");
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = ");
        if (emit_optional_equality(sb, instr, true, fn, ctx, ctx->current_block_id, 0)) {
            iron_strbuf_appendf(sb, ";\n");
            break;
        }
        if (lty && lty->kind == IRON_TYPE_TUPLE) {
            iron_strbuf_appendf(sb, "!(");
            int nc = lty->tuple.elem_count;
            for (int i = 0; i < nc; i++) {
                if (i > 0) iron_strbuf_appendf(sb, " && ");
                const Iron_Type *et = lty->tuple.elem_types[i];
                bool is_string = et && et->kind == IRON_TYPE_STRING;
                if (is_string) {
                    iron_strbuf_appendf(sb, "iron_string_equals(&(");
                    emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ").v%d, &(", i);
                    emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ").v%d)", i);
                } else {
                    iron_strbuf_appendf(sb, "(");
                    emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ").v%d == (", i);
                    emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ").v%d", i);
                }
            }
            iron_strbuf_appendf(sb, ")");
        } else if (lty && lty->kind == IRON_TYPE_ENUM && lty->enu.decl &&
                   lty->enu.decl->has_payloads) {
            bool full = iron_type_enum_has_equality(lty);
            if (full) iron_strbuf_appendf(sb, "(!%s_eq(", emit_type_to_c(lty, ctx));
            else iron_strbuf_appendf(sb, "(((");
            emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, full ? ", " : ").tag != (");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, full ? "))" : ").tag))");
        } else if (lty && lty->kind == IRON_TYPE_STRING) {
            iron_strbuf_appendf(sb, "(!iron_string_equals(&(");
            emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, "), &(");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ")))");
        } else if (lty && lty->kind == IRON_TYPE_PTR && !lty->ptr.is_unchecked) {
            iron_strbuf_appendf(sb, "(!iron_fatptr_equal(");
            emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ", ");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, "))");
        } else {
            emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, " != ");
            emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
        }
        iron_strbuf_appendf(sb, ";\n");
        break;
    }

    case IRON_LIR_LT:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "bool ");
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = ");
        if (emit_string_ordering(sb, instr, "<", fn, ctx, ctx->current_block_id, 0)) {
            iron_strbuf_appendf(sb, ";\n");
            break;
        }
        emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, " < ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        break;

    case IRON_LIR_LTE:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "bool ");
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = ");
        if (emit_string_ordering(sb, instr, "<=", fn, ctx, ctx->current_block_id, 0)) {
            iron_strbuf_appendf(sb, ";\n");
            break;
        }
        emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, " <= ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        break;

    case IRON_LIR_GT:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "bool ");
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = ");
        if (emit_string_ordering(sb, instr, ">", fn, ctx, ctx->current_block_id, 0)) {
            iron_strbuf_appendf(sb, ";\n");
            break;
        }
        emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, " > ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        break;

    case IRON_LIR_GTE:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "bool ");
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = ");
        if (emit_string_ordering(sb, instr, ">=", fn, ctx, ctx->current_block_id, 0)) {
            iron_strbuf_appendf(sb, ";\n");
            break;
        }
        emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, " >= ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        break;

    /* ── Logical ────────────────────────────────────────────────────────── */

    case IRON_LIR_AND:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "bool ");
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = ");
        emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, " && ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        break;

    case IRON_LIR_OR:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "bool ");
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = ");
        emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, " || ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        break;

    /* ── Bitwise ────────────────────────────────────────────────────────── */

    case IRON_LIR_SHL:
    case IRON_LIR_SHR:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = ");
        emit_shift_expr(sb, instr, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        break;

    case IRON_LIR_BAND:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = ");
        emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, " & ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        break;

    case IRON_LIR_BOR:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = ");
        emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, " | ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        break;

    case IRON_LIR_BXOR:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = ");
        emit_expr_to_buf(sb, instr->binop.left, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, " ^ ");
        emit_expr_to_buf(sb, instr->binop.right, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        break;

    /* ── Unary ──────────────────────────────────────────────────────────── */

    case IRON_LIR_NEG:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
        emit_val(sb, instr->id);
        /* The explicit conversion: C computes `-` on 8 and 16 bit values in
         * int, and clang warns when a constant result, such as -(-128) on
         * Int8, does not fit the variable (the value wraps, as Iron's does). */
        iron_strbuf_appendf(sb, " = (%s)(-(", emit_type_to_c(instr->type, ctx));
        emit_expr_to_buf(sb, instr->unop.operand, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, "));\n");
        break;

    case IRON_LIR_NOT:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "bool ");
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = !(");
        emit_expr_to_buf(sb, instr->unop.operand, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ");\n");
        break;

    case IRON_LIR_BNOT:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
        emit_val(sb, instr->id);
        /* The explicit conversion: C computes `~` on 8 and 16 bit values in
         * int, and clang warns when a constant result, such as -(-128) on
         * Int8, does not fit the variable (the value wraps, as Iron's does). */
        iron_strbuf_appendf(sb, " = (%s)(~(", emit_type_to_c(instr->type, ctx));
        emit_expr_to_buf(sb, instr->unop.operand, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, "));\n");
        break;

    /* ── Memory ─────────────────────────────────────────────────────────── */

    case IRON_LIR_ALLOCA: {
        Iron_Type *type = instr->alloca.alloc_type;
        if (emit_held_split_element(ctx, fn, instr->id) && type &&
            type->kind == IRON_TYPE_INTERFACE && type->interface.decl) {
            /* The key of a hold on an element of a list of interface
             * values (#2033, `$match_hold`): the registry the list is
             * pinned by, and the copy of a large implementor that the
             * operation is given. */
            const char *hic = emit_type_to_c(type, ctx);
            Iron_IfaceEntry *he = iron_iface_lookup(ctx->iface_reg, type->interface.decl->name);
            emit_indent(sb, ind);
            /* (`_hg`: the pin of an element lent by value, under which
             * the list may grow, #2310. `_hp`: the pin of a loop that does
             * not know the entry of its element.) */
            iron_strbuf_appendf(sb, "const void *_hp%u = NULL, *_hg%u = NULL;\n",
                                (unsigned)instr->id, (unsigned)instr->id);
            for (int j = 0; he && j < he->impl_count; j++) {
                Iron_IfaceImpl *im = &he->impls[j];
                if (!im->is_alive || !iface_variant_is_indirect(ctx, hic, im->type_name)) continue;
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "%s _hb%u_%d;\n",
                                    emit_mangle_name(im->type_name, ctx->arena),
                                    (unsigned)instr->id, im->tag);
            }
        }
        if (instr->alloca.source_param) {
            /* The caller's place of a parameter (#2781): read where it is. */
            iron_strbuf_appendf(sb, "#define %s (*(%s *)_iron_src_%u)\n", emit_vname(instr->id),
                                emit_type_to_c(type, ctx), (unsigned)instr->alloca.reference_param);
            arrput(ctx->boxed_vids, instr->id);
            break;
        }
        if (instr->alloca.reference_param) {
            const char *row = column_object(ctx, type);
            ptrdiff_t ri = g_debug_ref_names ? hmgeti(g_debug_ref_names, instr->id) : -1;
            if (ri >= 0) {
                const char *arg = emit_vname(instr->alloca.reference_param);
                const char *name = g_debug_ref_names[ri].value;
                const char *value_type = type && type->kind == IRON_TYPE_PTR &&
                                         !type->ptr.is_unchecked && type->ptr.pointee
                    ? emit_debug_fatptr(ctx, emit_type_to_c(type->ptr.pointee, ctx))
                    : emit_type_to_c(type, ctx);
                iron_strbuf_appendf(sb, "#ifdef IRON_VAR_LOCATION\n"
                                    "%s *IRON_VAR_LOCATION(%s) = %s;\n"
                                    "#else\n%s *_ref_%s = %s;\n#endif\n",
                                    value_type, name, arg, value_type, name, arg);
            }
            if (emit_def_instr(fn, instr->alloca.reference_param)) {
                /* The view of a type match arm (#2019): its pointer is a
                 * variable of this function, set where the arm starts
                 * ($match_view). */
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "%s *%s = NULL;\n", emit_type_to_c(type, ctx),
                                    emit_vname(instr->alloca.reference_param));
                /* The generation of the pointers made from the view while
                 * it is at the subject (#2024): none until one is made. */
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "uint64_t %s_vg = 0;\n",
                                    emit_vname(instr->alloca.reference_param));
            }
            if (row)
                iron_strbuf_appendf(sb, "#define %s Iron_List_%s_read_ref(%s)\n", emit_vname(instr->id),
                                    row, emit_vname(instr->alloca.reference_param));
            else if (type && type->kind == IRON_TYPE_INTERFACE)
                iron_strbuf_appendf(sb, "#define %s %s_read_ref(%s)\n", emit_vname(instr->id),
                                    emit_type_to_c(type, ctx), emit_vname(instr->alloca.reference_param));
            else
                iron_strbuf_appendf(sb, "#define %s (*%s)\n", emit_vname(instr->id),
                                    emit_vname(instr->alloca.reference_param));
            arrput(ctx->boxed_vids, instr->id);
            break;
        }
        /* Module-global slot (2026-07 remediation): a pointer alias to the
         * file-scope static. Normally lives in the entry block; when function
         * inlining moved it to a later block the hoist pre-declaration
         * already emitted the full aliasing initializer (see the hoist scan),
         * so is_hoisted makes this a no-op. */
        if (instr->alloca.global_name) {
            if (is_hoisted) break;
            const char *c_type = emit_local_decl_type(
                fn, instr, instr->alloca.alloc_type, ctx);
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "%s *", c_type);
            emit_val(sb, instr->id);
            /* The cast drops the const of a constant-data global (only
             * read through the alias: a `val` is never assigned). */
            iron_strbuf_appendf(sb, " = (%s *)&%s;\n", c_type,
                emit_global_static_name(ctx, instr->alloca.global_name));
            break;
        }

        /* Skip alloca for read-only parameter aliases — no variable needed */
        if (hmgeti(ctx->param_alias_ids, instr->id) >= 0) break;

        /* Skip alloca for capture aliases — the variable is an env field.
         * The capture alias map maps alloca_id -> capture_index. */
        if (ctx->capture_alias_map && hmgeti(ctx->capture_alias_map, instr->id) >= 0)
            break;

        /* Skip alloca if it was already hoisted to function entry (phi_hoisted).
         * This handles the case where function inlining splits a block and moves
         * an alloca to a later block, but earlier blocks still reference it.
         * The declaration was pre-emitted at function entry; only a no-op here. */
        if (is_hoisted) break;

        /* Check if this alloca holds a stack array (determined by pre-scan) */
        IronLIR_ValueId sa_origin = get_stack_array_origin(ctx, instr->id);
        if (sa_origin != IRON_LIR_VALUE_INVALID) {
            /* Emit as pointer to element type so C array decays correctly */
            const char *elem_c = "int64_t"; /* fallback */
            if (instr->alloca.alloc_type &&
                instr->alloca.alloc_type->kind == IRON_TYPE_ARRAY &&
                instr->alloca.alloc_type->array.elem) {
                elem_c = emit_type_to_c(instr->alloca.alloc_type->array.elem, ctx);
            }
            /* PARAM-01: Check if origin is a const pointer param.
             * HIR pipeline: param i has val_id = i+1, so 1..param_count are
             * synthetic param IDs.  pi_idx = sa_origin - 1. */
            bool is_const_origin = false;
            if (sa_origin != IRON_LIR_VALUE_INVALID &&
                sa_origin >= 1 &&
                sa_origin <= (IronLIR_ValueId)fn->param_count) {
                int pi_idx = (int)(sa_origin - 1);
                if (pi_idx < fn->param_count) {
                    ArrayParamMode pm = emit_get_array_param_mode(ctx, fn->name, pi_idx);
                    if (pm == ARRAY_PARAM_CONST_PTR) is_const_origin = true;
                }
            }
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "%s%s *", elem_c, is_const_origin ? " const" : "");
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, ";\n");
            /* Also emit companion length variable for this alloca */
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "int64_t ");
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, "_len;\n");
        } else if (instr->alloca.is_boxed) {
            /* A var a closure captures (#210): the slot is a counted cell
             * shared with the closure envs; `_vN` names the value inside
             * it for every load, store and address-of below. */
            const char *c_type = emit_local_decl_type(
                fn, instr, instr->alloca.alloc_type, ctx);
            /* The cell itself is allocated by the `$cell_new` glue at the
             * declaration (once per execution of it). */
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "%s *%s_box = NULL;\n", c_type, emit_vname(instr->id));
            iron_strbuf_appendf(sb, "#define %s (*%s_box)\n", emit_vname(instr->id), emit_vname(instr->id));
            /* --debug: the slot is reached through the macro, so the
             * debugger sees only the cell pointer; `_ref_<name>` names
             * it after the Iron binding (lib/debug shows it as `<name>`). */
            ptrdiff_t ri = g_debug_ref_names ? hmgeti(g_debug_ref_names, instr->id) : -1;
            if (ri >= 0) {
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "%s *_ref_%s = %s_box;\n", c_type,
                                    g_debug_ref_names[ri].value, emit_vname(instr->id));
            }
            arrput(ctx->boxed_vids, instr->id);
        } else {
            /* Declare a C variable of the alloc_type */
            const char *c_type = emit_local_decl_type(
                fn, instr, instr->alloca.alloc_type, ctx);
            emit_indent(sb, ind);
            if (instr->alloca.align == IRON_ALIGN_CACHELINE)
                iron_strbuf_appendf(sb, "_Alignas(IRON_CACHELINE) ");
            else if (instr->alloca.align)
                iron_strbuf_appendf(sb, "_Alignas(%u) ", (unsigned)instr->alloca.align);
            iron_strbuf_appendf(sb, "%s ", c_type);
            emit_val(sb, instr->id);
            /* Phase 23 VEC-01 Pitfall 7: bounded vector ALLOCA zero-init via
             * designated initializer.  Without this, garbage `len` field in the
             * emitted struct causes an immediate spurious panic on the first push
             * (bounds check fires because bv.len contains random stack data). */
            if (instr->alloca.alloc_type &&
                instr->alloca.alloc_type->kind == IRON_TYPE_ARRAY &&
                instr->alloca.alloc_type->array.is_bounded) {
                iron_strbuf_appendf(sb, " = {0};\n");
            } else {
                iron_strbuf_appendf(sb, ";\n");
            }
        }
        break;
    }

    case IRON_LIR_LOAD: {
        /* A load of a fused intermediate's slot (never written). */
        if (ctx->fusion_dead && hmgeti(ctx->fusion_dead, (const void *)instr) >= 0) break;
        /* A read of the variable of a round that started under a method
         * running on its element is a read of the element where it lies
         * (#2473, emit_split_reads_in_place). */
        {
            IronLIR_Instr *rel = emit_round_var_element(ctx, instr->load.ptr);
            if (rel) {
                emit_indent(sb, ind);
                if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = _fr%u ? %s_read_ref(&_fd%u) : ", (unsigned)rel->id,
                                    emit_type_to_c(instr->type, ctx), (unsigned)rel->id);
                emit_val(sb, instr->load.ptr);
                iron_strbuf_appendf(sb, ";\n");
                break;
            }
        }
        /* Split-loop body: the loop variable's slot is dead storage there;
         * read the per-branch item instead. */
        if (ctx->in_split_loop &&
            ctx->split_loop_var_alloca != IRON_LIR_VALUE_INVALID &&
            instr->load.ptr == ctx->split_loop_var_alloca) {
            emit_indent(sb, ind);
            if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, " = ");
            emit_val(sb, ctx->split_loop_item_vid);
            iron_strbuf_appendf(sb, ";\n");
            break;
        }
        /* Load from a capture alias: redirect to env field access */
        if (ctx->capture_alias_map) {
            ptrdiff_t ca_idx = hmgeti(ctx->capture_alias_map, instr->load.ptr);
            if (ca_idx >= 0) {
                int ci = ctx->capture_alias_map[ca_idx].value;
                Iron_CaptureEntry *cap = &ctx->current_captures[ci];
                emit_indent(sb, ind);
                if (!is_hoisted) {
                    const char *c_type = (cap->is_heap_handle && instr->type)
                                         ? emit_type_to_c(instr->type, ctx)
                                         : cap->type
                                         ? emit_type_to_c(cap->type, ctx)
                                         : "void*";
                    iron_strbuf_appendf(sb, "%s ", c_type);
                }
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = ");
                if (cap->is_heap_handle) {
                    /* heap binding: read the value through the handle */
                    const char *vt = emit_type_to_c(instr->type ? instr->type : cap->type, ctx);
                    iron_strbuf_appendf(sb,
                        "(iron_check_ptr(%s_e->%s, \"<captured heap binding>\", %u), ",
                        cap->is_mutable ? "*" : "", cap_c_name(cap->name, ctx),
                        (unsigned)instr->span.line);
                    iron_strbuf_appendf(sb, "*((%s *)(%s_e->%s).addr));\n", vt,
                                        cap->is_mutable ? "*" : "", cap_c_name(cap->name, ctx));
                } else if (cap->is_borrowed && !cap->is_mutable && cap->type &&
                           cap->type->kind == IRON_TYPE_INTERFACE &&
                           emit_iface_has_borrowed_value(ctx, emit_type_to_c(cap->type, ctx))) {
                    /* A borrowed interface value can be a descriptor of
                     * the place it lies in (the variable of a for loop
                     * captured by its row, or by its element while a
                     * method runs on it, #2473): its bytes are not the
                     * value, so a type test on a plain copy of them took
                     * the wrong arm. */
                    const char *ic = emit_type_to_c(cap->type, ctx);
                    iron_strbuf_appendf(sb, "%s_borrowed_value((%s *)_e->%s);\n", ic, ic,
                                        cap_c_name(cap->name, ctx));
                } else if (cap->is_mutable || cap->is_borrowed) {
                    /* var capture or nocopy borrow: dereference pointer field */
                    iron_strbuf_appendf(sb, "*_e->%s;\n", cap_c_name(cap->name, ctx));
                } else {
                    /* val capture: read field directly */
                    iron_strbuf_appendf(sb, "_e->%s;\n", cap_c_name(cap->name, ctx));
                }
                break;
            }
        }

        /* Load from a read-only parameter alias: reference the param directly */
        {
            ptrdiff_t pa_idx = hmgeti(ctx->param_alias_ids, instr->load.ptr);
            if (pa_idx >= 0) {
                IronLIR_ValueId param_val = ctx->param_alias_ids[pa_idx].value;
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = ");
                emit_val(sb, param_val);
                iron_strbuf_appendf(sb, ";\n");
                break;
            }
        }

        IronLIR_ValueId sa_origin = get_stack_array_origin(ctx, instr->load.ptr);
        if (sa_origin != IRON_LIR_VALUE_INVALID) {
            /* Loading from a stack-array alloca: emit as pointer copy */
            const char *elem_c = "int64_t"; /* fallback */
            if (instr->type && instr->type->kind == IRON_TYPE_ARRAY &&
                instr->type->array.elem) {
                elem_c = emit_type_to_c(instr->type->array.elem, ctx);
            }
            /* PARAM-01: preserve const qualifier from origin */
            bool is_const_origin = false;
            if (sa_origin != IRON_LIR_VALUE_INVALID && (sa_origin & 1) &&
                sa_origin <= (IronLIR_ValueId)(fn->param_count * 2)) {
                int pi_idx = (int)(sa_origin - 1) / 2;
                if (pi_idx < fn->param_count) {
                    ArrayParamMode pm = emit_get_array_param_mode(ctx, fn->name, pi_idx);
                    if (pm == ARRAY_PARAM_CONST_PTR) is_const_origin = true;
                }
            }
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "%s%s *", elem_c, is_const_origin ? " const" : "");
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, " = ");
            emit_val(sb, instr->load.ptr);
            iron_strbuf_appendf(sb, ";\n");
            /* Copy companion length */
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "int64_t ");
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, "_len = ");
            emit_val(sb, instr->load.ptr);
            iron_strbuf_appendf(sb, "_len;\n");
            /* Propagate stack-array status to loaded value */
            mark_stack_array(ctx, instr->id, sa_origin);
        } else {
            /* Load from the alloca variable — just copy it.
             * When the alloca is RC-typed (holds a heap/rc pointer), use the
             * alloca's type (T*) rather than the LOAD's inner type (T). */
            emit_indent(sb, ind);
            if (!is_hoisted) {
                iron_strbuf_appendf(sb, "%s ",
                    emit_local_decl_type(fn, instr, emit_value_c_type(fn, instr), ctx));
            }
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, " = ");
            /* Module-global slot: deref the pointer alias — reads the static. */
            if (emit_vid_global_slot(fn, instr->load.ptr)) {
                iron_strbuf_appendf(sb, "*");
            }
            emit_val(sb, instr->load.ptr);
            iron_strbuf_appendf(sb, ";\n");
        }
        break;
    }

    case IRON_LIR_STORE: {
        /* The store of a fused intermediate (never materialised). */
        if (ctx->fusion_dead && hmgeti(ctx->fusion_dead, (const void *)instr) >= 0) break;
        /* A replacement list inherits the caller’s storage alignment. */
        IronLIR_Instr *dest_slot = emit_def_instr(fn, instr->store.ptr);
        if (dest_slot && dest_slot->kind == IRON_LIR_ALLOCA && dest_slot->alloca.reference_param) {
            Iron_Type *value_type = emit_get_value_type(fn, instr->store.value);
            if (value_type && value_type->kind == IRON_TYPE_ARRAY && value_type->array.size < 0) {
                /* Rebinding a plain var parameter can replace an aligned
                 * caller's buffer. Preserve the caller’s promised alignment. */
                const char *lt = emit_type_to_c(value_type, ctx);
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "{ %s _next = ", lt);
                emit_expr_to_buf(sb, instr->store.value, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, "; uint16_t _align = ");
                emit_val(sb, dest_slot->alloca.reference_param);
                iron_strbuf_appendf(sb, "->storage_align; ");
                if (value_type->array.elem && value_type->array.elem->kind == IRON_TYPE_INTERFACE)
                    iron_strbuf_appendf(sb, "%s_realign(&_next, _align); ", lt);
                else if (emit_list_has_columns(ctx, value_type))
                    iron_strbuf_appendf(sb, "iron_list_realign(&_next, _align, _next.soa ? %s_ROW : sizeof(*_next.items)); ", lt);
                else
                    iron_strbuf_appendf(sb, "iron_list_realign(&_next, _align, sizeof(*_next.items)); ");
                iron_strbuf_appendf(sb, "*");
                emit_val(sb, dest_slot->alloca.reference_param);
                iron_strbuf_appendf(sb, " = _next; }\n");
                break;
            }
        }

        /* Redirect store to capture alias → env field assignment */
        if (ctx->capture_alias_map) {
            ptrdiff_t ca_idx = hmgeti(ctx->capture_alias_map, instr->store.ptr);
            if (ca_idx >= 0) {
                int ci = ctx->capture_alias_map[ca_idx].value;
                Iron_CaptureEntry *cap = &ctx->current_captures[ci];
                if (cap->is_mutable) {
                    /* var capture: write through pointer field; a concrete
                     * object stored into a captured interface binding is
                     * wrapped in the interface's tagged union, as a store
                     * into a slot is. */
                    Iron_Type *vt = emit_get_value_type(fn, instr->store.value);
                    bool wrap = cap->type && cap->type->kind == IRON_TYPE_INTERFACE &&
                                cap->type->interface.decl && vt &&
                                vt->kind == IRON_TYPE_OBJECT && vt->object.decl;
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "*_e->%s = ", cap_c_name(cap->name, ctx));
                    if (wrap)
                        iron_strbuf_appendf(sb, "%s_from_%s(",
                            emit_mangle_name(cap->type->interface.decl->name, ctx->arena),
                            emit_c_user_identifier(vt->object.decl->name, ctx->arena));
                    emit_expr_to_buf(sb, instr->store.value, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, wrap ? ");\n" : ";\n");
                }
                /* val capture: immutable, skip store */
                break;
            }
        }

        /* Skip store into read-only parameter alias alloca */
        if (hmgeti(ctx->param_alias_ids, instr->store.ptr) >= 0) break;

        /* Check if we're storing a stack array into an alloca */
        IronLIR_ValueId sa_ptr = get_stack_array_origin(ctx, instr->store.ptr);
        IronLIR_ValueId sa_val = get_stack_array_origin(ctx, instr->store.value);
        if (sa_ptr != IRON_LIR_VALUE_INVALID && sa_val != IRON_LIR_VALUE_INVALID) {
            /* Store stack array pointer into alloca: ptr = value; ptr_len = value_len; */
            emit_indent(sb, ind);
            emit_val(sb, instr->store.ptr);
            iron_strbuf_appendf(sb, " = ");
            emit_expr_to_buf(sb, instr->store.value, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ";\n");
            /* Propagate companion length */
            emit_indent(sb, ind);
            emit_val(sb, instr->store.ptr);
            iron_strbuf_appendf(sb, "_len = ");
            emit_val(sb, sa_val);
            iron_strbuf_appendf(sb, "_len;\n");
        } else {
            /* Check for interface wrapping: concrete type → interface tagged union */
            Iron_Type *ptr_type = (instr->store.ptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                                   fn->value_table[instr->store.ptr])
                                  ? fn->value_table[instr->store.ptr]->type : NULL;
            Iron_Type *val_type = (instr->store.value < (IronLIR_ValueId)arrlen(fn->value_table) &&
                                   fn->value_table[instr->store.value])
                                  ? fn->value_table[instr->store.value]->type : NULL;
            bool needs_iface_wrap = false;
            const char *wrap_iface = NULL;
            const char *wrap_impl = NULL;
            if (ptr_type && val_type &&
                ptr_type->kind == IRON_TYPE_INTERFACE &&
                val_type->kind == IRON_TYPE_OBJECT &&
                ptr_type->interface.decl && val_type->object.decl) {
                wrap_iface = emit_mangle_name(ptr_type->interface.decl->name, ctx->arena);
                wrap_impl = emit_c_user_identifier(val_type->object.decl->name, ctx->arena);
                needs_iface_wrap = true;
            }

            /* Write into alloca variable: ptr = value (or wrapped).
             * Module-global slot: deref the pointer alias — writes the static. */
            emit_indent(sb, ind);
            bool iface_ref = dest_slot && dest_slot->kind == IRON_LIR_ALLOCA &&
                             dest_slot->alloca.reference_param && ptr_type && ptr_type->kind == IRON_TYPE_INTERFACE;
            const char *row_ref = dest_slot && dest_slot->kind == IRON_LIR_ALLOCA &&
                                  dest_slot->alloca.reference_param ? column_object(ctx, ptr_type) : NULL;
            if (row_ref) {
                iron_strbuf_appendf(sb, "Iron_List_%s_store_ref(%s, ", row_ref, emit_vname(dest_slot->alloca.reference_param));
            } else if (iface_ref) {
                iron_strbuf_appendf(sb, "%s_store_ref(%s, ", emit_type_to_c(ptr_type, ctx),
                                    emit_vname(dest_slot->alloca.reference_param));
            } else {
                if (emit_vid_global_slot(fn, instr->store.ptr)) iron_strbuf_appendf(sb, "*");
                emit_val(sb, instr->store.ptr);
                iron_strbuf_appendf(sb, " = ");
            }
            if (needs_iface_wrap) {
                iron_strbuf_appendf(sb, "%s_from_%s(", wrap_iface, wrap_impl);
            }

            /* A heap / arena fat pointer stored into a slot of the pointee
             * type (the inliner binds a callee's by-value param this way):
             * copy the object out of the allocation. */
            IronLIR_Instr *slot_in = (instr->store.ptr < (IronLIR_ValueId)arrlen(fn->value_table))
                                     ? fn->value_table[instr->store.ptr] : NULL;
            Iron_Type *slot_t = (slot_in && slot_in->kind == IRON_LIR_ALLOCA)
                                ? slot_in->alloca.alloc_type : NULL;
            bool deref_fat = slot_t && slot_t->kind == IRON_TYPE_OBJECT &&
                             emit_val_is_heap_fat_ptr(fn, instr->store.value);
            bool deref_self = slot_t && slot_t->kind == IRON_TYPE_OBJECT &&
                              fn->is_mut_receiver_method && instr->store.value == 1;
            if (vid_is_var_param(fn, instr->store.value) || deref_self) {
                /* (deref_self: the receiver of a mutating method or drop
                 * is a T *; the inliner binds a by-value callee parameter,
                 * a pub getter's self, to it. Later passes removed this
                 * store; under --no-optimize it stayed and did not
                 * compile.) */
                emit_read_place(sb, ctx, slot_t, instr->store.value);
            } else if (needs_iface_wrap) {
                emit_iface_wrap_operand(sb, instr->store.value, fn, ctx, ctx->current_block_id, 0);
            } else if (deref_fat) {
                iron_strbuf_appendf(sb, "*((%s *)(", emit_type_to_c(slot_t, ctx));
                emit_expr_to_buf(sb, instr->store.value, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ").addr)");
            } else {
                emit_expr_to_buf(sb, instr->store.value, fn, ctx, ctx->current_block_id, 0);
            }
            if (needs_iface_wrap) {
                iron_strbuf_appendf(sb, ")");
            }
            iron_strbuf_appendf(sb, (iface_ref || row_ref) ? ");\n" : ";\n");
        }
        break;
    }

    /* ── Field / Index ──────────────────────────────────────────────────── */

    case IRON_LIR_GET_FIELD: {
        const char *field_c = emit_c_user_member_path(instr->field.field, ctx->arena);
        if (ctx->soa_object_types && (hmgeti(ctx->inline_eligible, instr->field.object) >= 0 ||
            !emit_def_instr(fn, instr->field.object) ||
            emit_def_instr(fn, instr->field.object)->kind != IRON_LIR_GET_INDEX)) {
            Iron_StrBuf col = iron_strbuf_create(128);
            if (emit_column_field_addr(&col, fn, ctx, instr->field.object,
                                       instr->field.field, ctx->current_block_id)) {
                emit_indent(sb, ind);
                if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = (*%s);\n", iron_strbuf_get(&col));
                iron_strbuf_free(&col);
                break;
            }
            iron_strbuf_free(&col);
        }
        /* Phase 41: .count on split collection → ._total_count */
        if (instr->field.field && strcmp(instr->field.field, "count") == 0 &&
            ctx->split_collection_ids) {
            ptrdiff_t sp_idx = hmgeti(ctx->split_collection_ids, instr->field.object);
            if (sp_idx >= 0) {
                emit_indent(sb, ind);
                if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = ");
                emit_val(sb, instr->field.object);
                iron_strbuf_appendf(sb, "._total_count;\n");
                break;
            }
        }
        /* Phase 23 VEC-01: .count on a bounded vector → .len (bvec struct has .len not .count).
         * for-loop lowering in hir_to_lir.c emits GET_FIELD "count" for all IRON_TYPE_ARRAY
         * iterables; remap to .len for is_bounded types so C sees the correct field name. */
        {
            Iron_Type *bvec_field_t = emit_get_value_type(fn, instr->field.object);
            if (instr->field.field && strcmp(instr->field.field, "count") == 0 &&
                bvec_field_t && bvec_field_t->kind == IRON_TYPE_ARRAY &&
                bvec_field_t->array.is_bounded) {
                emit_indent(sb, ind);
                if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = (int64_t)");
                emit_expr_to_buf(sb, instr->field.object, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ".len;\n");
                break;
            }
        }
        /* Check if this is a .count access on a stack array (from len() builtin) */
        IronLIR_ValueId sa_origin = get_stack_array_origin(ctx, instr->field.object);
        if (sa_origin != IRON_LIR_VALUE_INVALID &&
            instr->field.field && strcmp(instr->field.field, "count") == 0) {
            /* Emit: int64_t _vN = _vOBJ_len; (companion length variable) */
            emit_indent(sb, ind);
            if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, " = ");
            emit_val(sb, instr->field.object);
            iron_strbuf_appendf(sb, "_len;\n");
            break;
        }
        /* Type-name namespace access: Math.PI, Log.DEBUG, etc.
         * The object is a FUNC_REF (type name), not a runtime instance.
         * Emit Iron_TypeName_FieldName so the #define in the module header
         * resolves to the correct compile-time constant. */
        if (emit_val_is_type_ref(fn, instr->field.object)) {
            IronLIR_Instr *ref = fn->value_table[instr->field.object];
            const char *type_c = emit_resolve_func_c_name(ctx, ref->func_ref.func_name);
            const char *static_field_c = emit_c_static_member_identifier(
                type_c, instr->field.field, ctx->arena);
            emit_indent(sb, ind);
            if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, " = %s_%s;\n", type_c, static_field_c);
            break;
        }
        /* object.field or object->field for heap/rc pointers.
         * Phase 21 Pitfall 1: heap binding is Iron_FatPtr (not T*), so use
         * ((T *)_vN.addr)->field form for IRON_LIR_HEAP_ALLOC sources. */
        bool obj_is_fat_ptr = emit_val_is_any_fat_ptr(fn, instr->field.object);
        /* Use -> when the object value comes from a heap or rc allocation,
         * or when loaded from an alloca that holds a pointer (RC-typed alloca).
         * Excludes fat-ptr values (handled via obj_is_fat_ptr above). */
        bool obj_is_ptr = !obj_is_fat_ptr && emit_val_is_heap_ptr(fn, instr->field.object);
        /* Phase 33 OQ-02 parity (Phase 37): `*unchecked T` is a bare C T* —
         * the inline-expression GET_FIELD arm already used `->`; mirror it
         * in this statement form (4.3 boundary_box_unwrap repro). */
        if (!obj_is_fat_ptr && !obj_is_ptr &&
            emit_val_is_unchecked_ptr_typed(fn, instr->field.object))
            obj_is_ptr = true;
        /* Phase 37 (4.11): checked-ptr-typed value with no revealing
         * producer (parameter / load) — an Iron_FatPtr C local. */
        if (!obj_is_fat_ptr && !obj_is_ptr &&
            emit_val_is_checked_ptr_typed(fn, instr->field.object))
            obj_is_fat_ptr = true;

        /* Phase 21 SAFE-01 / Phase 30 OPT-03 (Plan 30-02): the ADDR_OF fat-ptr
         * field-access generation check is NO LONGER emitted inline here. It is
         * now a first-class IRON_LIR_GENCHECK inserted immediately before this
         * GET_FIELD by lower_genchecks() (lir_optimize.c) and expanded in the
         * IRON_LIR_GENCHECK arm (byte-identical string). HEAP_ALLOC bindings are
         * owners → lower_genchecks inserts no GENCHECK for them (only when the
         * object producer is an ADDR_OF), matching the prior inline condition. */

        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
        emit_val(sb, instr->id);

        /* Check if this field access is on a boxed recursive ADT slot:
         * field path format is "data.VariantName._N" — if slot N is boxed, wrap with *() */
        bool needs_deref = emit_field_is_boxed_payload(fn, instr);

        if (obj_is_fat_ptr) {
            /* Phase 21 Pitfall 1: fat-ptr (HEAP_ALLOC or ADDR_OF) needs .addr cast.
             * Generation check was already emitted above (before the assignment
             * statement) for ADDR_OF objects. */
            const char *obj_type = emit_fat_ptr_pointee_type_c(fn, instr->field.object, ctx);
            if (!obj_type)
                obj_type = emit_checked_ptr_pointee_type_c(fn, instr->field.object, ctx);
            iron_strbuf_appendf(sb, " = ((%s *)", obj_type ? obj_type : "void");
            emit_expr_to_buf(sb, instr->field.object, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ".addr)->%s;\n", field_c);
        } else if (needs_deref) {
            iron_strbuf_appendf(sb, " = *(");
            emit_expr_to_buf(sb, instr->field.object, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, "%s%s);\n", obj_is_ptr ? "->" : ".", field_c);
        } else {
            iron_strbuf_appendf(sb, " = ");
            emit_expr_to_buf(sb, instr->field.object, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, "%s%s;\n", obj_is_ptr ? "->" : ".", field_c);
        }
        break;
    }

    case IRON_LIR_SET_FIELD: {
        const char *field_c = emit_c_user_member_path(instr->field.field, ctx->arena);
        /* `ps[i].field = v` on a list that may hold columns writes the
         * field's column. */
        if (ctx->soa_object_types) {
            Iron_StrBuf col = iron_strbuf_create(128);
            if (emit_column_field_addr(&col, fn, ctx, instr->field.object, instr->field.field,
                                       ctx->current_block_id)) {
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "(*%s) = ", iron_strbuf_get(&col));
                emit_expr_to_buf(sb, instr->field.value, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ";\n");
                iron_strbuf_free(&col);
                break;
            }
            iron_strbuf_free(&col);
        }

        /* When the object is a LOAD from a mutable var-capture alloca, write
         * through the captured pointer: _e->capturename->fieldname = value.
         * Otherwise use the standard object.field or object->field emission. */
        bool wrote_via_capture = false;
        if (ctx->capture_alias_map) {
            IronLIR_ValueId obj_id = instr->field.object;
            if (obj_id != IRON_LIR_VALUE_INVALID &&
                obj_id < (IronLIR_ValueId)arrlen(fn->value_table) &&
                fn->value_table[obj_id] != NULL) {
                IronLIR_Instr *obj_instr = fn->value_table[obj_id];
                if (obj_instr->kind == IRON_LIR_LOAD) {
                    ptrdiff_t ca_idx = hmgeti(ctx->capture_alias_map, obj_instr->load.ptr);
                    if (ca_idx >= 0) {
                        int ci = ctx->capture_alias_map[ca_idx].value;
                        Iron_CaptureEntry *cap = &ctx->current_captures[ci];
                        if (cap->is_heap_handle) {
                            /* heap binding: write into the heap object */
                            const char *vt = emit_type_to_c(obj_instr->type ? obj_instr->type : cap->type, ctx);
                            emit_indent(sb, ind);
                            iron_strbuf_appendf(sb, "((%s *)(%s_e->%s).addr)->%s = ", vt,
                                                cap->is_mutable ? "*" : "", cap_c_name(cap->name, ctx),
                                                field_c);
                            emit_expr_to_buf(sb, instr->field.value, fn, ctx, ctx->current_block_id, 0);
                            iron_strbuf_appendf(sb, ";\n");
                            wrote_via_capture = true;
                        } else if (cap->is_mutable) {
                            /* Write through the capture pointer to the original struct */
                            emit_indent(sb, ind);
                            iron_strbuf_appendf(sb, "_e->%s->%s = ",
                                                cap_c_name(cap->name, ctx), field_c);
                            emit_expr_to_buf(sb, instr->field.value, fn, ctx, ctx->current_block_id, 0);
                            iron_strbuf_appendf(sb, ";\n");
                            wrote_via_capture = true;
                        }
                    }
                }
            }
        }
        if (!wrote_via_capture) {
            /* Module-global slot object (2026-07 remediation): write through
             * the pointer alias so the static's field is mutated in place. */
            if (emit_vid_global_slot(fn, instr->field.object)) {
                emit_indent(sb, ind);
                emit_val(sb, instr->field.object);
                iron_strbuf_appendf(sb, "->%s = ", field_c);
                emit_set_field_value(sb, fn, ctx, instr);
                iron_strbuf_appendf(sb, ";\n");
                break;
            }
            /* object.field = value or object->field = value for heap/rc.
             * Phase 21 Pitfall 1: heap binding is Iron_FatPtr; use
             * ((T *)_vN.addr)->field = value form. */
            emit_indent(sb, ind);
            bool obj_is_fat_ptr2 = emit_val_is_any_fat_ptr(fn, instr->field.object);
            bool obj_is_ptr2 = !obj_is_fat_ptr2 && emit_val_is_heap_ptr(fn, instr->field.object);
            /* Phase 33 OQ-02 parity (Phase 37): `*unchecked T` writes use `->`. */
            if (!obj_is_fat_ptr2 && !obj_is_ptr2 &&
                emit_val_is_unchecked_ptr_typed(fn, instr->field.object))
                obj_is_ptr2 = true;
            /* Phase 37 (4.11): checked-ptr-typed value (parameter / load). */
            if (!obj_is_fat_ptr2 && !obj_is_ptr2 &&
                emit_val_is_checked_ptr_typed(fn, instr->field.object))
                obj_is_fat_ptr2 = true;
            if (obj_is_fat_ptr2) {
                const char *obj_type2 = emit_fat_ptr_pointee_type_c(fn, instr->field.object, ctx);
                if (!obj_type2)
                    obj_type2 = emit_checked_ptr_pointee_type_c(fn, instr->field.object, ctx);
                iron_strbuf_appendf(sb, "((%s *)", obj_type2 ? obj_type2 : "void");
                emit_expr_to_buf(sb, instr->field.object, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ".addr)->%s = ", field_c);
            } else if (!obj_is_ptr2 && emit_vid_is_storage_path(fn, instr->field.object)) {
                /* The object operand is a LOAD / GET_FIELD of a binding.
                 * When that value was materialized into a temporary (always
                 * under --no-optimize, and whenever the load cannot be
                 * inlined), `_vN.field = v` wrote into the copy and the
                 * store was lost. Write through the binding's storage. */
                iron_strbuf_appendf(sb, "(*");
                /* (a write through the address: an element on the way is
                 * bounds checked, #2322) */
                ctx->place_addr_checked++;
                emit_receiver_addr(sb, fn, ctx, instr->field.object,
                                   ctx->current_block_id);
                ctx->place_addr_checked--;
                iron_strbuf_appendf(sb, ").%s = ", field_c);
            } else {
                emit_expr_to_buf(sb, instr->field.object, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, "%s%s = ", obj_is_ptr2 ? "->" : ".", field_c);
            }
            emit_set_field_value(sb, fn, ctx, instr);
            iron_strbuf_appendf(sb, ";\n");

            /* Phase 24 DROP-05 (Plan 24-03): partial-init cleanup instrumentation.
             * After each self.field assignment in an init body, register a cleanup
             * entry so that a panic mid-init unwinds already-initialized fields
             * in reverse-assignment (LIFO) order (DROP-05).
             * Condition: in_init_method AND field type is an object type with drop. */
            if (ctx->in_init_method && instr->field.field) {
                /* Recover the object's Iron_Type to find the field's type.
                 * Parameters (value IDs 1..param_count) have NULL value_table
                 * entries by design (see hir_to_lir.c:2668 "synthetic: no
                 * backing instr"). Fall back to fn->params[] for these. */
                Iron_Type *obj_ty = NULL;
                if (instr->field.object != IRON_LIR_VALUE_INVALID &&
                    instr->field.object < (IronLIR_ValueId)arrlen(fn->value_table)) {
                    if (fn->value_table[instr->field.object]) {
                        obj_ty = fn->value_table[instr->field.object]->type;
                    } else if (instr->field.object >= 1 &&
                               (int)(instr->field.object - 1) < fn->param_count) {
                        /* Parameter value — look up type from fn->params[] */
                        obj_ty = fn->params[instr->field.object - 1].type;
                    }
                    /* Unwrap pointer to get the object type */
                    if (obj_ty && obj_ty->kind == IRON_TYPE_PTR && obj_ty->ptr.pointee) {
                        obj_ty = obj_ty->ptr.pointee;
                    }
                }
                if (obj_ty && obj_ty->kind == IRON_TYPE_OBJECT && obj_ty->object.decl) {
                    struct Iron_ObjectDecl *owner_od = obj_ty->object.decl;
                    /* Find the field within the object declaration */
                    Iron_Type *field_ty = NULL;
                    for (int fi2 = 0; fi2 < owner_od->field_count; fi2++) {
                        Iron_Field *fld2 = (Iron_Field *)owner_od->fields[fi2];
                        if (fld2 && fld2->name &&
                            strcmp(fld2->name, instr->field.field) == 0) {
                            field_ty = fld2->field_type_cached;
                            break;
                        }
                    }
                    if (field_ty && field_ty->kind == IRON_TYPE_OBJECT &&
                        field_ty->object.decl &&
                        od_needs_drop(ctx, field_ty->object.decl)) {
                        const char *field_c = emit_type_to_c(field_ty, ctx);
                        /* Ensure the drop function exists before referencing it */
                        emit_ensure_drop(ctx, field_c, field_ty->object.decl);
                        int n = ctx->init_cleanup_counter++;
                        /* Emit the stack-allocated cleanup entry declaration + registration.
                         * The entry is declared with static storage so it persists across
                         * the current function invocation (required for IronInitCleanupEntry
                         * linked-list stability — entries must not be on the register-allocated
                         * portion of the frame).
                         * NOTE: Using static here means the entry is shared across calls;
                         * iron_init_cleanup_run_and_clear resets top=NULL per Pitfall 5. */
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb,
                            "{ static IronInitCleanupEntry _iron_cleanup_%d;\n", n);
                        emit_indent(sb, ind);
                        if (obj_is_fat_ptr2) {
                            const char *obj_type_c2 = emit_fat_ptr_pointee_type_c(fn, instr->field.object, ctx);
                            if (!obj_type_c2)
                                obj_type_c2 = emit_checked_ptr_pointee_type_c(fn, instr->field.object, ctx);
                            iron_strbuf_appendf(sb,
                                "  iron_init_cleanup_register(&_iron_cleanup_%d, "
                                "(void (*)(void *))%s_drop, "
                                "&((%s *)",
                                n, field_c, obj_type_c2 ? obj_type_c2 : "void");
                            emit_expr_to_buf(sb, instr->field.object, fn, ctx, ctx->current_block_id, 0);
                            iron_strbuf_appendf(sb, ".addr)->%s); }\n",
                                                emit_c_user_member_path(
                                                    instr->field.field, ctx->arena));
                        } else {
                            iron_strbuf_appendf(sb,
                                "  iron_init_cleanup_register(&_iron_cleanup_%d, "
                                "(void (*)(void *))%s_drop, &(",
                                n, field_c);
                            emit_expr_to_buf(sb, instr->field.object, fn, ctx, ctx->current_block_id, 0);
                            iron_strbuf_appendf(sb, "%s%s)); }\n",
                                obj_is_ptr2 ? "->" : ".",
                                emit_c_user_member_path(instr->field.field, ctx->arena));
                        }
                    }
                }
            }
        }
        break;
    }

    case IRON_LIR_GET_INDEX: {
        /* Phase 49: Monomorphic collection — direct items[i] access, no tag dispatch.
         * Monomorphic collections are removed from split_collection_ids by the
         * collapse pass, so they fall through to the standard array.items[i] path
         * below.  The interface type is preserved (Iron_Shape tagged union) to
         * maintain type compatibility with downstream method dispatch. */
        /* Phase 41: GET_INDEX on split collection → order-based lookup */
        if (ctx->split_collection_ids) {
            ptrdiff_t sp_idx = hmgeti(ctx->split_collection_ids, instr->index.array);
            if (sp_idx >= 0) {
                const char *sp_iface = ctx->split_collection_ids[sp_idx].value;
                /* Look up interface entry for implementor names */
                Iron_IfaceEntry *sp_entry = NULL;
                if (ctx->iface_reg) {
                    for (int ri = 0; ri < (int)shlen(ctx->iface_reg->map); ri++) {
                        const char *mangled_check = emit_mangle_name(
                            ctx->iface_reg->map[ri].value.iface_name, ctx->arena);
                        if (strcmp(mangled_check, sp_iface) == 0) {
                            sp_entry = &ctx->iface_reg->map[ri].value;
                            break;
                        }
                    }
                }
                if (sp_entry) {
                    /* Emit: switch on order[idx].tag to select from correct sub-array
                     * (a hoisted value is already declared) */
                    if (!is_hoisted) {
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "%s ", sp_iface);
                        emit_val(sb, instr->id);
                        iron_strbuf_appendf(sb, ";\n");
                    }
                    /* An `[I, unordered]` list has no positions (`xs[i]` on
                     * one is E0329) and, when every list of the interface is
                     * unordered, no order index either. The only read by
                     * index is a for loop that was not turned into
                     * per-implementor loops: its index enumerates the list
                     * one implementor after another, the order those loops
                     * visit it in. `_ui` ends as the index inside the
                     * implementor `_ut`. A value typed `[I]` promises
                     * insertion order and reads the order index. */
                    Iron_Type *sp_arr_t = emit_get_value_type(fn, instr->index.array);
                    /* Only that loop's own read: a list made as
                     * `[I, unordered]` and then bound or passed as `[I]`
                     * is indexed by the program, and once the binding is
                     * optimized away the value read still has the
                     * unordered type. Reading it this way gave another
                     * element than the same read unoptimized (#1673). */
                    bool no_order = sp_arr_t && sp_arr_t->kind == IRON_TYPE_ARRAY &&
                                    sp_arr_t->array.is_unordered &&
                                    emit_get_index_is_for_read(fn, instr);
                    if (no_order) {
                        Iron_StrBuf arr0 = iron_strbuf_create(48);
                        emit_expr_to_buf(&arr0, instr->index.array, fn, ctx, ctx->current_block_id, 0);
                        Iron_StrBuf count = iron_strbuf_create(48);
                        iron_strbuf_appendf(&count, "%s._total_count", iron_strbuf_get(&arr0));
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "{\n");
                        emit_indent(sb, ind + 1);
                        iron_strbuf_appendf(sb, "int64_t _ui = ");
                        emit_column_index(sb, fn, ctx, instr, ctx->current_block_id, iron_strbuf_get(&count));
                        iron_strbuf_appendf(sb, ";\n");
                        emit_indent(sb, ind + 1);
                        iron_strbuf_appendf(sb, "int _ut = -1;\n");
                        for (int ji = 0; ji < sp_entry->impl_count; ji++) {
                            Iron_IfaceImpl *impl2 = &sp_entry->impls[ji];
                            if (!impl2->is_alive) continue;
                            const char *lower_name = emit_c_lower_user_identifier(
                                impl2->type_name, ctx->arena);
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb,
                                "if (_ut < 0) { if (_ui < %s.%s_count) _ut = %d; else _ui -= %s.%s_count; }\n",
                                iron_strbuf_get(&arr0), lower_name, impl2->tag,
                                iron_strbuf_get(&arr0), lower_name);
                        }
                        iron_strbuf_free(&count);
                        iron_strbuf_free(&arr0);
                        ind++;
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "switch (_ut) {\n");
                    } else {
                        emit_split_note_order_use(ctx, sp_iface);
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "switch (");
                        emit_expr_to_buf(sb, instr->index.array, fn, ctx, ctx->current_block_id, 0);
                        iron_strbuf_appendf(sb, "._order[");
                        Iron_StrBuf count = iron_strbuf_create(48);
                        emit_expr_to_buf(&count, instr->index.array, fn, ctx, ctx->current_block_id, 0);
                        iron_strbuf_appendf(&count, "._order_count");
                        emit_column_index(sb, fn, ctx, instr, ctx->current_block_id, iron_strbuf_get(&count));
                        iron_strbuf_free(&count);
                        iron_strbuf_appendf(sb, "].tag) {\n");
                    }
                    for (int ji = 0; ji < sp_entry->impl_count; ji++) {
                        Iron_IfaceImpl *impl2 = &sp_entry->impls[ji];
                        if (!impl2->is_alive) continue;
                        const char *lower_name = emit_c_lower_user_identifier(
                            impl2->type_name, ctx->arena);
                        /* The element at insertion position `idx`, read from
                         * its type's storage: whole objects, reduced (_Stor)
                         * objects, or per-field (SoA) arrays. */
                        Iron_StrBuf arr_sb = iron_strbuf_create(64);
                        emit_expr_to_buf(&arr_sb, instr->index.array, fn, ctx, ctx->current_block_id, 0);
                        Iron_StrBuf idx_sb = iron_strbuf_create(64);
                        emit_expr_to_buf(&idx_sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                        const char *arr_s = iron_strbuf_get(&arr_sb);
                        /* the element's index inside its implementor's storage */
                        Iron_StrBuf sub_sb = iron_strbuf_create(64);
                        if (no_order)
                            iron_strbuf_appendf(&sub_sb, "_ui");
                        else
                            iron_strbuf_appendf(&sub_sb, "%s._order[%s].idx", arr_s,
                                                iron_strbuf_get(&idx_sb));
                        const char *sub_s = iron_strbuf_get(&sub_sb);
                        char soa_key[768];
                        snprintf(soa_key, sizeof(soa_key), "%s:%s", sp_iface, impl2->type_name);
                        bool el_soa = ctx->soa_types && shgeti(ctx->soa_types, soa_key) >= 0;
                        bool el_reduced = emit_split_impl_is_reduced(
                            ctx, sp_iface, impl2->type_name);
                        emit_indent(sb, ind + 1);
                        iron_strbuf_appendf(sb, "case %d: {\n", impl2->tag);
                        if (emit_split_round_slot(ctx, instr, sp_iface, sp_entry)) {
                            /* (No copy of this round yet: emit_split_read_copy.)
                             * An implementor that lies in the interface
                             * value is the variable's own bytes, which the
                             * hold of the round is told of by their size
                             * (#2327). One kept by column or with fields
                             * left out has no address a method changes it
                             * at, and is not lent by position. */
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "_fcp%u = NULL; _fcn%u = ", (unsigned)instr->id,
                                                (unsigned)instr->id);
                            if (!el_soa && !el_reduced &&
                                !iface_variant_is_indirect(ctx, sp_iface, impl2->type_name))
                                iron_strbuf_appendf(sb, "sizeof(%s);\n",
                                                    emit_mangle_name(impl2->type_name, ctx->arena));
                            else
                                iron_strbuf_appendf(sb, "0;\n");
                        }
                        if (emit_split_round_in_place(ctx, instr, sp_iface, sp_entry)) {
                            /* Whether this round starts under a method
                             * that is running on its element, and where
                             * the element lies (#2473). */
                            emit_indent(sb, ind + 2);
                            if (emit_split_reads_in_place(ctx, instr, sp_iface, impl2))
                                iron_strbuf_appendf(sb,
                                    "_fr%u = iron_recv_row_is_pinned(&%s.%s_items[%s]); "
                                    "if (_fr%u) _fd%u = ((%s){ .tag = IRON_IFACE_REF | %d, "
                                    ".data._iron_source = &%s.%s_items[%s] });\n",
                                    (unsigned)instr->id, arr_s, lower_name, sub_s,
                                    (unsigned)instr->id, (unsigned)instr->id, sp_iface, impl2->tag,
                                    arr_s, lower_name, sub_s);
                            else
                                iron_strbuf_appendf(sb, "_fr%u = false;\n", (unsigned)instr->id);
                        }
                        if (el_soa && impl2->decl) {
                            const char *im2 = emit_mangle_name(impl2->type_name, ctx->arena);
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "%s _el = {0};\n", im2);
                            Iron_ObjectDecl *od = impl2->decl;
                            for (int fi = 0; fi < od->field_count; fi++) {
                                Iron_Field *f = (Iron_Field *)od->fields[fi];
                                bool used = iron_layout_is_field_used(&ctx->layout,
                                    impl2->type_name, f->name);
                                if (!used) continue;
                                const char *nw = iron_vr_get_narrowed_type(&ctx->value_range,
                                    impl2->type_name, f->name);
                                const char *orig_type = "int64_t";
                                if (nw && f->type_ann) {
                                    Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)f->type_ann;
                                    if (!ta->is_func && !ta->is_nullable && !ta->is_array)
                                        orig_type = emit_annotation_to_c(ta->name, ctx);
                                }
                                emit_indent(sb, ind + 2);
                                iron_strbuf_appendf(sb, "_el.%s = %s%s%s%s.%s_%s[%s];\n",
                                    emit_c_user_identifier(f->name, ctx->arena),
                                    nw ? "(" : "", nw ? orig_type : "", nw ? ")" : "",
                                    arr_s, lower_name,
                                    emit_c_user_identifier(f->name, ctx->arena), sub_s);
                            }
                            emit_indent(sb, ind + 2);
                            emit_val(sb, instr->id);
                            iron_strbuf_appendf(sb, " = %s_from_%s(_el);\n", sp_iface,
                                emit_c_user_identifier(impl2->type_name, ctx->arena));
                        } else if (emit_split_read_copies(ctx, instr, sp_iface, impl2)) {
                            Iron_StrBuf el_sb = iron_strbuf_create(96);
                            iron_strbuf_appendf(&el_sb, "%s.%s_items[%s]", arr_s, lower_name, sub_s);
                            emit_indent(sb, ind + 2);
                            emit_split_read_copy(sb, ctx, instr, sp_iface, impl2, iron_strbuf_get(&el_sb));
                            iron_strbuf_free(&el_sb);
                        } else {
                            emit_indent(sb, ind + 2);
                            emit_val(sb, instr->id);
                            if (el_reduced) {
                                iron_strbuf_appendf(sb, " = %s_from_%s_Stor(%s.%s_items[%s]);\n",
                                    sp_iface, emit_c_user_identifier(
                                        impl2->type_name, ctx->arena),
                                    arr_s, lower_name, sub_s);
                            } else {
                                iron_strbuf_appendf(sb, " = ");
                                emit_split_elem_read_open(sb, ctx, sp_iface, impl2);
                                iron_strbuf_appendf(sb, "%s.%s_items[%s]",
                                    arr_s, lower_name, sub_s);
                                emit_split_elem_read_close(sb, ctx, sp_iface, impl2);
                                iron_strbuf_appendf(sb, ";\n");
                            }
                        }
                        emit_indent(sb, ind + 1);
                        iron_strbuf_appendf(sb, "} break;\n");
                        iron_strbuf_free(&arr_sb);
                        iron_strbuf_free(&idx_sb);
                        iron_strbuf_free(&sub_sb);
                    }
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "}\n");
                    if (no_order) {
                        ind--;
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "}\n");
                    }
                    break;
                }
            }
        }
        /* ARR-02: Check if the source array is stack-represented */
        IronLIR_ValueId sa_origin = get_stack_array_origin(ctx, instr->index.array);
        if (sa_origin != IRON_LIR_VALUE_INVALID) {
            /* LIST-01: stack array — the runtime length is the companion
             * <arr>_len variable (see the .count special case). A dynamic
             * index (xs[i]) was previously raw C indexing — an unchecked
             * stack read. iron_bounds_idx panics on OOB and returns the
             * index; clang folds it away for constant in-bounds indices.
             * bounds_elide: run_bounds_check_elimination proved a dominating
             * equivalent check with no barrier between → raw indexing. */
            emit_indent(sb, ind);
            if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, " = ");
            emit_expr_to_buf(sb, instr->index.array, fn, ctx, ctx->current_block_id, 0);
            if (instr->index.bounds_unchecked) {
                /* UNCHK-IDX: raw in normal builds, guarded in debug. */
                iron_strbuf_appendf(sb, "[IRON_UNCHECKED_IDX(");
                emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ", ");
                emit_val(sb, instr->index.array);
                iron_strbuf_appendf(sb, "_len, IRON_SITE)];\n");
            } else if (instr->index.bounds_elide) {
                iron_strbuf_appendf(sb, "[");
                emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, "];\n");
            } else {
                iron_strbuf_appendf(sb, "[iron_bounds_idx(");
                emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ", ");
                emit_val(sb, instr->index.array);
                iron_strbuf_appendf(sb, "_len, IRON_SITE)];\n");
            }
        } else {
            /* Check if the array has an array type — if so, inline .items[idx]
             * instead of calling _get() which is just return self->items[index] */
            Iron_Type *arr_t = emit_get_value_type(fn, instr->index.array);
            /* Phase 23 VEC-01: bounded vector index — emit inline bounds check against
             * bv.len (initialized region, NOT N capacity) per CONTEXT Area 3, then
             * read bv.data[i] directly.  Pitfall: check against len, not array size. */
            bool use_bvec = (arr_t && arr_t->kind == IRON_TYPE_ARRAY &&
                             arr_t->array.is_bounded);
            bool use_direct = (arr_t && arr_t->kind == IRON_TYPE_ARRAY && !use_bvec &&
                               !emit_list_has_columns(ctx, arr_t));
            if (arr_t && arr_t->kind == IRON_TYPE_VIEW) {
                emit_indent(sb, ind);
                if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = ");
                emit_view_elem(sb, fn, ctx, instr, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ";\n");
            } else if (use_bvec) {
                /* Inline bounds-check: if (i >= (int64_t)bv.len) iron_panic_bvec_oob(...)
                 * (omitted when the elision pass proved it redundant, or when
                 * the author declared the site unchecked — UNCHK-IDX routes
                 * the latter through IRON_UNCHECKED_IDX below instead). */
                if (!instr->index.bounds_elide && !instr->index.bounds_unchecked) {
                /* Unsigned compare: a negative index is out of range too
                 * (#674), and it is the form clang proves in counted loops. */
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "if ((uint64_t)(");
                emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ") >= (uint64_t)");
                emit_expr_to_buf(sb, instr->index.array, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb,
                    ".len) iron_panic_bvec_oob(IRON_SITE, ");
                emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ", (int64_t)");
                emit_expr_to_buf(sb, instr->index.array, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ".len);\n");
                }
                /* result = bv.data[i] */
                emit_indent(sb, ind);
                if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = ");
                emit_expr_to_buf(sb, instr->index.array, fn, ctx, ctx->current_block_id, 0);
                if (instr->index.bounds_unchecked) {
                    iron_strbuf_appendf(sb, ".data[IRON_UNCHECKED_IDX(");
                    emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ", (int64_t)");
                    emit_expr_to_buf(sb, instr->index.array, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ".len, IRON_SITE)];\n");
                } else {
                    iron_strbuf_appendf(sb, ".data[");
                    emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, "];\n");
                }
            } else if (use_direct) {
                /* LIST-01 inline bounds check before the direct read; unsigned
                 * compare catches negative indices too. Mirrors the bvec check
                 * shape above (index/array exprs re-emitted; LIR operands are
                 * value ids so re-emission cannot duplicate side effects).
                 * Omitted when the elision pass proved it redundant, or routed
                 * through IRON_UNCHECKED_IDX for author-declared unchecked
                 * sites (UNCHK-IDX). */
                if (!instr->index.bounds_elide && !instr->index.bounds_unchecked) {
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "if ((uint64_t)");
                emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, " >= (uint64_t)");
                emit_expr_to_buf(sb, instr->index.array, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ".count) iron_panic_index_oob(IRON_SITE, ");
                emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ", ");
                emit_expr_to_buf(sb, instr->index.array, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ".count);\n");
                }
                /* Direct field access: result = array.items[index]; */
                emit_indent(sb, ind);
                if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = ");
                emit_expr_to_buf(sb, instr->index.array, fn, ctx, ctx->current_block_id, 0);
                if (instr->index.bounds_unchecked) {
                    iron_strbuf_appendf(sb, ".items[IRON_UNCHECKED_IDX(");
                    emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ", (int64_t)");
                    emit_expr_to_buf(sb, instr->index.array, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ".count, IRON_SITE)];\n");
                } else {
                    iron_strbuf_appendf(sb, ".items[");
                    emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, "];\n");
                }
            } else if (emit_list_has_columns(ctx, arr_t)) {
                /* A list that may hold columns: gather the element inline. */
                emit_indent(sb, ind);
                if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = %s_read(", emit_type_to_c(arr_t, ctx));
                emit_expr_to_buf(sb, instr->index.array, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ", ");
                emit_column_index(sb, fn, ctx, instr, ctx->current_block_id, NULL);
                iron_strbuf_appendf(sb, ");\n");
            } else {
                /* Fallback: result = Iron_List_<suffix>_get(&array, index) */
                const char *list_type = "Iron_List_int64_t"; /* default fallback */
                if (arr_t) list_type = emit_type_to_c(arr_t, ctx);
                emit_indent(sb, ind);
                if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = %s_get(&", list_type);
                emit_expr_to_buf(sb, instr->index.array, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ", ");
                emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ");\n");
            }
        }
        break;
    }

    case IRON_LIR_SET_INDEX: {
        /* ARR-02: Check if the target array is stack-represented */
        IronLIR_ValueId sa_origin = get_stack_array_origin(ctx, instr->index.array);
        if (sa_origin != IRON_LIR_VALUE_INVALID) {
            /* LIST-01: mirror the GET stack-array bounds check — an OOB store
             * through a dynamic index is a stack smash without it. Bound is
             * the companion <arr>_len variable. bounds_elide → raw store (a
             * dominating equivalent check already proved the index in). */
            emit_indent(sb, ind);
            emit_expr_to_buf(sb, instr->index.array, fn, ctx, ctx->current_block_id, 0);
            if (instr->index.bounds_unchecked) {
                /* UNCHK-IDX: raw in normal builds, guarded in debug. */
                iron_strbuf_appendf(sb, "[IRON_UNCHECKED_IDX(");
                emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ", ");
                emit_val(sb, instr->index.array);
                iron_strbuf_appendf(sb, "_len, IRON_SITE)] = ");
            } else if (instr->index.bounds_elide) {
                iron_strbuf_appendf(sb, "[");
                emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, "] = ");
            } else {
                iron_strbuf_appendf(sb, "[iron_bounds_idx(");
                emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ", ");
                emit_val(sb, instr->index.array);
                iron_strbuf_appendf(sb, "_len, IRON_SITE)] = ");
            }
            emit_expr_to_buf(sb, instr->index.value, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ";\n");
        } else {
            /* Check if the array has an array type — if so, inline .items[idx]
             * instead of calling _set() which is just self->items[index] = item */
            Iron_Type *arr_t = emit_get_value_type(fn, instr->index.array);
            /* An interface list is a split collection: its set helper moves
             * the element between the per-type arrays when needed. */
            if (arr_t && arr_t->kind == IRON_TYPE_ARRAY && !arr_t->array.is_bounded &&
                arr_t->array.elem && arr_t->array.elem->kind == IRON_TYPE_INTERFACE &&
                arr_t->array.elem->interface.decl) {
                const char *im = emit_mangle_name(arr_t->array.elem->interface.decl->name,
                                                  ctx->arena);
                Iron_Type *vt = emit_get_value_type(fn, instr->index.value);
                bool wrap = vt && vt->kind == IRON_TYPE_OBJECT && vt->object.decl &&
                            vt->object.decl->name;
                emit_split_note_order_use(ctx, im);
                emit_debug_split_check(sb, fn, ctx, ind, "index", instr->index.array,
                                       instr->index.index);
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "Iron_SplitList_%s_set(", im);
                emit_receiver_addr(sb, fn, ctx, instr->index.array, ctx->current_block_id);
                iron_strbuf_appendf(sb, ", ");
                emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ", ");
                if (wrap) iron_strbuf_appendf(sb, "%s_from_%s(", im,
                    emit_c_user_identifier(vt->object.decl->name, ctx->arena));
                if (wrap) emit_iface_wrap_operand(sb, instr->index.value, fn, ctx, ctx->current_block_id, 0);
                else emit_expr_to_buf(sb, instr->index.value, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, "%s);\n", wrap ? ")" : "");
                if (g_emit_line_directives) {
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "iron_list_call_line = 0;\n");
                }
                break;
            }
            /* Phase 23 VEC-01 / 2026-07 UNCHK-IDX + task #24: bounded-vector
             * element write — checked AND unchecked. The Iron_BVec struct
             * stores elements inline (.data/.len; no .items/.count), so the
             * dynamic-List direct arm below would reference members the
             * struct does not have (the pre-existing checked `bv[i] = x`
             * clang error). Checked writes guard against .len — the
             * initialized region, the same bound the checked GET uses — via
             * iron_panic_bvec_oob; unchecked writes route through
             * IRON_UNCHECKED_IDX (raw in normal builds, guard kept under
             * --debug-build). */
            bool use_bvec = (arr_t && arr_t->kind == IRON_TYPE_ARRAY &&
                             arr_t->array.is_bounded);
            bool use_direct = (arr_t && arr_t->kind == IRON_TYPE_ARRAY &&
                               !use_bvec && !emit_list_has_columns(ctx, arr_t));
            if (arr_t && arr_t->kind == IRON_TYPE_VIEW) {
                emit_indent(sb, ind);
                emit_view_elem(sb, fn, ctx, instr, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, " = ");
                /* (an implementor assigned to an element of a view of
                 * interface values is wrapped into the interface's union,
                 * as for a fixed array, #2284) */
                emit_inline_elem_value(sb, arr_t->view.elem, instr->index.value, fn, ctx,
                                       ctx->current_block_id);
                iron_strbuf_appendf(sb, ";\n");
            } else if (use_bvec) {
                /* A bounded vector is a value struct with inline storage, so
                 * the write has to land in the vector's own storage: the slot
                 * it was loaded from, the field of an object in a slot or
                 * behind a pointer, an element of a list (`g.cells[i] = x`,
                 * `grids[k][i] = x`). A loaded copy would swallow the write.
                 * Checked writes guard against .len (the initialized region,
                 * the bound the checked GET uses) via iron_panic_bvec_oob;
                 * unchecked ones go through IRON_UNCHECKED_IDX. */
                const char *bv_c = emit_type_to_c(arr_t, ctx);
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "{\n");
                emit_indent(sb, ind + 1);
                iron_strbuf_appendf(sb, "%s *_bv = ", bv_c);
                if (emit_vid_is_storage_path(fn, instr->index.array)) {
                    emit_receiver_addr(sb, fn, ctx, instr->index.array, ctx->current_block_id);
                } else {
                    /* Not addressable storage (a call result, a parameter
                     * copy): write into the value itself, through the real
                     * definition when value_table aliases a promoted slot's
                     * LOAD to the value it stored (`var c = bv; c[0] = x`). */
                    IronLIR_ValueId recv = instr->index.array;
                    IronLIR_Instr *recv_def = emit_def_instr(fn, recv);
                    if (recv_def && recv_def->kind == IRON_LIR_LOAD) recv = recv_def->load.ptr;
                    iron_strbuf_appendf(sb, "&");
                    emit_expr_to_buf(sb, recv, fn, ctx, ctx->current_block_id, 0);
                }
                iron_strbuf_appendf(sb, ";\n");
                if (!instr->index.bounds_elide && !instr->index.bounds_unchecked) {
                    emit_indent(sb, ind + 1);
                    iron_strbuf_appendf(sb, "if ((uint64_t)(");
                    emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ") >= (uint64_t)_bv->len) iron_panic_bvec_oob(IRON_SITE, ");
                    emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ", (int64_t)_bv->len);\n");
                }
                emit_indent(sb, ind + 1);
                if (instr->index.bounds_unchecked) {
                    iron_strbuf_appendf(sb, "_bv->data[IRON_UNCHECKED_IDX(");
                    emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ", (int64_t)_bv->len, IRON_SITE)] = ");
                } else {
                    iron_strbuf_appendf(sb, "_bv->data[");
                    emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, "] = ");
                }
                emit_inline_elem_value(sb, arr_t->array.elem, instr->index.value, fn, ctx,
                                       ctx->current_block_id);
                iron_strbuf_appendf(sb, ";\n");
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "}\n");
            } else if (use_direct) {
                /* LIST-01: mirror the GET direct-path bounds check — the
                 * inlined .items[i] = v write skips _set()'s guard, so an OOB
                 * store would be an arbitrary-write primitive without this.
                 * Omitted when the elision pass proved it redundant, or routed
                 * through IRON_UNCHECKED_IDX for author-declared unchecked
                 * sites (UNCHK-IDX). */
                if (!instr->index.bounds_elide && !instr->index.bounds_unchecked) {
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "if ((uint64_t)");
                emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, " >= (uint64_t)");
                emit_expr_to_buf(sb, instr->index.array, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ".count) iron_panic_index_oob(IRON_SITE, ");
                emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ", ");
                emit_expr_to_buf(sb, instr->index.array, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ".count);\n");
                }
                /* Direct field access: array.items[index] = value; */
                emit_indent(sb, ind);
                emit_expr_to_buf(sb, instr->index.array, fn, ctx, ctx->current_block_id, 0);
                if (instr->index.bounds_unchecked) {
                    iron_strbuf_appendf(sb, ".items[IRON_UNCHECKED_IDX(");
                    emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ", (int64_t)");
                    emit_expr_to_buf(sb, instr->index.array, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ".count, IRON_SITE)] = ");
                } else {
                    iron_strbuf_appendf(sb, ".items[");
                    emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, "] = ");
                }
                emit_expr_to_buf(sb, instr->index.value, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ";\n");
            } else if (emit_list_has_columns(ctx, arr_t)) {
                /* A list that may hold columns: scatter the element inline. */
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "%s_write(&", emit_type_to_c(arr_t, ctx));
                emit_expr_to_buf(sb, instr->index.array, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ", ");
                emit_column_index(sb, fn, ctx, instr, ctx->current_block_id, NULL);
                iron_strbuf_appendf(sb, ", ");
                emit_expr_to_buf(sb, instr->index.value, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ");\n");
            } else {
                /* Fallback: Iron_List_<suffix>_set(&array, index, value) */
                const char *list_type = "Iron_List_int64_t"; /* default fallback */
                if (arr_t) list_type = emit_type_to_c(arr_t, ctx);
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "%s_set(&", list_type);
                emit_expr_to_buf(sb, instr->index.array, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ", ");
                emit_expr_to_buf(sb, instr->index.index, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ", ");
                emit_expr_to_buf(sb, instr->index.value, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ");\n");
            }
        }
        break;
    }

    /* ── Call ───────────────────────────────────────────────────────────── */

    case IRON_LIR_CALL: {
        /* The cells made to convert object arguments for this call. */
        size_t call_text_at = sb->len;
        EmitLentCell *lent_cells = NULL;
        /* Phase 49: Fusion chain dispatch — skip interior nodes, emit fused loop at terminal */
        if (ctx->fusion_chain_member) {
            ptrdiff_t fc_idx = hmgeti(ctx->fusion_chain_member, instr->id);
            if (fc_idx >= 0) {
                int chain_idx = ctx->fusion_chain_member[fc_idx].value;
                ptrdiff_t fp_idx = hmgeti(ctx->fusion_chain_position, instr->id);
                int pos = (fp_idx >= 0) ? ctx->fusion_chain_position[fp_idx].value : 0;
                FusionChain *chain = &ctx->fusion_chains[chain_idx];
                if (pos < chain->node_count - 1) {
                    return;  /* Interior node — skip emission entirely (fused at terminal) */
                }
                /* Terminal node — emit fused loop */
                emit_fused_chain(ctx, sb, fn, chain, instr, ctx->indent);
                /* Release the lambda temporaries the loop borrowed. */
                for (int pd = 0; pd < (int)arrlen(chain->post_drops); pd++) {
                    IronLIR_Instr *dr = chain->post_drops[pd];
                    hmdel(ctx->fusion_dead, (const void *)dr);
                    emit_instr(sb, dr, fn, ctx);
                    hmput(ctx->fusion_dead, (const void *)dr, true);
                }
                break;  /* skip normal CALL emission */
            }
        }

        /* Lifecycle glue (`$drop` / `$copy`, produced by hir_to_lir): run
         * the synthesized destructor / copy fixup of the object stored at
         * the argument's storage path. */
        {
            IronLIR_ValueId gfp = instr->call.func_ptr;
            const char *gname = (!instr->call.func_decl &&
                                 gfp != IRON_LIR_VALUE_INVALID &&
                                 gfp < (IronLIR_ValueId)arrlen(fn->value_table) &&
                                 fn->value_table[gfp] &&
                                 fn->value_table[gfp]->kind == IRON_LIR_FUNC_REF)
                                ? fn->value_table[gfp]->func_ref.func_name : NULL;
            if (gname && (strcmp(gname, "$iter_pin") == 0 || strcmp(gname, "$iter_unpin") == 0 ||
                          strcmp(gname, "$hold_pin") == 0 || strcmp(gname, "$hold_unpin") == 0) &&
                instr->call.arg_count == 1) {
                /* A for loop's pin on the list it iterates (#734), and the
                 * pin of a list lent to an operation while its later
                 * operands run (#1522, $hold_pin). A list kept as a stack
                 * array has no buffer that could move. */
                IronLIR_ValueId lv = instr->call.args[0];
                Iron_Type *lt = emit_get_value_type(fn, lv);
                if (get_stack_array_origin(ctx, lv) == IRON_LIR_VALUE_INVALID) {
                    emit_indent(sb, ind);
                    /* The list an interface value lent by value was read
                     * out of may grow under its pin (#2310). */
                    bool grows = gname[1] == 'h' && instr->call.pin_grows;
                    iron_strbuf_appendf(sb, "%s((const void *)(",
                                        gname[6] == 'p' ? (grows ? "iron_list_grow_pin" : "iron_list_iter_pin")
                                                        : (grows ? "iron_list_grow_unpin" : "iron_list_iter_unpin"));
                    emit_expr_to_buf(sb, lv, fn, ctx, ctx->current_block_id, 0);
                    /* A split list has one buffer per implementor: the
                     * pin is on the registry of them (#1562). */
                    iron_strbuf_appendf(sb, ").%s);\n", emit_type_is_split_list(lt) ? "_tracked" : "items");
                }
                break;
            }
            if (gname && (strcmp(gname, "$lent_pin") == 0 || strcmp(gname, "$lent_unpin") == 0 ||
                          strcmp(gname, "$lent_pin_round") == 0 ||
                          strcmp(gname, "$lent_unpin_round") == 0) &&
                (instr->call.arg_count == 1 || iron_lir_hold_yields(fn, instr))) {
                /* What a value lent to an operation owns is kept for it
                 * (#2027): the slot holds the bytes the operation was
                 * given, and every part is retained or pinned, and let
                 * go, from them (emit_lent_value). */
                IronLIR_ValueId ka = instr->call.args[0];
                IronLIR_Instr *kin = (ka != IRON_LIR_VALUE_INVALID &&
                                      ka < (IronLIR_ValueId)arrlen(fn->value_table))
                                     ? fn->value_table[ka] : NULL;
                Iron_Type *kt = (kin && kin->kind == IRON_LIR_ALLOCA) ? kin->alloca.alloc_type : NULL;
                if (!kt) {
                    /* A keep that silently does nothing is a read of
                     * freed memory: the build fails here. */
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "#error \"lent value without the slot of its bytes\"\n");
                    break;
                }
                const char *ktc = emit_type_to_c(kt, ctx);
                /* A keep that yields the value the operation is given
                 * (#2088, emit_settle_lent_holds left it so): an interface
                 * value in the slot that lies behind a pointer is pointed
                 * at a copy of its cell, and the operation reads the slot. */
                bool take = emit_hold_takes(fn, ka);
                Iron_StrBuf walk = iron_strbuf_create(256);
                /* For the round of a `for` loop (keep_for_round) a map or
                 * a set is pinned by its storage alone. */
                ctx->lent_storage = strstr(gname, "_round") != NULL;
                emit_lent_value(ctx, &walk, kt, "(*_lent)", gname[6] == 'p', take);
                ctx->lent_storage = false;
                if (walk.len > 0) {
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "{ %s *_lent = (%s *)", ktc, ktc);
                    emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                    iron_strbuf_appendf(sb, ";\n%s", iron_strbuf_get(&walk));
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "}\n");
                }
                iron_strbuf_free(&walk);
                if (iron_lir_hold_yields(fn, instr)) {
                    emit_indent(sb, ind);
                    if (!(ctx->phi_hoisted && hmgeti(ctx->phi_hoisted, instr->id) >= 0))
                        iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
                    iron_strbuf_appendf(sb, "%s = (*(const %s *)", emit_vname(instr->id), ktc);
                    emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                    iron_strbuf_appendf(sb, ");\n");
                }
                break;
            }
            if (gname && ((strcmp(gname, "$loop_pin") == 0 &&
                           (instr->call.arg_count == 1 || instr->call.arg_count == 2)) ||
                          ((strcmp(gname, "$loop_unpin_at") == 0 ||
                            strcmp(gname, "$loop_unpin_rest") == 0) && instr->call.arg_count == 2))) {
                /* The pins of the copy a loop over an array of fixed size
                 * or a bounded vector owns (#2136, hir_to_lir.c,
                 * loop_copy_kind): what every element in the slot owns is
                 * retained or pinned when the loop starts, as the keep of a
                 * round does for one element (emit_lent_value). The end of
                 * a round lets go what the element at its index owns, and
                 * every way out of the loop what the elements from the
                 * given count on own. */
                bool start = gname[6] == 'p';
                bool rest = !start && gname[12] == 'r';
                IronLIR_ValueId ka = instr->call.args[0];
                IronLIR_Instr *kin = (ka != IRON_LIR_VALUE_INVALID &&
                                      ka < (IronLIR_ValueId)arrlen(fn->value_table))
                                     ? fn->value_table[ka] : NULL;
                Iron_Type *kt = (kin && kin->kind == IRON_LIR_ALLOCA) ? kin->alloca.alloc_type : NULL;
                if (!kt || kt->kind != IRON_TYPE_ARRAY || !kt->array.elem ||
                    (kt->array.size < 0 && !kt->array.is_bounded)) {
                    /* A keep that silently does nothing is a read of
                     * freed memory: the build fails here. */
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "#error \"pins of a loop without the slot of its array\"\n");
                    break;
                }
                const char *ktc = emit_type_to_c(kt, ctx);
                Iron_StrBuf walk = iron_strbuf_create(256);
                /* A map or a set is pinned by its storage alone, as for the
                 * round of a loop over a list. */
                ctx->lent_storage = true;
                if (start)
                    emit_lent_value(ctx, &walk, kt, "(*_lent)", true, false);
                else
                    emit_lent_value(ctx, &walk, kt->array.elem, "(*_lent).data[_at]", false, false);
                ctx->lent_storage = false;
                if (walk.len > 0) {
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "{ %s *_lent = (%s *)", ktc, ktc);
                    emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                    iron_strbuf_appendf(sb, ";\n");
                    if (start) {
                        iron_strbuf_appendf(sb, "%s", iron_strbuf_get(&walk));
                    } else {
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "  int64_t _at = (int64_t)(");
                        emit_expr_to_buf(sb, instr->call.args[1], fn, ctx, ctx->current_block_id, 0);
                        iron_strbuf_appendf(sb, ");\n");
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, rest ? "  for (; _at >= 0 && _at < (int64_t)(*_lent).len; _at++) {\n%s"
                                                     : "  if (_at >= 0 && _at < (int64_t)(*_lent).len) {\n%s",
                                            iron_strbuf_get(&walk));
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "  }\n");
                    }
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "}\n");
                }
                iron_strbuf_free(&walk);
                /* The places of the parts the loop holds (LOOP_COPY_HOLDS):
                 * an interface value, or an enum whose copy makes another
                 * value, in the bytes of an element is held where the
                 * array keeps it, by the address of the same part in the
                 * slot (emit_parts_holds, as for the round of a loop over
                 * a list, #2326). The holds of an element end after its
                 * pins: what was parked for them is released when nothing
                 * of it is pinned. */
                bool holds = start ? instr->call.arg_count == 2 : instr->call.loop_holds;
                if (holds) {
                    Iron_StrBuf hw = iron_strbuf_create(256);
                    emit_parts_holds(ctx, &hw, kt->array.elem, "(*_rat).data[_at]", "(*_rkey).data[_at]",
                                     start, NULL);
                    if (hw.len == 0) {
                        /* No part of an element releases anything (an
                         * interface whose implementors own nothing). */
                        iron_strbuf_free(&hw);
                        break;
                    }
                    if (start && !emit_vid_is_storage_path(fn, instr->call.args[1])) {
                        /* The array is read from no storage this function
                         * can name (hir_to_lir.c asks the same question,
                         * value_reads_storage): a hold on a copy would
                         * keep nothing. The loop has its pins: a release
                         * that frees what an element owns stops there. The
                         * ends find no hold and release nothing. */
                        iron_strbuf_free(&hw);
                        break;
                    }
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "{ %s *_rkey = (%s *)", ktc, ktc);
                    emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                    iron_strbuf_appendf(sb, ";\n");
                    emit_indent(sb, ind);
                    if (start) {
                        iron_strbuf_appendf(sb, "  %s *_rat = (%s *)", ktc, ktc);
                        emit_receiver_addr(sb, fn, ctx, instr->call.args[1], ctx->current_block_id);
                        iron_strbuf_appendf(sb, ";\n");
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "  for (int64_t _at = 0; _at < (int64_t)(*_rkey).len; _at++) {\n%s",
                                            iron_strbuf_get(&hw));
                    } else {
                        iron_strbuf_appendf(sb, "  int64_t _at = (int64_t)(");
                        emit_expr_to_buf(sb, instr->call.args[1], fn, ctx, ctx->current_block_id, 0);
                        iron_strbuf_appendf(sb, ");\n");
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, rest ? "  for (; _at >= 0 && _at < (int64_t)(*_rkey).len; _at++) {\n%s"
                                                     : "  if (_at >= 0 && _at < (int64_t)(*_rkey).len) {\n%s",
                                            iron_strbuf_get(&hw));
                    }
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "  }\n");
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "}\n");
                    iron_strbuf_free(&hw);
                }
                break;
            }
            if (gname && ((strcmp(gname, "$parts_hold") == 0 && instr->call.arg_count == 3) ||
                          (strcmp(gname, "$parts_unhold") == 0 && instr->call.arg_count == 1))) {
                /* The places a round of a `for` loop holds (#2326,
                 * emit_parts_holds): the slot of the round, and for the
                 * start the list and the index the element was read at. */
                bool hold = gname[7] == 'h';
                IronLIR_ValueId ka = instr->call.args[0];
                IronLIR_Instr *kin = (ka != IRON_LIR_VALUE_INVALID &&
                                      ka < (IronLIR_ValueId)arrlen(fn->value_table))
                                     ? fn->value_table[ka] : NULL;
                Iron_Type *kt = (kin && kin->kind == IRON_LIR_ALLOCA) ? kin->alloca.alloc_type : NULL;
                Iron_Type *lt = hold ? emit_get_value_type(fn, instr->call.args[1]) : NULL;
                /* The round of a loop over a view holds the same parts
                 * where the view has the element (#2759): nothing pins
                 * those bytes, so each hold waits only for the value the
                 * round read (iron_match_hold_round_view). */
                bool over_view = hold && lt && lt->kind == IRON_TYPE_VIEW;
                if (!kt || (hold && !over_view &&
                            (!lt || lt->kind != IRON_TYPE_ARRAY || lt->array.size >= 0 ||
                             lt->array.is_bounded || emit_type_is_split_list(lt)))) {
                    /* A hold that silently does nothing is a read of
                     * freed memory: the build fails here. */
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "#error \"round hold without its slot or its list\"\n");
                    break;
                }
                const char *ktc = emit_type_to_c(kt, ctx);
                /* A list of objects that may be kept in columns: each
                 * member of the element is held where its column has
                 * it. */
                const char *columns = hold && !over_view && emit_list_has_columns(ctx, lt) &&
                                      kt->kind == IRON_TYPE_OBJECT && kt->object.decl
                                      ? emit_mangle_name(kt->object.decl->name, ctx->arena) : NULL;
                Iron_StrBuf walk = iron_strbuf_create(256);
                ctx->parts_hold_view = over_view;
                emit_parts_holds(ctx, &walk, kt, "(*_rat)", "(*_rkey)", hold, columns);
                ctx->parts_hold_view = false;
                if (walk.len > 0) {
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "{ %s *_rkey = (%s *)", ktc, ktc);
                    emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                    iron_strbuf_appendf(sb, ";\n");
                    if (hold) {
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "  %s _rlist = ", emit_type_to_c(lt, ctx));
                        emit_expr_to_buf(sb, instr->call.args[1], fn, ctx, ctx->current_block_id, 0);
                        iron_strbuf_appendf(sb, "; int64_t _rindex = ");
                        emit_expr_to_buf(sb, instr->call.args[2], fn, ctx, ctx->current_block_id, 0);
                        iron_strbuf_appendf(sb, ";\n");
                        emit_indent(sb, ind);
                        if (columns)
                            iron_strbuf_appendf(sb, "  (void)_rlist; (void)_rindex;\n");
                        else
                            iron_strbuf_appendf(sb, "  %s *_rat = &_rlist.%s[_rindex];\n", ktc,
                                                over_view ? "ptr" : "items");
                    }
                    iron_strbuf_appendf(sb, "%s", iron_strbuf_get(&walk));
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "}\n");
                }
                iron_strbuf_free(&walk);
                break;
            }
            if (gname && strcmp(gname, "$lent_guard") == 0 && instr->call.arg_count == 2) {
                /* The bytes a lent value was read from are guarded for the
                 * operation (#2390): a part of it that nothing keeps (an
                 * object with a `drop` block, a `nocopy` object, a lock, a
                 * channel) is not released there, or moved out, while the
                 * operation reads the value. Any byte of the value counts:
                 * the part may be all of it, and nothing parks a value
                 * that is replaced as a whole. The second operand is the
                 * slot whose address names the guard. */
                Iron_Type *gt = emit_get_value_type(fn, instr->call.args[0]);
                IronLIR_Instr *gk = emit_def_instr(fn, instr->call.args[1]);
                if (!gt || !gk || gk->kind != IRON_LIR_ALLOCA) {
                    /* A guard that silently does nothing is a read of a
                     * dropped value: the build fails here. */
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "#error \"lent guard without its place or its key\"\n");
                    break;
                }
                if (!emit_type_lent_unkept(ctx, gt)) break;
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "iron_lent_guard_object((const void *)");
                emit_receiver_addr(sb, fn, ctx, instr->call.args[1], ctx->current_block_id);
                iron_strbuf_appendf(sb, ", (const void *)");
                emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                iron_strbuf_appendf(sb, ", sizeof(%s));\n", emit_type_to_c(gt, ctx));
                /* A value that is given as its bytes (it holds no `nocopy`
                 * object, lock, channel or file of its own, which would
                 * make it one that is borrowed) and holds an interface
                 * value that can be or hold an object declared `nocopy`:
                 * the operation reads a second set of bytes of that
                 * object, which is not changed where it lies while the
                 * operation runs (#2431, #2391). */
                if (!iron_type_lent_part(gt) && emit_type_lent_single(ctx, gt)) {
                    Iron_StrBuf walk = iron_strbuf_create(256);
                    emit_copy_guard_value(ctx, &walk, gt, "(*_gp)", "_gk");
                    if (walk.len > 0) {
                        const char *gtc = emit_type_to_c(gt, ctx);
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "{ const void *_gk = (const void *)");
                        emit_receiver_addr(sb, fn, ctx, instr->call.args[1], ctx->current_block_id);
                        iron_strbuf_appendf(sb, "; %s *_gp = (%s *)", gtc, gtc);
                        emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                        iron_strbuf_appendf(sb, ";\n%s", iron_strbuf_get(&walk));
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "}\n");
                    }
                    iron_strbuf_free(&walk);
                }
                break;
            }
            if (gname && strcmp(gname, "$lent_unguard") == 0 && instr->call.arg_count == 1) {
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "iron_lent_unguard((const void *)");
                emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                iron_strbuf_appendf(sb, ");\n");
                break;
            }
            if (gname && strcmp(gname, "$adopt") == 0 && instr->call.arg_count == 1) {
                /* A value handed over where the program wrote a copy
                 * (keep_move.c): its lists are made to read as those of
                 * the copy (#2315, emit_adopt_value). */
                IronLIR_ValueId aa = instr->call.args[0];
                IronLIR_Instr *ain = (aa != IRON_LIR_VALUE_INVALID &&
                                      aa < (IronLIR_ValueId)arrlen(fn->value_table))
                                     ? fn->value_table[aa] : NULL;
                Iron_Type *at = (ain && ain->kind == IRON_LIR_ALLOCA) ? ain->alloca.alloc_type : NULL;
                if (!at) {
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "#error \"value handed over without the slot of its bytes\"\n");
                    break;
                }
                if (get_stack_array_origin(ctx, aa) != IRON_LIR_VALUE_INVALID) break;
                const char *atc = emit_type_to_c(at, ctx);
                Iron_StrBuf walk = iron_strbuf_create(256);
                emit_adopt_value(ctx, &walk, at, "(*_adopt)");
                if (walk.len > 0) {
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "{ %s *_adopt = (%s *)", atc, atc);
                    emit_receiver_addr(sb, fn, ctx, aa, ctx->current_block_id);
                    iron_strbuf_appendf(sb, ";\n%s", iron_strbuf_get(&walk));
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "}\n");
                }
                iron_strbuf_free(&walk);
                break;
            }
            if (gname && strcmp(gname, "$take_check") == 0 && instr->call.arg_count == 1) {
                /* The optional a take() is about to move out of the
                 * caller's place (#1473) is not being read there. */
                IronLIR_ValueId tv = instr->call.args[0];
                Iron_Type *tt = emit_get_value_type(fn, tv);
                if (!tt) break;
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "IRON_TAKE_CHECK(");
                emit_receiver_addr(sb, fn, ctx, tv, ctx->current_block_id);
                iron_strbuf_appendf(sb, ", sizeof(%s));\n", emit_type_to_c(tt, ctx));
                /* Nor is it a part, which nothing keeps, of a value an
                 * operation was given a copy of (#2320). */
                if (emit_type_lent_unkept(ctx, tt)) {
                    emit_indent(sb, ind);
                    /* (and, with an object that has a `drop` block in
                     * it, of the element a round of a `for` loop keeps,
                     * #2382) */
                    iron_strbuf_appendf(sb, "%s(", emit_type_drop_part(ctx, tt)
                                                   ? "IRON_LENT_TAKE_CHECK" : "IRON_LENT_PART_TAKE_CHECK");
                    emit_receiver_addr(sb, fn, ctx, tv, ctx->current_block_id);
                    iron_strbuf_appendf(sb, ", sizeof(%s));\n", emit_type_to_c(tt, ctx));
                }
                break;
            }
            if (gname && strcmp(gname, "$match_moved") == 0 && instr->call.arg_count == 2) {
                /* An element about to be overwritten was copied out to be
                 * released from the copy: holds on it move along (#1994). */
                IronLIR_ValueId ma = instr->call.args[1];
                IronLIR_Instr *min = (ma != IRON_LIR_VALUE_INVALID &&
                                      ma < (IronLIR_ValueId)arrlen(fn->value_table))
                                     ? fn->value_table[ma] : NULL;
                Iron_Type *mt = (min && min->kind == IRON_LIR_ALLOCA) ? min->alloca.alloc_type : NULL;
                if (!mt) break;
                /* An element of a list kept in columns has no one
                 * address: each member is followed out of its column
                 * (#2020; `Iron_List_<T>_moved`, emit_structs.c). */
                IronLIR_Instr *gin = emit_def_instr(fn, instr->call.args[0]);
                if (column_object(ctx, mt) && gin && gin->kind == IRON_LIR_GET_INDEX &&
                    !(ctx->split_collection_ids &&
                      hmgeti(ctx->split_collection_ids, gin->index.array) >= 0) &&
                    emit_list_has_columns(ctx, emit_get_value_type(fn, gin->index.array)) &&
                    get_stack_array_origin(ctx, gin->index.array) == IRON_LIR_VALUE_INVALID) {
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "%s_moved(",
                        emit_type_to_c(emit_get_value_type(fn, gin->index.array), ctx));
                    emit_expr_to_buf(sb, gin->index.array, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ", ");
                    emit_column_index(sb, fn, ctx, gin, ctx->current_block_id, NULL);
                    iron_strbuf_appendf(sb, ", ");
                    emit_receiver_addr(sb, fn, ctx, ma, ctx->current_block_id);
                    iron_strbuf_appendf(sb, ");\n");
                    break;
                }
                /* An element that is or holds a part nothing keeps, in
                 * an array inside a value an operation was given a copy
                 * of: it is about to be released, and the program stops
                 * before anything of it is (#2320). */
                if (emit_type_lent_unkept(ctx, mt)) {
                    emit_indent(sb, ind);
                    /* The same for an element with a `drop` block in it
                     * that a round of a `for` loop keeps, or that lies in
                     * the element it keeps (#2382). */
                    /* An enum or an interface value is parked where a
                     * round holds its place (#2326). */
                    /* A value whose objects with a `drop` block all lie
                     * in such parts is released part by part, and each
                     * is parked for a round that holds its place. */
                    iron_strbuf_appendf(sb, "%s(", !emit_type_drop_part(ctx, mt) ? "IRON_LENT_PART_CHECK"
                                                   : emit_type_round_held(ctx, mt) ? "IRON_LENT_HELD_CHECK"
                                                   : !emit_type_drop_part_unheld(ctx, mt)
                                                     ? "IRON_LENT_HELD_PARTS_CHECK"
                                                   : "IRON_LENT_GUARD_CHECK");
                    emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                    iron_strbuf_appendf(sb, ", sizeof(%s));\n", emit_type_to_c(mt, ctx));
                }
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "IRON_MATCH_MOVED(");
                emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                iron_strbuf_appendf(sb, ", ");
                emit_receiver_addr(sb, fn, ctx, ma, ctx->current_block_id);
                iron_strbuf_appendf(sb, ", sizeof(%s));\n", emit_type_to_c(mt, ctx));
                break;
            }
            if (gname && strcmp(gname, "$view_keep") == 0) {
                /* What a view of a part of a `for` variable points into is
                 * kept until the round ends (#2505, view_keep_note): the
                 * String the call is given is retained, the buffer of the
                 * list it is given is pinned, from the value the call is
                 * given and right before it. The first operand is the
                 * slot of the round. */
                IronLIR_ValueId kv = instr->call.arg_count == 2 ? instr->call.args[1]
                                                                : IRON_LIR_VALUE_INVALID;
                Iron_Type *vt = kv != IRON_LIR_VALUE_INVALID ? emit_get_value_type(fn, kv) : NULL;
                bool text = vt && vt->kind == IRON_TYPE_STRING;
                bool list = vt && vt->kind == IRON_TYPE_ARRAY && vt->array.size < 0 &&
                            !vt->array.is_bounded;
                if (!text && !list) {
                    /* A keep that silently does nothing is a read of freed
                     * memory: the build fails here. */
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "#error \"view of a for variable without its keep\"\n");
                    break;
                }
                if (list && get_stack_array_origin(ctx, kv) != IRON_LIR_VALUE_INVALID)
                    break;      /* no buffer that could move */
                emit_indent(sb, ind);
                if (text) {
                    iron_strbuf_appendf(sb, "{ Iron_String _vk = ");
                    emit_expr_to_buf(sb, kv, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, "; iron_view_keep_string(");
                    emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                    iron_strbuf_appendf(sb, ", &_vk); }\n");
                } else {
                    iron_strbuf_appendf(sb, "iron_view_keep_list(");
                    emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                    iron_strbuf_appendf(sb, ", (const void *)(");
                    emit_expr_to_buf(sb, kv, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ").%s);\n", emit_type_is_split_list(vt) ? "_tracked" : "items");
                }
                break;
            }
            if (gname && strcmp(gname, "$view_unkeep") == 0 &&
                instr->call.arg_count >= 1 && instr->call.arg_count <= 3) {
                /* The end of the round, or an end that was offered after a
                 * statement (two operands) or inside an expression (three)
                 * and stayed. */
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "{ int64_t *_vh = ");
                emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                iron_strbuf_appendf(sb, "; if (*_vh) iron_view_keeps_end(_vh); }\n");
                break;
            }
            if (gname && strcmp(gname, "$round_guard") == 0 &&
                (instr->call.arg_count == 2 || instr->call.arg_count == 3)) {
                /* The element the variable of a `for` loop is the bytes
                 * of, guarded for the round (keep_for_round, #2382): an
                 * object with a `drop` block that lies in it is not
                 * released there while the round reads the variable; the
                 * program stops before the block runs
                 * (iron_lent_guard_round). The second operand is a slot
                 * of the round, whose address names the guard. The third,
                 * where there is one, is the slot of the keep of a round
                 * that holds the places of the enums and interface values
                 * in the element (`$parts_hold`): the keys of those holds
                 * lie in it. Nothing is written for an element without
                 * such a part. */
                IronLIR_Instr *sin = instr->call.arg_count == 3
                                     ? emit_def_instr(fn, instr->call.args[2]) : NULL;
                Iron_Type *st = sin && sin->kind == IRON_LIR_ALLOCA ? sin->alloca.alloc_type : NULL;
                /* Only where the holds of that keep are written in this
                 * function: a guard that named a slot without them would
                 * let go what nothing parks. */
                bool holds = false;
                for (int hb = 0; st && hb < fn->block_count && !holds; hb++) {
                    IronLIR_Block *hblk = fn->blocks[hb];
                    for (int hi = 0; hi < hblk->instr_count && !holds; hi++) {
                        IronLIR_Instr *h = hblk->instrs[hi];
                        if (h->kind != IRON_LIR_CALL || h->call.func_decl || h->call.arg_count != 3 ||
                            h->call.args[0] != instr->call.args[2])
                            continue;
                        IronLIR_Instr *href = emit_def_instr(fn, h->call.func_ptr);
                        holds = href && href->kind == IRON_LIR_FUNC_REF && href->func_ref.func_name &&
                                strcmp(href->func_ref.func_name, "$parts_hold") == 0;
                    }
                }
                if (!holds) st = NULL;
                IronLIR_Instr *el = emit_def_instr(fn, instr->call.args[0]);
                IronLIR_Instr *kin = emit_def_instr(fn, instr->call.args[1]);
                Iron_Type *lt = el && el->kind == IRON_LIR_GET_INDEX
                                ? emit_get_value_type(fn, el->index.array) : NULL;
                if (!el || el->kind != IRON_LIR_GET_INDEX || !el->type || !lt ||
                    !kin || kin->kind != IRON_LIR_ALLOCA ||
                    (instr->call.arg_count == 3 && (!sin || sin->kind != IRON_LIR_ALLOCA)) ||
                    (ctx->split_collection_ids &&
                     hmgeti(ctx->split_collection_ids, el->index.array) >= 0)) {
                    /* A guard that silently does nothing is a `drop` block
                     * run under the round: the build fails here. */
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "#error \"round guard without its element or its slot\"\n");
                    break;
                }
                if (!emit_type_drop_part(ctx, el->type)) break;
                emit_indent(sb, ind);
                if (emit_list_has_columns(ctx, lt) &&
                    get_stack_array_origin(ctx, el->index.array) == IRON_LIR_VALUE_INVALID) {
                    /* An element of a list that may be kept in columns
                     * has no one address: member by member
                     * (`Iron_List_<T>_guard`, emit_structs.c). */
                    iron_strbuf_appendf(sb, "%s_guard(", emit_type_to_c(lt, ctx));
                    emit_expr_to_buf(sb, el->index.array, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ", ");
                    emit_column_index(sb, fn, ctx, el, ctx->current_block_id, NULL);
                    iron_strbuf_appendf(sb, ", (const void *)");
                    emit_receiver_addr(sb, fn, ctx, instr->call.args[1], ctx->current_block_id);
                    if (st) {
                        iron_strbuf_appendf(sb, ", (const void *)");
                        emit_receiver_addr(sb, fn, ctx, instr->call.args[2], ctx->current_block_id);
                        iron_strbuf_appendf(sb, ", sizeof(%s));\n", emit_type_to_c(st, ctx));
                    } else {
                        iron_strbuf_appendf(sb, ", NULL, 0);\n");
                    }
                    break;
                }
                iron_strbuf_appendf(sb, "%s((const void *)",
                                    st ? "iron_lent_guard_round_held" : "iron_lent_guard_round");
                emit_receiver_addr(sb, fn, ctx, instr->call.args[1], ctx->current_block_id);
                iron_strbuf_appendf(sb, ", (const void *)");
                emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                iron_strbuf_appendf(sb, ", sizeof(%s)", emit_type_to_c(el->type, ctx));
                if (st) {
                    iron_strbuf_appendf(sb, ", (const void *)");
                    emit_receiver_addr(sb, fn, ctx, instr->call.args[2], ctx->current_block_id);
                    iron_strbuf_appendf(sb, ", sizeof(%s)", emit_type_to_c(st, ctx));
                }
                iron_strbuf_appendf(sb, ");\n");
                break;
            }
            if (gname && strcmp(gname, "$round_unguard") == 0 && instr->call.arg_count == 1) {
                /* Nothing where the guard of this slot wrote nothing (an
                 * element without such a part). */
                Iron_Type *gt = NULL;
                for (int gb = 0; gb < fn->block_count && !gt; gb++) {
                    IronLIR_Block *gblk = fn->blocks[gb];
                    for (int gi = 0; gi < gblk->instr_count && !gt; gi++) {
                        IronLIR_Instr *g = gblk->instrs[gi];
                        if (g->kind != IRON_LIR_CALL || g->call.func_decl ||
                            (g->call.arg_count != 2 && g->call.arg_count != 3) ||
                            g->call.args[1] != instr->call.args[0])
                            continue;
                        IronLIR_Instr *gref = emit_def_instr(fn, g->call.func_ptr);
                        if (!gref || gref->kind != IRON_LIR_FUNC_REF || !gref->func_ref.func_name ||
                            strcmp(gref->func_ref.func_name, "$round_guard") != 0)
                            continue;
                        IronLIR_Instr *gel = emit_def_instr(fn, g->call.args[0]);
                        gt = gel ? gel->type : NULL;
                    }
                }
                if (!gt || !emit_type_drop_part(ctx, gt)) break;
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "IRON_LENT_UNGUARD(");
                emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                iron_strbuf_appendf(sb, ");\n");
                break;
            }
            if (gname && (strcmp(gname, "$round_hold") == 0 || strcmp(gname, "$round_unhold") == 0)) {
                /* The hold a round of a `for` loop over a list of interface
                 * values has on its element, and its end (#2218). The
                 * element is held by its entry in the order of the list,
                 * which the pin of the loop keeps where it is; an
                 * assignment of the element hands the value it replaces
                 * over to be parked (Iron_SplitList_<I>_set), and the end
                 * of the round releases it. The address of the round's
                 * slot names the round. An interface none of whose
                 * implementors owns anything needs no hold. */
                bool hold = gname[7] == 'h';
                /* (A hold of two operands was not told of its variable: no
                 * code lends an element of such a list by address,
                 * iron_lir_prune_round_holds.) */
                if (hold ? (instr->call.arg_count != 3 && instr->call.arg_count != 2)
                         : instr->call.arg_count != 1)
                    break;
                IronLIR_ValueId ka = instr->call.args[hold ? 1 : 0];
                IronLIR_Instr *kin = emit_def_instr(fn, ka);
                Iron_Type *kt = (kin && kin->kind == IRON_LIR_ALLOCA) ? kin->alloca.alloc_type : NULL;
                IronLIR_Instr *el = hold ? emit_def_instr(fn, instr->call.args[0]) : NULL;
                if (!kt || kt->kind != IRON_TYPE_INTERFACE || !kt->interface.decl ||
                    (hold && (!el || el->kind != IRON_LIR_GET_INDEX ||
                              !emit_type_is_split_list(emit_get_value_type(fn, el->index.array))))) {
                    /* A hold that silently does nothing is a read of freed
                     * memory, so the build fails here. */
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "#error \"round hold without its slot or its element\"\n");
                    break;
                }
                const char *kc = emit_type_to_c(kt, ctx);
                /* No code assigns an element of such a list: nothing to
                 * hold against. */
                if (!emit_iface_elements_assigned(ctx, kc)) break;
                /* An interface none of whose implementors owns anything
                 * has nothing to keep alive. Its hold is still what tells
                 * the end of a method that changed the element where it
                 * is which rounds read the element (IRON_ROUND_REFRESH),
                 * and what tells an assignment of the element that the
                 * round goes on reading the value it started with: a hold
                 * that was told of its variable is written out for such
                 * an interface too (#2516; before, the variable read what
                 * the method left only when some arm of a type match in
                 * the program viewed the interface, which gives it
                 * glue). */
                bool glue = iface_needs_glue(ctx, kt, false);
                if (!glue) {
                    IronLIR_Instr *hc = hold ? instr : emit_round_hold_of_key(fn, ka);
                    if (!hc || hc->call.arg_count != 3) break;
                }
                if (glue) emit_ensure_iface_glue(ctx, kt, true);
                emit_indent(sb, ind);
                if (hold) {
                    /* The hold is told of the round's copy of an
                     * implementor kept in its column (iron_round_hold). */
                    bool slot = emit_split_round_slot(ctx, el, kc,
                                                      iron_iface_lookup(ctx->iface_reg, kt->interface.decl->name));
                    /* An implementor that lies in the interface value is
                     * read from the variable itself: the hold is told of
                     * its bytes there (#2327). */
                    if (slot && instr->call.arg_count == 2 &&
                        shgeti(ctx->iface_elem_lent, kc) >= 0) {
                        /* A method could give this round its element
                         * again and the round would not see it. */
                        iron_strbuf_appendf(sb, "\n#error \"round hold without its variable\"\n");
                        emit_indent(sb, ind);
                    }
                    if (slot && instr->call.arg_count == 3) {
                        iron_strbuf_appendf(sb, "if (!_fcp%u && _fcn%u) _fcp%u = (void *)&((%s *)",
                                            (unsigned)el->id, (unsigned)el->id, (unsigned)el->id, kc);
                        /* (the bytes of the slot itself, also in a round
                         * that reads its element in place, #2473: the
                         * slot is not read there, and `_fd` is not a
                         * value) */
                        ctx->round_var_raw = true;
                        emit_receiver_addr(sb, fn, ctx, instr->call.args[2], ctx->current_block_id);
                        ctx->round_var_raw = false;
                        iron_strbuf_appendf(sb, ")->data;\n");
                        emit_indent(sb, ind);
                    }
                    iron_strbuf_appendf(sb, "iron_round_hold((const void *)&(");
                    emit_expr_to_buf(sb, el->index.array, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ")._order[");
                    emit_expr_to_buf(sb, el->index.index, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, "], (const void *)");
                    emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                    if (slot)
                        iron_strbuf_appendf(sb, ", _fcp%u, _fcn%u);\n", (unsigned)el->id, (unsigned)el->id);
                    else
                        iron_strbuf_appendf(sb, ", NULL, 0);\n");
                    /* The variable is a copy of an implementor the read
                     * copies by value: a part of the element that nothing
                     * keeps is not released in the list during the round
                     * (#2320). */
                    emit_lent_guard_element(sb, ctx, fn, kt, el->index.array, el->index.index, ka,
                                            true, false, ind);
                } else {
                    iron_strbuf_appendf(sb, "{ void *_mp = iron_match_unhold((const void *)");
                    emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                    if (glue)
                        iron_strbuf_appendf(sb, "); if (_mp) { %s_drop((%s *)_mp); "
                                                "iron_match_parked_free(_mp, _Alignof(%s)); } }\n",
                                            kc, kc, kc);
                    else
                        /* the parked value owns nothing */
                        iron_strbuf_appendf(sb, "); if (_mp) iron_match_parked_free(_mp, _Alignof(%s)); }\n",
                                            kc);
                }
                break;
            }
            if (gname && (strcmp(gname, "$match_hold") == 0 || strcmp(gname, "$match_unhold") == 0)) {
                /* The hold an arm of a match has on the place its subject
                 * was read from, and its end (#1994, iron_runtime.h). The
                 * last argument is the arm's copy of the subject, whose
                 * address names the arm. An enum that releases nothing
                 * needs no hold. */
                bool hold = gname[7] == 'h';
                /* Three operands and no result: the hold of an element of a
                 * list of interface values (#2033). Three and a result: a
                 * hold that yields the value the operation is given
                 * (#2088). */
                bool yield_hold = hold && iron_lir_hold_yields(fn, instr);
                bool elem_hold = hold && instr->call.arg_count == 3 && !yield_hold;
                if (!elem_hold && !yield_hold && instr->call.arg_count != (hold ? 2 : 1)) break;
                IronLIR_ValueId ka = instr->call.args[hold ? 1 : 0];
                IronLIR_Instr *kin = (ka != IRON_LIR_VALUE_INVALID &&
                                      ka < (IronLIR_ValueId)arrlen(fn->value_table))
                                     ? fn->value_table[ka] : NULL;
                Iron_Type *kt = (kin && kin->kind == IRON_LIR_ALLOCA) ? kin->alloca.alloc_type : NULL;
                /* An interface value lent to an operation, or an optional
                 * one (#2023): the value is the first member of the
                 * optional, and its drop is what goes by the address. */
                Iron_Type *kit = kt && kt->kind == IRON_TYPE_NULLABLE ? kt->nullable.inner : kt;
                bool iface = kit && kit->kind == IRON_TYPE_INTERFACE && kit->interface.decl;
                if (!kt || (kt->kind != IRON_TYPE_ENUM && !iface)) {
                    /* The arm's copy of the subject is gone (a pass took
                     * it for dead): a hold that silently does nothing is
                     * a read of freed memory, so the build fails here. */
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "#error \"match hold without the subject's copy\"\n");
                    break;
                }
                if (iface ? !iface_needs_glue(ctx, kit, false) : !enum_needs_glue(ctx, kt, false)) {
                    /* Nothing of the value is released, so nothing is held.
                     * An interface whose values can hold an object there
                     * is one of still gives the operation a copy of its
                     * bytes: the bytes the copy was made from are recorded
                     * for the hold, so that the object is not changed
                     * where it is under the operation (#2391). */
                    if (!iface || !emit_type_lent_single(ctx, kit)) break;
                    /* (The hold of the subject of a type match records
                     * nothing: call.subject_hold. Its end finds no entry.) */
                    if (hold && instr->call.subject_hold) break;
                    const char *nkc = emit_type_to_c(kit, ctx);
                    emit_indent(sb, ind);
                    if (!hold) {
                        iron_strbuf_appendf(sb, "iron_lent_unguard((const void *)");
                        emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                        iron_strbuf_appendf(sb, ");\n");
                        break;
                    }
                    IronLIR_Instr *nsel = kt == kit ? emit_held_split_element(ctx, fn, ka) : NULL;
                    IronLIR_ValueId nlist = IRON_LIR_VALUE_INVALID, nindex = IRON_LIR_VALUE_INVALID;
                    if (nsel && !emit_split_element_read(ctx, fn, nsel, &nlist, &nindex)) nsel = NULL;
                    if (elem_hold && !nsel) {
                        iron_strbuf_appendf(sb, "#error \"hold of a list element without its read\"\n");
                        break;
                    }
                    if (nsel) {
                        /* (The variable of a loop over an `[I, unordered]`
                         * list read one implementor after another has no
                         * entry to find its element by: see below.) */
                        IronLIR_Instr *ngiven = emit_def_instr(fn, instr->call.args[2]);
                        bool no_entry = ctx->in_split_loop && nsel->id != instr->call.args[2] &&
                            (instr->call.args[2] == ctx->split_loop_item_vid ||
                             (ngiven && ngiven->kind == IRON_LIR_LOAD &&
                              ngiven->load.ptr == ctx->split_loop_var_alloca));
                        iron_strbuf_appendf(sb, "(void)0;\n");
                        if (!no_entry)
                            emit_lent_guard_element(sb, ctx, fn, kit, nlist, nindex, ka, false, true, ind);
                        break;
                    }
                    iron_strbuf_appendf(sb, "iron_lent_copy_guard((const void *)");
                    emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                    iron_strbuf_appendf(sb, ", (const void *)&(*(%s *)", nkc);
                    if (kt != kit) iron_strbuf_appendf(sb, "&(*");
                    emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                    if (kt != kit) iron_strbuf_appendf(sb, ").value");
                    iron_strbuf_appendf(sb, ").data, sizeof(((%s *)0)->data));\n", nkc);
                    break;
                }
                if (iface) emit_ensure_iface_glue(ctx, kit, true);
                const char *kc = emit_type_to_c(iface ? kit : kt, ctx);
                /* An element of a list of interface values (#2033). The
                 * list keeps it in the column of its implementor and
                 * releases it there, so the hold is on the element's entry
                 * in the order of the list, where Iron_SplitList_<I>_set
                 * parks the value it replaces (emit_split.c) and which the
                 * pin of the list keeps where it is. The operation is
                 * given the bytes in the key, where hir_to_lir.c stored
                 * the element as it was read. A large implementor is read
                 * through a pointer into its column, where the last
                 * element of the column moves in when this one leaves for
                 * another implementor: the key is given a copy that this
                 * function keeps instead. What the element owns is kept
                 * from the key, as for any other place (#2032). */
                IronLIR_Instr *sel = iface && kt == kit ? emit_held_split_element(ctx, fn, ka) : NULL;
                IronLIR_ValueId sel_list = IRON_LIR_VALUE_INVALID, sel_index = IRON_LIR_VALUE_INVALID;
                if (sel && !emit_split_element_read(ctx, fn, sel, &sel_list, &sel_index)) sel = NULL;
                if (elem_hold && !sel) {
                    /* A hold without the entry it is on would keep
                     * nothing: the build fails here. */
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "#error \"hold of a list element without its read\"\n");
                    break;
                }
                if (sel) {
                    emit_ensure_iface_lent_elem_glue(ctx, kit);
                    Iron_IfaceEntry *se = iron_iface_lookup(ctx->iface_reg, kit->interface.decl->name);
                    if (hold) {
                        bool any = false;
                        for (int j = 0; se && j < se->impl_count; j++) {
                            Iron_IfaceImpl *im = &se->impls[j];
                            if (!im->is_alive || !iface_variant_is_indirect(ctx, kc, im->type_name))
                                continue;
                            const char *mc = emit_c_user_identifier(im->type_name, ctx->arena);
                            emit_indent(sb, ind);
                            iron_strbuf_appendf(sb, "%sif ((*(%s *)", any ? "else " : "", kc);
                            emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                            iron_strbuf_appendf(sb, ").tag == %d) { _hb%u_%d = *(*(%s *)", im->tag,
                                                (unsigned)ka, im->tag, kc);
                            emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                            iron_strbuf_appendf(sb, ").data.%s; (*(%s *)", mc, kc);
                            emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                            iron_strbuf_appendf(sb, ").data.%s = &_hb%u_%d; }\n", mc, (unsigned)ka, im->tag);
                            any = true;
                        }
                    }
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "%s_lent_%s_elem((%s *)", kc, hold ? "pin" : "unpin", kc);
                    emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                    iron_strbuf_appendf(sb, ");\n");
                    emit_indent(sb, ind);
                    if (hold) {
                        /* The list is pinned for as long as the hold lasts,
                         * by the registry of its buffers as it was read
                         * with the element. The operation reads the bytes
                         * in the key, so the list may grow under it and
                         * other elements may be inserted and removed: the
                         * hold goes with its entry (iron_list_grow_pin,
                         * #2310; emit_split.c). Removing the element
                         * itself, clearing the list, replacing or freeing
                         * it stops the program. */
                        /* The variable of a loop over an `[I, unordered]`
                         * list that is read one implementor after another
                         * (in_split_loop): the list may have no order, and
                         * the loop does not know the element's entry in
                         * it. Such a list has no element to assign
                         * (E0329), and the pin of a loop, which lets
                         * nothing move, stops everything else that
                         * releases one. */
                        IronLIR_Instr *given = emit_def_instr(fn, instr->call.args[2]);
                        bool no_entry = ctx->in_split_loop && sel->id != instr->call.args[2] &&
                            (instr->call.args[2] == ctx->split_loop_item_vid ||
                             (given && given->kind == IRON_LIR_LOAD &&
                              given->load.ptr == ctx->split_loop_var_alloca));
                        iron_strbuf_appendf(sb, "_h%c%u = (const void *)(", no_entry ? 'p' : 'g',
                                            (unsigned)ka);
                        emit_expr_to_buf(sb, sel_list, fn, ctx, ctx->current_block_id, 0);
                        iron_strbuf_appendf(sb, ")._tracked; _h%c%u = NULL; %s(_h%c%u);\n",
                                            no_entry ? 'g' : 'p', (unsigned)ka,
                                            no_entry ? "iron_list_iter_pin" : "iron_list_grow_pin",
                                            no_entry ? 'p' : 'g', (unsigned)ka);
                        if (no_entry) break;
                        emit_split_note_order_use(ctx, kc);
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "iron_match_hold((const void *)&(");
                        emit_expr_to_buf(sb, sel_list, fn, ctx, ctx->current_block_id, 0);
                        iron_strbuf_appendf(sb, ")._order[");
                        emit_expr_to_buf(sb, sel_index, fn, ctx, ctx->current_block_id, 0);
                        iron_strbuf_appendf(sb, "], (const void *)");
                        emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                        iron_strbuf_appendf(sb, ");\n");
                        /* The operation reads the key: a part of the
                         * element that nothing keeps is not released in
                         * the list while it runs (#2320). */
                        emit_lent_guard_element(sb, ctx, fn, kit, sel_list, sel_index, ka, false,
                                                !instr->call.subject_hold, ind);
                    } else {
                        iron_strbuf_appendf(sb, "{ void *_mp = iron_match_unhold((const void *)");
                        emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                        iron_strbuf_appendf(sb, "); if (_mp) { %s_drop((%s *)_mp); "
                                                "iron_match_parked_free(_mp, _Alignof(%s)); } }\n",
                                            kc, kc, kc);
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "iron_list_iter_unpin(_hp%u); iron_list_grow_unpin(_hg%u);\n",
                                            (unsigned)ka, (unsigned)ka);
                    }
                    break;
                }
                if (iface) {
                    /* What the lent value owns is kept with the hold
                     * (#2032): the key takes the bytes of the place when
                     * the hold starts, and the parts are retained or
                     * pinned, and let go, from that copy.
                     *
                     * A hold that yields the value the operation is given
                     * (#2088, emit_settle_lent_holds left it so): a
                     * variant kept behind a pointer is copied as well, the
                     * key is pointed at the copy and the operation is
                     * given the key, so it reads the value as it was when
                     * the hold started. */
                    bool take = emit_hold_takes(fn, ka);
                    emit_ensure_iface_lent_glue(ctx, kit, take);
                    const char *ktc = emit_type_to_c(kt, ctx);
                    emit_indent(sb, ind);
                    if (hold) {
                        iron_strbuf_appendf(sb, "*(%s *)", ktc);
                        emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                        if (instr->call.hold_key_round != 0 && yield_hold) {
                            /* A part of a `for` variable kept for the
                             * round: the key takes what the variable
                             * reads (#2326). */
                            iron_strbuf_appendf(sb, " = ");
                            emit_expr_to_buf(sb, instr->call.args[2], fn, ctx, ctx->current_block_id, 0);
                        } else {
                            iron_strbuf_appendf(sb, " = *(const %s *)", ktc);
                            emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                        }
                        iron_strbuf_appendf(sb, ";\n");
                        emit_indent(sb, ind);
                    }
                    if (kt != kit) {
                        iron_strbuf_appendf(sb, "if ((*(%s *)", ktc);
                        emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                        iron_strbuf_appendf(sb, ").has_value) ");
                    }
                    iron_strbuf_appendf(sb, "%s_lent_%s(&(*(%s *)", kc,
                                        take ? (hold ? "take" : "untake") : (hold ? "pin" : "unpin"), ktc);
                    emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                    iron_strbuf_appendf(sb, ")%s);\n", kt != kit ? ".value" : "");
                }
                emit_indent(sb, ind);
                if (hold) {
                    iron_strbuf_appendf(sb, "iron_match_hold((const void *)");
                    if (iface && kt != kit) iron_strbuf_appendf(sb, "&(*");
                    emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                    if (iface && kt != kit) iron_strbuf_appendf(sb, ").value");
                    iron_strbuf_appendf(sb, ", (const void *)");
                    emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                    iron_strbuf_appendf(sb, ");\n");
                    if (iface && emit_type_lent_unkept(ctx, kit)) {
                        /* The operation reads the bytes in the key. A part
                         * of the value that the keep does not keep (an
                         * object with a `drop` block, a lock, a channel)
                         * is still the caller's, where the value lies:
                         * releasing it there, or moving it out, while the
                         * hold is armed stops the program (#2320). A
                         * variant kept behind a pointer is read where it
                         * is and lies outside these bytes. */
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "iron_lent_guard((const void *)");
                        emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                        iron_strbuf_appendf(sb, ", (const void *)");
                        if (kt != kit) iron_strbuf_appendf(sb, "&(*");
                        emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                        if (kt != kit) iron_strbuf_appendf(sb, ").value");
                        iron_strbuf_appendf(sb, ", sizeof(%s));\n", kc);
                        /* Nor is an object declared nocopy changed there
                         * while the operation reads the copy (#2391,
                         * IRON_LENT_CHANGE_CHECK at the head of a method
                         * that changes its receiver): the implementor
                         * where the value keeps it inline. */
                        if (emit_type_lent_single(ctx, kit) && !instr->call.subject_hold) {
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "iron_lent_copy_guard((const void *)");
                        emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                        iron_strbuf_appendf(sb, ", (const void *)&(*(%s *)", kc);
                        if (kt != kit) iron_strbuf_appendf(sb, "&(*");
                        emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                        if (kt != kit) iron_strbuf_appendf(sb, ").value");
                        iron_strbuf_appendf(sb, ").data, sizeof(((%s *)0)->data));\n", kc);
                        }
                    }
                    if (iron_lir_hold_yields(fn, instr)) {
                        /* The value the operation is given: the key, or
                         * the value in it for a narrowed optional. */
                        bool whole = iron_type_equals(instr->type, kt);
                        emit_indent(sb, ind);
                        if (!(ctx->phi_hoisted && hmgeti(ctx->phi_hoisted, instr->id) >= 0))
                            iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
                        iron_strbuf_appendf(sb, "%s = (*(const %s *)", emit_vname(instr->id),
                                            emit_type_to_c(kt, ctx));
                        emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                        iron_strbuf_appendf(sb, ")%s;\n", whole ? "" : ".value");
                    }
                } else {
                    iron_strbuf_appendf(sb, "{ void *_mp = iron_match_unhold((const void *)");
                    emit_receiver_addr(sb, fn, ctx, ka, ctx->current_block_id);
                    iron_strbuf_appendf(sb, "); if (_mp) { %s_%s((%s *)_mp); "
                                            "iron_match_parked_free(_mp, _Alignof(%s)); } }\n",
                                        kc, iface ? "drop" : "free", kc, kc);
                }
                break;
            }
            if (gname && strcmp(gname, "$match_alias") == 0 && instr->call.arg_count == 2) {
                /* A view of a `for` variable whose arm releases nothing
                 * (prune_match_views): the arm reads the variable, and
                 * nothing is held. */
                Iron_Type *vt = emit_type_view_type(fn, instr->id);
                emit_indent(sb, ind);
                if (!vt) {
                    iron_strbuf_appendf(sb, "#error \"type match view without its slot\"\n");
                    break;
                }
                /* (In a round that reads its element in place the address
                 * of the variable is that of the element, #2473:
                 * emit_place_addr.) */
                iron_strbuf_appendf(sb, "%s = (%s *)", emit_vname(instr->id), emit_type_to_c(vt, ctx));
                emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                iron_strbuf_appendf(sb, ";\n");
                break;
            }
            if (gname && strcmp(gname, "$match_unalias") == 0 && instr->call.arg_count == 1) {
                /* The pointers made from such a view end with the arm, as
                 * those of a view that is held do (#2024). */
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "if (%s_vg) iron_match_view_gen_end(&%s_vg);\n",
                                    emit_vname(instr->call.args[0]), emit_vname(instr->call.args[0]));
                break;
            }
            if (gname && strcmp(gname, "$match_view") == 0 && instr->call.arg_count == 2) {
                /* The view an arm has of a `for` variable (#2192). The arm
                 * reads the variable, which is the bytes of the element;
                 * the value is released where the element is, so the hold
                 * is taken there.
                 *
                 * An element with an address (in a list, an array of fixed
                 * size, a bounded vector, a view): the place is held and
                 * the arm goes on reading the variable, whose bytes stay
                 * good while the release waits for the end of the arm.
                 * Nothing but the pin of a list keeps an element at its
                 * address, so the hold may by then be on another element
                 * (#2195, #2045): parking that one only delays its
                 * release, and the arm never reads it.
                 *
                 * A list of interface values keeps its elements by
                 * implementor and has no address to hold. Where the round
                 * of the loop keeps the variable the arm reads it and
                 * holds nothing (emit_view_left_to_round, #2493).
                 * Otherwise the view is held by the element's entry in
                 * the order of the list, which the pin of the loop keeps
                 * where it is, and goes to the value
                 * Iron_SplitList_<I>_set hands over when it parks. */
                Iron_Type *vt = emit_type_view_type(fn, instr->id);
                IronLIR_Instr *el = emit_def_instr(fn, instr->call.args[1]);
                emit_indent(sb, ind);
                if (!vt || !el || el->kind != IRON_LIR_GET_INDEX) {
                    iron_strbuf_appendf(sb, "#error \"type match view without its slot or its element\"\n");
                    break;
                }
                const char *vc = emit_type_to_c(vt, ctx);
                const char *vn = emit_vname(instr->id);
                /* (In a round that reads its element in place the address
                 * of the variable is that of the element, #2473:
                 * emit_place_addr.) */
                iron_strbuf_appendf(sb, "%s = (%s *)", vn, vc);
                emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                iron_strbuf_appendf(sb, ";\n");
                emit_indent(sb, ind);
                if (emit_view_left_to_round(ctx, fn, instr)) {
                    iron_strbuf_appendf(sb, "/* the round keeps the variable */\n");
                    break;
                }
                bool split = emit_type_is_split_list(emit_get_value_type(fn, el->index.array));
                if (!split) {
                    iron_strbuf_appendf(sb, "iron_match_hold((const void *)");
                    if (vt->kind == IRON_TYPE_NULLABLE) iron_strbuf_appendf(sb, "&(");
                    emit_receiver_addr(sb, fn, ctx, instr->call.args[1], ctx->current_block_id);
                    if (vt->kind == IRON_TYPE_NULLABLE) iron_strbuf_appendf(sb, ")->value");
                    iron_strbuf_appendf(sb, ", (const void *)&%s);\n", vn);
                    break;
                }
                iron_strbuf_appendf(sb, "iron_match_hold_view((const void *)&(");
                emit_expr_to_buf(sb, el->index.array, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ")._order[iron_bounds_idx(");
                emit_expr_to_buf(sb, el->index.index, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ", (");
                emit_expr_to_buf(sb, el->index.array, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ")._order_count, IRON_SITE)]");
                iron_strbuf_appendf(sb, ", (void **)&%s, (const void *)%s, sizeof(%s), &%s_vg);\n",
                                    vn, vn, vc, vn);
                break;
            }
            if (gname && strcmp(gname, "$match_view") == 0 && instr->call.arg_count == 1) {
                /* The view an arm of a type match has of its subject starts
                 * at the subject and is held there (#2019, iron_runtime.h):
                 * a release of the interface value at that address parks
                 * the value and moves the view to it. */
                Iron_Type *vt = emit_type_view_type(fn, instr->id);
                if (!vt) {
                    /* The view's slot is gone (a pass took it for dead): a
                     * view that is never set is a read through NULL, so the
                     * build fails here. */
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "#error \"type match view without its slot\"\n");
                    break;
                }
                const char *vc = emit_type_to_c(vt, ctx);
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "%s = (%s *)", emit_vname(instr->id), vc);
                emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                iron_strbuf_appendf(sb, ";\n");
                emit_indent(sb, ind);
                const char *vn = emit_vname(instr->id);
                /* An element of a list of interface values is lent by its
                 * position: the view is held by the element's entry in the
                 * order of the list, where a replacement of the element
                 * parks it (emit_split.c, <I>_view_place). */
                if (vt->kind != IRON_TYPE_NULLABLE && shgeti(ctx->iface_elem_lent, vc) >= 0)
                    iron_strbuf_appendf(sb, "iron_match_hold_view(%s_view_place(%s), (void **)&%s, "
                                            "(const void *)%s, sizeof(%s), &%s_vg);\n",
                                        vc, vn, vn, vn, vc, vn);
                else
                iron_strbuf_appendf(sb, "iron_match_hold_view((const void *)%s%s%s, (void **)&%s, "
                                        "(const void *)%s, sizeof(%s), &%s_vg);\n",
                                    vt->kind == IRON_TYPE_NULLABLE ? "&" : "", vn,
                                    vt->kind == IRON_TYPE_NULLABLE ? "->value" : "", vn, vn, vc, vn);
                break;
            }
            if (gname && strcmp(gname, "$match_unview") == 0 && instr->call.arg_count == 1) {
                /* The end of that view: the value that was parked for it is
                 * released when this arm was the last one reading it. */
                IronLIR_ValueId pv = instr->call.args[0];
                Iron_Type *vt = emit_type_view_type(fn, pv);
                if (!vt) {
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "#error \"type match view without its slot\"\n");
                    break;
                }
                /* The hold of a `for` variable's element that has an
                 * address parks the interface value alone, also where the
                 * element is an optional of one. */
                IronLIR_Instr *vcall = emit_def_instr(fn, pv);
                /* A view that was left to the round of its loop holds
                 * nothing (#2493): only the pointers made from it end. */
                if (emit_view_left_to_round(ctx, fn, vcall)) {
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "if (%s_vg) iron_match_view_gen_end(&%s_vg);\n",
                                        emit_vname(pv), emit_vname(pv));
                    break;
                }
                IronLIR_Instr *vel = vcall && vcall->kind == IRON_LIR_CALL && vcall->call.arg_count == 2
                                     ? emit_def_instr(fn, vcall->call.args[1]) : NULL;
                if (vel && vel->kind == IRON_LIR_GET_INDEX && vt->kind == IRON_TYPE_NULLABLE &&
                    !emit_type_is_split_list(emit_get_value_type(fn, vel->index.array)))
                    vt = vt->nullable.inner;
                const char *vc = emit_type_to_c(vt, ctx);
                bool glue = vt->kind == IRON_TYPE_NULLABLE ? optional_needs_glue(ctx, vt, false)
                                                           : iface_needs_glue(ctx, vt, false);
                if (glue) {
                    if (vt->kind == IRON_TYPE_NULLABLE) emit_ensure_optional_glue(ctx, vt, true);
                    else emit_ensure_iface_glue(ctx, vt, true);
                }
                emit_indent(sb, ind);
                /* The pointers made from the view while it was at the
                 * subject end with the arm (#2024). */
                iron_strbuf_appendf(sb, "iron_match_view_gen_end(&%s_vg);\n", emit_vname(pv));
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "{ void *_mp = iron_match_unhold((const void *)&%s); if (_mp) { ",
                                    emit_vname(pv));
                if (glue) iron_strbuf_appendf(sb, "%s_drop((%s *)_mp); ", vc, vc);
                iron_strbuf_appendf(sb, "iron_match_parked_free(_mp, _Alignof(%s)); } }\n", vc);
                break;
            }
            if (gname && strcmp(gname, "$cell_new") == 0 && instr->call.arg_count == 1) {
                /* A fresh counted cell for a boxed `var` (#210), allocated
                 * where the declaration runs. */
                IronLIR_ValueId ca = instr->call.args[0];
                IronLIR_Instr *cin = (ca != IRON_LIR_VALUE_INVALID &&
                                      ca < (IronLIR_ValueId)arrlen(fn->value_table))
                                     ? fn->value_table[ca] : NULL;
                if (cin && cin->kind == IRON_LIR_ALLOCA && cin->alloca.is_boxed) {
                    const char *c_type = emit_local_decl_type(
                        fn, cin, cin->alloca.alloc_type, ctx);
                    const char *dropfn = emit_cell_drop_fn(ctx, cin->alloca.alloc_type);
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "%s_box = (%s *)iron_cell_alloc(sizeof(%s), %s);\n",
                                        emit_vname(ca), c_type, c_type, dropfn);
                    ptrdiff_t ri = g_debug_ref_names ? hmgeti(g_debug_ref_names, ca) : -1;
                    if (ri >= 0) {
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "_ref_%s = %s_box;\n",
                                            g_debug_ref_names[ri].value, emit_vname(ca));
                    }
                }
                break;
            }
            if (gname && strncmp(gname, "$is:", 4) == 0 && instr->call.arg_count == 1) {
                emit_indent(sb, ind);
                if (!is_hoisted) iron_strbuf_appendf(sb, "bool ");
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = ");
                emit_type_test(sb, instr, fn, ctx, gname, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ";\n");
                break;
            }
            if (gname && gname[0] == '$' && instr->call.arg_count == 1) {
                if (ctx->fusion_dead && hmgeti(ctx->fusion_dead, (const void *)instr) >= 0) break;
                bool is_drop = strcmp(gname, "$drop") == 0;
                IronLIR_ValueId ga = instr->call.args[0];
                IronLIR_Instr *gin = (ga != IRON_LIR_VALUE_INVALID &&
                                      ga < (IronLIR_ValueId)arrlen(fn->value_table))
                                     ? fn->value_table[ga] : NULL;
                Iron_Type *gt = (gin && gin->kind == IRON_LIR_ALLOCA)
                                ? gin->alloca.alloc_type
                                : emit_get_value_type(fn, ga);
                /* An owned list: free it through its runtime _free, which
                 * drops each element. A list the optimizer kept as a C stack
                 * array owns no heap buffer and is skipped. */
                if (is_drop && gt && gt->kind == IRON_TYPE_ARRAY &&
                    gt->array.size < 0 && !gt->array.is_bounded) {
                    if (get_stack_array_origin(ctx, ga) == IRON_LIR_VALUE_INVALID) {
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "%s_free(", emit_type_to_c(gt, ctx));
                        emit_receiver_addr(sb, fn, ctx, ga, ctx->current_block_id);
                        iron_strbuf_appendf(sb, ");\n");
                    }
                    break;
                }
                /* An enum frees its boxed payloads and destroys / fixes up
                 * the payload fields that own something (#231, #258). */
                if (gt && gt->kind == IRON_TYPE_ENUM) {
                    if (enum_needs_glue(ctx, gt, !is_drop)) {
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "%s_%s(", emit_type_to_c(gt, ctx),
                                            is_drop ? "free" : "copied");
                        emit_receiver_addr(sb, fn, ctx, ga, ctx->current_block_id);
                        iron_strbuf_appendf(sb, ");\n");
                    }
                    break;
                }
                /* An Arena value (an Iron_Arena_RT *) is destroyed with its
                 * binding (#231); a `heap Arena` goes through FREE instead. */
                if (is_drop && gt && gt->kind == IRON_TYPE_OBJECT && gt->object.decl &&
                    gt->object.decl->name && strcmp(gt->object.decl->name, "Arena") == 0) {
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "iron_arena_rt_destroy(*");
                    emit_receiver_addr(sb, fn, ctx, ga, ctx->current_block_id);
                    iron_strbuf_appendf(sb, ");\n");
                    break;
                }
                /* A closure shares its counted env (#190). */
                if (gt && gt->kind == IRON_TYPE_FUNC) {
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "%s(*", is_drop ? "iron_closure_release" : "iron_closure_retain");
                    emit_receiver_addr(sb, fn, ctx, ga, ctx->current_block_id);
                    iron_strbuf_appendf(sb, ");\n");
                    break;
                }
                /* A string shares counted characters (#182). */
                if (gt && (gt->kind == IRON_TYPE_STRING ||
                           (gt->kind == IRON_TYPE_NULLABLE && gt->nullable.inner &&
                            gt->nullable.inner->kind == IRON_TYPE_STRING))) {
                    bool opt = gt->kind == IRON_TYPE_NULLABLE;
                    emit_indent(sb, ind);
                    if (opt) {
                        iron_strbuf_appendf(sb, "if ((*");
                        emit_receiver_addr(sb, fn, ctx, ga, ctx->current_block_id);
                        iron_strbuf_appendf(sb, ").has_value) ");
                    }
                    iron_strbuf_appendf(sb, "%s(", is_drop ? "iron_string_release" : "iron_string_retain");
                    if (opt) iron_strbuf_appendf(sb, "&(*");
                    emit_receiver_addr(sb, fn, ctx, ga, ctx->current_block_id);
                    if (opt) iron_strbuf_appendf(sb, ").value");
                    iron_strbuf_appendf(sb, ");\n");
                    break;
                }
                /* `T?` of an owning T: T's glue on .value when has_value. */
                if (gt && gt->kind == IRON_TYPE_NULLABLE && optional_needs_glue(ctx, gt, !is_drop)) {
                    emit_ensure_optional_glue(ctx, gt, is_drop);
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "%s_%s(", emit_type_to_c(gt, ctx),
                                        is_drop ? "drop" : "copied");
                    emit_receiver_addr(sb, fn, ctx, ga, ctx->current_block_id);
                    iron_strbuf_appendf(sb, ");\n");
                    break;
                }
                /* A bounded vector / fixed-size array whose elements own
                 * something: drop or fix up data[0 .. len) (#245). */
                if (gt && gt->kind == IRON_TYPE_ARRAY && gt->array.is_bounded) {
                    if (bvec_needs_glue(ctx, gt, !is_drop)) {
                        emit_ensure_bvec_glue(ctx, gt, is_drop);
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "%s_%s(", emit_type_to_c(gt, ctx),
                                            is_drop ? "drop" : "copied");
                        emit_receiver_addr(sb, fn, ctx, ga, ctx->current_block_id);
                        iron_strbuf_appendf(sb, ");\n");
                    }
                    break;
                }
                /* A tuple whose elements own something (#450). */
                if (gt && gt->kind == IRON_TYPE_TUPLE) {
                    if (tuple_needs_glue(ctx, gt, !is_drop)) {
                        emit_ensure_tuple_glue(ctx, gt, is_drop);
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "%s_%s(", emit_type_to_c(gt, ctx),
                                            is_drop ? "drop" : "copied");
                        emit_receiver_addr(sb, fn, ctx, ga, ctx->current_block_id);
                        iron_strbuf_appendf(sb, ");\n");
                    }
                    break;
                }
                if (gt && gt->kind == IRON_TYPE_INTERFACE) {
                    if (iface_needs_glue(ctx, gt, !is_drop)) {
                        emit_ensure_iface_glue(ctx, gt, is_drop);
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "%s_%s(", emit_type_to_c(gt, ctx),
                                            is_drop ? "drop" : "copied");
                        emit_receiver_addr(sb, fn, ctx, ga, ctx->current_block_id);
                        iron_strbuf_appendf(sb, ");\n");
                    }
                    break;
                }
                /* A Box cell (an element a list write replaced): freed with
                 * its contents. */
                if (is_drop && gt && gt->kind == IRON_TYPE_OBJECT && gt->object.decl &&
                    gt->object.decl->name && gt->object.elem &&
                    strcmp(gt->object.decl->name, "Box") == 0) {
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "%s_free(", emit_type_to_c(gt, ctx));
                    emit_receiver_addr(sb, fn, ctx, ga, ctx->current_block_id);
                    iron_strbuf_appendf(sb, ");\n");
                    break;
                }
                if (gt && gt->kind == IRON_TYPE_OBJECT && gt->object.decl) {
                    struct Iron_ObjectDecl *god = gt->object.decl;
                    const char *gc = emit_type_to_c(gt, ctx);
                    bool need = is_drop ? od_needs_drop(ctx, god)
                                        : od_needs_copy_fixup(ctx, god);
                    if (need) {
                        if (is_drop) emit_ensure_drop(ctx, gc, god);
                        else         emit_ensure_copy_fixup(ctx, gc, god);
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "%s_%s(", gc, is_drop ? "drop" : "copied");
                        emit_receiver_addr(sb, fn, ctx, ga, ctx->current_block_id);
                        iron_strbuf_appendf(sb, ");\n");
                    }
                }
                break;
            }
        }

        /* The descriptor for a concrete var-interface argument contains
         * its runtime type and the address of the actual payload. */
        bool *iface_refs = NULL;
        if (instr->call.args_by_addr && ctx->iface_reg) {
            const char *cn = NULL;
            if (instr->call.func_decl) {
                cn = instr->call.func_decl->name;
            } else {
                IronLIR_ValueId fp0 = instr->call.func_ptr;
                if (fp0 != IRON_LIR_VALUE_INVALID &&
                    fp0 < (IronLIR_ValueId)arrlen(fn->value_table) &&
                    fn->value_table[fp0] &&
                    fn->value_table[fp0]->kind == IRON_LIR_FUNC_REF)
                    cn = fn->value_table[fp0]->func_ref.func_name;
            }
            IronLIR_Func *cf = cn ? emit_find_ir_func(ctx, cn) : NULL;
            for (int i = 0; cf && i < instr->call.arg_count && i < cf->param_count; i++) {
                if (!instr->call.args_by_addr[i]) continue;
                Iron_Type *pt = cf->params[i].type;
                if (!pt || pt->kind != IRON_TYPE_INTERFACE || !pt->interface.decl ||
                    !pt->interface.decl->name) continue;
                IronLIR_ValueId sv = instr->call.args[i];
                IronLIR_Instr *slot_in = (sv != IRON_LIR_VALUE_INVALID &&
                                          sv < (IronLIR_ValueId)arrlen(fn->value_table))
                                         ? fn->value_table[sv] : NULL;
                if (!slot_in) continue;
                /* The source is a binding's slot, or a place: a `var` field
                 * or an element holding the concrete object (`run(h.game)`,
                 * `run(gs[i])`), accessed directly in its own storage
                 * (#731). */
                Iron_Type *src_t = slot_in->kind == IRON_LIR_ALLOCA
                                   ? slot_in->alloca.alloc_type : emit_get_value_type(fn, sv);
                if (!src_t || src_t->kind != IRON_TYPE_OBJECT ||
                    !src_t->object.decl || !src_t->object.decl->name) continue;
                const char *iface_c = emit_mangle_name(pt->interface.decl->name, ctx->arena);
                const char *impl = src_t->object.decl->name;
                if (!iface_refs) {
                    iface_refs = iron_arena_alloc(ctx->arena, sizeof(bool) * (size_t)instr->call.arg_count,
                                                  _Alignof(bool));
                    if (!iface_refs) iron_oom_abort("var interface arguments");
                }
                iface_refs[i] = true;
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "%s _ifw%u_%d = { .tag = IRON_IFACE_REF | %s_TAG_%s, .data._iron_source = ",
                                    iface_c, (unsigned)instr->id, i, iface_c,
                                    emit_c_user_identifier(impl, ctx->arena));
                emit_receiver_addr(sb, fn, ctx, sv, ctx->current_block_id);
                iron_strbuf_appendf(sb, " };\n");
            }
        }
        /* Check for __builtin_fill(count, value) -> stack array or Iron_List_T */
        {
            IronLIR_ValueId fptr = instr->call.func_ptr;
            if (fptr != IRON_LIR_VALUE_INVALID &&
                fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                fn->value_table[fptr] != NULL &&
                fn->value_table[fptr]->kind == IRON_LIR_FUNC_REF &&
                strcmp(fn->value_table[fptr]->func_ref.func_name,
                       "__builtin_fill") == 0 &&
                instr->call.arg_count == 2) {

                /* A fill is a fixed C array only when its count is a small
                 * constant and its result does not escape (the pre-scan
                 * put it in stack_array_ids). */
                bool use_stack = false;
                int64_t fill_count = 0;
                if (iron_lir_fill_count_fits_stack(fn, instr) &&
                    get_stack_array_origin(ctx, instr->id) != IRON_LIR_VALUE_INVALID) {
                    use_stack = true;
                    fill_count = fn->value_table[instr->call.args[0]]->const_int.value;
                }

                if (use_stack) {
                    /* Emit as stack array with fill loop (constant count) */
                    const char *elem_type = "int64_t";
                    if (instr->type && instr->type->kind == IRON_TYPE_ARRAY &&
                        instr->type->array.elem)
                        elem_type = emit_type_to_c(instr->type->array.elem, ctx);
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "%s ", elem_type);
                    emit_val(sb, instr->id);
                    iron_strbuf_appendf(sb, "[%lld];\n", (long long)fill_count);
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "for (int64_t _fill_i = 0; _fill_i < %lld; _fill_i++) ",
                                         (long long)fill_count);
                    emit_val(sb, instr->id);
                    iron_strbuf_appendf(sb, "[_fill_i] = ");
                    emit_expr_to_buf(sb, instr->call.args[1], fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ";\n");
                    /* Emit companion length variable */
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "int64_t ");
                    emit_val(sb, instr->id);
                    iron_strbuf_appendf(sb, "_len = %lld;\n", (long long)fill_count);
                    /* Mark as stack array */
                    mark_stack_array(ctx, instr->id, instr->id);
                } else if (get_stack_array_origin(ctx, instr->id) != IRON_LIR_VALUE_INVALID) {
                    /* The list stays in the function and its count is not a
                     * small constant. It was an alloca of sizeof(T) * n with
                     * no check (#1919): a negative count gave a length below
                     * zero that every later bounds check accepted, a large
                     * one ran past the stack or wrapped, and a call in a
                     * loop grew the frame on every turn. The count is now
                     * evaluated once and checked, and the frame holds the
                     * elements only when there are at most
                     * IRON_FILL_STACK_MAX_COUNT of them and the call runs
                     * at most once per activation; otherwise they are in
                     * the call site's buffer `_fh<id>`, declared at the top
                     * of the function and freed when it returns. */
                    ptrdiff_t dfi = hmgeti(ctx->dyn_fill_sites, instr->id);
                    if (dfi < 0)
                        iron_ice("fill call %%%u in %s has no buffer declared",
                                 (unsigned)instr->id, fn->name ? fn->name : "?");
                    bool fill_once = ctx->dyn_fill_sites[dfi].value == 1;
                    const char *elem_type = "int64_t";
                    if (instr->type && instr->type->kind == IRON_TYPE_ARRAY &&
                        instr->type->array.elem)
                        elem_type = emit_type_to_c(instr->type->array.elem, ctx);
                    unsigned fid = (unsigned)instr->id;
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "int64_t ");
                    emit_val(sb, instr->id);
                    iron_strbuf_appendf(sb, "_len = iron_fill_count(");
                    emit_expr_to_buf(sb, instr->call.args[0], fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ", sizeof(%s), IRON_SITE);\n", elem_type);
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "%s *", elem_type);
                    emit_val(sb, instr->id);
                    iron_strbuf_appendf(sb, " = ");
                    if (fill_once) {
                        emit_val(sb, instr->id);
                        iron_strbuf_appendf(sb, "_len <= IRON_FILL_STACK_MAX_COUNT ? "
                                            "(%s *)__builtin_alloca(sizeof(%s) * (size_t)",
                                            elem_type, elem_type);
                        emit_val(sb, instr->id);
                        iron_strbuf_appendf(sb, "_len) : ");
                    }
                    iron_strbuf_appendf(sb, "(%s *)(_fh%u = iron_fill_heap(_fh%u, ",
                                        elem_type, fid, fid);
                    emit_val(sb, instr->id);
                    iron_strbuf_appendf(sb, "_len, sizeof(%s)));\n", elem_type);
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "for (int64_t _fill_i = 0; _fill_i < ");
                    emit_val(sb, instr->id);
                    iron_strbuf_appendf(sb, "_len; _fill_i++) ");
                    emit_val(sb, instr->id);
                    iron_strbuf_appendf(sb, "[_fill_i] = ");
                    emit_expr_to_buf(sb, instr->call.args[1], fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ";\n");
                    mark_stack_array(ctx, instr->id, instr->id);
                } else {
                    /* A list on the heap. The count is evaluated once and
                     * checked as above: a negative count panics here too
                     * (it gave an empty list), and one whose bytes do not
                     * fit is an allocation failure. */
                    const char *list_type = emit_type_to_c(instr->type, ctx);
                    Iron_Type *fet = (instr->type && instr->type->kind == IRON_TYPE_ARRAY)
                                     ? instr->type->array.elem : NULL;
                    const char *fet_c = fet ? emit_type_to_c(fet, ctx) : "int64_t";
                    bool fill_soa = emit_list_has_columns(ctx, instr->type) &&
                                    instr->type->array.layout_hint == 1;
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "int64_t _fill_n%u = iron_fill_count(",
                                        (unsigned)instr->id);
                    emit_expr_to_buf(sb, instr->call.args[0], fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ", sizeof(%s), IRON_SITE);\n", fet_c);
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "%s ", list_type);
                    emit_val(sb, instr->id);
                    /* A column list and an over-aligned one take their
                     * storage on the first push, once the layout is set. */
                    bool fill_reserved = !fill_soa &&
                        !(instr->type && instr->type->kind == IRON_TYPE_ARRAY &&
                          instr->type->array.storage_align);
                    if (fill_soa)
                        iron_strbuf_appendf(sb, " = %s_create_soa();\n", list_type);
                    else if (!fill_reserved)
                        iron_strbuf_appendf(sb, " = %s_create();\n", list_type);
                    else
                        iron_strbuf_appendf(sb, " = %s_create_with_capacity(_fill_n%u);\n",
                                            list_type, (unsigned)instr->id);
                    emit_list_alignment(sb, instr->id, instr->type, ind);
                    if (fill_reserved && fet &&
                        (iron_type_is_numeric(fet) || fet->kind == IRON_TYPE_BOOL)) {
                        /* Numbers and booleans have no owner to copy: they
                         * are stored straight into the reserved storage, a
                         * loop the C compiler turns into a block fill. */
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "for (int64_t _fill_i = 0; _fill_i < _fill_n%u; _fill_i++) ",
                                            (unsigned)instr->id);
                        emit_val(sb, instr->id);
                        iron_strbuf_appendf(sb, ".items[_fill_i] = ");
                        emit_expr_to_buf(sb, instr->call.args[1], fn, ctx, ctx->current_block_id, 0);
                        iron_strbuf_appendf(sb, ";\n");
                        emit_indent(sb, ind);
                        emit_val(sb, instr->id);
                        iron_strbuf_appendf(sb, ".count = _fill_n%u;\n", (unsigned)instr->id);
                        break;
                    }
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "for (int64_t _fill_i = 0; _fill_i < _fill_n%u; _fill_i++) {\n",
                                        (unsigned)instr->id);
                    /* Each element is a copy of the value with its own
                     * owner (manual 9.1, "n copies of v"): pushing the
                     * same list, string or handle n times shared one
                     * buffer between every element and the argument
                     * (use after free once any of them was dropped). */
                    emit_indent(sb, ind + 1);
                    iron_strbuf_appendf(sb, "%s _fill_v = ", fet_c);
                    emit_expr_to_buf(sb, instr->call.args[1], fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ";\n");
                    emit_copy_fixup_lvalue(sb, ind + 1, ctx, fet, "_fill_v");
                    emit_indent(sb, ind + 1);
                    iron_strbuf_appendf(sb, "%s_push(&", list_type);
                    emit_val(sb, instr->id);
                    iron_strbuf_appendf(sb, ", _fill_v);\n");
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "}\n");
                }
                break;
            }
        }

        /* ── Split collection method dispatch (Phase 47) ────────────────────
         * When a collection method (map, filter, reduce, forEach, sum) is called
         * on a split collection, emit inline per-item iteration using the _order
         * array instead of calling the Iron_List_*_method() C runtime function
         * (which only works on flat arrays). */
        {
            IronLIR_ValueId hfp = instr->call.func_ptr;
            const char *hname = (!instr->call.func_decl && hfp != IRON_LIR_VALUE_INVALID &&
                                 hfp < (IronLIR_ValueId)arrlen(fn->value_table) &&
                                 fn->value_table[hfp] &&
                                 fn->value_table[hfp]->kind == IRON_LIR_FUNC_REF)
                ? emit_resolve_func_c_name(ctx, fn->value_table[hfp]->func_ref.func_name) : NULL;
            if (emit_inline_list_hof(sb, ind, fn, ctx, instr, hname, is_hoisted)) break;
        }
        if (ctx->split_collection_ids && instr->call.arg_count >= 1) {
            IronLIR_ValueId self_arg = instr->call.args[0];
            ptrdiff_t sp_idx = hmgeti(ctx->split_collection_ids, self_arg);
            if (sp_idx >= 0) {
                /* Identify which collection method is being called */
                const char *fn_name = NULL;
                IronLIR_ValueId fptr = instr->call.func_ptr;
                if (fptr != IRON_LIR_VALUE_INVALID &&
                    fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                    fn->value_table[fptr] != NULL &&
                    fn->value_table[fptr]->kind == IRON_LIR_FUNC_REF) {
                    fn_name = emit_resolve_func_c_name(ctx, fn->value_table[fptr]->func_ref.func_name);
                }
                const char *coll_method = NULL;
                if (fn_name && strncmp(fn_name, "Iron_List_", 10) == 0) {
                    const char *suffix = strrchr(fn_name, '_');
                    if (suffix) {
                        if (strcmp(suffix, "_map") == 0) coll_method = "map";
                        else if (strcmp(suffix, "_filter") == 0) coll_method = "filter";
                        else if (strcmp(suffix, "_reduce") == 0) coll_method = "reduce";
                        else if (strcmp(suffix, "_forEach") == 0) coll_method = "forEach";
                        else if (strcmp(suffix, "_sum") == 0) coll_method = "sum";
                        else if (strcmp(suffix, "_push") == 0) coll_method = "push";   /* Phase 55: PUSH-01 */
                        else if (strcmp(suffix, "_len") == 0) coll_method = "len";     /* Phase 55: PUSH-01 (len) */
                        else if (strcmp(suffix, "_pop") == 0) coll_method = "pop";     /* Phase 55: PUSH-01 (pop) */
                        else if (strcmp(suffix, "_get") == 0) coll_method = "get";     /* Phase 55: PUSH-01 (get) */
                        else if (strcmp(suffix, "_insert") == 0) coll_method = "insert";
                        else if (strcmp(suffix, "_remove") == 0) coll_method = "remove";
                        else if (strcmp(suffix, "_clear") == 0) coll_method = "clear";
                        else if (strcmp(suffix, "_reverse") == 0) coll_method = "reverse";
                    }
                }
                if (coll_method) {
                    /* Get interface info */
                    const char *sp_iface = ctx->split_collection_ids[sp_idx].value;
                    /* push, len and clear work on the per-implementor
                     * arrays alone; every other method here walks or edits
                     * the order index. */
                    if (strcmp(coll_method, "push") != 0 && strcmp(coll_method, "len") != 0 &&
                        strcmp(coll_method, "clear") != 0)
                        emit_split_note_order_use(ctx, sp_iface);
                    if (shgeti(ctx->iface_elem_lent, sp_iface) >= 0 &&
                        (strcmp(coll_method, "push") == 0 || strcmp(coll_method, "pop") == 0 ||
                         strcmp(coll_method, "insert") == 0 || strcmp(coll_method, "remove") == 0 ||
                         strcmp(coll_method, "clear") == 0 || strcmp(coll_method, "reverse") == 0)) {
                        emit_indent(sb, ind);
                        /* (Any push and a reverse too: the element is lent
                         * by its position. The pin is on the registry of
                         * the list's buffers, emit_split.c. The pin of an
                         * element lent by value, #2310, stops only the
                         * clear here: the others take its hold along or
                         * look for it themselves.) */
                        iron_strbuf_appendf(sb, "%s(", strcmp(coll_method, "clear") == 0
                                                       ? "IRON_LIST_PIN_CHECK" : "IRON_LIST_GROW_CHECK");
                        emit_split_self_lvalue(sb, fn, ctx, self_arg);
                        iron_strbuf_appendf(sb, "._tracked);\n");
                    }
                    Iron_IfaceEntry *sp_entry = NULL;
                    if (ctx->iface_reg) {
                        for (int ri = 0; ri < (int)shlen(ctx->iface_reg->map); ri++) {
                            const char *mc2 = emit_mangle_name(
                                ctx->iface_reg->map[ri].value.iface_name, ctx->arena);
                            if (strcmp(mc2, sp_iface) == 0) {
                                sp_entry = &ctx->iface_reg->map[ri].value;
                                break;
                            }
                        }
                    }
                    if (sp_entry) {
                        /* Build the ordered item-fetch switch body.
                         * Each concrete type gets a case that wraps the sub-array item
                         * in the interface tagged union. */
                        if (strcmp(coll_method, "map") == 0 && instr->call.arg_count >= 2) {
                            /* map: create result list, iterate _order, call lambda, push */
                            const char *result_list_type = emit_type_to_c(instr->type, ctx);
                            const char *result_elem_type = (instr->type && instr->type->kind == IRON_TYPE_ARRAY && instr->type->array.elem)
                                ? emit_type_to_c(instr->type->array.elem, ctx) : "int64_t";
                            emit_indent(sb, ind);
                            if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", result_list_type);
                            emit_val(sb, instr->id);
                            iron_strbuf_appendf(sb, " = %s_create();\n", result_list_type);
                            emit_indent(sb, ind);
                            iron_strbuf_appendf(sb, "{\n");
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "typedef %s (*_SpMapFn)(void *, %s);\n",
                                result_elem_type, sp_iface);
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "_SpMapFn _sp_map_fn; iron_mem_copy(&_sp_map_fn, &");
                            emit_expr_to_buf(sb, instr->call.args[1], fn, ctx, ctx->current_block_id, 0);
                            iron_strbuf_appendf(sb, ".fn, sizeof(_sp_map_fn));\n");
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "for (int64_t _oi = 0; _oi < ");
                            emit_val(sb, self_arg);
                            iron_strbuf_appendf(sb, "._order_count; _oi++) {\n");
                            /* Build tagged union item from _order */
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "%s _sp_item;\n", sp_iface);
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "switch (");
                            emit_val(sb, self_arg);
                            iron_strbuf_appendf(sb, "._order[_oi].tag) {\n");
                            for (int ji = 0; ji < sp_entry->impl_count; ji++) {
                                Iron_IfaceImpl *impl = &sp_entry->impls[ji];
                                if (!impl->is_alive) continue;
                                const char *lower_name = emit_c_lower_user_identifier(
                                    impl->type_name, ctx->arena);
                                emit_indent(sb, ind + 3);
                                iron_strbuf_appendf(sb, "case %d: _sp_item = ", impl->tag);
                                emit_split_elem_read_open(sb, ctx, sp_iface, impl);
                                emit_val(sb, self_arg);
                                iron_strbuf_appendf(sb, ".%s_items[", lower_name);
                                emit_val(sb, self_arg);
                                iron_strbuf_appendf(sb, "._order[_oi].idx]");
                                emit_split_elem_read_close(sb, ctx, sp_iface, impl);
                                iron_strbuf_appendf(sb, "; break;\n");
                            }
                            emit_indent(sb, ind + 3);
                            iron_strbuf_appendf(sb, "default: iron_mem_set(&_sp_item, 0, sizeof(_sp_item)); break;\n");
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "}\n");
                            /* Call lambda and push result */
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "%s_push(&", result_list_type);
                            emit_val(sb, instr->id);
                            iron_strbuf_appendf(sb, ", _sp_map_fn(");
                            emit_expr_to_buf(sb, instr->call.args[1], fn, ctx, ctx->current_block_id, 0);
                            iron_strbuf_appendf(sb, ".env, _sp_item));\n");
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "}\n");
                            emit_indent(sb, ind);
                            iron_strbuf_appendf(sb, "}\n");
                            break;
                        } else if (strcmp(coll_method, "filter") == 0 && instr->call.arg_count >= 2) {
                            /* filter: create result split list, iterate _order,
                             * call predicate, conditionally push to result */
                            emit_indent(sb, ind);
                            if (!is_hoisted) iron_strbuf_appendf(sb, "Iron_SplitList_%s ", sp_iface);
                            emit_val(sb, instr->id);
                            iron_strbuf_appendf(sb, " = {0};\n");
                            /* Track result as split collection */
                            hmput(ctx->split_collection_ids, instr->id, sp_iface);
                            emit_indent(sb, ind);
                            iron_strbuf_appendf(sb, "{\n");
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "typedef bool (*_SpFilterFn)(void *, %s);\n", sp_iface);
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "_SpFilterFn _sp_filter_fn; iron_mem_copy(&_sp_filter_fn, &");
                            emit_expr_to_buf(sb, instr->call.args[1], fn, ctx, ctx->current_block_id, 0);
                            iron_strbuf_appendf(sb, ".fn, sizeof(_sp_filter_fn));\n");
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "for (int64_t _oi = 0; _oi < ");
                            emit_val(sb, self_arg);
                            iron_strbuf_appendf(sb, "._order_count; _oi++) {\n");
                            /* Build tagged union item */
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "%s _sp_item;\n", sp_iface);
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "switch (");
                            emit_val(sb, self_arg);
                            iron_strbuf_appendf(sb, "._order[_oi].tag) {\n");
                            for (int ji = 0; ji < sp_entry->impl_count; ji++) {
                                Iron_IfaceImpl *impl = &sp_entry->impls[ji];
                                if (!impl->is_alive) continue;
                                const char *lower_name = emit_c_lower_user_identifier(
                                    impl->type_name, ctx->arena);
                                emit_indent(sb, ind + 3);
                                iron_strbuf_appendf(sb, "case %d: _sp_item = ", impl->tag);
                                emit_split_elem_read_open(sb, ctx, sp_iface, impl);
                                emit_val(sb, self_arg);
                                iron_strbuf_appendf(sb, ".%s_items[", lower_name);
                                emit_val(sb, self_arg);
                                iron_strbuf_appendf(sb, "._order[_oi].idx]");
                                emit_split_elem_read_close(sb, ctx, sp_iface, impl);
                                iron_strbuf_appendf(sb, "; break;\n");
                            }
                            emit_indent(sb, ind + 3);
                            iron_strbuf_appendf(sb, "default: break;\n");
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "}\n");
                            /* Call predicate and conditionally push */
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "if (_sp_filter_fn(");
                            emit_expr_to_buf(sb, instr->call.args[1], fn, ctx, ctx->current_block_id, 0);
                            iron_strbuf_appendf(sb, ".env, _sp_item)) {\n");
                            emit_indent(sb, ind + 3);
                            iron_strbuf_appendf(sb, "switch (");
                            emit_val(sb, self_arg);
                            iron_strbuf_appendf(sb, "._order[_oi].tag) {\n");
                            for (int ji = 0; ji < sp_entry->impl_count; ji++) {
                                Iron_IfaceImpl *impl = &sp_entry->impls[ji];
                                if (!impl->is_alive) continue;
                                const char *lower_name = emit_c_lower_user_identifier(
                                    impl->type_name, ctx->arena);
                                emit_indent(sb, ind + 4);
                                /* The kept element gets its own copy: the
                                 * result list owns it (copy glue fixes up
                                 * its lists, strings and rc fields). */
                                const char *fim = emit_mangle_name(impl->type_name, ctx->arena);
                                bool fcopy = impl->decl && od_needs_copy_fixup(ctx, impl->decl);
                                iron_strbuf_appendf(sb, "case %d: { %s _fk = ", impl->tag, fim);
                                emit_val(sb, self_arg);
                                iron_strbuf_appendf(sb, ".%s_items[", lower_name);
                                emit_val(sb, self_arg);
                                iron_strbuf_appendf(sb, "._order[_oi].idx]; ");
                                if (fcopy) iron_strbuf_appendf(sb, "%s_copied(&_fk); ", fim);
                                iron_strbuf_appendf(sb, "Iron_SplitList_%s_push_%s(&", sp_iface,
                                    emit_c_user_identifier(impl->type_name, ctx->arena));
                                emit_val(sb, instr->id);
                                iron_strbuf_appendf(sb, ", _fk); } break;\n");
                            }
                            emit_indent(sb, ind + 3);
                            iron_strbuf_appendf(sb, "}\n");
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "}\n");
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "}\n");
                            emit_indent(sb, ind);
                            iron_strbuf_appendf(sb, "}\n");
                            break;
                        } else if (strcmp(coll_method, "reduce") == 0 && instr->call.arg_count >= 3) {
                            /* reduce(init, f): accumulate across all items in order */
                            const char *acc_type = emit_type_to_c(instr->type, ctx);
                            emit_indent(sb, ind);
                            if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", acc_type);
                            emit_val(sb, instr->id);
                            iron_strbuf_appendf(sb, " = ");
                            emit_expr_to_buf(sb, instr->call.args[1], fn, ctx, ctx->current_block_id, 0);
                            iron_strbuf_appendf(sb, ";\n");
                            /* The accumulator owns its value, as in the
                             * flat list's reduce (emit_inline_list_hof,
                             * #1841): a copy of the initial value to start
                             * with, and each step ends the one it replaces. */
                            char sp_acc_lv[32];
                            snprintf(sp_acc_lv, sizeof(sp_acc_lv), "%s", emit_vname(instr->id));
                            bool sp_acc_lent = iron_type_lent_part(instr->type) != NULL;
                            emit_copy_fixup_lvalue(sb, ind, ctx, instr->type, sp_acc_lv);
                            emit_indent(sb, ind);
                            iron_strbuf_appendf(sb, "{\n");
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "typedef %s (*_SpReduceFn)(void *, %s%s, %s);\n",
                                acc_type, acc_type, sp_acc_lent ? " const *" : "", sp_iface);
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "_SpReduceFn _sp_reduce_fn; iron_mem_copy(&_sp_reduce_fn, &");
                            emit_expr_to_buf(sb, instr->call.args[2], fn, ctx, ctx->current_block_id, 0);
                            iron_strbuf_appendf(sb, ".fn, sizeof(_sp_reduce_fn));\n");
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "for (int64_t _oi = 0; _oi < ");
                            emit_val(sb, self_arg);
                            iron_strbuf_appendf(sb, "._order_count; _oi++) {\n");
                            /* Build tagged union item */
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "%s _sp_item;\n", sp_iface);
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "switch (");
                            emit_val(sb, self_arg);
                            iron_strbuf_appendf(sb, "._order[_oi].tag) {\n");
                            for (int ji = 0; ji < sp_entry->impl_count; ji++) {
                                Iron_IfaceImpl *impl = &sp_entry->impls[ji];
                                if (!impl->is_alive) continue;
                                const char *lower_name = emit_c_lower_user_identifier(
                                    impl->type_name, ctx->arena);
                                emit_indent(sb, ind + 3);
                                iron_strbuf_appendf(sb, "case %d: _sp_item = ", impl->tag);
                                emit_split_elem_read_open(sb, ctx, sp_iface, impl);
                                emit_val(sb, self_arg);
                                iron_strbuf_appendf(sb, ".%s_items[", lower_name);
                                emit_val(sb, self_arg);
                                iron_strbuf_appendf(sb, "._order[_oi].idx]");
                                emit_split_elem_read_close(sb, ctx, sp_iface, impl);
                                iron_strbuf_appendf(sb, "; break;\n");
                            }
                            emit_indent(sb, ind + 3);
                            iron_strbuf_appendf(sb, "default: iron_mem_set(&_sp_item, 0, sizeof(_sp_item)); break;\n");
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "}\n");
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "%s _sp_acc = _sp_reduce_fn(", acc_type);
                            emit_expr_to_buf(sb, instr->call.args[2], fn, ctx, ctx->current_block_id, 0);
                            iron_strbuf_appendf(sb, ".env, %s", sp_acc_lent ? "&" : "");
                            emit_val(sb, instr->id);
                            iron_strbuf_appendf(sb, ", _sp_item);\n");
                            emit_end_owned_lvalue(sb, ind + 2, ctx, instr->type, sp_acc_lv);
                            emit_indent(sb, ind + 2);
                            emit_val(sb, instr->id);
                            iron_strbuf_appendf(sb, " = _sp_acc;\n");
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "}\n");
                            emit_indent(sb, ind);
                            iron_strbuf_appendf(sb, "}\n");
                            break;
                        } else if (strcmp(coll_method, "forEach") == 0 && instr->call.arg_count >= 2) {
                            /* forEach: iterate _order, call lambda on each item */
                            emit_indent(sb, ind);
                            iron_strbuf_appendf(sb, "{\n");
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "typedef void (*_SpForEachFn)(void *, %s);\n", sp_iface);
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "_SpForEachFn _sp_each_fn; iron_mem_copy(&_sp_each_fn, &");
                            emit_expr_to_buf(sb, instr->call.args[1], fn, ctx, ctx->current_block_id, 0);
                            iron_strbuf_appendf(sb, ".fn, sizeof(_sp_each_fn));\n");
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "for (int64_t _oi = 0; _oi < ");
                            emit_val(sb, self_arg);
                            iron_strbuf_appendf(sb, "._order_count; _oi++) {\n");
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "%s _sp_item;\n", sp_iface);
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "switch (");
                            emit_val(sb, self_arg);
                            iron_strbuf_appendf(sb, "._order[_oi].tag) {\n");
                            for (int ji = 0; ji < sp_entry->impl_count; ji++) {
                                Iron_IfaceImpl *impl = &sp_entry->impls[ji];
                                if (!impl->is_alive) continue;
                                const char *lower_name = emit_c_lower_user_identifier(
                                    impl->type_name, ctx->arena);
                                emit_indent(sb, ind + 3);
                                iron_strbuf_appendf(sb, "case %d: _sp_item = ", impl->tag);
                                emit_split_elem_read_open(sb, ctx, sp_iface, impl);
                                emit_val(sb, self_arg);
                                iron_strbuf_appendf(sb, ".%s_items[", lower_name);
                                emit_val(sb, self_arg);
                                iron_strbuf_appendf(sb, "._order[_oi].idx]");
                                emit_split_elem_read_close(sb, ctx, sp_iface, impl);
                                iron_strbuf_appendf(sb, "; break;\n");
                            }
                            emit_indent(sb, ind + 3);
                            iron_strbuf_appendf(sb, "default: break;\n");
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "}\n");
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "_sp_each_fn(");
                            emit_expr_to_buf(sb, instr->call.args[1], fn, ctx, ctx->current_block_id, 0);
                            iron_strbuf_appendf(sb, ".env, _sp_item);\n");
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "}\n");
                            emit_indent(sb, ind);
                            iron_strbuf_appendf(sb, "}\n");
                            break;
                        } else if (strcmp(coll_method, "sum") == 0) {
                            /* sum: not meaningful on interface arrays (no + operator) */
                            /* Emit zero-initialized result */
                            emit_indent(sb, ind);
                            if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
                            emit_val(sb, instr->id);
                            iron_strbuf_appendf(sb, " = 0;\n");
                            break;
                        } else if (strcmp(coll_method, "push") == 0 && instr->call.arg_count >= 2) {
                            /* Phase 55 / PUSH-01: .push() on interface split collection.
                             *
                             * The HIR->LIR lowering uniformly mangles array method calls to
                             * "Iron_List_<elem>_<method>", producing names like
                             * "Iron_List_Iron_Shape_push" that do not exist for interface
                             * arrays (which lower to Iron_SplitList with per-type push
                             * functions "Iron_SplitList_<Iface>_push_<Type>"). Without this
                             * branch, the call falls through to generic emission and the
                             * bogus name leaks into the generated C as an undeclared function.
                             *
                             * Two dispatch modes:
                             *   (a) pushed value has concrete object type -> emit a direct
                             *       per-type push call. Mirrors the array-literal path at
                             *       emit_c.c:~2575 and the fusion terminal at emit_fusion.c.
                             *   (b) pushed value has interface (tagged union) type -> emit a
                             *       runtime switch over the value's .tag dispatching to the
                             *       matching per-type push, reading the concrete payload out
                             *       of the tagged union's data.<TypeName> member. */
                            IronLIR_ValueId push_val = instr->call.args[1];
                            Iron_Type *et = emit_get_value_type(fn, push_val);
                            if (et && et->kind == IRON_TYPE_OBJECT && et->object.decl) {
                                /* --- Mode (a): concrete object arg --- */
                                emit_indent(sb, ind);
                                iron_strbuf_appendf(sb, "Iron_SplitList_%s_push_%s(",
                                    sp_iface, emit_c_user_identifier(
                                        et->object.decl->name, ctx->arena));
                                emit_receiver_addr(sb, fn, ctx, self_arg, ctx->current_block_id);
                                iron_strbuf_appendf(sb, ", ");
                                emit_iface_wrap_operand(sb, push_val, fn, ctx, ctx->current_block_id, 0);
                                iron_strbuf_appendf(sb, ");\n");
                                break;
                            } else if (et && et->kind == IRON_TYPE_INTERFACE) {
                                /* --- Mode (b): interface-typed arg, runtime tag dispatch --- */
                                emit_indent(sb, ind);
                                iron_strbuf_appendf(sb, "{\n");
                                emit_indent(sb, ind + 1);
                                iron_strbuf_appendf(sb, "%s _sp_push_val = ", sp_iface);
                                emit_expr_to_buf(sb, push_val, fn, ctx, ctx->current_block_id, 0);
                                iron_strbuf_appendf(sb, ";\n");
                                emit_indent(sb, ind + 1);
                                iron_strbuf_appendf(sb, "switch (_sp_push_val.tag) {\n");
                                for (int ji = 0; ji < sp_entry->impl_count; ji++) {
                                    Iron_IfaceImpl *impl = &sp_entry->impls[ji];
                                    if (!impl->is_alive) continue;
                                    /* Honor indirect (pointer-indirected) variants used for
                                     * large payloads. See emit_structs.c:278-311. */
                                    char ikey[512];
                                    snprintf(ikey, sizeof(ikey), "%s:%s",
                                             sp_iface, impl->type_name);
                                    bool is_indirect = (ctx->indirect_variants &&
                                                        shgeti(ctx->indirect_variants, ikey) >= 0);
                                    const char *impl_c = emit_c_user_identifier(
                                        impl->type_name, ctx->arena);
                                    emit_indent(sb, ind + 2);
                                    iron_strbuf_appendf(sb,
                                        "case %d: Iron_SplitList_%s_push_%s(",
                                        impl->tag, sp_iface, impl_c);
                                    emit_receiver_addr(sb, fn, ctx, self_arg, ctx->current_block_id);
                                    /* The pushed value is owned (copied for the
                                     * list): a boxed payload moves out of its box,
                                     * which is freed. */
                                    if (is_indirect)
                                        iron_strbuf_appendf(sb,
                                            ", *_sp_push_val.data.%s); iron_mem_free(_sp_push_val.data.%s); break;\n",
                                            impl_c, impl_c);
                                    else
                                        iron_strbuf_appendf(sb,
                                            ", _sp_push_val.data.%s); break;\n",
                                            impl_c);
                                }
                                emit_indent(sb, ind + 2);
                                iron_strbuf_appendf(sb, "default: break;\n");
                                emit_indent(sb, ind + 1);
                                iron_strbuf_appendf(sb, "}\n");
                                emit_indent(sb, ind);
                                iron_strbuf_appendf(sb, "}\n");
                                break;
                            }
                            /* Fall-through: pushed value has neither concrete nor interface
                             * type — defer to generic emission (will produce the legacy bogus
                             * name and fail loudly at C compile time, which is strictly
                             * better than silently miscompiling). */
                        } else if (strcmp(coll_method, "insert") == 0 ||
                                   strcmp(coll_method, "remove") == 0 ||
                                   strcmp(coll_method, "clear") == 0 ||
                                   strcmp(coll_method, "reverse") == 0) {
                            /* Generated split list helpers (emit_split.c): the
                             * list by address, an inserted concrete object wrapped
                             * into the interface. */
                            bool returns = strcmp(coll_method, "remove") == 0;
                            if (instr->call.arg_count >= 2 &&
                                (returns || strcmp(coll_method, "insert") == 0))
                                emit_debug_split_check(sb, fn, ctx, ind,
                                                       returns ? "index" : "insert",
                                                       self_arg, instr->call.args[1]);
                            emit_indent(sb, ind);
                            if (returns) {
                                if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", sp_iface);
                                emit_val(sb, instr->id);
                                iron_strbuf_appendf(sb, " = ");
                            }
                            /* `clear` runs the drop glue of the elements
                             * and then gives the list its storage back
                             * (#2009): the list that holds this one as (a
                             * part of) an element is pinned and the shared
                             * object that holds it is kept for the call,
                             * as for the call of any method that may free
                             * (the general path below, which this one
                             * leaves before). */
                            IronLIR_ValueId sc_list = IRON_LIR_VALUE_INVALID;
                            IronLIR_ValueId sc_holder = IRON_LIR_VALUE_INVALID;
                            if (strcmp(coll_method, "clear") == 0 && instr->call.self_by_addr) {
                                if (instr->call.pin_recv) sc_list = emit_elem_list(ctx, fn, self_arg, 0);
                                if (sc_list != IRON_LIR_VALUE_INVALID &&
                                    get_stack_array_origin(ctx, sc_list) != IRON_LIR_VALUE_INVALID)
                                    sc_list = IRON_LIR_VALUE_INVALID;
                                if (sc_list == IRON_LIR_VALUE_INVALID && instr->call.pin_gen_recv) {
                                    int holder_kind = 0;
                                    IronLIR_ValueId hv = emit_place_holder(fn, self_arg, &holder_kind, 0);
                                    if (hv != IRON_LIR_VALUE_INVALID && holder_kind == 2 &&
                                        emit_rc_receiver_needs_pin(fn, hv, 0))
                                        sc_holder = hv;
                                }
                            }
                            if (sc_list != IRON_LIR_VALUE_INVALID) {
                                iron_strbuf_appendf(sb, "const void *_lpb%u_0 = ", (unsigned)instr->id);
                                if (hmgeti(ctx->split_collection_ids, sc_list) >= 0) {
                                    emit_split_self_lvalue(sb, fn, ctx, sc_list);
                                    iron_strbuf_appendf(sb, "._tracked");
                                } else {
                                    iron_strbuf_appendf(sb, "(");
                                    emit_expr_to_buf(sb, sc_list, fn, ctx, ctx->current_block_id, 0);
                                    iron_strbuf_appendf(sb, ").items");
                                }
                                iron_strbuf_appendf(sb, "; uint64_t _lpg%u_0 = iron_list_pin(_lpb%u_0);\n",
                                                    (unsigned)instr->id, (unsigned)instr->id);
                                emit_indent(sb, ind);
                            }
                            if (sc_holder != IRON_LIR_VALUE_INVALID) {
                                iron_strbuf_appendf(sb, "void *_rchold%u = (void *)(", (unsigned)instr->id);
                                emit_expr_to_buf(sb, sc_holder, fn, ctx, ctx->current_block_id, 0);
                                iron_strbuf_appendf(sb, "); iron_rc_retain(_rchold%u);\n", (unsigned)instr->id);
                                emit_indent(sb, ind);
                            }
                            iron_strbuf_appendf(sb, "Iron_SplitList_%s_%s(", sp_iface, coll_method);
                            emit_receiver_addr(sb, fn, ctx, self_arg, ctx->current_block_id);
                            for (int ai = 1; ai < instr->call.arg_count; ai++) {
                                IronLIR_ValueId av = instr->call.args[ai];
                                Iron_Type *avt = emit_get_value_type(fn, av);
                                bool wrap = ai == 2 && avt && avt->kind == IRON_TYPE_OBJECT &&
                                            avt->object.decl && avt->object.decl->name;
                                iron_strbuf_appendf(sb, ", ");
                                if (wrap) iron_strbuf_appendf(sb, "%s_from_%s(", sp_iface,
                                    emit_c_user_identifier(avt->object.decl->name, ctx->arena));
                                if (wrap) emit_iface_wrap_operand(sb, av, fn, ctx, ctx->current_block_id, 0);
                                else emit_expr_to_buf(sb, av, fn, ctx, ctx->current_block_id, 0);
                                if (wrap) iron_strbuf_appendf(sb, ")");
                            }
                            iron_strbuf_appendf(sb, ");\n");
                            if (sc_list != IRON_LIR_VALUE_INVALID) {
                                emit_indent(sb, ind);
                                iron_strbuf_appendf(sb, "iron_list_unpin(_lpb%u_0, _lpg%u_0);\n",
                                                    (unsigned)instr->id, (unsigned)instr->id);
                            }
                            if (sc_holder != IRON_LIR_VALUE_INVALID) {
                                emit_indent(sb, ind);
                                iron_strbuf_appendf(sb, "iron_rc_release(_rchold%u);\n", (unsigned)instr->id);
                            }
                            break;
                        } else if (strcmp(coll_method, "len") == 0) {
                            /* Phase 55 / PUSH-01: .len() on interface split collection.
                             *
                             * Returns `_total_count` directly. The Iron_SplitList struct
                             * always emits `_total_count` (see emit_split.c:370), which
                             * is authoritative for the whole collection (sum across all
                             * per-type sub-arrays). No per-type fan-out is required.
                             *
                             * Without this branch, the call falls through to generic
                             * direct-call emission and the bogus
                             * "Iron_List_Iron_<Iface>_len" name leaks into the generated
                             * C as an undeclared function. */
                            emit_indent(sb, ind);
                            if (!is_hoisted) {
                                iron_strbuf_appendf(sb, "%s ",
                                    emit_type_to_c(instr->type, ctx));
                            }
                            emit_val(sb, instr->id);
                            iron_strbuf_appendf(sb, " = ");
                            emit_val(sb, self_arg);
                            iron_strbuf_appendf(sb, "._total_count;\n");
                            break;
                        } else if (strcmp(coll_method, "pop") == 0) {
                            /* .pop() on a list of interface values: remove of
                             * the last position (#1573). The last order entry
                             * names the last slot of its implementor's array
                             * only while the list has seen nothing but push and
                             * pop; after insert, reverse, remove or an element
                             * assignment it can name any slot, so the element
                             * leaves through the remove helper, which refills
                             * the slot and fixes the order index
                             * (emit_split.c). The prescan there stores whole
                             * objects for an interface whose lists are popped. */
                            /* (A hoisted result is declared already.) */
                            if (!is_hoisted) {
                                emit_indent(sb, ind);
                                iron_strbuf_appendf(sb, "%s ", sp_iface);
                                emit_val(sb, instr->id);
                                iron_strbuf_appendf(sb, ";\n");
                            }
                            emit_indent(sb, ind);
                            iron_strbuf_appendf(sb, "{\n");
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "Iron_SplitList_%s *_sp_pop_l = ", sp_iface);
                            emit_receiver_addr(sb, fn, ctx, self_arg, ctx->current_block_id);
                            iron_strbuf_appendf(sb, ";\n");
                            /* An empty list panics as other lists do (#418):
                             * the debug trap on the Iron line, then the
                             * runtime's "pop from an empty list" naming it. */
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "if (_sp_pop_l->_order_count <= 0) {\n");
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "iron_dbg_list_check_pop(0, IRON_SITE);\n");
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "iron_list_call_site(IRON_SITE);\n");
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb,
                                "iron_panic_index_oob(\"Iron_SplitList_%s_pop\", 0, -1, 0);\n",
                                sp_iface);
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "}\n");
                            /* (remove checks the pin: a pinned list keeps its
                             * elements, #1562. The element that is lent by
                             * value stops the program under the name the
                             * program wrote, #2310.) */
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb,
                                "IRON_LIST_HANDOUT_CHECK(_sp_pop_l->_tracked, "
                                "&_sp_pop_l->_order[_sp_pop_l->_order_count - 1], "
                                "sizeof(*_sp_pop_l->_order), \"pop\");\n");
                            emit_indent(sb, ind + 1);
                            emit_val(sb, instr->id);
                            iron_strbuf_appendf(sb,
                                " = Iron_SplitList_%s_remove(_sp_pop_l, _sp_pop_l->_order_count - 1);\n",
                                sp_iface);
                            emit_indent(sb, ind);
                            iron_strbuf_appendf(sb, "}\n");
                            break;
                        } else if (strcmp(coll_method, "get") == 0 && instr->call.arg_count >= 2) {
                            /* Phase 55 / PUSH-01: .get(i) on interface split collection.
                             *
                             * Consult _order[i] to recover the (tag, sub_index) of the
                             * element at logical index i, dispatch via a tag switch to
                             * the matching per-type sub-array, read the element, wrap
                             * it back into the interface tagged union via
                             * Iron_<Iface>_from_<Type>, and return as the result.
                             *
                             * Semantics mirror .pop() except NO count decrement and NO
                             * _order shrink — this is a pure read.
                             *
                             * Scoping (per 55-CONTEXT.md, same as pop):
                             *   - AoS implementors: full implementation.
                             *   - SoA implementors: the simple <lower>_items[idx] read
                             *     does not apply to per-field SoA storage. If ANY alive
                             *     impl is SoA, emit a defensive fallback (zero-init the
                             *     result and leave a comment) rather than miscompiling.
                             *   - Indirect variants: Iron_<Iface>_from_<Type> handles
                             *     the heap allocation internally, so passing the by-value
                             *     struct read from <lower>_items is correct regardless
                             *     of indirection. */
                            IronLIR_ValueId idx_val = instr->call.args[1];
                            const char *get_type = emit_type_to_c(instr->type, ctx);

                            /* Check for any SoA implementor — defensive fallback. */
                            bool any_soa = false;
                            for (int ji = 0; ji < sp_entry->impl_count; ji++) {
                                Iron_IfaceImpl *impl = &sp_entry->impls[ji];
                                if (!impl->is_alive) continue;
                                char soa_key_tmp[768];
                                snprintf(soa_key_tmp, sizeof(soa_key_tmp),
                                    "%s:%s", sp_iface, impl->type_name);
                                if (ctx->soa_types &&
                                    shgeti(ctx->soa_types, soa_key_tmp) >= 0) {
                                    any_soa = true;
                                    break;
                                }
                            }

                            if (!is_hoisted) {
                                emit_indent(sb, ind);
                                iron_strbuf_appendf(sb, "%s ", get_type);
                                emit_val(sb, instr->id);
                                iron_strbuf_appendf(sb, ";\n");
                            }

                            if (any_soa) {
                                /* SoA fallback: known limitation — get on split
                                 * collections whose implementors use SoA layout is
                                 * not yet supported. Zero-init the result. */
                                emit_indent(sb, ind);
                                iron_strbuf_appendf(sb, "iron_mem_set(&");
                                emit_val(sb, instr->id);
                                iron_strbuf_appendf(sb, ", 0, sizeof(");
                                emit_val(sb, instr->id);
                                iron_strbuf_appendf(sb, ")); /* SoA get not yet supported */\n");
                                break;
                            }

                            emit_indent(sb, ind);
                            iron_strbuf_appendf(sb, "{\n");
                            /* Compute index once */
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "int64_t _sp_get_i = ");
                            emit_expr_to_buf(sb, idx_val, fn, ctx, ctx->current_block_id, 0);
                            iron_strbuf_appendf(sb, ";\n");
                            /* Bounds check, as for other lists (#418). */
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "if ((uint64_t)_sp_get_i >= (uint64_t)");
                            emit_val(sb, self_arg);
                            iron_strbuf_appendf(sb, "._order_count) {\n");
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "iron_dbg_list_check_index(");
                            emit_val(sb, self_arg);
                            iron_strbuf_appendf(sb, "._order_count, _sp_get_i, IRON_SITE);\n");
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "iron_list_call_site(IRON_SITE);\n");
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb,
                                "iron_panic_index_oob(\"Iron_SplitList_%s_get\", 0, _sp_get_i, ", sp_iface);
                            emit_val(sb, self_arg);
                            iron_strbuf_appendf(sb, "._order_count);\n");
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "}\n");
                            /* Tag switch over _order[_sp_get_i].tag */
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "switch (");
                            emit_val(sb, self_arg);
                            iron_strbuf_appendf(sb, "._order[_sp_get_i].tag) {\n");
                            for (int ji = 0; ji < sp_entry->impl_count; ji++) {
                                Iron_IfaceImpl *impl = &sp_entry->impls[ji];
                                if (!impl->is_alive) continue;
                                /* Lowercase type name for sub-array field access */
                                const char *lower_name = emit_c_lower_user_identifier(
                                    impl->type_name, ctx->arena);
                                emit_indent(sb, ind + 2);
                                iron_strbuf_appendf(sb, "case %d: ", impl->tag);
                                emit_val(sb, instr->id);
                                iron_strbuf_appendf(sb, " = ");
                                emit_split_elem_read_open(sb, ctx, sp_iface, impl);
                                emit_val(sb, self_arg);
                                iron_strbuf_appendf(sb, ".%s_items[", lower_name);
                                emit_val(sb, self_arg);
                                iron_strbuf_appendf(sb, "._order[_sp_get_i].idx]");
                                emit_split_elem_read_close(sb, ctx, sp_iface, impl);
                                iron_strbuf_appendf(sb, "; break;\n");
                            }
                            emit_indent(sb, ind + 2);
                            iron_strbuf_appendf(sb, "default: iron_mem_set(&");
                            emit_val(sb, instr->id);
                            iron_strbuf_appendf(sb, ", 0, sizeof(");
                            emit_val(sb, instr->id);
                            iron_strbuf_appendf(sb, ")); break;\n");
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "}\n");
                            emit_indent(sb, ind);
                            iron_strbuf_appendf(sb, "}\n");
                            break;
                        }
                    }
                }
            }
        }

        /* list.contains(v) / list.sort(): need element equality / ordering,
         * which the generic Iron_List_<T> macros cannot provide, so emit them
         * here from the element type (the checker restricts both to
         * numeric, Bool and String elements). */
        if (emit_list_contains_or_sort(sb, instr, fn, ctx, ind, is_hoisted)) break;

        /* Bounded-vector methods beyond push / len (pop, clear, remove,
         * insert, reverse, contains, sort), emitted on the Iron_BVec struct. */
        if (emit_bvec_method(sb, instr, fn, ctx, ind, is_hoisted)) break;

        /* Phase 23 VEC-01: bounded-vector method interception.
         * hir_to_lir.c generates `CALL Iron_List_<elem>_<method>(&bv, ...)` for
         * `bv.<method>(...)` on any IRON_TYPE_ARRAY receiver.  When the first
         * argument's type is bounded (is_bounded=true), the receiver is an
         * `Iron_BVec_T_N` struct — calling Iron_List_T_<method> on it is a C type
         * error.  Intercept push and len here; emit inline codegen instead. */
        {
            const char *bv_callee = NULL;
            IronLIR_ValueId bv_fptr = instr->call.func_ptr;
            if (bv_fptr != IRON_LIR_VALUE_INVALID &&
                bv_fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                fn->value_table[bv_fptr] != NULL &&
                fn->value_table[bv_fptr]->kind == IRON_LIR_FUNC_REF) {
                bv_callee = fn->value_table[bv_fptr]->func_ref.func_name;
            }
            if (bv_callee && instr->call.arg_count >= 1) {
                size_t clen = strlen(bv_callee);
                /* Detect _push or _len suffix */
                bool is_push_call = (clen >= 5 &&
                                     strcmp(bv_callee + clen - 5, "_push") == 0);
                bool is_len_call  = (clen >= 4 &&
                                     strcmp(bv_callee + clen - 4, "_len") == 0);
                if (is_push_call || is_len_call) {
                    Iron_Type *recv_t = emit_get_value_type(fn, instr->call.args[0]);
                    if (recv_t && recv_t->kind == IRON_TYPE_ARRAY &&
                        recv_t->array.is_bounded && recv_t->array.size >= 0) {
                        if (is_push_call && instr->call.arg_count >= 2) {
                            int N = recv_t->array.size;
                            /* Bounded vecs are value types (structs): push
                             * through the receiver's storage (a slot, or a
                             * field reached through a pointer) so the write
                             * sticks; a loaded copy lost it. */
                            emit_indent(sb, ind);
                            iron_strbuf_appendf(sb, "{\n");
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "%s *_bv = ",
                                                emit_type_to_c(recv_t, ctx));
                            /* (The index of a vector that is an element
                             * of another one is checked here, after the
                             * value pushed was made: #2483.) */
                            ctx->place_addr_checked++;
                            emit_receiver_addr(sb, fn, ctx, instr->call.args[0],
                                               ctx->current_block_id);
                            ctx->place_addr_checked--;
                            iron_strbuf_appendf(sb, ";\n");
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb,
                                "if (_bv->len >= %d) iron_panic_bvec_oob(IRON_SITE,"
                                " (int64_t)_bv->len, (int64_t)%d);\n", N, N);
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "_bv->data[_bv->len] = ");
                            emit_inline_elem_value(sb, recv_t->array.elem, instr->call.args[1],
                                                   fn, ctx, ctx->current_block_id);
                            iron_strbuf_appendf(sb, ";\n");
                            emit_indent(sb, ind + 1);
                            iron_strbuf_appendf(sb, "_bv->len += 1;\n");
                            emit_indent(sb, ind);
                            iron_strbuf_appendf(sb, "}\n");
                            break;  /* skip standard CALL emission */
                        } else if (is_len_call) {
                            /* result = (int64_t)bv.len; */
                            bool is_v = (instr->type == NULL ||
                                         instr->type->kind == IRON_TYPE_VOID);
                            emit_indent(sb, ind);
                            if (!is_v) {
                                if (!is_hoisted)
                                    iron_strbuf_appendf(sb, "%s ",
                                        emit_type_to_c(instr->type, ctx));
                                emit_val(sb, instr->id);
                                iron_strbuf_appendf(sb, " = (int64_t)");
                                emit_expr_to_buf(sb, instr->call.args[0], fn, ctx,
                                                 ctx->current_block_id, 0);
                                iron_strbuf_appendf(sb, ".len;\n");
                            }
                            break;  /* skip standard CALL emission */
                        }
                    }
                }
            }
        }

        /* `xs.len()` on a dynamic list reads the count field in place
         * instead of calling the out-of-line Iron_List_<T>_len: an opaque
         * call in a loop condition makes clang reload and recheck the count
         * on every iteration and blocks vectorization of
         * `while i < xs.len() { ... xs[i] ... }`. The receiver expression
         * is exactly the one the call would have been handed. */
        if (emit_inline_list_len(sb, instr, fn, ctx, ind, is_hoisted)) break;
        if (emit_inline_string_accessor(sb, instr, fn, ctx, ind, is_hoisted)) break;

        bool is_void = (instr->type == NULL ||
                        instr->type->kind == IRON_TYPE_VOID);

        /* Phase 22 READ-08: sret call-site transformation.
         * If the callee is a readonly function returning a fixed-size array,
         * emit: `T_array _vN_sret; callee(&_vN_sret, args...);` and bind the
         * result id to `_vN_sret` instead of assigning from return value.
         * Look up callee by IR name in the LIR module to check is_readonly +
         * return_type (Pitfall 6: both decl and call sites must agree on ABI). */
        {
            const char *callee_ir_name = emit_direct_callee_name(fn, instr);
            if (callee_ir_name) {
                const IronLIR_Func *callee_fn = emit_find_lir_func_by_name(ctx, callee_ir_name);
                if (emit_func_use_sret(callee_fn)) {
                    /* sret call: declare stack slot, call with &slot as first arg */
                    const char *array_c_type = emit_type_to_c(callee_fn->return_type, ctx);
                    if (!is_hoisted) {
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "%s ", array_c_type);
                        emit_val(sb, instr->id);
                        iron_strbuf_appendf(sb, ";\n");
                    }
                    /* Emit the call: callee_c(&_vID, args...) */
                    emit_indent(sb, ind);
                    const char *callee_c_name;
                    if (instr->call.func_decl) {
                        Iron_FuncDecl *fd2 = instr->call.func_decl;
                        callee_c_name = (fd2->is_extern && fd2->extern_c_name)
                            ? fd2->extern_c_name
                            : emit_mangle_func_name(fd2->name, ctx->arena);
                    } else {
                        callee_c_name = emit_resolve_func_c_name(ctx, callee_ir_name);
                    }
                    iron_strbuf_appendf(sb, "%s(&", callee_c_name);
                    emit_val(sb, instr->id);
                    for (int ai = 0; ai < instr->call.arg_count; ai++) {
                        iron_strbuf_appendf(sb, ", ");
                        emit_expr_to_buf(sb, instr->call.args[ai], fn, ctx,
                                         ctx->current_block_id, 0);
                    }
                    iron_strbuf_appendf(sb, ");\n");
                    break;
                }
            }
        }

        /* Receiver provenance (#542): the callee takes the address of (a part
         * of) its receiver; hand it the receiver's generation. Nothing runs
         * between this store and the call. */
        /* List element borrows (#543): pin the list of every element
         * pointer argument (and of an element receiver the callee might
         * outgrow) for the call; the pointer gets the pin's generation. */
        bool small_pins[16] = { false };
        int small_kinds[16] = { 0 };
        bool small_opts[16] = { false };
        bool *lpinned = small_pins;
        bool *lopt = small_opts;
        int *vkind = small_kinds;
        if (instr->call.arg_count > 16) {
            size_t n = (size_t)instr->call.arg_count;
            lpinned = iron_arena_alloc(ctx->arena, n * sizeof(*lpinned), _Alignof(bool));
            lopt = iron_arena_alloc(ctx->arena, n * sizeof(*lopt), _Alignof(bool));
            vkind = iron_arena_alloc(ctx->arena, n * sizeof(*vkind), _Alignof(int));
            if (!lpinned || !lopt || !vkind) iron_oom_abort("argument pins");
            memset(lopt, 0, n * sizeof(*lopt));
        }
        for (int i = 0; i < instr->call.arg_count; i++) {
            IronLIR_ValueId av = instr->call.args[i];
            IronLIR_ValueId lv = IRON_LIR_VALUE_INVALID;
            /* A pointer into the payload of a narrowed binding that can
             * change (or the receiver's generation handed to a method that
             * takes &self there) lives for the call only, like an element
             * pointer: a copy the callee keeps must not outlive the next
             * assignment to the binding. */
            bool narrowed = false;
            if (instr->call.self_by_addr && i == 0) {
                if (instr->call.pin_recv) lv = emit_elem_list(ctx, fn, av, 0);
                if (lv == IRON_LIR_VALUE_INVALID && instr->call.pass_self_gen)
                    narrowed = emit_place_in_changeable_narrowed(fn, ctx, av, 0);
            } else if (instr->call.var_scopes && instr->call.var_scopes[i] >= 0) {
                lv = emit_elem_list(ctx, fn, av, 0);
                narrowed = emit_place_in_changeable_narrowed(fn, ctx, av, 0);
                if (iface_refs && iface_refs[i]) narrowed = true;
            } else {
                IronLIR_Instr *ad = emit_lent_addr_arg(fn, av, &lopt[i]);
                if (ad) {
                    lv = emit_elem_list(ctx, fn, ad->addr_of.target, 0);
                    if (lv == IRON_LIR_VALUE_INVALID)
                        narrowed = emit_place_in_changeable_narrowed(fn, ctx, ad->addr_of.target, 0);
                }
            }
            if (lv == IRON_LIR_VALUE_INVALID && !narrowed) continue;
            lpinned[i] = true;
            emit_indent(sb, ind);
            if (lv == IRON_LIR_VALUE_INVALID ||
                get_stack_array_origin(ctx, lv) != IRON_LIR_VALUE_INVALID) {
                /* A list the optimizer keeps as a stack array never moves,
                 * but the pointer still lives only for the call, whatever
                 * the list's representation (the same program must behave
                 * the same at every optimization level). A narrowed place
                 * inside a list element is in the list's buffer like any
                 * other: that list is pinned below. */
                iron_strbuf_appendf(sb, "const void *_lpb%u_%d = NULL; uint64_t _lpg%u_%d = iron_list_pin(NULL);\n",
                                    (unsigned)instr->id, i, (unsigned)instr->id, i);
                continue;
            }
            iron_strbuf_appendf(sb, "const void *_lpb%u_%d = ", (unsigned)instr->id, i);
            if (hmgeti(ctx->split_collection_ids, lv) >= 0) {
                /* The registry of the split list's buffers stands for it
                 * (emit_split.c): the list's own address would miss a free
                 * of the list by the container it is in (#1562). */
                emit_split_self_lvalue(sb, fn, ctx, lv);
                iron_strbuf_appendf(sb, "._tracked");
            } else {
                iron_strbuf_appendf(sb, "(");
                emit_expr_to_buf(sb, lv, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ").items");
            }
            iron_strbuf_appendf(sb, "; uint64_t _lpg%u_%d = iron_list_pin(_lpb%u_%d);\n",
                                (unsigned)instr->id, i, (unsigned)instr->id, i);
            /* The element of a list of interface values is lent by the
             * address of its list and its position (IronIfaceRow), so the
             * list itself has to stay where it is too: the storage that
             * holds it is kept like that of any place lent by address
             * (#1575). An element of any other list is lent by its address
             * in the list's buffer, which the pin above keeps. A receiver
             * is resolved to its implementor's array when the method is
             * entered and not read through the list again. */
            if (hmgeti(ctx->split_collection_ids, lv) >= 0 &&
                !(instr->call.self_by_addr && i == 0))
                vkind[i] = emit_pin_place_storage(sb, ind, fn, ctx, instr, i, lv);
        }
        /* A field or element handed to a `var` parameter by address: the
         * list it is in is pinned, the heap, arena or pointed-to value it
         * is in keeps its generation pinned, and the rc object is retained
         * for the call, so the callee cannot move or end the storage it mutates. */
        for (int i = 0; instr->call.args_by_addr && i < instr->call.arg_count; i++) {
            if (!instr->call.args_by_addr[i] || lpinned[i]) continue;
            IronLIR_ValueId av = instr->call.args[i];
            IronLIR_Instr *ad = emit_def_instr(fn, av);
            if (!ad || ad->kind == IRON_LIR_ALLOCA) continue;
            vkind[i] = emit_pin_place_storage(sb, ind, fn, ctx, instr, i, av);
        }
        bool rc_pin = instr->call.self_by_addr && instr->call.arg_count > 0 &&
                      emit_rc_receiver_needs_pin(fn, instr->call.args[0], 0);
        /* A receiver that is a part of an object behind such a handle
         * (`h.p.bump()`, #2007): a callee that may free could replace the
         * handle, which frees the object its receiver is in. The call
         * holds a reference to the object, as for the handle itself. */
        IronLIR_ValueId rc_holder = IRON_LIR_VALUE_INVALID;
        if (instr->call.self_by_addr && instr->call.arg_count > 0 && !rc_pin &&
            instr->call.pin_gen_recv && !lpinned[0]) {
            int holder_kind = 0;
            IronLIR_ValueId hv = emit_place_holder(fn, instr->call.args[0], &holder_kind, 0);
            if (hv != IRON_LIR_VALUE_INVALID && holder_kind == 2 &&
                emit_rc_receiver_needs_pin(fn, hv, 0))
                rc_holder = hv;
        }
        /* Receiver pins: a receiver reached through a heap or arena handle
         * or a checked pointer, when the callee might free or reset. */
        bool gen_pin = instr->call.self_by_addr && instr->call.pin_gen_recv &&
                       instr->call.arg_count > 0 && !lpinned[0] &&
                       (emit_val_is_any_fat_ptr(fn, instr->call.args[0]) ||
                        emit_val_is_checked_ptr_typed(fn, instr->call.args[0]));
        bool iface_pin = instr->call.self_by_addr && instr->call.pin_iface_recv &&
                         instr->call.arg_count > 0;
        /* A method that changes its receiver, called on an element of a
         * list of interface values lent by position, while a round of a
         * `for` loop over the list reads a copy of that element (#2218):
         * the round reads what the method left (IRON_ROUND_REFRESH after
         * the call), and a round that starts under the method finds the
         * receiver pinned and reads the element where it is. So every such
         * call on an interface some round holds an element of pins its
         * receiver, whatever its callee may do. */
        bool round_recv = false;
        if (instr->call.self_by_addr && instr->call.arg_count > 0) {
            Iron_Type *receiver = emit_get_value_type(fn, instr->call.args[0]);
            if (receiver && receiver->kind == IRON_TYPE_PTR) receiver = receiver->ptr.pointee;
            const char *iface = receiver && receiver->kind == IRON_TYPE_INTERFACE ? emit_type_to_c(receiver, ctx) : NULL;
            bool projected = iface && shgeti(ctx->iface_elem_lent, iface) >= 0;
            round_recv = projected && shgeti(ctx->iface_elem_round, iface) >= 0;
            iface_pin = iface_pin || round_recv;
            if (iface_pin) {
                emit_indent(sb, ind);
                /* An element lent by position is pinned as a row, at its
                 * slot in its implementor's array (iron_recv_pin_at). */
                iron_strbuf_appendf(sb, "int _ipr%u = 0; const void *_ipin%u = ", (unsigned)instr->id, (unsigned)instr->id);
                if (projected) iron_strbuf_appendf(sb, "%s_pin_row(", iface);
                emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                if (projected) iron_strbuf_appendf(sb, ", &_ipr%u)", (unsigned)instr->id);
                iron_strbuf_appendf(sb, "; iron_recv_pin_at(_ipin%u, _ipr%u);\n", (unsigned)instr->id, (unsigned)instr->id);
            }
            if (round_recv) {
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "const void *_irow%u = %s_view_place(", (unsigned)instr->id, iface);
                emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                iron_strbuf_appendf(sb, ");\n");
            }
        }
        /* Optional pins (#2336): an operand given by address that lies in
         * the value of an optional place other code can reach. The place
         * is pinned by the address of its flag for the call, and a write
         * that leaves it null stops the program (IRON_OPT_PIN_CHECK).
         * An element of a bounded vector on the way is pinned by the
         * address of the vector's length and its index (#2483): an
         * operation that leaves the length at or below the index stops
         * the program at the same check. An argument that is a pointer
         * made from the place where the argument is written (`*T`, `?*T`)
         * is held to its vectors as well, and its indexes are checked
         * again here: a later operand of the call may have shortened a
         * vector since the pointer was made. */
        int opt_pins = 0;
        for (int i = 0; i < instr->call.arg_count; i++) {
            bool by_addr = (instr->call.self_by_addr && i == 0) ||
                           (instr->call.args_by_addr && instr->call.args_by_addr[i]);
            bool marked = i >= 64 || (instr->call.pin_opt_mask & ((uint64_t)1 << i));
            IronLIR_ValueId place = instr->call.args[i];
            if (!by_addr) {
                bool optional_ptr = false;
                IronLIR_Instr *ad = emit_lent_addr_arg(fn, place, &optional_ptr);
                if (!ad) continue;
                place = ad->addr_of.target;
            } else if (!marked) {
                continue;
            }
            IronLIR_ValueId element = IRON_LIR_VALUE_INVALID;
            for (IronLIR_ValueId ov = iron_lir_pinned_place_below(fn, place, &element);
                 ov != IRON_LIR_VALUE_INVALID && emit_vid_is_storage_path(fn, ov);
                 ov = iron_lir_pinned_place_below(fn, ov, &element)) {
                if (element == IRON_LIR_VALUE_INVALID) {
                    /* (The value of an optional behind a pointer argument
                     * is #2806.) */
                    if (!by_addr) continue;
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "const void *_opin%u_%d = &(*", (unsigned)instr->id, opt_pins);
                    emit_receiver_addr(sb, fn, ctx, ov, ctx->current_block_id);
                    iron_strbuf_appendf(sb, ").has_value; iron_opt_pin(_opin%u_%d);\n",
                                        (unsigned)instr->id, opt_pins);
                    opt_pins++;
                    continue;
                }
                IronLIR_Instr *ed = emit_def_instr(fn, element);
                if (!ed || ed->kind != IRON_LIR_GET_INDEX) break;
                emit_indent(sb, ind);
                if (!marked) {
                    iron_strbuf_appendf(sb, "(void)iron_bounds_idx(");
                    emit_expr_to_buf(sb, ed->index.index, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ", (int64_t)(*");
                    emit_receiver_addr(sb, fn, ctx, ov, ctx->current_block_id);
                    iron_strbuf_appendf(sb, ").len, IRON_SITE);\n");
                    continue;
                }
                iron_strbuf_appendf(sb, "const void *_opin%u_%d = &(*", (unsigned)instr->id, opt_pins);
                emit_receiver_addr(sb, fn, ctx, ov, ctx->current_block_id);
                iron_strbuf_appendf(sb, ").len; iron_bvec_pin(_opin%u_%d, iron_bounds_idx(",
                                    (unsigned)instr->id, opt_pins);
                emit_expr_to_buf(sb, ed->index.index, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ", (int64_t)*(const uint32_t *)_opin%u_%d, IRON_SITE));\n",
                                    (unsigned)instr->id, opt_pins);
                opt_pins++;
            }
        }
        if (gen_pin) {
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "uint64_t _gpin%u = (", (unsigned)instr->id);
            emit_expr_to_buf(sb, instr->call.args[0], fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ").gen; iron_gen_pin(_gpin%u);\n", (unsigned)instr->id);
        }
        if (rc_pin) {
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "void *_rcpin%u = (void *)(", (unsigned)instr->id);
            emit_expr_to_buf(sb, instr->call.args[0], fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, "); iron_rc_retain(_rcpin%u);\n", (unsigned)instr->id);
        }
        if (rc_holder != IRON_LIR_VALUE_INVALID) {
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "void *_rchold%u = (void *)(", (unsigned)instr->id);
            emit_expr_to_buf(sb, rc_holder, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, "); iron_rc_retain(_rchold%u);\n", (unsigned)instr->id);
        }
        if (emit_call_hands_var_gens(instr)) {
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "const uint64_t _vgen%u[%d] = {", (unsigned)instr->id, instr->call.arg_count);
            for (int i = 0; i < instr->call.arg_count; i++) {
                if (instr->call.var_scopes[i] < 0) continue;
                if (i < 64 && (instr->call.var_nogen_mask >> i) & 1) continue;
                g_addr_scope = instr->call.var_scopes[i];
                iron_strbuf_appendf(sb, "[%d] = ", i);
                if (lpinned[i]) iron_strbuf_appendf(sb, "_lpg%u_%d", (unsigned)instr->id, i);
                else emit_place_gen(sb, fn, ctx, instr->call.args[i], 0);
                iron_strbuf_appendf(sb, ", ");
            }
            iron_strbuf_appendf(sb, "}; iron_stk.var_gens = _vgen%u;\n", (unsigned)instr->id);
        }
        if (instr->call.pass_self_gen && instr->call.arg_count > 0) {
            g_addr_scope = instr->call.recv_scope;
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "iron_self_gen = ");
            if (lpinned[0])
                iron_strbuf_appendf(sb, "_lpg%u_0", (unsigned)instr->id);
            else
                emit_container_gen(sb, fn, ctx, instr->call.args[0], 0);
            iron_strbuf_appendf(sb, ";\n");
            /* A method dispatched on a place of interface type runs on the
             * payload of the value the place holds now: a pointer it makes
             * into `self` is good until the place takes another value or
             * the storage of the place ends, whichever is first, which is
             * the payload generation of the place (#2105; the generation
             * of the place itself outlives the value). A value that only
             * refers to a concrete object (a `var` parameter given one)
             * cannot take another implementor, and an element of a list
             * lent for this call ends with the call. An element lent by
             * position is known by its place in its implementor's array,
             * as its receiver pin is. */
            Iron_Type *srt = emit_get_value_type(fn, instr->call.args[0]);
            if (srt && srt->kind == IRON_TYPE_PTR) srt = srt->ptr.pointee;
            if (srt && srt->kind == IRON_TYPE_INTERFACE && !lpinned[0]) {
                const char *sic = emit_type_to_c(srt, ctx);
                bool rows = shgeti(ctx->iface_elem_lent, sic) >= 0;
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "{ %s *_pl%u = (%s *)(", sic, (unsigned)instr->id, sic);
                emit_receiver_addr(sb, fn, ctx, instr->call.args[0], ctx->current_block_id);
                iron_strbuf_appendf(sb, "); if (!(_pl%u->tag & IRON_IFACE_REF)) iron_self_gen = "
                                        "iron_payload_gen%s(", (unsigned)instr->id, rows ? "_at" : "");
                if (rows) iron_strbuf_appendf(sb, "%s_pin_place(_pl%u)", sic, (unsigned)instr->id);
                else iron_strbuf_appendf(sb, "_pl%u", (unsigned)instr->id);
                if (rows) iron_strbuf_appendf(sb, ", iron_self_gen, _pl%u->tag == IRON_IFACE_ROW); }\n", (unsigned)instr->id);
                else iron_strbuf_appendf(sb, ", iron_self_gen); }\n");
            }
        }
        /* Determine if this is a true C extern call — only those need Iron_String
         * arguments converted to const char* via iron_string_cstr().
         * Stdlib stubs (extern but no extern_c_name) expect Iron_String directly. */
        bool is_extern_call = false;
        if (instr->call.func_decl && instr->call.func_decl->is_extern &&
            instr->call.func_decl->extern_c_name) {
            is_extern_call = true;
        } else if (!instr->call.func_decl) {
            /* Indirect call: check if the FUNC_REF target is extern */
            IronLIR_ValueId fptr = instr->call.func_ptr;
            if (fptr != IRON_LIR_VALUE_INVALID &&
                fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                fn->value_table[fptr] != NULL &&
                fn->value_table[fptr]->kind == IRON_LIR_FUNC_REF) {
                const char *ref_name = fn->value_table[fptr]->func_ref.func_name;
                for (int fi = 0; fi < ctx->module->func_count; fi++) {
                    if (strcmp(ctx->module->funcs[fi]->name, ref_name) == 0 &&
                        ctx->module->funcs[fi]->is_extern &&
                        ctx->module->funcs[fi]->extern_c_name) {
                        is_extern_call = true;
                        break;
                    }
                }
            }
        }

        bool c_optional_ptr = is_extern_call && emit_optional_void_ptr(instr->type);
        bool c_string_result = is_extern_call && emit_extern_string_result(instr->type);
        emit_indent(sb, ind);
        if (c_optional_ptr) {
            iron_strbuf_appendf(sb, "void *_cptr%u = ", (unsigned)instr->id);
        } else if (c_string_result) {
            iron_strbuf_appendf(sb, "const char *_cstr%u = ", (unsigned)instr->id);
        } else if (!is_void) {
            if (!is_hoisted) {
                iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
            }
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, " = ");
        }

        bool has_env_arg = false;  /* set true when closure .env is emitted as first arg */
        EmitDebugListCall dbg_list = { 0 };
        if (g_emit_line_directives && instr->call.self_by_addr && !instr->call.func_decl)
            dbg_list.method = emit_debug_list_method(fn, ctx, instr, &dbg_list.split);
        dbg_list.call_at = (size_t)-1;
        if (instr->call.func_decl) {
            /* Direct call: use the mangled function name */
            Iron_FuncDecl *fd = instr->call.func_decl;
            if (fd->is_extern && fd->extern_c_name) {
                iron_strbuf_appendf(sb, "%s(", fd->extern_c_name);
            } else {
                iron_strbuf_appendf(sb, "%s(", emit_mangle_func_name(fd->name, ctx->arena));
            }
        } else {
            /* Indirect call: check if func_ptr is a FUNC_REF — if so, emit
             * a direct call to avoid the invalid (void (*)(...)) cast pattern. */
            IronLIR_ValueId fptr = instr->call.func_ptr;
            bool emitted_direct = false;
            if (fptr != IRON_LIR_VALUE_INVALID &&
                fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                fn->value_table[fptr] != NULL &&
                fn->value_table[fptr]->kind == IRON_LIR_FUNC_REF) {
                /* Direct call via known function name — honor extern_c_name */
                const char *c_name = emit_resolve_func_c_name(
                    ctx, fn->value_table[fptr]->func_ref.func_name);
                if (dbg_list.method) dbg_list.call_at = sb->len;
                iron_strbuf_appendf(sb, "%s(", c_name);
                emitted_direct = true;
                /* An intrinsic helper macro that builds a value of the
                 * call's type (a view, list, optional, StringBuilder)
                 * takes that C type first (runtime/iron_intrinsics.h). */
                if (strncmp(c_name, "iron_t_", 7) == 0) {
                    iron_strbuf_appendf(sb, "%s",
                        (instr->type && instr->type->kind != IRON_TYPE_VOID)
                            ? emit_type_to_c(instr->type, ctx) : "void");
                    has_env_arg = true;
                }
            }
            if (!emitted_direct) {
                /* True indirect call through an Iron_Closure value.
                 * Dispatch through .fn with .env as the first argument.
                 * All IRON_TYPE_FUNC values are now Iron_Closure fat pointers. */
                const char *ret_c = (instr->type && instr->type->kind != IRON_TYPE_VOID)
                    ? emit_type_to_c(instr->type, ctx)
                    : "void";
                /* Check if fptr value has IRON_TYPE_FUNC type (Iron_Closure).
                 * If so, dispatch through .fn field passing .env as first arg.
                 * fptr_instr may be NULL for synthetic param values — check the
                 * function's param type array in that case. */
                bool is_closure_call = false;
                if (fptr != IRON_LIR_VALUE_INVALID &&
                    fptr < (IronLIR_ValueId)arrlen(fn->value_table)) {
                    IronLIR_Instr *fptr_instr = fn->value_table[fptr];
                    if (fptr_instr && fptr_instr->type &&
                        fptr_instr->type->kind == IRON_TYPE_FUNC) {
                        is_closure_call = true;
                    }
                    /* Synthetic param values have NULL backing instruction.
                     * Param value IDs are assigned sequentially: param 0 → ID 1,
                     * param 1 → ID 2, etc. Check the function's param type array. */
                    if (!fptr_instr && fn->params &&
                        fptr >= 1 && fptr <= (IronLIR_ValueId)fn->param_count) {
                        int pi = (int)(fptr - 1);
                        if (fn->params[pi].type &&
                            fn->params[pi].type->kind == IRON_TYPE_FUNC) {
                            is_closure_call = true;
                        }
                    }
                }
                if (is_closure_call) {
                    /* All lifted lambda functions use a uniform calling convention:
                     * fn(void *_env, arg0, arg1, ...). Always pass closure.env as
                     * the first argument, regardless of capture count. Non-capturing
                     * closures have env=NULL and their lifted function ignores it.
                     *
                     * This holds for EVERY Iron_Closure value, no matter which
                     * instruction produced it. The previous producer-kind gate
                     * (MAKE_CLOSURE / LOAD / GET_FIELD / synthetic param) left
                     * closure values that arrive via other producers — most
                     * visibly a CALL result returned through a second function
                     * hop (`val f = build(); f()`) — on a dead fallback that
                     * degraded the dispatch to `((void (*)(void))v.fn)()` and
                     * produced invalid C for non-void closures. Dispatch
                     * env-first unconditionally instead. */
                    /* The cast spells the lambda's real prototype: calling
                     * a fixed-arity function through a `...` pointer is
                     * undefined, and on Apple arm64 variadic arguments go
                     * on the stack while the callee reads registers. */
                    Iron_Type *cft = NULL;
                    if (fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                        fn->value_table[fptr] && fn->value_table[fptr]->type &&
                        fn->value_table[fptr]->type->kind == IRON_TYPE_FUNC)
                        cft = fn->value_table[fptr]->type;
                    else if (fptr >= 1 && fptr <= (IronLIR_ValueId)fn->param_count &&
                             fn->params[fptr - 1].type &&
                             fn->params[fptr - 1].type->kind == IRON_TYPE_FUNC)
                        cft = fn->params[fptr - 1].type;
                    iron_strbuf_appendf(sb, "((%s (*)(void*", ret_c);
                    if (cft) {
                        for (int pi = 0; pi < cft->func.param_count; pi++) {
                            Iron_Type *pt = cft->func.param_types[pi];
                            iron_strbuf_appendf(sb, ", %s%s", pt ? emit_type_to_c(pt, ctx) : "void*",
                                                iron_type_lent_part(pt) ||
                                                iron_func_type_lends_source(cft, pi) ? " const *" : "");
                        }
                    } else {
                        iron_strbuf_appendf(sb, ", ...");
                    }
                    iron_strbuf_appendf(sb, "))");
                    emit_expr_to_buf(sb, fptr, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ".fn)(");
                    emit_expr_to_buf(sb, fptr, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ".env");
                    /* .env is already emitted as first arg; subsequent args get comma prefix */
                    has_env_arg = true;
                } else {
                    /* Fallback: direct call without prototype */
                    iron_strbuf_appendf(sb, "((void (*)(void))");
                    emit_val(sb, fptr);
                    iron_strbuf_appendf(sb, ")(");
                }
            }
        }

        /* PARAM-01/02: Resolve callee IR name for pointer-mode check */
        const char *callee_ir_name = NULL;
        const char *callee_any_name = NULL;   /* an extern (runtime) callee too */
        if (instr->call.func_decl && emit_find_ir_func(ctx, instr->call.func_decl->name))
            callee_any_name = instr->call.func_decl->name;
        if (instr->call.func_decl && !instr->call.func_decl->is_extern) {
            callee_ir_name = instr->call.func_decl->name;
        } else if (!instr->call.func_decl) {
            IronLIR_ValueId fptr2 = instr->call.func_ptr;
            if (fptr2 != IRON_LIR_VALUE_INVALID &&
                fptr2 < (IronLIR_ValueId)arrlen(fn->value_table) &&
                fn->value_table[fptr2] != NULL &&
                fn->value_table[fptr2]->kind == IRON_LIR_FUNC_REF) {
                const char *rn2 = fn->value_table[fptr2]->func_ref.func_name;
                IronLIR_Func *cf = emit_find_ir_func(ctx, rn2);
                if (cf && !cf->is_extern) callee_ir_name = rn2;
                if (cf) callee_any_name = rn2;
            }
        }

        /* Receiver ABI: the HIR→LIR lowering layer sets `self_by_addr` on
         * calls whose target C function takes its first argument by pointer
         * (collection method calls, mutating Timer methods). The old code
         * here used a prefix-strncmp heuristic on the C name — that was a
         * footgun because any future extern matching the prefix but taking
         * a value receiver would silently miscompile. Metadata on the LIR
         * call instruction is authoritative. See lir.h:IRON_LIR_CALL.
         * self_by_addr + hir_to_lir.c for the two population sites. */
        bool self_by_addr = instr->call.self_by_addr;

        /* Phase 96 STR-01: iron_string_concat is a runtime helper whose C
         * signature is `Iron_String iron_string_concat(const Iron_String *,
         * const Iron_String *)` — both arguments by pointer. The HIR call
         * built in hir_lower.c passes the operands as Iron_String values,
         * so the emitter wraps each argument with `&` (mirrors the
         * iron_string_equals inline emission earlier in this file). The
         * sibling emit_helpers.c rule keeps the lowercase iron_* name
         * verbatim through the mangler.
         *
         * Detection runs against the FUNC_REF name directly (not via
         * callee_ir_name) because iron_string_concat lives in the runtime
         * library — there is no matching IronLIR_Func in the module, so
         * the callee_ir_name resolution earlier in this block leaves the
         * variable NULL. */
        bool runtime_args_by_addr = false;
        /* Phase 37 rc-balance (M3): calls to a synthesized closure-env
         * teardown companion (`<lifted>_env_drop`, emitted by the
         * MAKE_CLOSURE arm) take `void *env` but the LIR drop pump passes
         * the Iron_Closure VALUE — emit `<arg>.env` for the sole argument.
         * The `_env_drop` suffix is only ever produced by this compiler's
         * own synthesis (lifted names are `__lambda_N` internal
         * identifiers), so suffix detection cannot collide with user code. */
        bool env_drop_call = false;
        bool cell_release_call = false;
        {
            IronLIR_ValueId fptr_chk = instr->call.func_ptr;
            if (!instr->call.func_decl &&
                fptr_chk != IRON_LIR_VALUE_INVALID &&
                fptr_chk < (IronLIR_ValueId)arrlen(fn->value_table) &&
                fn->value_table[fptr_chk] != NULL &&
                fn->value_table[fptr_chk]->kind == IRON_LIR_FUNC_REF) {
                const char *rn_chk = fn->value_table[fptr_chk]->func_ref.func_name;
                if (rn_chk && (strcmp(rn_chk, "iron_string_concat") == 0 ||
                               strcmp(rn_chk, "iron_string_concat_append") == 0)) {
                    runtime_args_by_addr = true;
                }
                /* The frame's share of a mutable capture cell (#210): the
                 * argument is the boxed slot; pass its storage address. */
                if (rn_chk && strncmp(rn_chk, "iron_cell_release", 17) == 0) {
                    cell_release_call = true;
                }
                if (rn_chk) {
                    size_t rn_len = strlen(rn_chk);
                    if (rn_len > 9 &&
                        strcmp(rn_chk + rn_len - 9, "_env_drop") == 0) {
                        env_drop_call = true;
                    }
                }
            }
        }

        bool first_arg = !has_env_arg;  /* false when .env was already emitted */
        for (int i = 0; i < instr->call.arg_count; i++) {
            if (i > 0 && i <= 2) dbg_list.arg_end[i - 1] = sb->len;
            if (!first_arg) iron_strbuf_appendf(sb, ", ");
            first_arg = false;
            if (i < 2) dbg_list.arg_at[i] = sb->len;
            IronLIR_ValueId arg_id = instr->call.args[i];

            /* Pointer-receiver self: emit &arg for the first argument.
             * If the arg is the enclosing function's first parameter and
             * that function takes self by pointer (is_mut_receiver_method),
             * the argument is ALREADY a pointer — emit it directly instead
             * of taking its address, which would yield a pointer-to-pointer
             * and silently miscompile (and segfault) through the setter. */
            if (cell_release_call && i == 0) {
                emit_receiver_addr(sb, fn, ctx, arg_id, ctx->current_block_id);
                continue;
            }
            /* An element pointer into a pinned list: the pin's generation. */
            if (lpinned[i] && !(instr->call.args_by_addr && instr->call.args_by_addr[i]) && !(self_by_addr && i == 0)) {
                /* Given to a `?*T` parameter, the pointer is the value of
                 * an optional that is never null (#2766). */
                if (lopt[i])
                    iron_strbuf_appendf(sb, "(%s){ .value = ",
                                        emit_type_to_c(emit_get_value_type(fn, arg_id), ctx));
                iron_strbuf_appendf(sb, "(Iron_FatPtr){ .addr = (");
                emit_expr_to_buf(sb, arg_id, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ")%s.addr, .gen = _lpg%u_%d }", lopt[i] ? ".value" : "",
                                    (unsigned)instr->id, i);
                if (lopt[i]) iron_strbuf_appendf(sb, ", .has_value = true }");
                continue;
            }
            if (instr->call.self_through_handle && i == 0) {
                /* A `shared` interface handle for a dispatcher that takes
                 * the value (#1202). */
                iron_strbuf_appendf(sb, "(*");
                emit_expr_to_buf(sb, arg_id, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ")");
                continue;
            }
            if (self_by_addr && i == 0) {
                /* Pointer-receiver self: hand the callee the address of the
                 * storage the receiver names (binding slot, capture env
                 * pointer, global, rc/heap pointee, or field chain) — never
                 * the address of a temporary copy. See emit_receiver_addr. */
                ctx->place_addr_checked++;
                emit_receiver_addr(sb, fn, ctx, arg_id, ctx->current_block_id);
                ctx->place_addr_checked--;
                continue;
            }

            /* A by-value receiver reached through a pointer: pass the
             * pointee (`p.m()` with p: *T and a readonly m). */
            if (i == 0 && !(instr->call.args_by_addr && instr->call.args_by_addr[i]) &&
                (callee_ir_name || callee_any_name)) {
                Iron_Type *a0t = emit_get_value_type(fn, arg_id);
                IronLIR_Func *cfn0 = emit_find_ir_func(ctx, callee_ir_name ? callee_ir_name
                                                                           : callee_any_name);
                Iron_Type *p0t = (cfn0 && cfn0->param_count > 0) ? cfn0->params[0].type : NULL;
                if (fn->is_mut_receiver_method && arg_id == 1 && column_object(ctx, p0t)) {
                    emit_read_place(sb, ctx, p0t, arg_id);
                    continue;
                }
                if (a0t && a0t->kind == IRON_TYPE_RC && a0t->rc.inner &&
                    p0t && p0t->kind == IRON_TYPE_OBJECT &&
                    iron_type_equals(a0t->rc.inner, p0t)) {
                    /* An rc handle (`T *` in C) for a by-value receiver. */
                    iron_strbuf_appendf(sb, "(*");
                    emit_expr_to_buf(sb, arg_id, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ")");
                    continue;
                }
                if (a0t && a0t->kind == IRON_TYPE_PTR && a0t->ptr.pointee &&
                    p0t && p0t->kind != IRON_TYPE_PTR &&
                    iron_type_equals(a0t->ptr.pointee, p0t)) {
                    const char *row = column_object(ctx, p0t);
                    if (row) {
                        iron_strbuf_appendf(sb, "Iron_List_%s_read_ref((", row);
                        emit_expr_to_buf(sb, arg_id, fn, ctx, ctx->current_block_id, 0);
                        iron_strbuf_appendf(sb, a0t->ptr.is_unchecked ? "))" : ").addr)");
                    } else if (a0t->ptr.is_unchecked) {
                        iron_strbuf_appendf(sb, "(*");
                        emit_expr_to_buf(sb, arg_id, fn, ctx, ctx->current_block_id, 0);
                        iron_strbuf_appendf(sb, ")");
                    } else {
                        iron_strbuf_appendf(sb, "(*((%s *)(", emit_type_to_c(p0t, ctx));
                        emit_expr_to_buf(sb, arg_id, fn, ctx, ctx->current_block_id, 0);
                        iron_strbuf_appendf(sb, ").addr))");
                    }
                    continue;
                }
            }

            /* Phase 96 STR-01: runtime helper takes operands by pointer. */
            if (runtime_args_by_addr) {
                iron_strbuf_appendf(sb, "&(");
                emit_expr_to_buf(sb, arg_id, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ")");
                continue;
            }

            /* Phase 37 rc-balance (M3): env-drop companion takes the env
             * pointer, not the Iron_Closure value — project `.env`. */
            if (env_drop_call && i == 0) {
                iron_strbuf_appendf(sb, "(");
                emit_expr_to_buf(sb, arg_id, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ").env");
                continue;
            }

            /* PARM-02: arg bound to a callee `var` param — arg_id is the
             * ALLOCA of the caller's mutable binding; pass its address so
             * the callee's `T *_vN` slot aliases the caller's storage.
             * Module-global slot: already the static's address — verbatim. */
            if (instr->call.args_by_addr && instr->call.args_by_addr[i]) {
                if (iface_refs && iface_refs[i]) {
                    iron_strbuf_appendf(sb, "&_ifw%u_%d", (unsigned)instr->id, i);
                    continue;
                }
                /* The address of the binding's storage: its slot, the
                 * global, or the cell a lambda reaches it through when the
                 * binding is a capture (a captured var passed on to a
                 * `var` parameter had no declared slot to take). */
                Iron_Type *type = emit_get_value_type(fn, arg_id);
                bool pointer_slot = type && type->kind == IRON_TYPE_PTR;
                ctx->place_addr_checked++;
                emit_place_addr(sb, fn, ctx, arg_id, ctx->current_block_id, pointer_slot);
                ctx->place_addr_checked--;
                continue;
            }

            /* Arena stub receiver/arg: unwrap a heap-bound (fat-ptr) arena to
             * its Iron_Arena_RT * handle. The generic heap-deref below never
             * fires for the extern arena.iron stubs (callee_ir_name excludes
             * extern callees) — see emit_call_param_is_arena. */
            if (emit_val_is_any_fat_ptr(fn, arg_id) &&
                emit_call_param_is_arena(ctx, fn, instr, i)) {
                iron_strbuf_appendf(sb, "*((Iron_Arena_RT **)(");
                emit_expr_to_buf(sb, arg_id, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ").addr)");
                continue;
            }

            /* PARAM-01/02: Check if callee expects pointer+length */
            ArrayParamMode callee_pmode = ARRAY_PARAM_LIST;
            if (callee_ir_name)
                callee_pmode = emit_get_array_param_mode(ctx, callee_ir_name, i);

            if (callee_pmode == ARRAY_PARAM_CONST_PTR ||
                callee_pmode == ARRAY_PARAM_MUT_PTR) {
                IronLIR_ValueId sa_origin = get_stack_array_origin(ctx, arg_id);
                if (sa_origin != IRON_LIR_VALUE_INVALID) {
                    /* Stack array: pass pointer + companion length */
                    emit_val(sb, arg_id);
                    iron_strbuf_appendf(sb, ", ");
                    emit_val(sb, arg_id);
                    iron_strbuf_appendf(sb, "_len");
                } else {
                    /* Iron_List_T: extract .items and .count */
                    emit_val(sb, arg_id);
                    iron_strbuf_appendf(sb, ".items, ");
                    emit_val(sb, arg_id);
                    iron_strbuf_appendf(sb, ".count");
                }
                continue;
            }

            /* A small list literal may use the stack representation even
             * when the callee keeps the common Iron_List_T ABI. Wrap its
             * pointer and companion length in that ABI. This is especially
             * important for layout: soa parameters: their element type has
             * column support, so pointer parameter optimization is disabled,
             * while a short literal can still be stored as AoS on the stack
             * and represented by the same list header (#824). */
            IronLIR_ValueId list_sa_origin = get_stack_array_origin(ctx, arg_id);
            if (callee_pmode == ARRAY_PARAM_LIST &&
                list_sa_origin != IRON_LIR_VALUE_INVALID && callee_ir_name) {
                IronLIR_Func *callee_fn = emit_find_ir_func(ctx, callee_ir_name);
                Iron_Type *param_t = callee_fn && i < callee_fn->param_count
                                     ? callee_fn->params[i].type : NULL;
                if (param_t && param_t->kind == IRON_TYPE_ARRAY &&
                    param_t->array.size < 0 && !param_t->array.is_bounded) {
                    iron_strbuf_appendf(sb, "(%s){ .items = ",
                                        emit_type_to_c(param_t, ctx));
                    emit_val(sb, arg_id);
                    iron_strbuf_appendf(sb, ", .count = ");
                    emit_val(sb, arg_id);
                    iron_strbuf_appendf(sb, "_len }");
                    continue;
                }
            }

            /* For extern calls, apply FFI type conversions:
             * - Iron_String → const char* via iron_string_cstr()
             * - int64_t → int32_t via a cast when extern param is Int32
             *   (an Int param is int64_t in the prototype, #877)
             * - Float64 → float via (float) cast when extern param is Float32
             * This bridges Iron's uniform types to C's native types.
             *
             * PROT-02 / Phase 66 Plan 02 Step 5: rewritten from an if-chain
             * on arg_type->kind to an exhaustive switch under the
             * -Werror=switch-enum strictness posture. Semantics are
             * byte-for-byte identical to the pre-switch form. */
            bool is_string_arg = false;
            bool needs_int_cast = false;
            bool needs_float_cast = false;
            if (is_extern_call && arg_id != IRON_LIR_VALUE_INVALID) {
                /* A parameter of the enclosing function has no instruction
                 * in the value table; its type comes from the signature.
                 * Without it a `String` parameter passed on to an extern
                 * was handed over as the runtime struct. */
                Iron_Type *arg_type = emit_get_value_type(fn, arg_id);

                if (emit_optional_void_ptr(arg_type)) {
                    iron_strbuf_appendf(sb, "iron_optional_void_ptr_to_c(");
                    emit_expr_to_buf(sb, arg_id, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ")");
                    continue;
                }

                /* Resolve the extern's corresponding C parameter type, if any. */
                Iron_Type *pt = NULL;
                if (arg_type) {
                    const char *ext_name = NULL;
                    if (instr->call.func_decl && instr->call.func_decl->extern_c_name)
                        ext_name = instr->call.func_decl->name;
                    if (ext_name) {
                        for (int ei = 0; ei < ctx->module->extern_decl_count; ei++) {
                            IronLIR_ExternDecl *ed = ctx->module->extern_decls[ei];
                            if (strcmp(ed->iron_name, ext_name) == 0 &&
                                i < ed->param_count && ed->param_types[i]) {
                                pt = ed->param_types[i];
                                break;
                            }
                        }
                    }
                }

                if (arg_type) {
                    switch ((int)(arg_type->kind)) {
                        case IRON_TYPE_STRING:
                            is_string_arg = true;
                            break;
                        case IRON_TYPE_INT:
                        case IRON_TYPE_INT64:
                            if (pt && pt->kind == IRON_TYPE_INT32) {
                                needs_int_cast = true;
                            }
                            break;
                        case IRON_TYPE_FLOAT64:
                            if (pt && pt->kind == IRON_TYPE_FLOAT32) {
                                needs_float_cast = true;
                            }
                            break;
                        /* -Wswitch-enum opt-out: the FFI cast bridge only
                         * rewrites STRING, INT/INT64, and FLOAT64 arguments.
                         * Every other Iron_TypeKind (OBJECT, INTERFACE,
                         * ENUM, ARRAY, BOOL, FLOAT32, int/uint variants
                         * other than INT/INT64, etc.) passes through to the
                         * generic emit path below unchanged — the Iron
                         * runtime value already has the same layout as the
                         * corresponding extern C parameter type. */
                        default:
                            break;
                    }
                }
            }
            if (is_string_arg) {
                /* (It stops the program for a string that holds a zero
                 * byte: C would read a shorter text, #2448.) */
                iron_strbuf_appendf(sb, "iron_string_extern_arg(&");
                emit_expr_to_buf(sb, arg_id, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ")");
            } else if (needs_int_cast) {
                iron_strbuf_appendf(sb, "(int32_t)(");
                emit_expr_to_buf(sb, arg_id, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ")");
            } else if (needs_float_cast) {
                iron_strbuf_appendf(sb, "(float)(");
                emit_expr_to_buf(sb, arg_id, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ")");
            } else {
                /* Heap-pointer deref: if the argument is a heap/rc pointer but the
                 * callee's corresponding parameter expects a value type (IRON_TYPE_OBJECT),
                 * dereference the pointer so the value is passed by value as expected.
                 * Phase 21 Pitfall 1: heap binding is Iron_FatPtr — must use
                 * *((T *)_vN.addr) instead of *_vN for deref. */
                bool needs_deref = false;
                bool arg_is_fat_ptr = emit_val_is_any_fat_ptr(fn, arg_id);
                if ((arg_is_fat_ptr || emit_val_is_heap_ptr(fn, arg_id)) && callee_ir_name) {
                    IronLIR_Func *callee_fn = emit_find_ir_func(ctx, callee_ir_name);
                    if (callee_fn && i < callee_fn->param_count) {
                        Iron_Type *param_t = callee_fn->params[i].type;
                        if (param_t && param_t->kind == IRON_TYPE_OBJECT) {
                            needs_deref = true;
                        }
                    }
                }
                if (needs_deref && arg_is_fat_ptr) {
                    /* Phase 21: deref through .addr cast — works for both
                     * HEAP_ALLOC and ADDR_OF fat-ptr values. */
                    const char *hp_type = emit_fat_ptr_pointee_type_c(fn, arg_id, ctx);
                    iron_strbuf_appendf(sb, "*((%s *)", hp_type ? hp_type : "void");
                    emit_expr_to_buf(sb, arg_id, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ".addr)");
                } else if (needs_deref) {
                    iron_strbuf_appendf(sb, "(*");
                    emit_expr_to_buf(sb, arg_id, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ")");
                } else {
                    /* Interface wrapping: if arg is concrete object and the
                     * callee parameter expects an interface type, wrap it */
                    /* (A parameter of the enclosing function has no
                     * instruction in the value table: its type comes from
                     * the signature. An object parameter passed on to an
                     * interface parameter was not converted.) */
                    Iron_Type *arg_t2 = emit_get_value_type(fn, arg_id);
                    bool wrapped = false;
                    if (arg_t2 && arg_t2->kind == IRON_TYPE_OBJECT &&
                        arg_t2->object.decl && ctx->iface_reg) {
                        /* Check callee parameter type — look up the IR function */
                        Iron_Type *param_iface_t = NULL;
                        /* The interface the parameter has, when it is known.
                         * An object that implements several interfaces was
                         * converted to the first of them in the registry
                         * whatever the parameter's type was. */
                        const char *param_iface_name = NULL;
                        if (callee_ir_name) {
                            IronLIR_Func *callee_fn2 = emit_find_ir_func(ctx, callee_ir_name);
                            if (callee_fn2 && i < callee_fn2->param_count) {
                                Iron_Type *pt2 = callee_fn2->params[i].type;
                                if (pt2 && pt2->kind == IRON_TYPE_INTERFACE &&
                                    pt2->interface.decl) {
                                    param_iface_t = pt2;
                                    param_iface_name = pt2->interface.decl->name;
                                }
                            }
                        }
                        /* A function value: its type gives the parameter's.
                         * The object was passed as it is, and the C did not
                         * compile. */
                        if (!param_iface_t && !callee_ir_name && has_env_arg) {
                            Iron_Type *fvt = emit_get_value_type(fn, instr->call.func_ptr);
                            if (fvt && fvt->kind == IRON_TYPE_FUNC && i < fvt->func.param_count) {
                                Iron_Type *pt3 = fvt->func.param_types[i];
                                if (pt3 && pt3->kind == IRON_TYPE_INTERFACE &&
                                    pt3->interface.decl && pt3->interface.decl->name) {
                                    param_iface_t = pt3;
                                    param_iface_name = pt3->interface.decl->name;
                                }
                            }
                        }
                        /* Also check dispatch function name pattern (a
                         * dispatcher is generated, never a module function:
                         * `shape_twice(x: Sq)` next to `interface Shape`
                         * had its argument wrapped, #672). */
                        if (!param_iface_t &&
                            !(callee_ir_name && emit_find_ir_func(ctx, callee_ir_name))) {
                            const char *callee_resolved = NULL;
                            IronLIR_ValueId fp = instr->call.func_ptr;
                            if (fp != IRON_LIR_VALUE_INVALID &&
                                fp < (IronLIR_ValueId)arrlen(fn->value_table) &&
                                fn->value_table[fp] &&
                                fn->value_table[fp]->kind == IRON_LIR_FUNC_REF) {
                                callee_resolved = emit_resolve_func_c_name(ctx,
                                    fn->value_table[fp]->func_ref.func_name);
                            }
                            Iron_FuncDecl *ms = NULL;
                            Iron_IfaceEntry *ent = emit_dispatcher_of(ctx, callee_resolved, &ms);
                            if (ent) {
                                param_iface_t = ent->iface_type;
                                if (!param_iface_t && ent->iface_decl) {
                                    /* Use interface name to find the type */
                                    param_iface_t = (Iron_Type *)1; /* sentinel */
                                }
                                /* The receiver is the dispatcher's
                                 * interface; another argument has the
                                 * type the method's signature gives. */
                                if (i == 0) {
                                    param_iface_name = ent->iface_name;
                                } else if (ms && i - 1 < ms->param_count) {
                                    Iron_Param *mp = (Iron_Param *)ms->params[i - 1];
                                    Iron_Type *mt = mp ? mp->resolved_type : NULL;
                                    if (mt && mt->kind == IRON_TYPE_INTERFACE &&
                                        mt->interface.decl)
                                        param_iface_name = mt->interface.decl->name;
                                }
                            }
                        }
                        if (param_iface_t) {
                            /* Find which interface this object implements:
                             * the parameter's when the object implements
                             * it, the first that lists the object if not. */
                            bool named = false;
                            for (int ri2 = 0; param_iface_name && !named &&
                                              ri2 < (int)shlen(ctx->iface_reg->map); ri2++) {
                                Iron_IfaceEntry *ent = &ctx->iface_reg->map[ri2].value;
                                if (strcmp(ent->iface_name, param_iface_name) != 0) continue;
                                for (int ji2 = 0; ji2 < ent->impl_count; ji2++)
                                    if (strcmp(ent->impls[ji2].type_name,
                                               arg_t2->object.decl->name) == 0) named = true;
                            }
                            for (int ri2 = 0; ri2 < (int)shlen(ctx->iface_reg->map); ri2++) {
                                Iron_IfaceEntry *ent = &ctx->iface_reg->map[ri2].value;
                                if (named && strcmp(ent->iface_name, param_iface_name) != 0) continue;
                                for (int ji2 = 0; ji2 < ent->impl_count; ji2++) {
                                    if (strcmp(ent->impls[ji2].type_name,
                                              arg_t2->object.decl->name) == 0) {
                                        const char *im2 = emit_mangle_name(ent->iface_name, ctx->arena);
                                        const char *mem2 = emit_c_user_identifier(
                                            arg_t2->object.decl->name, ctx->arena);
                                        bool cell = iface_variant_is_indirect(
                                            ctx, im2, arg_t2->object.decl->name);
                                        if (cell) {
                                            Iron_StrBuf cp = iron_strbuf_create(48);
                                            iron_strbuf_appendf(&cp, "data.%s", mem2);
                                            EmitLentCell lc = {
                                                im2, iron_arena_strdup(ctx->arena,
                                                    iron_strbuf_get(&cp), cp.len), i };
                                            iron_strbuf_free(&cp);
                                            if (!lc.cell) iron_oom_abort("emit_c.c:lent cell");
                                            arrput(lent_cells, lc);
                                            iron_strbuf_appendf(sb, "(_ifl%u_%d = ",
                                                                (unsigned)instr->id, i);
                                        }
                                        iron_strbuf_appendf(sb, "%s_from_%s(", im2, mem2);
                                        emit_iface_wrap_operand(sb, arg_id, fn, ctx,
                                                                ctx->current_block_id, 0);
                                        iron_strbuf_appendf(sb, cell ? "))" : ")");
                                        wrapped = true;
                                        break;
                                    }
                                }
                                if (wrapped) break;
                            }
                        }
                    }
                    if (!wrapped) {
                        const char *lt = NULL, *lcell = NULL;
                        bool lends = callee_ir_name || has_env_arg;
                        if (!lends && !instr->call.func_decl) {
                            /* A lookup in a table, or the dispatcher of an
                             * interface method, which hands its parameters
                             * to the implementor's method as they are. */
                            IronLIR_Instr *hr = emit_def_instr(fn, instr->call.func_ptr);
                            const char *rn = hr && hr->kind == IRON_LIR_FUNC_REF
                                             ? hr->func_ref.func_name : NULL;
                            Iron_FuncDecl *dsig = NULL;
                            lends = rn && ((i == 1 && emit_hash_call_lends_key(rn)) ||
                                           (!emit_find_ir_func(ctx, rn) &&
                                            emit_dispatcher_of(ctx, emit_resolve_func_c_name(ctx, rn),
                                                               &dsig) && dsig));
                        }
                        if (lends && emit_arg_lent_cast(ctx, fn, arg_id, &lt, &lcell)) {
                            EmitLentCell lc = { lt, lcell, i };
                            arrput(lent_cells, lc);
                            iron_strbuf_appendf(sb, "(_ifl%u_%d = ", (unsigned)instr->id, i);
                            emit_expr_to_buf(sb, arg_id, fn, ctx, ctx->current_block_id, 0);
                            iron_strbuf_appendf(sb, ")");
                        } else {
                            emit_expr_to_buf(sb, arg_id, fn, ctx, ctx->current_block_id, 0);
                        }
                    }
                }
            }
        }
        if (instr->call.arg_count >= 1 && instr->call.arg_count <= 2)
            dbg_list.arg_end[instr->call.arg_count - 1] = sb->len;
        iron_strbuf_appendf(sb, ")");
        emit_debug_list_check(sb, &dbg_list, instr->call.arg_count);
        iron_strbuf_appendf(sb, ";\n");
        if (emit_call_hands_var_gens(instr)) iron_strbuf_appendf(sb, "    iron_stk.var_gens = NULL;\n");
        if (lent_cells) {
            Iron_StrBuf decls = iron_strbuf_create(128);
            for (int lc = 0; lc < (int)arrlen(lent_cells); lc++) {
                emit_indent(&decls, ind);
                iron_strbuf_appendf(&decls, "%s _ifl%u_%d;\n", lent_cells[lc].type_c,
                                    (unsigned)instr->id, lent_cells[lc].arg);
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "iron_mem_free(_ifl%u_%d.%s);\n",
                                    (unsigned)instr->id, lent_cells[lc].arg,
                                    lent_cells[lc].cell);
            }
            emit_insert_text(sb, call_text_at, iron_strbuf_get(&decls), decls.len);
            iron_strbuf_free(&decls);
            arrfree(lent_cells);
        }
        if (c_optional_ptr) {
            unsigned id = (unsigned)instr->id;
            const char *type = emit_type_to_c(instr->type, ctx);
            emit_indent(sb, ind);
            if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", type);
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, " = (%s){ .has_value = _cptr%u != NULL, .value = _cptr%u };\n",
                                type, id, id);
        } else if (c_string_result) {
            unsigned id = (unsigned)instr->id;
            bool optional = instr->type->kind == IRON_TYPE_NULLABLE;
            const char *type = emit_type_to_c(instr->type, ctx);
            emit_indent(sb, ind);
            if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", type);
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, " = ");
            if (optional)
                iron_strbuf_appendf(sb, "(%s){ .has_value = _cstr%u != NULL, .value = ", type, id);
            iron_strbuf_appendf(sb, "iron_string_from_cstr(_cstr%u ? _cstr%u : \"\", "
                                "_cstr%u ? iron_cstr_len(_cstr%u) : 0)", id, id, id, id);
            iron_strbuf_appendf(sb, optional ? " };\n" : ";\n");
        }
        if (rc_holder != IRON_LIR_VALUE_INVALID) {
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "iron_rc_release(_rchold%u);\n", (unsigned)instr->id);
        }
        if (rc_pin) {
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "iron_rc_release(_rcpin%u);\n", (unsigned)instr->id);
        }
        if (gen_pin) {
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "iron_gen_unpin(_gpin%u);\n", (unsigned)instr->id);
        }
        if (iface_pin) {
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "iron_recv_unpin_at(_ipin%u, _ipr%u);\n", (unsigned)instr->id, (unsigned)instr->id);
        }
        for (int k = opt_pins - 1; k >= 0; k--) {
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "iron_opt_unpin(_opin%u_%d);\n", (unsigned)instr->id, k);
        }
        if (round_recv) {
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "IRON_ROUND_REFRESH(_irow%u, _ipin%u);\n",
                                (unsigned)instr->id, (unsigned)instr->id);
        }
        for (int i = instr->call.arg_count - 1; i >= 0; i--) {
            if (!lpinned[i]) continue;
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "iron_list_unpin(_lpb%u_%d, _lpg%u_%d);\n",
                                (unsigned)instr->id, i, (unsigned)instr->id, i);
        }
        /* (After the lists are unpinned: releasing the shared object that
         * holds a list of interface values may free that list.) */
        for (int i = instr->call.arg_count - 1; i >= 0; i--) {
            if (!vkind[i]) continue;
            emit_indent(sb, ind);
            if (vkind[i] == 3)
                iron_strbuf_appendf(sb, "iron_list_iter_unpin(_vpb%u_%d);\n", (unsigned)instr->id, i);
            else if (vkind[i] == 1)
                iron_strbuf_appendf(sb, "iron_gen_unpin(_vpg%u_%d);\n", (unsigned)instr->id, i);
            else
                iron_strbuf_appendf(sb, "iron_rc_release(_vpr%u_%d);\n", (unsigned)instr->id, i);
        }
        /* 2026-07 remediation (ARENA-10 arena-OOM panic name): an Arena ctor
         * bound by a LET carries its binding name (hir_to_lir
         * tag_arena_ctor_binding). The result C local is the runtime handle
         * (Iron_Arena_RT *) — store the surface name into it so
         * iron_panic_arena_oom reports `arena "<binding>"`. Additive: the
         * shared ctor bridge (emit_structs.c ir_emit_arena_stub_glue) keeps
         * its arity, so non-LET ctor uses and the web emitter are untouched. */
        if (instr->call.arena_binding_name) {
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "if (");
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, ") ");
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, "->name = \"%s\";\n",
                                instr->call.arena_binding_name);
        }
        break;
    }

    /* ── Control flow ───────────────────────────────────────────────────── */

    case IRON_LIR_JUMP:
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "goto %s;\n",
                            emit_resolve_label(fn, instr->jump.target, ctx->arena));
        break;

    case IRON_LIR_BRANCH:
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "if (");
        ctx->bare_cond = true;
        emit_expr_to_buf(sb, instr->branch.cond, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ") goto %s; else goto %s;\n",
                            emit_resolve_label(fn, instr->branch.then_block, ctx->arena),
                            emit_resolve_label(fn, instr->branch.else_block, ctx->arena));
        break;

    case IRON_LIR_SWITCH: {
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "switch (");
        emit_expr_to_buf(sb, instr->sw.subject, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ") {\n");
        for (int i = 0; i < instr->sw.case_count; i++) {
            /* A label is a value of the subject's type (the checker
             * rejects the others, E0292), so its conversion to the promoted
             * subject type keeps its value. A label of a UInt64 or UInt
             * subject above the largest Int is printed as the negative
             * number with the same 64 bits, which converts to it. INT64_MIN as -9223372036854775807LL - 1:
             * the token 9223372036854775808LL does not fit in long long.
             * A label within 32 bits is printed bare. */
            int64_t cv = instr->sw.case_values[i];
            const char *target = emit_resolve_label(fn, instr->sw.case_blocks[i], ctx->arena);
            emit_indent(sb, ind + 1);
            if (cv == INT64_MIN)
                iron_strbuf_appendf(sb, "case (-9223372036854775807LL - 1): goto %s;\n", target);
            else if (cv >= INT32_MIN && cv <= INT32_MAX)
                iron_strbuf_appendf(sb, "case %lld: goto %s;\n", (long long)cv, target);
            else
                iron_strbuf_appendf(sb, "case %lldLL: goto %s;\n", (long long)cv, target);
        }
        emit_indent(sb, ind + 1);
        iron_strbuf_appendf(sb, "default: goto %s;\n",
                            emit_resolve_label(fn, instr->sw.default_block, ctx->arena));
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "}\n");
        break;
    }

    case IRON_LIR_RETURN: {
        /* Phase 20 PTR-10 (Plan 20-02b): stack-frame TLS counter return-path
         * bump. Mirrors the prologue bump injected at function entry; emitted
         * BEFORE any free()s and the actual return statement so the TLS gen
         * is updated at the precise frame-exit point. OQ-E per-call lock:
         * each return path bumps once, so a function with N returns plus the
         * entry-bump observes N+1 increments per call (entry + each exit).
         * Stack pointers captured before the entry-bump or after the
         * exit-bump fail iron_check_stack_pointer_gen with the
         * "dangling stack pointer to frame" panic. */
        if (fn->takes_local_addr) {
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "iron_stack_leave(_iron_stack_saved);\n");
        }
        /* Owned lists are freed through their binding's scope-exit $drop
         * (hir_to_lir), which is correct on every path. (Freeing each list
         * origin at every return freed lists a path never created.) */

        /* Recursive enum locals are freed through their binding's
         * scope-exit $drop (hir_to_lir), like every other owned value. */

        /* Phase 24 DROP-05 (Plan 24-03): on successful init body exit, reset
         * the partial-init cleanup stack. The fields are now owned by the
         * freshly-constructed object, so we only need to reset the top pointer
         * (not call drop_fn on them). iron_init_cleanup_run_and_clear would
         * incorrectly drop already-owned fields, so we reset directly. */
        if (ctx->in_init_method && ctx->init_cleanup_counter > 0) {
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "iron_init_cleanup_top = NULL; /* DROP-05: successful init exit */\n");
        }
        /* Phase 24 DROP-04 (Plan 24-03): drop-method panic-trap epilogue.
         * Clear iron_in_destructor on normal return from the drop body so
         * subsequent code does not see a stale true value. */
        if (ctx->in_drop_method) {
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "iron_in_destructor = false;\n");
        }
        emit_indent(sb, ind);
        if (instr->ret.is_void) {
            iron_strbuf_appendf(sb, "return;\n");
        } else if (emit_func_use_sret(fn)) {
            /* Phase 22 READ-08: sret return form — write value through caller-
             * provided _sret pointer instead of returning by value. The callee
             * owns the write; the caller reads _ret_slot after the call. */
            iron_strbuf_appendf(sb, "*_sret = ");
            if (fn->is_mut_receiver_method && instr->ret.value == 1)
                emit_read_place(sb, ctx, fn->return_type, instr->ret.value);
            else
                emit_expr_to_buf(sb, instr->ret.value, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ";\nreturn;\n");
        } else {
            /* Check if return needs interface wrapping:
             * function returns interface, value is concrete */
            bool ret_wrapped = false;
            if (fn->return_type && fn->return_type->kind == IRON_TYPE_INTERFACE &&
                fn->return_type->interface.decl && ctx->iface_reg) {
                IronLIR_ValueId rv = instr->ret.value;
                Iron_Type *rv_type = (rv < (IronLIR_ValueId)arrlen(fn->value_table) &&
                                      fn->value_table[rv])
                                     ? fn->value_table[rv]->type : NULL;
                if (rv_type && rv_type->kind == IRON_TYPE_OBJECT && rv_type->object.decl) {
                    const char *iface_m = emit_mangle_name(
                        fn->return_type->interface.decl->name, ctx->arena);
                    iron_strbuf_appendf(sb, "return %s_from_%s(",
                        iface_m, emit_c_user_identifier(
                            rv_type->object.decl->name, ctx->arena));
                    emit_iface_wrap_operand(sb, instr->ret.value, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ");\n");
                    ret_wrapped = true;
                }
            }
            if (!ret_wrapped) {
                iron_strbuf_appendf(sb, "return ");
                /* Phase 85 INIT-11: when an init body returns `self` and the
                 * callee is a mut-receiver method (self passed as `T *_v1`),
                 * dereference so the return matches the by-value signature.
                 * Without this the emitted `return _v1` would try to return
                 * a pointer from a function whose signature is `T f(T *self)`.
                 * The is_mut_receiver_method + vid==1 duo is the exact
                 * signal used by emit_val_is_heap_ptr for `self->field`
                 * rewrites, so reusing it keeps the two sites in lockstep. */
                if (fn->is_mut_receiver_method && instr->ret.value == 1)
                    emit_read_place(sb, ctx, fn->return_type, instr->ret.value);
                else
                    emit_expr_to_buf(sb, instr->ret.value, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ";\n");
            }
        }
        break;
    }

    /* ── Cast ───────────────────────────────────────────────────────────── */

    case IRON_LIR_CAST: {
        const char *target_c = emit_type_to_c(instr->cast.target_type, ctx);
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", target_c);
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = ");
        if (!emit_optional_cast(sb, instr, fn, ctx, ctx->current_block_id, 0)) {
            const char *f2i = emit_float_to_int_helper(fn, instr, ctx);
            if (f2i) {
                iron_strbuf_appendf(sb, "%s(", f2i);
                emit_expr_to_buf(sb, instr->cast.value, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ")");
            } else {
                iron_strbuf_appendf(sb, "(%s)", target_c);
                emit_expr_to_buf(sb, instr->cast.value, fn, ctx, ctx->current_block_id, 0);
            }
        }
        iron_strbuf_appendf(sb, ";\n");
        break;
    }

    /* ── Memory management ──────────────────────────────────────────────── */

    case IRON_LIR_HEAP_ALLOC: {
        /* Phase 21 POL-02: emit Iron_FatPtr via iron_heap_alloc — activates
         * Phase 19 generation-tracking substrate for heap allocations.
         * instr->type is the inner (value) type, e.g. Iron_Point.
         * The heap result is Iron_FatPtr: Iron_FatPtr _vN = iron_heap_alloc(...).
         *
         * PHASE-31: auto_free connects to DBG-05 forgotten-free warning;
         * do NOT emit iron_heap_free here. */
        const char *val_type = emit_type_to_c(instr->type, ctx);
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_debug_fatptr(ctx, val_type));
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb,
            " = iron_heap_alloc_aligned(IRON_SITE, sizeof(%s), _Alignof(%s));\n",
            val_type, val_type);
        /* OOM guard: iron_heap_alloc returns fp.addr=NULL on OOM */
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "if (!");
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, ".addr) iron_oom_abort(\"emit_c HEAP_ALLOC\");\n");
        /* Store the inner value into the allocated memory */
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "*((%s *)", val_type);
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, ".addr) = ");
        emit_expr_to_buf(sb, instr->heap_alloc.inner_val, fn, ctx,
                         ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        break;
    }

    case IRON_LIR_RC_ALLOC: {
        /* Phase 26 POL-06 (Plan 26-02 + Plan 26-03): header-prepended atomic
         * refcount allocation via iron_rc_alloc (Plan 26-01 runtime substrate).
         *
         * Plan 26-03 wires the drop_fn argument: object types with a drop
         * need (user drop body OR any field with its own drop) get a
         * synthesized <TypeName>_rc_drop trampoline pointer (Iron_RcHeader
         * stores it; iron_rc_release invokes it at refcount=0). Primitives
         * and types without drop need pass NULL — iron_rc_release simply
         * frees the block on the last reference.
         *
         * FIX-01 rank 4 (Phase 67-02 inheritance): OOM guard before deref. */
        const char *val_type = NULL;
        struct Iron_ObjectDecl *od = NULL;
        if (instr->type && instr->type->kind == IRON_TYPE_RC && instr->type->rc.inner) {
            val_type = emit_type_to_c(instr->type->rc.inner, ctx);
            if (instr->type->rc.inner->kind == IRON_TYPE_OBJECT) {
                od = instr->type->rc.inner->object.decl;
            }
        } else {
            val_type = emit_type_to_c(instr->type, ctx);
        }

        /* Phase 26 POL-06 (Plan 26-03): pass <TypeName>_rc_drop trampoline
         * fn-ptr for types with drop need; NULL for primitives / no-drop. */
        const char *drop_fn_arg = "NULL";
        char drop_fn_name_buf[256];
        /* `rc Mutex(v)` / `rc Channel[T](n)` / `rc RWLock(v)`: the last
         * reference destroys the handle like a binding's scope exit does
         * (it leaked the lock and its value). */
        const char *res_kind = NULL;
        if (od && od->name && instr->type->rc.inner->object.elem) {
            if (strcmp(od->name, "Mutex") == 0) res_kind = "Mutex";
            else if (strcmp(od->name, "Channel") == 0) res_kind = "Channel";
            else if (strcmp(od->name, "RWLock") == 0) res_kind = "RWLock";
        }
        if (res_kind) {
            const Iron_Type *re = instr->type->rc.inner->object.elem;
            if (res_kind[0] == 'M') emit_ensure_mutex(ctx, re);
            else if (res_kind[0] == 'C') emit_ensure_channel(ctx, re);
            else emit_ensure_rwlock(ctx, re);
            const char *esc = emit_elem_c_escaped(ctx, re);
            int n = snprintf(drop_fn_name_buf, sizeof(drop_fn_name_buf),
                             "Iron_%s_%s_rc_drop", res_kind, esc ? esc : "");
            if (esc && n > 0 && (size_t)n < sizeof(drop_fn_name_buf)) {
                if (shgeti(ctx->mono_registry, drop_fn_name_buf) < 0) {
                    char *key = iron_arena_strdup(ctx->arena, drop_fn_name_buf, (size_t)n);
                    if (!key) iron_oom_abort("emit_c RC_ALLOC rc_drop name");
                    shput(ctx->mono_registry, key, true);
                    iron_strbuf_appendf(&ctx->lifted_funcs,
                        "static void %s(void *p) { Iron_%s_%s_destroy((%s *)p); }\n",
                        drop_fn_name_buf, res_kind, esc, val_type);
                }
                drop_fn_arg = drop_fn_name_buf;
            }
        } else if (od && od_has_rc_drop_need(ctx, od)) {
            emit_ensure_rc_drop(ctx, val_type, od);
            int n = snprintf(drop_fn_name_buf, sizeof(drop_fn_name_buf),
                             "%s_rc_drop", val_type);
            if (n > 0 && (size_t)n < sizeof(drop_fn_name_buf)) {
                drop_fn_arg = drop_fn_name_buf;
            }
        } else if (!od && instr->type && instr->type->kind == IRON_TYPE_RC &&
                   instr->type->rc.inner) {
            /* `shared x` of an interface value, an enum, a tuple, an
             * optional, a string: the last reference drops the value the cell
             * holds, as a binding's scope exit would (#1280: the cell took
             * a copy and never let it go). */
            Iron_Type *in = instr->type->rc.inner;
            const char *esc = emit_elem_c_escaped(ctx, in);
            char lv[320];
            int ln = snprintf(lv, sizeof(lv), "(*(%s *)p)", val_type);
            int n = esc ? snprintf(drop_fn_name_buf, sizeof(drop_fn_name_buf),
                                   "Iron_rc_value_drop_%s", esc) : -1;
            if (n > 0 && (size_t)n < sizeof(drop_fn_name_buf) && ln > 0 &&
                (size_t)ln < sizeof(lv)) {
                ptrdiff_t have = shgeti(ctx->mono_registry, drop_fn_name_buf);
                if (have < 0) {
                    Iron_StrBuf body = iron_strbuf_create(128);
                    if (in->kind == IRON_TYPE_STRING)
                        iron_strbuf_appendf(&body, "    iron_string_release(&%s);\n", lv);
                    else
                        emit_drop_lvalue(&body, 1, ctx, in, lv);
                    char *key = iron_arena_strdup(ctx->arena, drop_fn_name_buf, (size_t)n);
                    if (!key) iron_oom_abort("emit_c RC_ALLOC value drop name");
                    shput(ctx->mono_registry, key, body.len > 0);
                    if (body.len > 0)
                        iron_strbuf_appendf(&ctx->lifted_funcs, "static void %s(void *p) {\n%s}\n",
                                            drop_fn_name_buf, iron_strbuf_get(&body));
                    iron_strbuf_free(&body);
                    have = shgeti(ctx->mono_registry, drop_fn_name_buf);
                }
                if (ctx->mono_registry[have].value) drop_fn_arg = drop_fn_name_buf;
            }
        }

        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s *", val_type);
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = (%s *)iron_rc_alloc_aligned(sizeof(%s), _Alignof(%s), %s);\n",
                            val_type, val_type, val_type, drop_fn_arg);
        /* FIX-01 rank 4: OOM guard before dereference */
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "if (!");
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, ") iron_oom_abort(\"emit_c RC_ALLOC\");\n");
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "*");
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = ");
        emit_expr_to_buf(sb, instr->rc_alloc.inner_val, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        break;
    }

    case IRON_LIR_ARENA_ALLOC: {
        /* Phase 28 ARENA-03/05 (Plan 28-04): bump-allocate from an arena via
         * the Plan 28-02 runtime. Mirrors IRON_LIR_HEAP_ALLOC (:3669) — the
         * result is an Iron_FatPtr whose .gen snapshots the arena's live
         * generation; deref routing tags it IRON_LIR_GEN_ARENA so field access
         * goes through iron_check_arena_pointer_gen.
         *
         * arena_val resolved → iron_arena_rt_alloc(<arena>, sizeof(T));
         * arena_val INVALID (bare heap inside `in arena {}`) →
         *   iron_arena_rt_alloc(iron_arena_rt_current(), sizeof(T))
         * (ARENA-05/11 TLS-default resolution). */
        const char *val_type = emit_type_to_c(instr->type, ctx);
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_debug_fatptr(ctx, val_type));
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = iron_arena_rt_alloc_aligned(");
        if (instr->arena_alloc.arena_val != IRON_LIR_VALUE_INVALID) {
            /* Handle expression: unwraps heap-bound (fat-ptr) arenas to the
             * Iron_Arena_RT * handle; stack-bound arenas pass through. */
            emit_arena_handle_to_buf(sb, instr->arena_alloc.arena_val, fn, ctx);
        } else {
            iron_strbuf_appendf(sb, "iron_arena_rt_current()");
        }
        iron_strbuf_appendf(sb, ", sizeof(%s), _Alignof(%s));\n", val_type, val_type);
        /* OOM guard: iron_arena_rt_alloc panics on OOM (ARENA-10), but guard
         * the .addr anyway to mirror the heap arm's defensive shape. */
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "if (!");
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, ".addr) iron_oom_abort(\"emit_c ARENA_ALLOC\");\n");
        /* Store the inner value into the arena-allocated memory. */
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "*((%s *)", val_type);
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, ".addr) = ");
        emit_expr_to_buf(sb, instr->arena_alloc.inner_val, fn, ctx,
                         ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        break;
    }

    case IRON_LIR_ARENA_PUSH: {
        /* Phase 28 ARENA-04 (Plan 28-04): push the arena onto the runtime TLS
         * active-arena stack so bare `heap T(...)` inside resolves to it. */
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "iron_arena_rt_push(");
        /* Handle expression: unwraps heap-bound (fat-ptr) arenas to the
         * Iron_Arena_RT * handle; stack-bound arenas pass through. */
        emit_arena_handle_to_buf(sb, instr->arena_push.arena_val, fn, ctx);
        iron_strbuf_appendf(sb, ");\n");
        break;
    }

    case IRON_LIR_ARENA_POP: {
        /* Phase 28 ARENA-04 (Plan 28-04): pop the TLS active-arena top. Emitted
         * on every exit edge of the `in arena {}` block (scope-exit pump). */
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "iron_arena_rt_pop();\n");
        break;
    }

    /* Stack scopes (#537): the block's scope gets an id of its own; its
     * saved and current gens live in function-level locals declared by the
     * prologue (emit_func_body_into). */
    case IRON_LIR_SCOPE_ENTER: {
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "_iron_ss%d = iron_stack_enter(); _iron_sg%d = iron_stack_gen;\n",
                            instr->scope.id, instr->scope.id);
        break;
    }

    case IRON_LIR_SCOPE_LEAVE: {
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "iron_stack_leave(_iron_ss%d);\n", instr->scope.id);
        break;
    }

    case IRON_LIR_RC_RETAIN: {
        /* Phase 26 POL-06 (Plan 26-02): atomic relaxed-increment of the
         * refcount header on the rc payload pointer. The runtime helper
         * iron_rc_retain recovers Iron_RcHeader via pointer arithmetic
         * (see Plan 26-01 iron_rc.c).
         *
         * Phase 37 rc-balance (M1): a retain stamped with a NULLABLE type
         * targets an `rc T?` optional STRUCT { T* value; bool has_value; }
         * (upgrade() results and their aliases). Emit the conditional form
         * guarding on .has_value — the payload pointer only exists when the
         * upgrade CAS won. */
        emit_indent(sb, ind);
        if (instr->type && instr->type->kind == IRON_TYPE_NULLABLE) {
            iron_strbuf_appendf(sb, "if (");
            emit_val(sb, instr->rc_retain.target);
            iron_strbuf_appendf(sb, ".has_value) iron_rc_retain((void *)");
            emit_val(sb, instr->rc_retain.target);
            iron_strbuf_appendf(sb, ".value);\n");
        } else {
            iron_strbuf_appendf(sb, "iron_rc_retain((void *)");
            emit_val(sb, instr->rc_retain.target);
            iron_strbuf_appendf(sb, ");\n");
        }
        break;
    }

    case IRON_LIR_RC_RELEASE: {
        /* Phase 26 POL-06 (Plan 26-02): atomic release-decrement +
         * acquire-fence + drop_fn trampoline on last-reference. The runtime
         * helper iron_rc_release handles the full last-drop machinery (see
         * Plan 26-01 iron_rc.c).
         *
         * Phase 37 rc-balance (M1): NULLABLE-typed release — conditional
         * release of an `rc T?` binding's +1 strong ref (see RC_RETAIN arm).
         * This is the scope-exit balance for iron_rc_upgrade's successful
         * CAS, which previously leaked (the final drop never fired). */
        emit_indent(sb, ind);
        if (instr->type && instr->type->kind == IRON_TYPE_NULLABLE) {
            iron_strbuf_appendf(sb, "if (");
            emit_val(sb, instr->rc_release.target);
            iron_strbuf_appendf(sb, ".has_value) iron_rc_release((void *)");
            emit_val(sb, instr->rc_release.target);
            iron_strbuf_appendf(sb, ".value);\n");
        } else {
            iron_strbuf_appendf(sb, "iron_rc_release((void *)");
            emit_val(sb, instr->rc_release.target);
            iron_strbuf_appendf(sb, ");\n");
        }
        break;
    }

    /* Phase 27 POL-08 (Plan 27-02): weak rc runtime calls.
     * Plan 27-01 runtime exposes iron_weak_rc_retain (relaxed fetch_add on
     * weak_count) and iron_weak_rc_release (RELEASE fetch_sub; frees on the
     * weak 1→0 edge — the strong cohort's collective weak guarantees
     * strong==0 and completed drop_fn by then; see RC-LAYOUT.md §7). */
    case IRON_LIR_WEAK_RC_RETAIN: {
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "iron_weak_rc_retain((void *)");
        emit_val(sb, instr->weak_rc_retain.target);
        iron_strbuf_appendf(sb, ");\n");
        break;
    }

    case IRON_LIR_WEAK_RC_RELEASE: {
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "iron_weak_rc_release((void *)");
        emit_val(sb, instr->weak_rc_release.target);
        iron_strbuf_appendf(sb, ");\n");
        break;
    }

    /* Phase 27 POL-08 (Plan 27-02): rc.downgrade() → weak rc. Plan 27-01
     * runtime exposes iron_rc_downgrade — bumps weak_count and returns the
     * SAME user pointer (alias-typed at compile time via IRON_TYPE_WEAK_RC). */
    case IRON_LIR_WEAK_RC_DOWNGRADE: {
        const char *val_type = emit_type_to_c(instr->type, ctx);
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", val_type);
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = (%s)iron_rc_downgrade((void *)", val_type);
        emit_val(sb, instr->weak_rc_downgrade.source);
        iron_strbuf_appendf(sb, ");\n");
        break;
    }

    /* Phase 27 POL-09 (Plan 27-02): weak.upgrade() → T?. Plan 27-01 runtime
     * exposes iron_rc_upgrade — Rust Arc canonical CAS loop on refcount;
     * returns NULL on observed strong==0 (mid-destructor race safe). The
     * IR result type is the IRON_TYPE_NULLABLE wrapping IRON_TYPE_RC. */
    case IRON_LIR_WEAK_RC_UPGRADE: {
        const char *val_type = emit_type_to_c(instr->type, ctx);
        /* The IR result type is IRON_TYPE_NULLABLE(rc T) — a C optional
         * STRUCT { T* value; bool has_value; }. iron_rc_upgrade returns the
         * raw payload pointer (NULL when strong==0), so the optional must be
         * CONSTRUCTED field-by-field; the previous single-cast emission
         * ((Optional)iron_rc_upgrade(...)) cast void* to a struct type and
         * never compiled (masked by the corpus' broken weak-rc fixtures). */
        if (instr->type && instr->type->kind == IRON_TYPE_NULLABLE) {
            const char *inner_c = emit_type_to_c(instr->type->nullable.inner, ctx);
            /* (a hoisted value is declared already: a bare `_vN;` was an
             * unused expression statement) */
            if (!is_hoisted) {
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "%s ", val_type);
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, ";\n");
            }
            emit_indent(sb, ind);
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, ".value = (%s)iron_rc_upgrade((void *)", inner_c);
            emit_val(sb, instr->weak_rc_upgrade.source);
            iron_strbuf_appendf(sb, ");  /* Phase 27 GA2 — NULL when strong==0 */\n");
            emit_indent(sb, ind);
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, ".has_value = (");
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, ".value != NULL);\n");
        } else {
            /* Non-nullable result (pointer-shaped) — direct cast is valid. */
            emit_indent(sb, ind);
            if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", val_type);
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, " = (%s)iron_rc_upgrade((void *)", val_type);
            emit_val(sb, instr->weak_rc_upgrade.source);
            iron_strbuf_appendf(sb, ");  /* Phase 27 GA2 — returns NULL when strong==0 */\n");
        }
        break;
    }

    case IRON_LIR_FREE: {
        /* Phase 24 DROP-01 (Plan 24-02): call <TypeName>_drop before freeing.
         * B2: recover Iron_ObjectDecl* DIRECTLY from the freed value's Iron_Type.
         * The IRON_LIR_FREE value-id carries an Iron_Type whose kind is
         * IRON_TYPE_OBJECT and object.decl points to the Iron_ObjectDecl.
         * Pitfall 4: NULL guard required — unusual free targets skip drop emit. */
        Iron_Type *vt = (instr->free_instr.value < (IronLIR_ValueId)arrlen(fn->value_table))
                        ? (fn->value_table[instr->free_instr.value]
                           ? fn->value_table[instr->free_instr.value]->type : NULL)
                        : NULL;
        struct Iron_ObjectDecl *od = (vt && vt->kind == IRON_TYPE_OBJECT) ? vt->object.decl : NULL;
        /* Phase 28 ARENA (Plan 28-04, Open Q3): the stdlib `Arena` type carries
         * a synthesized drop that releases its malloc-backed region via
         * iron_arena_rt_destroy. arena.iron declares no user `drop` block (it
         * uses `val` fields to avoid E0264), so emit the destroy here on the
         * FREE path. This composes with Phase 24 drop machinery under both
         * `defer free` (8.6 fixtures) and scope exit: both lower to IRON_LIR_FREE
         * on the Arena fat ptr. We do NOT run destructors on arena reset
         * (Anti-Pattern — reset is bulk-free; see W0605). */
        if (od && od->name && strcmp(od->name, "Arena") == 0) {
            const char *arena_c = emit_type_to_c(vt, ctx);
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "iron_arena_rt_destroy(*(Iron_Arena_RT **)(");
            emit_expr_to_buf(sb, instr->free_instr.value, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ").addr);  /* Arena synthesized drop -> bulk free */\n");
            emit_indent(sb, ind);
            /* Phase 31 DBG-04: route through iron_heap_free_dbg so the free-site
             * (__FILE__/__LINE__ in the generated C) is recorded; debug builds
             * report it on a double-free, release builds ignore it. */
            iron_strbuf_appendf(sb, "iron_heap_free_dbg(");
            emit_expr_to_buf(sb, instr->free_instr.value, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ", IRON_SITE);\n");
            (void)arena_c;
            break;
        }
        if (od) {
            /* Check that this object type has a drop block via od_has_drop_lir.
             * Methods are LIR top-level functions (Plan 86), NOT od->methods. */
            if (od_needs_drop(ctx, od)) {
                const char *obj_c = emit_type_to_c(vt, ctx);
                emit_ensure_drop(ctx, obj_c, od);   /* synthesis BEFORE use — Pitfall 3 */
                /* Phase 24 DROP-04 (Plan 24-03): the drop function itself sets
                 * iron_in_destructor=true in its prologue (emit_func_body) and
                 * clears it on return. No call-site wrap needed here. */
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "%s_drop((%s *)(", obj_c, obj_c);
                emit_expr_to_buf(sb, instr->free_instr.value, fn, ctx, ctx->current_block_id, 0);
                iron_strbuf_appendf(sb, ").addr);\n");  /* Iron_FatPtr .addr — Phase 19 ABI */
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "/* Phase 26 POL-06: rc drop dispatch via IRON_LIR_RC_RELEASE -> iron_rc_release in iron_rc.c (last-reference fires drop_fn trampoline + free). This arm is the heap FREE path only -- see RESEARCH Pitfall 7. */\n");
            }
        }
        emit_indent(sb, ind);
        /* Phase 31 DBG-04: route through iron_heap_free_dbg so the free-site
         * (__FILE__/__LINE__ in the generated C) is recorded; debug builds
         * report BOTH sites on a double-free, release builds ignore the site. */
        iron_strbuf_appendf(sb, "iron_heap_free_dbg(");
        emit_expr_to_buf(sb, instr->free_instr.value, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ", IRON_SITE);\n");
        break;
    }

    /* ── Construct ──────────────────────────────────────────────────────── */

    case IRON_LIR_CONSTRUCT: {
        /* Emit: T _vN = { .field0 = _vA, .field1 = _vB, ... }; */
        const char *c_type = emit_type_to_c(instr->construct.type, ctx);

        /* ADT enum with payloads: emit { .tag = T_TAG_V, .data.V = { payload... } } */
        if (instr->construct.type &&
            instr->construct.type->kind == IRON_TYPE_ENUM &&
            instr->construct.type->enu.decl &&
            instr->construct.type->enu.decl->has_payloads) {
            Iron_EnumDecl *adt_ed = instr->construct.type->enu.decl;
            const char *adt_mangled = instr->construct.type->enu.mangled_name
                ? instr->construct.type->enu.mangled_name
                : emit_mangle_name(adt_ed->name, ctx->arena);
            /* Determine variant index from first field value (tag int constant) */
            int variant_idx = 0;
            if (instr->construct.field_count > 0) {
                IronLIR_ValueId tag_vid = instr->construct.field_vals[0];
                if (tag_vid < (IronLIR_ValueId)arrlen(fn->value_table)) {
                    IronLIR_Instr *tag_instr = fn->value_table[tag_vid];
                    if (tag_instr && tag_instr->kind == IRON_LIR_CONST_INT) {
                        variant_idx = (int)tag_instr->const_int.value;
                    }
                }
            }
            if (variant_idx < 0 || variant_idx >= adt_ed->variant_count)
                variant_idx = 0;
            /* PROT-03 row 26 (AUDIT-01 M-severity): same pattern as row 25 —
             * loop-bound + non-NULL assert before the Iron_EnumVariant cast
             * from the void** variants array in the CONSTRUCT statement
             * emitter. */
            assert(variant_idx >= 0 && variant_idx < adt_ed->variant_count);
            assert(adt_ed->variants[variant_idx] != NULL);
            Iron_EnumVariant *adt_ev = (Iron_EnumVariant *)adt_ed->variants[variant_idx];
            const char *variant_c = emit_c_user_identifier(adt_ev->name, ctx->arena);
            int payload_count = instr->construct.field_count - 1;

            /* Pre-emit malloc for boxed fields (before struct literal) */
            bool *pib = NULL;
            if (instr->construct.type->enu.payload_is_boxed &&
                instr->construct.type->enu.payload_is_boxed[variant_idx]) {
                pib = instr->construct.type->enu.payload_is_boxed[variant_idx];
            }
            if (pib && payload_count > 0 && adt_ev->payload_count > 0) {
                for (int pi = 0; pi < payload_count && pi < adt_ev->payload_count; pi++) {
                    if (pib[pi]) {
                        Iron_Type ***vpt_box = instr->construct.type->enu.variant_payload_types;
                        const char *field_type = (vpt_box && vpt_box[variant_idx] && vpt_box[variant_idx][pi])
                            ? emit_type_to_c(vpt_box[variant_idx][pi], ctx) : "void";
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "%s *__box_%u_%d = (%s *)iron_mem_alloc(sizeof(%s));\n",
                            field_type, (unsigned)instr->id, pi, field_type, field_type);
                        /* FIX-02 Phase 67-02: OOM guard on boxed ADT field */
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb,
                            "if (!__box_%u_%d) iron_oom_abort(\"emit_c boxed ADT\");\n",
                            (unsigned)instr->id, pi);
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "*__box_%u_%d = ", (unsigned)instr->id, pi);
                        emit_expr_to_buf(sb, instr->construct.field_vals[1 + pi], fn, ctx, ctx->current_block_id, 0);
                        iron_strbuf_appendf(sb, ";\n");
                    }
                }
            }

            emit_indent(sb, ind);
            /* A value hoisted to function entry (used by a block emitted
             * earlier) is already declared: assign a compound literal. */
            if (is_hoisted) {
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = (%s){", c_type);
            } else {
                iron_strbuf_appendf(sb, "%s ", c_type);
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = {");
            }

            /* Emit .tag */
            iron_strbuf_appendf(sb, " .tag = %s_TAG_%s", adt_mangled, variant_c);
            /* Emit .data.VariantName = { payload... } if any payloads */
            if (payload_count > 0 && adt_ev->payload_count > 0) {
                iron_strbuf_appendf(sb, ", .data.%s = {", variant_c);
                for (int pi = 0; pi < payload_count && pi < adt_ev->payload_count; pi++) {
                    if (pi > 0) iron_strbuf_appendf(sb, ", ");
                    else iron_strbuf_appendf(sb, " ");
                    iron_strbuf_appendf(sb, "._%d = ", pi);
                    if (pib && pib[pi]) {
                        iron_strbuf_appendf(sb, "__box_%u_%d", (unsigned)instr->id, pi);
                    } else {
                        emit_enum_payload_value(sb, fn, ctx, instr, pi, ctx->current_block_id, 0);
                    }
                }
                iron_strbuf_appendf(sb, " }");
            }
        /* Use field names from the object decl if available */
        } else if (instr->construct.type &&
            instr->construct.type->kind == IRON_TYPE_OBJECT &&
            instr->construct.type->object.decl) {
            emit_indent(sb, ind);
            /* A value hoisted to function entry (used by a block emitted
             * earlier) is already declared: assign a compound literal. */
            if (is_hoisted) {
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = (%s){", c_type);
            } else {
                iron_strbuf_appendf(sb, "%s ", c_type);
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = {");
            }
            Iron_ObjectDecl *od = instr->construct.type->object.decl;
            int field_start = 0;
            /* If the object has a parent, first field is _base */
            if (od->extends_name) {
                if (instr->construct.field_count > 0) {
                    iron_strbuf_appendf(sb, " ._base = ");
                    emit_expr_to_buf(sb, instr->construct.field_vals[0], fn, ctx, ctx->current_block_id, 0);
                    field_start = 1;
                    if (instr->construct.field_count > 1)
                        iron_strbuf_appendf(sb, ",");
                }
            }
            int od_field_idx = 0;
            int effective_field_count = instr->construct.field_count;
            if (effective_field_count > od->field_count + field_start) {
                effective_field_count = od->field_count + field_start;
            }
            for (int i = field_start; i < effective_field_count; i++) {
                if (i > field_start) iron_strbuf_appendf(sb, ",");
                bool value_slot = false;
                Iron_Field *cf = NULL;
                if (od_field_idx < od->field_count) {
                    Iron_Field *f = (Iron_Field *)od->fields[od_field_idx];
                    cf = f;
                    value_slot = emit_object_field_is_value_slot(od, od_field_idx);
                    od_field_idx++;
                    iron_strbuf_appendf(sb, " .%s = ",
                                        emit_c_user_identifier(f->name, ctx->arena));
                } else {
                    iron_strbuf_appendf(sb, " ");
                }
                /* §3.6 non-transitive: heap/arena fat-ptr into a plain
                 * by-value field → deref-copy (see emit_construct_field_value). */
                emit_construct_field_value(sb, fn, ctx,
                                           instr->construct.field_vals[i],
                                           value_slot, cf, ctx->current_block_id, 0);
            }
        /* Phase 59 01d: tuple construct — emit C99 designated init
         * with field names v0, v1, ... matching the typedef produced
         * by emit_ensure_tuple. */
        } else if (instr->construct.type &&
            instr->construct.type->kind == IRON_TYPE_TUPLE) {
            emit_indent(sb, ind);
            /* A value hoisted to function entry (used by a block emitted
             * earlier) is already declared: assign a compound literal. */
            if (is_hoisted) {
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = (%s){", c_type);
            } else {
                iron_strbuf_appendf(sb, "%s ", c_type);
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = {");
            }
            for (int i = 0; i < instr->construct.field_count; i++) {
                if (i > 0) iron_strbuf_appendf(sb, ",");
                iron_strbuf_appendf(sb, " .v%d = ", i);
                emit_tuple_component_value(sb, fn, ctx, instr, i, ctx->current_block_id, 0);
            }
        } else {
            emit_indent(sb, ind);
            /* A value hoisted to function entry (used by a block emitted
             * earlier) is already declared: assign a compound literal. */
            if (is_hoisted) {
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = (%s){", c_type);
            } else {
                iron_strbuf_appendf(sb, "%s ", c_type);
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = {");
            }
            /* Fallback: positional initialization */
            for (int i = 0; i < instr->construct.field_count; i++) {
                if (i > 0) iron_strbuf_appendf(sb, ", ");
                else iron_strbuf_appendf(sb, " ");
                emit_expr_to_buf(sb, instr->construct.field_vals[i], fn, ctx, ctx->current_block_id, 0);
            }
        }
        iron_strbuf_appendf(sb, " };\n");
        break;
    }

    /* ── Array literal ──────────────────────────────────────────────────── */

    case IRON_LIR_ARRAY_LIT: {
        /* Check if this is an interface-typed array (elements need wrapping) */
        bool is_iface_array = instr->array_lit.elem_type &&
                              instr->array_lit.elem_type->kind == IRON_TYPE_INTERFACE;
        const char *iface_mangled = NULL;
        if (is_iface_array) {
            iface_mangled = emit_mangle_name(
                instr->array_lit.elem_type->interface.decl->name, ctx->arena);
        }

        /* Phase 49: Monomorphic collection — emit as standard Iron_List with tagged
         * union elements instead of Iron_SplitList.  Monomorphic collections are
         * removed from split_collection_ids by the Phase 49 collapse pass, so the
         * Phase 41 split check below will NOT match.  The code falls through to the
         * standard (non-split) Iron_List emission path which wraps each element via
         * <Iface>_from_<Type>().  This preserves type compatibility with downstream
         * method dispatch while eliminating split collection overhead (no per-type
         * sub-arrays, no _order array, no tag dispatch in for-loop iteration). */

        /* A literal typed as a bounded vector [T; <=N] builds the vector
         * value directly: { .len = count, .data = { e0, e1, ... } }. */
        if (instr->type && instr->type->kind == IRON_TYPE_ARRAY &&
            instr->type->array.is_bounded) {
            const char *bvec_c = emit_type_to_c(instr->type, ctx);
            bool bv_hoisted = ctx->phi_hoisted &&
                              hmgeti(ctx->phi_hoisted, instr->id) >= 0;
            emit_indent(sb, ind);
            if (bv_hoisted) {
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = (%s){ .len = %d", bvec_c,
                                    instr->array_lit.element_count);
            } else {
                iron_strbuf_appendf(sb, "%s ", bvec_c);
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = { .len = %d", instr->array_lit.element_count);
            }
            if (instr->array_lit.element_count > 0) {
                iron_strbuf_appendf(sb, ", .data = { ");
                /* (an implementor in a vector of an interface is wrapped
                 * into the interface's union) */
                for (int i = 0; i < instr->array_lit.element_count; i++) {
                    if (i > 0) iron_strbuf_appendf(sb, ", ");
                    emit_inline_elem_value(sb, instr->type->array.elem,
                                           instr->array_lit.elements[i], fn, ctx,
                                           ctx->current_block_id);
                }
                iron_strbuf_appendf(sb, " }");
            }
            iron_strbuf_appendf(sb, " };\n");
            break;
        }

        /* Phase 41: Interface arrays use split collection instead of stack/heap array */
        if (is_iface_array && ctx->iface_reg) {
            /* Emit as Iron_SplitList_<Iface> with per-type push calls.
             * Phase 53: If hoisted (phi_hoisted), skip the type prefix since
             * the declaration was pre-emitted at function entry. Use a
             * compound literal for the zero-init assignment. */
            bool is_hoisted = ctx->phi_hoisted &&
                              hmgeti(ctx->phi_hoisted, instr->id) >= 0;
            emit_indent(sb, ind);
            if (is_hoisted) {
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = (Iron_SplitList_%s){0};\n", iface_mangled);
            } else {
                iron_strbuf_appendf(sb, "Iron_SplitList_%s ", iface_mangled);
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = {0};\n");
            }
            emit_list_alignment(sb, instr->id, instr->type, ind);
            /* Push each element to the correct type sub-array: a concrete
             * object straight to its own, an interface value (`[t, t]` for
             * a `t: Shape`) to the one its tag names. */
            for (int i = 0; i < instr->array_lit.element_count; i++) {
                IronLIR_ValueId eid = instr->array_lit.elements[i];
                Iron_Type *et = emit_get_value_type(fn, eid);
                emit_indent(sb, ind);
                if (et && et->kind == IRON_TYPE_OBJECT && et->object.decl) {
                    iron_strbuf_appendf(sb, "Iron_SplitList_%s_push_%s(&",
                        iface_mangled, emit_c_user_identifier(
                            et->object.decl->name, ctx->arena));
                    emit_val(sb, instr->id);
                    iron_strbuf_appendf(sb, ", ");
                    emit_iface_wrap_operand(sb, eid, fn, ctx, ctx->current_block_id, 0);
                } else {
                    iron_strbuf_appendf(sb, "Iron_SplitList_%s__append(&", iface_mangled);
                    emit_val(sb, instr->id);
                    iron_strbuf_appendf(sb, ", ");
                    emit_expr_to_buf(sb, eid, fn, ctx, ctx->current_block_id, 0);
                }
                iron_strbuf_appendf(sb, ");\n");
            }
            /* Track this ValueId as a split collection */
            const char *iface_mangled_copy = iron_arena_strdup(ctx->arena, iface_mangled, strlen(iface_mangled));
            if (!iface_mangled_copy) iron_oom_abort("emit_c.c:emit_instr array_lit split iface_mangled");
            hmput(ctx->split_collection_ids, instr->id, iface_mangled_copy);
        } else if (instr->array_lit.use_stack_repr) {
            /* ARR-01: Emit as C stack array for known-size arrays (<= 256 elements).
             * Produces: elem_type _vN[] = {v0, v1, ...};
             *           int64_t _vN_len = count; */
            const char *elem_c_type = emit_type_to_c(instr->array_lit.elem_type, ctx);
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "%s ", elem_c_type);
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, "[] = {");
            for (int i = 0; i < instr->array_lit.element_count; i++) {
                if (i > 0) iron_strbuf_appendf(sb, ", ");
                emit_expr_to_buf(sb, instr->array_lit.elements[i], fn, ctx, ctx->current_block_id, 0);
            }
            iron_strbuf_appendf(sb, "};\n");
            /* Emit companion length variable */
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "int64_t ");
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, "_len = %d;\n", instr->array_lit.element_count);
            /* Register this value as a stack array for downstream use */
            mark_stack_array(ctx, instr->id, instr->id);
        } else {
            /* Create a type-specific Iron_List_<suffix> and push each element.
             * e.g. [Int] -> Iron_List_int64_t_create(), Iron_List_int64_t_push() */
            Iron_Type *arr_type = iron_type_make_array(ctx->arena, instr->array_lit.elem_type, -1, false);
            const char *list_type = emit_type_to_c(arr_type, ctx);
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "%s ", list_type);
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, " = %s_create%s();\n", list_type,
                emit_list_has_columns(ctx, instr->type) && instr->type->array.layout_hint == 1
                    ? "_soa" : "");
            emit_list_alignment(sb, instr->id, instr->type, ind);
            for (int i = 0; i < instr->array_lit.element_count; i++) {
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "%s_push(&", list_type);
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, ", ");
                /* Wrap concrete elements into tagged union for interface arrays */
                if (is_iface_array) {
                    IronLIR_ValueId eid = instr->array_lit.elements[i];
                    Iron_Type *et = emit_get_value_type(fn, eid);
                    if (et && et->kind == IRON_TYPE_OBJECT && et->object.decl) {
                        iron_strbuf_appendf(sb, "%s_from_%s(",
                            iface_mangled, emit_c_user_identifier(
                                et->object.decl->name, ctx->arena));
                        emit_iface_wrap_operand(sb, eid, fn, ctx, ctx->current_block_id, 0);
                        iron_strbuf_appendf(sb, ")");
                    } else {
                        emit_expr_to_buf(sb, eid, fn, ctx, ctx->current_block_id, 0);
                    }
                } else {
                    emit_expr_to_buf(sb, instr->array_lit.elements[i], fn, ctx, ctx->current_block_id, 0);
                }
                iron_strbuf_appendf(sb, ");\n");
            }
        }
        break;
    }

    /* ── Slice ──────────────────────────────────────────────────────────── */

    case IRON_LIR_SLICE: {
        /* `xs[a..b]`: a new list of the elements in [a, b), each copied
         * for its new owner. The source is a runtime list (.items/.count)
         * or a stack array with its companion _len. Bounds are checked
         * like an index. */
        Iron_Type *lt = instr->type;
        Iron_Type *et = (lt && lt->kind == IRON_TYPE_ARRAY) ? lt->array.elem : NULL;
        const char *list_c = emit_type_to_c(lt, ctx);
        const char *elem_c = et ? emit_type_to_c(et, ctx) : "int64_t";
        IronLIR_ValueId sa = get_stack_array_origin(ctx, instr->slice.array);
        /* A bounded vector / fixed-size array source: inline .data[0 .. len). */
        Iron_Type *src_t = emit_get_value_type(fn, instr->slice.array);
        bool src_bvec = src_t && src_t->kind == IRON_TYPE_ARRAY && src_t->array.is_bounded;
        Iron_StrBuf src = iron_strbuf_create(64);
        emit_expr_to_buf(&src, instr->slice.array, fn, ctx, ctx->current_block_id, 0);
        const char *src_s = iron_strbuf_get(&src);
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", list_c);
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = %s_create();\n", list_c);
        emit_new_list_layout(sb, ind, ctx, instr->id, lt,
            sa == IRON_LIR_VALUE_INVALID && !src_bvec && emit_list_has_columns(ctx, src_t)
                ? src_s : NULL);
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "{ int64_t _sl_n = ");
        if (sa != IRON_LIR_VALUE_INVALID) {
            emit_val(sb, sa);
            iron_strbuf_appendf(sb, "_len; ");
        } else {
            iron_strbuf_appendf(sb, "(%s).%s; ", src_s, src_bvec ? "len" : "count");
        }
        iron_strbuf_appendf(sb, "int64_t _sl_s = ");
        if (instr->slice.start == IRON_LIR_VALUE_INVALID) iron_strbuf_appendf(sb, "0");
        else emit_expr_to_buf(sb, instr->slice.start, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, "; int64_t _sl_e = ");
        if (instr->slice.end == IRON_LIR_VALUE_INVALID) iron_strbuf_appendf(sb, "_sl_n");
        else emit_expr_to_buf(sb, instr->slice.end, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "  if (_sl_s < 0 || _sl_s > _sl_n) iron_panic_index_oob(IRON_SITE, _sl_s, _sl_n);\n");
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "  if (_sl_e < _sl_s || _sl_e > _sl_n) iron_panic_index_oob(IRON_SITE, _sl_e, _sl_n);\n");
        /* The buffer of a list the slice reads is pinned while copy glue
         * that may run code of the program is at work (#2009): a `copy`
         * block that frees, clears or shrinks the list stops there, as
         * under a `for` loop over it. */
        bool sl_pin = sa == IRON_LIR_VALUE_INVALID && !src_bvec && et &&
                      iron_lir_copy_runs_code(ctx->module, et);
        if (sl_pin) {
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "  const void *_sl_pin = (%s).items; iron_list_iter_pin(_sl_pin);\n", src_s);
        }
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "  for (int64_t _sl_i = _sl_s; _sl_i < _sl_e; _sl_i++) {\n");
        emit_indent(sb, ind);
        if (sa == IRON_LIR_VALUE_INVALID && !src_bvec && emit_list_has_columns(ctx, src_t))
            iron_strbuf_appendf(sb, "    %s _sl_el = %s_read(%s, _sl_i);\n",
                                elem_c, emit_type_to_c(src_t, ctx), src_s);
        else
        iron_strbuf_appendf(sb, "    %s _sl_el = %s%s[_sl_i];\n", elem_c, src_s,
                            sa != IRON_LIR_VALUE_INVALID ? "" : src_bvec ? ".data" : ".items");
        emit_copy_fixup_lvalue(sb, ind + 2, ctx, et, "_sl_el");
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "    %s_push(&", list_c);
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, ", _sl_el);\n");
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "  }\n");
        if (sl_pin) {
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "  iron_list_iter_unpin(_sl_pin);\n");
        }
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "}\n");
        iron_strbuf_free(&src);
        break;
    }

    /* ── Null checks ────────────────────────────────────────────────────── */

    case IRON_LIR_IS_NULL:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "bool ");
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = !");
        emit_expr_to_buf(sb, instr->null_check.value, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ".has_value;\n");
        break;

    case IRON_LIR_IS_NOT_NULL:
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "bool ");
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = ");
        emit_expr_to_buf(sb, instr->null_check.value, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ".has_value;\n");
        break;

    /* ── String interpolation ───────────────────────────────────────────── */

    case IRON_LIR_INTERP_STRING: {
        /* Two-pass snprintf interpolation:
         *   Pass 1: measure with snprintf(NULL, 0, fmt, args...)
         *   Pass 2: allocate and fill with snprintf(buf, n+1, fmt, args...)
         * Each part is given a printf format specifier based on its type.
         * String parts use iron_string_cstr() to convert to C string.
         *
         * IMPORTANT: the result variable is declared BEFORE the inner block
         * so it remains in scope for subsequent instructions. */

        /* Declare result variable at outer scope (unless it was declared
         * at the function entry) */
        if (!is_hoisted) {
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "Iron_String ");
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, ";\n");
        }

        /* Open temporary block for buf variables */
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "{\n");
        ind++;

        /* Build format string and collect conversion expressions */
        Iron_StrBuf fmt_sb   = iron_strbuf_create(64);
        Iron_StrBuf args_sb  = iron_strbuf_create(128);
        bool        first_arg = true;

        for (int i = 0; i < instr->interp_string.part_count; i++) {
            IronLIR_ValueId part_id = instr->interp_string.parts[i];
            /* Look up the type of this part. emit_get_value_type falls back
             * to fn->params for synthetic param ValueIds (1..param_count,
             * NULL value_table entry) — the raw value_table lookup used
             * before returned NULL for a directly-interpolated parameter,
             * silently formatting an int64_t through iron_string_cstr
             * (garbage/empty output). */
            Iron_Type *part_type = emit_get_value_type(fn, part_id);

            /* Determine format specifier and conversion */
            const char *fmt_spec = "%s";  /* default: string */
            if (part_type) {
                switch ((int)(part_type->kind)) {
                    case IRON_TYPE_INT:
                    case IRON_TYPE_INT8:
                    case IRON_TYPE_INT16:
                    case IRON_TYPE_INT32:
                    case IRON_TYPE_INT64:
                        fmt_spec = "%lld";
                        break;
                    /* Unsigned values print unsigned: through %lld,
                     * UInt(0) - UInt(1) printed -1. */
                    case IRON_TYPE_UINT:
                    case IRON_TYPE_UINT8:
                    case IRON_TYPE_UINT16:
                    case IRON_TYPE_UINT32:
                    case IRON_TYPE_UINT64:
                        fmt_spec = "%llu";
                        break;
                    case IRON_TYPE_FLOAT:
                    case IRON_TYPE_FLOAT32:
                    case IRON_TYPE_FLOAT64:
                        /* Formatted by iron_fmt_float (shortest
                         * round-trip), passed as a string. */
                        fmt_spec = "%s";
                        break;
                    case IRON_TYPE_BOOL:
                        /* emitted as ternary inline */
                        fmt_spec = "%s";
                        break;
                    /* A String is passed whole (%S takes an Iron_String *):
                     * through %s it stopped at a zero byte. */
                    case IRON_TYPE_STRING:
                        fmt_spec = "%S";
                        break;
                    /* Phase 33 STDLIB-10 (Plan 33-06): *unchecked T pointers
                     * interpolate
                     * as their dereferenced primitive value — `{p}` for
                     * `p: *unchecked Int` prints the Int the pointer references.
                     * Matches the UNCHECKED-LAYOUT.md spec: the unchecked regime
                     * is bare C-style pointer dereferencing (UNCK-03). Only the
                     * primitive pointees get a dedicated specifier; structured
                     * pointees fall through to %s (string fallback) because
                     * to_string()-via-iron_string_cstr is not defined for a bare
                     * pointer to a struct. */
                    case IRON_TYPE_PTR:
                        if (part_type->ptr.is_unchecked && part_type->ptr.pointee) {
                            switch ((int)part_type->ptr.pointee->kind) {
                                case IRON_TYPE_INT:
                                case IRON_TYPE_INT8:
                                case IRON_TYPE_INT16:
                                case IRON_TYPE_INT32:
                                case IRON_TYPE_INT64:
                                    fmt_spec = "%lld"; break;
                                case IRON_TYPE_UINT:
                                case IRON_TYPE_UINT8:
                                case IRON_TYPE_UINT16:
                                case IRON_TYPE_UINT32:
                                case IRON_TYPE_UINT64:
                                    fmt_spec = "%llu"; break;
                                case IRON_TYPE_FLOAT:
                                case IRON_TYPE_FLOAT32:
                                case IRON_TYPE_FLOAT64:
                                    fmt_spec = "%s"; break;
                                case IRON_TYPE_BOOL:
                                    fmt_spec = "%s"; break;
                                default:
                                    fmt_spec = "%s"; break;
                            }
                        }
                        break;
                    /* -Wswitch-enum opt-out: interp-string format selector
                     * only distinguishes integer / float / bool from the
                     * generic string path; every other kind goes through
                     * the caller's iron_string_cstr fallback. */
                    default:
                        fmt_spec = "%s";
                        break;
                }
            }

            iron_strbuf_appendf(&fmt_sb, "%s", fmt_spec);

            if (!first_arg) iron_strbuf_appendf(&args_sb, ", ");
            first_arg = false;

            if (part_type) {
                switch ((int)(part_type->kind)) {
                    case IRON_TYPE_INT:
                    case IRON_TYPE_INT8:
                    case IRON_TYPE_INT16:
                    case IRON_TYPE_INT32:
                    case IRON_TYPE_INT64: {
                        /* Cast to long long for %lld */
                        Iron_StrBuf tmp = iron_strbuf_create(32);
                        emit_val(&tmp, part_id);
                        iron_strbuf_appendf(&args_sb, "(long long)(%s)",
                                            iron_strbuf_get(&tmp));
                        iron_strbuf_free(&tmp);
                        break;
                    }
                    case IRON_TYPE_UINT:
                    case IRON_TYPE_UINT8:
                    case IRON_TYPE_UINT16:
                    case IRON_TYPE_UINT32:
                    case IRON_TYPE_UINT64: {
                        /* Cast to unsigned long long for %llu */
                        Iron_StrBuf tmp = iron_strbuf_create(32);
                        emit_val(&tmp, part_id);
                        iron_strbuf_appendf(&args_sb, "(unsigned long long)(%s)",
                                            iron_strbuf_get(&tmp));
                        iron_strbuf_free(&tmp);
                        break;
                    }
                    case IRON_TYPE_FLOAT:
                    case IRON_TYPE_FLOAT32:
                    case IRON_TYPE_FLOAT64: {
                        Iron_StrBuf tmp = iron_strbuf_create(32);
                        emit_val(&tmp, part_id);
                        iron_strbuf_appendf(&args_sb,
                            "iron_fmt_float((double)(%s), %s, (char[IRON_FMT_FLOAT_BUF]){0})",
                            iron_strbuf_get(&tmp),
                            part_type->kind == IRON_TYPE_FLOAT32 ? "true" : "false");
                        iron_strbuf_free(&tmp);
                        break;
                    }
                    case IRON_TYPE_BOOL: {
                        /* "true" / "false" ternary */
                        Iron_StrBuf tmp = iron_strbuf_create(32);
                        emit_val(&tmp, part_id);
                        iron_strbuf_appendf(&args_sb, "(%s ? \"true\" : \"false\")",
                                            iron_strbuf_get(&tmp));
                        iron_strbuf_free(&tmp);
                        break;
                    }
                    case IRON_TYPE_STRING: {
                        /* %S: the Iron_String itself, zero bytes included */
                        Iron_StrBuf tmp = iron_strbuf_create(32);
                        emit_val(&tmp, part_id);
                        iron_strbuf_appendf(&args_sb, "(const Iron_String *)&%s",
                                            iron_strbuf_get(&tmp));
                        iron_strbuf_free(&tmp);
                        break;
                    }
                    /* An enum prints its variant name. */
                    case IRON_TYPE_ENUM: {
                        Iron_StrBuf tmp = iron_strbuf_create(32);
                        emit_val(&tmp, part_id);
                        bool adt = part_type->enu.decl && part_type->enu.decl->has_payloads;
                        iron_strbuf_appendf(&args_sb, "%s_name(%s%s)", emit_type_to_c(part_type, ctx),
                                            iron_strbuf_get(&tmp), adt ? ".tag" : "");
                        iron_strbuf_free(&tmp);
                        break;
                    }
                    /* T?: "null" without a value, else the value formatted
                     * as a string (the format spec for nullables is %s). The
                     * optional is an Iron_Optional_<T>{value, has_value}. */
                    case IRON_TYPE_NULLABLE: {
                        Iron_StrBuf tmp = iron_strbuf_create(32);
                        emit_val(&tmp, part_id);
                        const char *v = iron_strbuf_get(&tmp);
                        Iron_Type *inner = part_type->nullable.inner;
                        iron_strbuf_appendf(&args_sb, "(%s.has_value ? ", v);
                        switch (inner ? (int)inner->kind : (int)IRON_TYPE_ERROR) {
                            case IRON_TYPE_INT: case IRON_TYPE_INT8: case IRON_TYPE_INT16:
                            case IRON_TYPE_INT32: case IRON_TYPE_INT64:
                                iron_strbuf_appendf(&args_sb,
                                    "iron_fmt_int((int64_t)%s.value, (char[IRON_FMT_INT_BUF]){0})", v);
                                break;
                            case IRON_TYPE_UINT: case IRON_TYPE_UINT8: case IRON_TYPE_UINT16:
                            case IRON_TYPE_UINT32: case IRON_TYPE_UINT64:
                                iron_strbuf_appendf(&args_sb,
                                    "iron_fmt_uint((uint64_t)%s.value, (char[IRON_FMT_INT_BUF]){0})", v);
                                break;
                            case IRON_TYPE_FLOAT: case IRON_TYPE_FLOAT32: case IRON_TYPE_FLOAT64:
                                iron_strbuf_appendf(&args_sb,
                                    "iron_fmt_float((double)%s.value, %s, (char[IRON_FMT_FLOAT_BUF]){0})",
                                    v, inner->kind == IRON_TYPE_FLOAT32 ? "true" : "false");
                                break;
                            case IRON_TYPE_BOOL:
                                iron_strbuf_appendf(&args_sb, "(%s.value ? \"true\" : \"false\")", v);
                                break;
                            case IRON_TYPE_ENUM: {
                                bool adt = inner->enu.decl && inner->enu.decl->has_payloads;
                                iron_strbuf_appendf(&args_sb, "%s_name(%s.value%s)", emit_type_to_c(inner, ctx),
                                                    v, adt ? ".tag" : "");
                                break;
                            }
                            default:
                                iron_strbuf_appendf(&args_sb, "iron_string_cstr(&%s.value)", v);
                                break;
                        }
                        iron_strbuf_appendf(&args_sb, " : \"null\")");
                        iron_strbuf_free(&tmp);
                        break;
                    }
                    /* Phase 33 STDLIB-10 (Plan 33-06): *unchecked T
                     * interpolates as dereferenced pointee. Bare C `*p` — no
                     * generation check (UNCK-03 contract). UB if p is dangling
                     * (DROP-07 / UNCHECKED-LAYOUT §4); the user is responsible
                     * for keeping the underlying storage alive. */
                    case IRON_TYPE_PTR:
                        if (part_type->ptr.is_unchecked && part_type->ptr.pointee) {
                            Iron_StrBuf tmp = iron_strbuf_create(32);
                            emit_val(&tmp, part_id);
                            switch ((int)part_type->ptr.pointee->kind) {
                                case IRON_TYPE_INT:
                                case IRON_TYPE_INT8:
                                case IRON_TYPE_INT16:
                                case IRON_TYPE_INT32:
                                case IRON_TYPE_INT64:
                                    iron_strbuf_appendf(&args_sb,
                                        "(long long)(*(%s))",
                                        iron_strbuf_get(&tmp));
                                    break;
                                case IRON_TYPE_UINT:
                                case IRON_TYPE_UINT8:
                                case IRON_TYPE_UINT16:
                                case IRON_TYPE_UINT32:
                                case IRON_TYPE_UINT64:
                                    iron_strbuf_appendf(&args_sb,
                                        "(unsigned long long)(*(%s))",
                                        iron_strbuf_get(&tmp));
                                    break;
                                case IRON_TYPE_FLOAT:
                                case IRON_TYPE_FLOAT32:
                                case IRON_TYPE_FLOAT64:
                                    iron_strbuf_appendf(&args_sb,
                                        "iron_fmt_float((double)(*(%s)), %s, (char[IRON_FMT_FLOAT_BUF]){0})",
                                        iron_strbuf_get(&tmp),
                                        part_type->ptr.pointee->kind == IRON_TYPE_FLOAT32
                                            ? "true" : "false");
                                    break;
                                case IRON_TYPE_BOOL:
                                    iron_strbuf_appendf(&args_sb,
                                        "(*(%s) ? \"true\" : \"false\")",
                                        iron_strbuf_get(&tmp));
                                    break;
                                default:
                                    iron_strbuf_appendf(&args_sb, "\"<unchecked ptr>\"");
                                    break;
                            }
                            iron_strbuf_free(&tmp);
                        } else {
                            /* Checked-regime PTR fallback — opaque "<ptr>". */
                            iron_strbuf_appendf(&args_sb, "\"<ptr>\"");
                        }
                        break;
                    /* -Wswitch-enum opt-out: interp-string argument emitter
                     * handles primitives + String explicitly; every other
                     * Iron_TypeKind (OBJECT, INTERFACE, ENUM, ARRAY, etc.)
                     * is coerced through iron_string_cstr which looks up
                     * the object's to_string() method. */
                    default: {
                        /* Generic: try cstr conversion */
                        Iron_StrBuf tmp = iron_strbuf_create(32);
                        emit_val(&tmp, part_id);
                        iron_strbuf_appendf(&args_sb, "iron_string_cstr(&%s)",
                                            iron_strbuf_get(&tmp));
                        iron_strbuf_free(&tmp);
                        break;
                    }
                }
            } else {
                /* No type info: fall back to cstr */
                Iron_StrBuf tmp = iron_strbuf_create(32);
                emit_val(&tmp, part_id);
                iron_strbuf_appendf(&args_sb, "iron_string_cstr(&%s)",
                                    iron_strbuf_get(&tmp));
                iron_strbuf_free(&tmp);
            }
        }

        const char *fmt_str  = iron_strbuf_get(&fmt_sb);
        const char *args_str = iron_strbuf_get(&args_sb);

        /* One runtime call formats the parts (iron_fmt.c, vsnprintf
         * inside the runtime): the generated code stays free of libc. */
        emit_indent(sb, ind);
        emit_val(sb, instr->id);
        if (instr->interp_string.part_count > 0) {
            iron_strbuf_appendf(sb, " = iron_string_interp(\"%s\", %s);\n", fmt_str, args_str);
        } else {
            iron_strbuf_appendf(sb, " = iron_string_from_cstr(\"\", 0);\n");
        }

        iron_strbuf_free(&fmt_sb);
        iron_strbuf_free(&args_sb);

        ind--;
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "}\n");
        break;
    }

    /* ── Closures / function references ─────────────────────────────────── */

    case IRON_LIR_MAKE_CLOSURE: {
        /* Emit an Iron_Closure fat pointer.
         * Capturing closures: emit __lambda_N_env_t typedef into struct_bodies,
         * malloc+populate the env, and build Iron_Closure { .env = ..., .fn = ... }.
         * Non-capturing closures: Iron_Closure { .env = NULL, .fn = cast_fn }. */
        const char *func_name = instr->make_closure.lifted_func_name;
        int cap_count = instr->make_closure.capture_count;
        Iron_CaptureEntry *cap_meta = instr->make_closure.capture_metadata;

        if (cap_count > 0 && cap_meta) {
            /* Env struct type name: <func_name>_env_t */
            Iron_StrBuf env_type_sb = iron_strbuf_create(64);
            iron_strbuf_appendf(&env_type_sb, "%s_env_t", func_name);
            const char *env_type = iron_arena_strdup(ctx->arena,
                                                      iron_strbuf_get(&env_type_sb),
                                                      env_type_sb.len);
            if (!env_type) iron_oom_abort("emit_c.c:emit_instr MAKE_CLOSURE env_type");
            iron_strbuf_free(&env_type_sb);

            /* Emit typedef into struct_bodies (deduplicated via mono_registry) */
            emit_closure_env_typedef(ctx, env_type, cap_meta, cap_count);

            /* Phase 26 OQ-03 (Plan 26-03): synthesize <func_name>_env_drop
             * companion function (Approach A). It goes into struct_bodies,
             * after the env typedef: this closure may be created inside a
             * lifted lambda whose own body is being written to lifted_funcs
             * right now, and appending there split that function in two. For each rc-typed val capture,
             * emit iron_rc_release on the env field; then free the env block.
             * Dedup via ctx->emitted_env_drops -- one companion per lifted
             * closure function. The hir_to_lir.c IRON_HIR_EXPR_CLOSURE arm
             * emits IRON_LIR_RC_RETAIN per rc capture at construct time, so
             * count(retain) == count(release) per closure instance. The
             * companion is referenced by symbol for any future drop-stack
             * wiring; today closure-env lifetime is bounded by scope and the
             * env_drop body is emitted so the retain/release balance is
             * statically observable in generated C (test_oq03 invariant). */
            bool env_drop_already_emitted = false;
            for (int ei = 0; ei < (int)arrlen(ctx->emitted_env_drops); ei++) {
                if (strcmp(ctx->emitted_env_drops[ei], func_name) == 0) {
                    env_drop_already_emitted = true;
                    break;
                }
            }
            if (!env_drop_already_emitted) {
                char *func_copy = iron_arena_strdup(ctx->arena, func_name, strlen(func_name));
                if (!func_copy) iron_oom_abort("emit_c.c MAKE_CLOSURE env_drop name");
                arrput(ctx->emitted_env_drops, func_copy);

                /* The drop statements for captured val objects (#257), built
                 * first: ensuring their glue may emit into lifted_funcs, which
                 * renders after struct_bodies, so each gets a prototype here. */
                Iron_StrBuf obj_drops = iron_strbuf_create(64);
                for (int ci = 0; ci < cap_count; ci++) {
                    if (cap_meta[ci].is_mutable) continue;
                    if (cap_meta[ci].is_borrowed || cap_meta[ci].is_heap_handle) continue;
                    Iron_Type *ct = cap_meta[ci].type;
                    if (!capture_env_owns_copy(ct))
                        continue;
                    char lv[300];
                    snprintf(lv, sizeof(lv), "_env->%s", cap_c_name(cap_meta[ci].name, ctx));
                    Iron_StrBuf stmt = iron_strbuf_create(64);
                    emit_drop_lvalue(&stmt, 1, ctx, ct, lv);
                    /* (an enum's glue is declared already, and a String?,
                     * shared T? or weak T? is released inline) */
                    bool inline_release = ct->kind == IRON_TYPE_NULLABLE && ct->nullable.inner &&
                        (ct->nullable.inner->kind == IRON_TYPE_STRING ||
                         ct->nullable.inner->kind == IRON_TYPE_RC ||
                         ct->nullable.inner->kind == IRON_TYPE_WEAK_RC);
                    if (stmt.len > 0 && ct->kind != IRON_TYPE_ENUM && !inline_release) {
                        iron_strbuf_appendf(&ctx->struct_bodies, "static void %s_drop(%s *self);\n",
                                            emit_type_to_c(ct, ctx), emit_type_to_c(ct, ctx));
                    }
                    if (stmt.len > 0) {
                        iron_strbuf_appendf(&obj_drops, "%s", iron_strbuf_get(&stmt));
                    }
                    iron_strbuf_free(&stmt);
                }

                iron_strbuf_appendf(&ctx->struct_bodies,
                    "/* Phase 26 OQ-03 (Plan 26-03) + Phase 27 OQ-04 (Plan 27-03):\n"
                    " * env-drop companion for %s.\n"
                    " * Releases each rc/weak-rc-typed captured field then frees the\n"
                    " * heap env block. Symbol is preserved for future drop-stack\n"
                    " * wiring; the body is emitted today so that closure rc/weak-rc\n"
                    " * captures contribute count(iron_rc_release) +\n"
                    " * count(iron_weak_rc_release) matching the construct-time\n"
                    " * count(iron_rc_retain) + count(iron_weak_rc_retain)\n"
                    " * (test_oq03 + test_oq04 closure_retain_release invariants). */\n"
                    "static void %s_env_drop(void *env_void) {\n"
                    "    if (!env_void) return;\n"
                    "    %s *_env = (%s *)env_void;\n",
                    func_name, func_name, env_type, env_type);
                bool any_rc_field = false;
                for (int ci = 0; ci < cap_count; ci++) {
                    if (cap_meta[ci].is_mutable) {
                        if (cap_meta[ci].is_boxed) {
                            /* The env's share of the capture cell (#210); a
                             * cell holding a closure may be a cycle (#246). */
                            bool cl = cap_meta[ci].type && cap_meta[ci].type->kind == IRON_TYPE_FUNC;
                            iron_strbuf_appendf(&ctx->struct_bodies,
                                "    %s(_env->%s);\n",
                                cl ? "iron_cell_release_closure" : "iron_cell_release",
                                cap_c_name(cap_meta[ci].name, ctx));
                            any_rc_field = true;
                        }
                        continue;
                    }
                    Iron_Type *cap_ty = cap_meta[ci].type;
                    if (!cap_ty) continue;
                    if (cap_ty->kind == IRON_TYPE_RC) {
                        iron_strbuf_appendf(&ctx->struct_bodies,
                            "    iron_rc_release((void *)_env->%s);\n",
                            cap_c_name(cap_meta[ci].name, ctx));
                        any_rc_field = true;
                    } else if (cap_ty->kind == IRON_TYPE_WEAK_RC) {
                        /* Phase 27 OQ-04: env_drop releases weak-rc capture,
                         * mirror of Phase 26 OQ-03. iron_weak_rc_release
                         * relaxed-decs weak_count; if both counts hit 0
                         * the block is freed (Plan 27-01 substrate). */
                        iron_strbuf_appendf(&ctx->struct_bodies,
                            "    iron_weak_rc_release((void *)_env->%s);\n",
                            cap_c_name(cap_meta[ci].name, ctx));
                        any_rc_field = true;  /* triggers env_drop emission for weak-rc-only captures */
                    } else if (cap_ty->kind == IRON_TYPE_STRING) {
                        /* A captured string is the env's own share (#182). */
                        iron_strbuf_appendf(&ctx->struct_bodies,
                            "    iron_string_release(&_env->%s);\n", cap_c_name(cap_meta[ci].name, ctx));
                        any_rc_field = true;
                    } else if (cap_ty->kind == IRON_TYPE_FUNC) {
                        /* A captured closure is the env's own share (#190). */
                        iron_strbuf_appendf(&ctx->struct_bodies,
                            "    iron_closure_release(_env->%s);\n", cap_c_name(cap_meta[ci].name, ctx));
                        any_rc_field = true;
                    }
                }
                /* The env's copies of captured val objects (#257). */
                if (obj_drops.len > 0) {
                    iron_strbuf_appendf(&ctx->struct_bodies, "%s", iron_strbuf_get(&obj_drops));
                    any_rc_field = true;
                }
                iron_strbuf_free(&obj_drops);
                if (!any_rc_field) {
                    iron_strbuf_appendf(&ctx->struct_bodies,
                        "    (void)_env;  /* no rc-typed captures */\n");
                }
                iron_strbuf_appendf(&ctx->struct_bodies,
                    "    iron_closure_env_free(env_void);\n"
                    "}\n\n");
                /* `holds` companion (#246): does this env own a share of a
                 * given capture cell? Lets a frame break the cycle of a
                 * lambda stored in the var it captures. */
                bool any_cell = false;
                for (int ci = 0; ci < cap_count; ci++)
                    if (cap_meta[ci].is_mutable && cap_meta[ci].is_boxed) any_cell = true;
                if (any_cell) {
                    iron_strbuf_appendf(&ctx->struct_bodies,
                        "static bool %s_env_holds(void *env_void, void *cell) {\n"
                        "    %s *_env = (%s *)env_void;\n"
                        "    return ", func_name, env_type, env_type);
                    bool first = true;
                    for (int ci = 0; ci < cap_count; ci++) {
                        if (!(cap_meta[ci].is_mutable && cap_meta[ci].is_boxed)) continue;
                        iron_strbuf_appendf(&ctx->struct_bodies, "%s(void *)_env->%s == cell",
                                            first ? "" : " || ", cap_c_name(cap_meta[ci].name, ctx));
                        first = false;
                    }
                    iron_strbuf_appendf(&ctx->struct_bodies, ";\n}\n");
                    /* The env side: when the last outside copy of this
                     * closure goes while a closure-typed cell this env
                     * alone holds still stores it, clear and release it. */
                    iron_strbuf_appendf(&ctx->struct_bodies,
                        "static void %s_env_cycle_break(void *env_void) {\n"
                        "    %s *_env = (%s *)env_void;\n", func_name, env_type, env_type);
                    for (int ci = 0; ci < cap_count; ci++) {
                        if (!(cap_meta[ci].is_mutable && cap_meta[ci].is_boxed)) continue;
                        if (!cap_meta[ci].type || cap_meta[ci].type->kind != IRON_TYPE_FUNC) continue;
                        const char *cn = cap_c_name(cap_meta[ci].name, ctx);
                        iron_strbuf_appendf(&ctx->struct_bodies,
                            "    if (iron_cell_count(_env->%s) == 1 && ((Iron_Closure *)_env->%s)->env == env_void) {\n"
                            "        Iron_Closure _dead = *(Iron_Closure *)_env->%s;\n"
                            "        ((Iron_Closure *)_env->%s)->fn = NULL;\n"
                            "        ((Iron_Closure *)_env->%s)->env = NULL;\n"
                            "        iron_closure_release(_dead);\n"
                            "        return;\n"
                            "    }\n", cn, cn, cn, cn, cn);
                    }
                    iron_strbuf_appendf(&ctx->struct_bodies, "    (void)_env;\n}\n\n");
                }
            }

            /* Allocate env struct */
            emit_indent(sb, ind);
            /* The env is counted (#190): its drop runs when the last copy
             * of the closure is released. */
            iron_strbuf_appendf(sb, "%s *_env_%u = (%s *)iron_closure_env_alloc(sizeof(%s), %s_env_drop);\n",
                                env_type, instr->id, env_type, env_type, func_name);
            {
                bool any_cell = false;
                for (int ci = 0; ci < cap_count; ci++)
                    if (cap_meta[ci].is_mutable && cap_meta[ci].is_boxed) any_cell = true;
                if (any_cell) {
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "iron_closure_env_set_holds(_env_%u, %s_env_holds, %s_env_cycle_break);\n",
                                        instr->id, func_name, func_name);
                }
            }

            /* Populate env fields */
            for (int ci = 0; ci < cap_count; ci++) {
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "_env_%u->%s = ", instr->id, cap_c_name(cap_meta[ci].name, ctx));
                if (cap_meta[ci].is_mutable || cap_meta[ci].is_borrowed) {
                    /* var capture: store the address of the outer variable's
                     * storage. A borrowed nocopy capture uses the same address
                     * path but remains immutable in the lifted body (#704). */
                    emit_receiver_addr(sb, fn, ctx, instr->make_closure.captures[ci],
                                       ctx->current_block_id);
                } else {
                    /* val capture: store loaded value */
                    emit_capture_val(sb, instr->make_closure.captures[ci], ctx);
                }
                iron_strbuf_appendf(sb, ";\n");
                if (cap_meta[ci].is_mutable && cap_meta[ci].is_boxed) {
                    /* The env takes its own share of the capture cell (#210). */
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "iron_cell_retain(_env_%u->%s);\n",
                                        instr->id, cap_c_name(cap_meta[ci].name, ctx));
                }
                if (!cap_meta[ci].is_mutable && cap_meta[ci].type &&
                    cap_meta[ci].type->kind == IRON_TYPE_STRING) {
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "iron_string_retain(&_env_%u->%s);\n",
                                        instr->id, cap_c_name(cap_meta[ci].name, ctx));
                }
                if (!cap_meta[ci].is_mutable && cap_meta[ci].type &&
                    cap_meta[ci].type->kind == IRON_TYPE_FUNC) {
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "iron_closure_retain(_env_%u->%s);\n",
                                        instr->id, cap_c_name(cap_meta[ci].name, ctx));
                }
                /* A captured val object (interface, vector, optional) is a
                 * copy the env owns: fix it up like any other copy (#257). */
                if (!cap_meta[ci].is_mutable && !cap_meta[ci].is_borrowed &&
                        !cap_meta[ci].is_heap_handle && cap_meta[ci].type &&
                    capture_env_owns_copy(cap_meta[ci].type)) {
                    char lv[300];
                    snprintf(lv, sizeof(lv), "_env_%u->%s", instr->id, cap_c_name(cap_meta[ci].name, ctx));
                    emit_copy_fixup_lvalue(sb, ind, ctx, cap_meta[ci].type, lv);
                }
            }

            /* Build Iron_Closure with env */
            emit_indent(sb, ind);
            if (is_hoisted) {
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = (Iron_Closure){ .env = _env_%u, .fn = (void(*)(void*))%s };\n",
                                    instr->id, func_name);
            } else {
                iron_strbuf_appendf(sb, "Iron_Closure ");
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb,
                    " = { .env = _env_%u, .fn = (void(*)(void*))%s };\n",
                    instr->id, func_name);
            }
        } else {
            /* Non-capturing: Iron_Closure with NULL env */
            emit_indent(sb, ind);
            if (is_hoisted) {
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb, " = (Iron_Closure){ .env = NULL, .fn = (void(*)(void*))%s };\n",
                                    func_name);
            } else {
                iron_strbuf_appendf(sb, "Iron_Closure ");
                emit_val(sb, instr->id);
                iron_strbuf_appendf(sb,
                    " = { .env = NULL, .fn = (void(*)(void*))%s };\n",
                    func_name);
            }
        }
        break;
    }

    case IRON_LIR_FUNC_REF: {
        /* FUNC_REF values are resolved directly from the value_table at CALL
         * sites (see the IRON_LIR_CALL case), so the emitted void* cast is
         * dead code.  Skip emission entirely for all FUNC_REF instructions. */
        break;
    }

    /* ── Concurrency ────────────────────────────────────────────────────── */

    case IRON_LIR_SPAWN: {
        char pool_name[48];
        const char *pool = NULL;
        /* The task's name as a C string literal, or NULL: a bound spawn
         * hands it to the runtime, which names the task when the system
         * refuses its thread (#1878). */
        Iron_StrBuf task_lit = iron_strbuf_create(32);
        {
            const IronLIR_Func *lifted =
                emit_find_lir_func_by_name(ctx, instr->spawn.lifted_func_name);
            if (lifted && lifted->task_name && *lifted->task_name) {
                iron_strbuf_appendf(&task_lit, "\"");
                for (const char *c = lifted->task_name; *c; c++) {
                    unsigned char ch = (unsigned char)*c;
                    if (ch == '\\' || ch == '"') iron_strbuf_appendf(&task_lit, "\\%c", ch);
                    else if (ch < 0x20 || ch == 0x7f) iron_strbuf_appendf(&task_lit, "\\%03o", ch);
                    else iron_strbuf_appendf(&task_lit, "%c", ch);
                }
                iron_strbuf_appendf(&task_lit, "\"");
            } else {
                iron_strbuf_appendf(&task_lit, "NULL");
            }
        }
        if (instr->spawn.pool_val != IRON_LIR_VALUE_INVALID) {
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "Iron_Pool *iron__pool_%u = (Iron_Pool *)(%s.handle);\n",
                                instr->id, emit_vname(instr->spawn.pool_val));
            snprintf(pool_name, sizeof(pool_name), "iron__pool_%u", instr->id);
            pool = pool_name;
        }
        const char *func_name   = instr->spawn.lifted_func_name;
        const char *c_func_name = emit_mangle_func_name(func_name, ctx->arena);
        int cap_count = instr->spawn.capture_count;
        Iron_CaptureEntry *cap_meta = instr->spawn.capture_metadata;

        /* If there are captures, emit an env struct typedef. The env struct is
         * heap-allocated and passed as void* to the wrapper. The lifted spawn
         * function receives void* _env as its first parameter (like lambdas). */
        const char *env_type = NULL;
        if (cap_count > 0 && cap_meta) {
            /* Env struct type: <func_name>_env_t */
            Iron_StrBuf env_type_sb = iron_strbuf_create(64);
            iron_strbuf_appendf(&env_type_sb, "%s_env_t", func_name);
            env_type = iron_arena_strdup(ctx->arena,
                                         iron_strbuf_get(&env_type_sb),
                                         env_type_sb.len);
            if (!env_type) iron_oom_abort("emit_c.c:emit_instr SPAWN env_type");
            iron_strbuf_free(&env_type_sb);

            emit_closure_env_typedef(ctx, env_type, cap_meta, cap_count);
        }

        if (instr->type && instr->type->kind != IRON_TYPE_VOID) {
            /* Handled spawn: generate a wrapper that captures the result into
             * the handle's result field, then start the thread.
             *
             * For non-capturing spawns: arg is the handle itself (self-ref pattern).
             * For capturing spawns (void return): arg is the env struct; use
             *   Iron_handle_create(wrapper, env_arg) for the handle.
             * For capturing spawns (non-void return): the wrapper receives the
             * handle and publishes its result before completion is signalled.
             */

            /* Build a deterministic wrapper name */
            Iron_StrBuf wrapper_sb = iron_strbuf_create(64);
            iron_strbuf_appendf(&wrapper_sb, "%s_wrapper", c_func_name);
            const char *wrapper_name = iron_arena_strdup(ctx->arena,
                                                          iron_strbuf_get(&wrapper_sb),
                                                          wrapper_sb.len);
            if (!wrapper_name) iron_oom_abort("emit_c.c:emit_instr SPAWN wrapper_name");
            iron_strbuf_free(&wrapper_sb);

            /* Look up the lifted function to determine its return type */
            IronLIR_Func *lifted_fn = NULL;
            for (int fi = 0; fi < ctx->module->func_count; fi++) {
                if (ctx->module->funcs[fi]->name &&
                    strcmp(ctx->module->funcs[fi]->name, func_name) == 0) {
                    lifted_fn = ctx->module->funcs[fi];
                    break;
                }
            }

            bool has_return = lifted_fn && lifted_fn->return_type &&
                              lifted_fn->return_type->kind != IRON_TYPE_VOID;
            const char *ret_c = has_return
                ? emit_type_to_c(lifted_fn->return_type, ctx)
                : NULL;

            /* The env's copies of captured val objects are dropped with the
             * env (#262). Built before the wrapper's text starts: ensuring
             * the glue appends to lifted_funcs too. */
            Iron_StrBuf spawn_obj_drops = iron_strbuf_create(64);
            for (int ci = 0; cap_meta && ci < cap_count; ci++) {
                if (cap_meta[ci].is_mutable) continue;
                if (cap_meta[ci].is_borrowed || cap_meta[ci].is_heap_handle) continue;
                Iron_Type *ct = cap_meta[ci].type;
                if (!capture_env_owns_copy(ct))
                    continue;
                char lv[300];
                snprintf(lv, sizeof(lv), "_e->%s", cap_c_name(cap_meta[ci].name, ctx));
                emit_drop_lvalue(&spawn_obj_drops, 1, ctx, ct, lv);
            }

            /* The wrapper, written once: a spawn in a deferred block is
             * emitted at every exit of the block, and each copy wrote the
             * wrapper again (C redefinition). */
            Iron_StrBuf spawn_wrap = iron_strbuf_create(256);
            iron_strbuf_appendf(&spawn_wrap,
                has_return && cap_count > 0 && cap_meta && env_type
                    ? "static void %s(void *_arg, Iron_Handle *_h) {\n"
                    : "static void %s(void *_arg) {\n",
                wrapper_name);

            if (cap_count > 0 && cap_meta && env_type) {
                /* Capturing spawn: arg is the env struct. Result-bearing
                 * wrappers publish through the handle before the runtime
                 * signals completion, then release the one-shot env. */
                if (has_return && ret_c) {
                    iron_strbuf_appendf(&spawn_wrap,
                        "    %s *_e = (%s *)_arg;\n", env_type, env_type);
                    iron_strbuf_appendf(&spawn_wrap,
                        "    %s _result = %s(_e);\n", ret_c, c_func_name);
                    emit_spawn_publish_result(&spawn_wrap, ctx, lifted_fn->return_type, ret_c);
                    emit_spawn_env_string_releases(&spawn_wrap, ctx, cap_meta, cap_count);
                    iron_strbuf_appendf(&spawn_wrap, "%s", iron_strbuf_get(&spawn_obj_drops));
                    iron_strbuf_appendf(&spawn_wrap,
                        "    iron_mem_free(_arg);\n");
                } else {
                    iron_strbuf_appendf(&spawn_wrap,
                        "    %s *_e = (%s *)_arg;\n", env_type, env_type);
                    iron_strbuf_appendf(&spawn_wrap,
                        "    %s(_e);\n", c_func_name);
                    emit_spawn_env_string_releases(&spawn_wrap, ctx, cap_meta, cap_count);
                    iron_strbuf_appendf(&spawn_wrap, "%s", iron_strbuf_get(&spawn_obj_drops));
                    iron_strbuf_appendf(&spawn_wrap, "    iron_mem_free(_arg);\n");
                }
            } else {
                /* Non-capturing spawn: arg is the handle itself (self-ref) */
                iron_strbuf_appendf(&spawn_wrap,
                    "    Iron_Handle *_h = (Iron_Handle *)_arg;\n");
                if (has_return && ret_c) {
                    iron_strbuf_appendf(&spawn_wrap,
                        "    %s _result = %s();\n", ret_c, c_func_name);
                    emit_spawn_publish_result(&spawn_wrap, ctx, lifted_fn->return_type, ret_c);
                } else {
                    iron_strbuf_appendf(&spawn_wrap,
                        "    %s();\n", c_func_name);
                }
            }

            iron_strbuf_appendf(&spawn_wrap, "}\n\n");
            iron_strbuf_free(&spawn_obj_drops);
            if (shgeti(ctx->mono_registry, (char *)wrapper_name) < 0) {
                shput(ctx->mono_registry, (char *)wrapper_name, true);
                iron_strbuf_appendf(&ctx->lifted_funcs, "%s", iron_strbuf_get(&spawn_wrap));
            }
            iron_strbuf_free(&spawn_wrap);

            if (cap_count > 0 && cap_meta && env_type) {
                /* Capturing handled spawn: allocate env, populate, use Iron_handle_create */
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "%s *_env_%u = (%s *)iron_mem_alloc(sizeof(%s));\n",
                    env_type, instr->id, env_type, env_type);
                /* FIX-02 Phase 67-02: OOM guard on closure env (B) */
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb,
                    "if (!_env_%u) iron_oom_abort(\"emit_c closure env (B)\");\n",
                    instr->id);
                /* Populate env fields */
                for (int ci = 0; ci < cap_count; ci++) {
                    emit_indent(sb, ind);
                    iron_strbuf_appendf(sb, "_env_%u->%s = ", instr->id, cap_c_name(cap_meta[ci].name, ctx));
                    if (cap_meta[ci].is_mutable || cap_meta[ci].is_borrowed) {
                        /* the outer variable's storage, as for a closure:
                         * in a lifted body that is the enclosing env's
                         * pointer, not the address of its alias slot */
                        emit_receiver_addr(sb, fn, ctx, instr->spawn.captures[ci],
                                           ctx->current_block_id);
                    } else {
                        emit_capture_rhs(sb, instr->spawn.captures[ci], &cap_meta[ci], ctx);
                    }
                    iron_strbuf_appendf(sb, ";\n");
                    if (!cap_meta[ci].is_mutable && cap_meta[ci].type &&
                        cap_meta[ci].type->kind == IRON_TYPE_STRING) {
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "iron_string_retain(&_env_%u->%s);\n",
                                            instr->id, cap_c_name(cap_meta[ci].name, ctx));
                    }
                    if (!cap_meta[ci].is_mutable && cap_meta[ci].type &&
                        cap_meta[ci].type->kind == IRON_TYPE_FUNC) {
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "iron_closure_retain(_env_%u->%s);\n",
                                            instr->id, cap_c_name(cap_meta[ci].name, ctx));
                    }
                    /* A captured val object is the env's own copy (#262). */
                    if (!cap_meta[ci].is_mutable && !cap_meta[ci].is_borrowed &&
                        !cap_meta[ci].is_heap_handle && cap_meta[ci].type &&
                        capture_env_owns_copy(cap_meta[ci].type)) {
                        char lv[300];
                        snprintf(lv, sizeof(lv), "_env_%u->%s", instr->id, cap_c_name(cap_meta[ci].name, ctx));
                        emit_copy_fixup_lvalue(sb, ind, ctx, cap_meta[ci].type, lv);
                    }
                }
                emit_spawn_env_cell_retains(sb, ctx, ind, instr->id, cap_meta, cap_count);
                /* Result wrappers receive both env and handle so the value is
                 * visible to await before completion is signalled. */
                emit_indent(sb, ind);
                if (!is_hoisted) iron_strbuf_appendf(sb, "Iron_Handle *");
                emit_val(sb, instr->id);
                if (pool) {
                    iron_strbuf_appendf(sb, " = iron_handle_start(%s, %s, %s, _env_%u, false);\n",
                                        pool, has_return ? "NULL" : wrapper_name,
                                        has_return ? wrapper_name : "NULL", instr->id);
                } else if (has_return) {
                    iron_strbuf_appendf(sb, " = Iron_handle_create_result("
                                        "(void (*)(void *, Iron_Handle *))%s, _env_%u, %s);\n",
                                        wrapper_name, instr->id, iron_strbuf_get(&task_lit));
                } else {
                    iron_strbuf_appendf(sb, " = Iron_handle_create("
                                        "(void (*)(void *))%s, _env_%u, %s);\n",
                                        wrapper_name, instr->id, iron_strbuf_get(&task_lit));
                }
            } else {
                /* Non-capturing handled spawn: use iron_handle_create_self_ref */
                emit_indent(sb, ind);
                if (!is_hoisted) iron_strbuf_appendf(sb, "Iron_Handle *");
                emit_val(sb, instr->id);
                if (pool)
                    iron_strbuf_appendf(sb, " = iron_handle_start(%s, %s, NULL, NULL, true);\n",
                                        pool, wrapper_name);
                else iron_strbuf_appendf(sb, " = iron_handle_create_self_ref("
                                    "(void (*)(void *))%s, %s);\n", wrapper_name,
                                    iron_strbuf_get(&task_lit));
            }
        } else {
            /* Fire-and-forget spawn -- use pool_submit */
            if (cap_count > 0 && cap_meta && env_type) {
                /* Capturing fire-and-forget: allocate env, populate, submit */
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "{\n");
                int inner = ind + 1;
                emit_indent(sb, inner);
                iron_strbuf_appendf(sb, "%s *_env_%u = (%s *)iron_mem_alloc(sizeof(%s));\n",
                    env_type, instr->id, env_type, env_type);
                /* FIX-02 Phase 67-02: OOM guard on closure env (C) */
                emit_indent(sb, inner);
                iron_strbuf_appendf(sb,
                    "if (!_env_%u) iron_oom_abort(\"emit_c closure env (C)\");\n",
                    instr->id);
                for (int ci = 0; ci < cap_count; ci++) {
                    emit_indent(sb, inner);
                    iron_strbuf_appendf(sb, "_env_%u->%s = ", instr->id, cap_c_name(cap_meta[ci].name, ctx));
                    if (cap_meta[ci].is_mutable || cap_meta[ci].is_borrowed) {
                        /* the outer variable's storage, as for a closure:
                         * in a lifted body that is the enclosing env's
                         * pointer, not the address of its alias slot */
                        emit_receiver_addr(sb, fn, ctx, instr->spawn.captures[ci],
                                           ctx->current_block_id);
                    } else {
                        emit_capture_rhs(sb, instr->spawn.captures[ci], &cap_meta[ci], ctx);
                    }
                    iron_strbuf_appendf(sb, ";\n");
                    if (!cap_meta[ci].is_mutable && cap_meta[ci].type &&
                        cap_meta[ci].type->kind == IRON_TYPE_STRING) {
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "iron_string_retain(&_env_%u->%s);\n",
                                            instr->id, cap_c_name(cap_meta[ci].name, ctx));
                    }
                    if (!cap_meta[ci].is_mutable && cap_meta[ci].type &&
                        cap_meta[ci].type->kind == IRON_TYPE_FUNC) {
                        emit_indent(sb, ind);
                        iron_strbuf_appendf(sb, "iron_closure_retain(_env_%u->%s);\n",
                                            instr->id, cap_c_name(cap_meta[ci].name, ctx));
                    }
                    /* A captured val object is the env's own copy (#262). */
                    if (!cap_meta[ci].is_mutable && !cap_meta[ci].is_borrowed &&
                        !cap_meta[ci].is_heap_handle && cap_meta[ci].type &&
                        capture_env_owns_copy(cap_meta[ci].type)) {
                        char lv[300];
                        snprintf(lv, sizeof(lv), "_env_%u->%s", instr->id, cap_c_name(cap_meta[ci].name, ctx));
                        emit_copy_fixup_lvalue(sb, ind, ctx, cap_meta[ci].type, lv);
                    }
                }
                emit_spawn_env_cell_retains(sb, ctx, inner, instr->id, cap_meta, cap_count);
                /* Emit a simple wrapper that calls with env and frees */
                Iron_StrBuf ff_wrapper_sb = iron_strbuf_create(64);
                iron_strbuf_appendf(&ff_wrapper_sb, "%s_ff_wrapper", c_func_name);
                const char *ff_wrapper = iron_arena_strdup(ctx->arena,
                                                            iron_strbuf_get(&ff_wrapper_sb),
                                                            ff_wrapper_sb.len);
                if (!ff_wrapper) iron_oom_abort("emit_c.c:emit_instr SPAWN ff_wrapper");
                iron_strbuf_free(&ff_wrapper_sb);

                if (shgeti(ctx->mono_registry, (char *)ff_wrapper) < 0) {
                    shput(ctx->mono_registry, (char *)ff_wrapper, true);
                    /* The env's shares and copies go with the env (#262):
                     * built first, since ensuring glue appends to lifted_funcs. */
                    Iron_StrBuf ff_call = iron_strbuf_create(64);
                    emit_ff_spawn_call(&ff_call, ctx, func_name, c_func_name, "_e");
                    Iron_StrBuf ff_drops = iron_strbuf_create(64);
                    emit_spawn_env_string_releases(&ff_drops, ctx, cap_meta, cap_count);
                    for (int ci = 0; ci < cap_count; ci++) {
                        if (cap_meta[ci].is_mutable) continue;
                        if (cap_meta[ci].is_borrowed || cap_meta[ci].is_heap_handle) continue;
                        Iron_Type *ct = cap_meta[ci].type;
                        if (!capture_env_owns_copy(ct))
                            continue;
                        char lv[300];
                        snprintf(lv, sizeof(lv), "_e->%s", cap_c_name(cap_meta[ci].name, ctx));
                        emit_drop_lvalue(&ff_drops, 1, ctx, ct, lv);
                    }
                    iron_strbuf_appendf(&ctx->lifted_funcs,
                        "static void %s(void *_arg) {\n", ff_wrapper);
                    iron_strbuf_appendf(&ctx->lifted_funcs,
                        "    %s *_e = (%s *)_arg;\n", env_type, env_type);
                    iron_strbuf_appendf(&ctx->lifted_funcs, "%s", iron_strbuf_get(&ff_call));
                    iron_strbuf_appendf(&ctx->lifted_funcs, "%s", iron_strbuf_get(&ff_drops));
                    iron_strbuf_appendf(&ctx->lifted_funcs,
                        "    iron_mem_free(_arg);\n");
                    iron_strbuf_appendf(&ctx->lifted_funcs, "}\n\n");
                    iron_strbuf_free(&ff_drops);
                    iron_strbuf_free(&ff_call);
                }

                emit_indent(sb, inner);
                iron_strbuf_appendf(sb, "Iron_pool_submit(%s, %s, _env_%u);\n",
                    pool ? pool : "Iron_global_pool", ff_wrapper, instr->id);
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "}\n");
            } else {
                /* Non-capturing fire-and-forget: through a wrapper with
                 * the pool's signature. */
                Iron_StrBuf ffw_sb = iron_strbuf_create(64);
                iron_strbuf_appendf(&ffw_sb, "%s_ff_wrapper", c_func_name);
                const char *ffw = iron_arena_strdup(ctx->arena, iron_strbuf_get(&ffw_sb), ffw_sb.len);
                if (!ffw) iron_oom_abort("emit_c.c:emit_instr SPAWN ff wrapper (no env)");
                iron_strbuf_free(&ffw_sb);
                if (shgeti(ctx->mono_registry, (char *)ffw) < 0) {
                    shput(ctx->mono_registry, (char *)ffw, true);
                    Iron_StrBuf ff_call = iron_strbuf_create(64);
                    emit_ff_spawn_call(&ff_call, ctx, func_name, c_func_name, NULL);
                    iron_strbuf_appendf(&ctx->lifted_funcs,
                        "static void %s(void *_arg) {\n    (void)_arg;\n%s}\n\n",
                        ffw, iron_strbuf_get(&ff_call));
                    iron_strbuf_free(&ff_call);
                }
                emit_indent(sb, ind);
                iron_strbuf_appendf(sb, "Iron_pool_submit(");
                iron_strbuf_appendf(sb, "%s", pool ? pool : "Iron_global_pool");
                iron_strbuf_appendf(sb, ", %s, NULL);\n", ffw);
            }
        }
        iron_strbuf_free(&task_lit);
        break;
    }

    case IRON_LIR_PARALLEL_FOR: {
        /* Range-splitting parallel-for pattern using Iron_pool_submit.
         *
         * Without captures: chunk function has signature void chunk(int64_t i)
         * With captures: chunk function has signature void chunk(void *_env, int64_t i)
         *   and the ctx struct embeds the env fields.
         *
         * We emit:
         *   1. Optionally an env struct typedef for captured variables.
         *   2. A context struct: { int64_t start; int64_t end; [env fields] }
         *   3. A wrapper function looping [start,end) calling chunk for each i.
         *   4. Inline range-splitting logic that malloc's a ctx per chunk + submits.
         *   5. Iron_pool_barrier at the end.
         */
        const char *chunk_func = instr->parallel_for.chunk_func_name;
        int pfor_cap_count = instr->parallel_for.capture_count;
        Iron_CaptureEntry *pfor_cap_meta = instr->parallel_for.capture_metadata;

        /* Derive context struct name and wrapper name from chunk func name */
        Iron_StrBuf ctx_type_sb = iron_strbuf_create(64);
        iron_strbuf_appendf(&ctx_type_sb, "%s_ctx", chunk_func);
        const char *ctx_type = iron_arena_strdup(ctx->arena,
                                                   iron_strbuf_get(&ctx_type_sb),
                                                   ctx_type_sb.len);
        if (!ctx_type) iron_oom_abort("emit_c.c:emit_instr PARALLEL_FOR ctx_type");
        iron_strbuf_free(&ctx_type_sb);

        Iron_StrBuf wrapper_sb = iron_strbuf_create(64);
        iron_strbuf_appendf(&wrapper_sb, "%s_wrapper", chunk_func);
        const char *wrapper_name = iron_arena_strdup(ctx->arena,
                                                       iron_strbuf_get(&wrapper_sb),
                                                       wrapper_sb.len);
        if (!wrapper_name) iron_oom_abort("emit_c.c:emit_instr PARALLEL_FOR wrapper_name");
        iron_strbuf_free(&wrapper_sb);

        /* Emit context struct typedef into lifted_funcs section.
         * For capturing pfor, embed env fields directly in the ctx struct.
         * Written once: a parallel for in a deferred block is emitted at
         * every exit of the block (C redefinition). */
        Iron_StrBuf pfor_wrap = iron_strbuf_create(512);
        iron_strbuf_appendf(&pfor_wrap, "typedef struct {\n");
        iron_strbuf_appendf(&pfor_wrap, "    int64_t start;\n");
        iron_strbuf_appendf(&pfor_wrap, "    int64_t end;\n");
        if (pfor_cap_count > 0 && pfor_cap_meta) {
            for (int ci = 0; ci < pfor_cap_count; ci++) {
                const char *field_type = pfor_cap_meta[ci].type
                                         ? emit_type_to_c(pfor_cap_meta[ci].type, ctx)
                                         : "void*";
                if (pfor_cap_meta[ci].is_mutable) {
                    iron_strbuf_appendf(&pfor_wrap,
                        "    %s *%s;\n", field_type, cap_c_name(pfor_cap_meta[ci].name, ctx));
                } else {
                    iron_strbuf_appendf(&pfor_wrap,
                        "    %s %s;\n", field_type, cap_c_name(pfor_cap_meta[ci].name, ctx));
                }
            }
        }
        iron_strbuf_appendf(&pfor_wrap, "} %s;\n\n", ctx_type);

        /* Resolve the mangled C name for the chunk function. */
        const char *chunk_c_name = emit_mangle_func_name(chunk_func, ctx->arena);

        /* Emit wrapper function into lifted_funcs section.
         * For captures, build a pseudo-env and pass it as first arg. */
        iron_strbuf_appendf(&pfor_wrap,
            "static void %s(void *_arg) {\n", wrapper_name);
        iron_strbuf_appendf(&pfor_wrap,
            "    %s *_c = (%s *)_arg;\n", ctx_type, ctx_type);
        iron_strbuf_appendf(&pfor_wrap,
            "    int64_t _start = _c->start;\n");
        iron_strbuf_appendf(&pfor_wrap,
            "    int64_t _end   = _c->end;\n");
        if (pfor_cap_count > 0 && pfor_cap_meta) {
            /* Build a local env struct to pass to the chunk function */
            Iron_StrBuf env_type_sb = iron_strbuf_create(64);
            iron_strbuf_appendf(&env_type_sb, "%s_env_t", chunk_func);
            const char *env_type = iron_arena_strdup(ctx->arena,
                                                      iron_strbuf_get(&env_type_sb),
                                                      env_type_sb.len);
            if (!env_type) iron_oom_abort("emit_c.c:emit_instr PARALLEL_FOR pfor_env_type");
            iron_strbuf_free(&env_type_sb);

            /* Emit env struct typedef (deduplicated) */
            if (shgeti(ctx->mono_registry, (char *)env_type) < 0) {
                shput(ctx->mono_registry, (char *)env_type, true);
                /* Pre-declare it in struct_bodies */
                iron_strbuf_appendf(&ctx->struct_bodies, "typedef struct {\n");
                for (int ci = 0; ci < pfor_cap_count; ci++) {
                    const char *field_type = pfor_cap_meta[ci].type
                                             ? emit_type_to_c(pfor_cap_meta[ci].type, ctx)
                                             : "void*";
                    if (pfor_cap_meta[ci].is_mutable) {
                        iron_strbuf_appendf(&ctx->struct_bodies,
                            "    %s *%s;\n", field_type, cap_c_name(pfor_cap_meta[ci].name, ctx));
                    } else {
                        iron_strbuf_appendf(&ctx->struct_bodies,
                            "    %s %s;\n", field_type, cap_c_name(pfor_cap_meta[ci].name, ctx));
                    }
                }
                iron_strbuf_appendf(&ctx->struct_bodies, "} %s;\n\n", env_type);
            }

            iron_strbuf_appendf(&pfor_wrap,
                "    %s _local_env;\n", env_type);
            for (int ci = 0; ci < pfor_cap_count; ci++) {
                iron_strbuf_appendf(&pfor_wrap,
                    "    _local_env.%s = _c->%s;\n",
                    cap_c_name(pfor_cap_meta[ci].name, ctx), cap_c_name(pfor_cap_meta[ci].name, ctx));
            }
            iron_strbuf_appendf(&pfor_wrap,
                "    iron_mem_free(_arg);\n");
            iron_strbuf_appendf(&pfor_wrap,
                "    for (int64_t _i = _start; _i < _end; _i++) {\n");
            iron_strbuf_appendf(&pfor_wrap,
                "        %s(&_local_env, _i);\n", chunk_c_name);
            iron_strbuf_appendf(&pfor_wrap,
                "    }\n");
        } else {
            iron_strbuf_appendf(&pfor_wrap,
                "    iron_mem_free(_arg);\n");
            iron_strbuf_appendf(&pfor_wrap,
                "    for (int64_t _i = _start; _i < _end; _i++) {\n");
            iron_strbuf_appendf(&pfor_wrap,
                "        %s(_i);\n", chunk_c_name);
            iron_strbuf_appendf(&pfor_wrap,
                "    }\n");
        }
        iron_strbuf_appendf(&pfor_wrap, "}\n\n");
        if (shgeti(ctx->mono_registry, (char *)wrapper_name) < 0) {
            shput(ctx->mono_registry, (char *)wrapper_name, true);
            iron_strbuf_appendf(&ctx->lifted_funcs, "%s", iron_strbuf_get(&pfor_wrap));
        }
        iron_strbuf_free(&pfor_wrap);

        /* Emit inline range-splitting and submission loop */
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "{\n");
        int inner = ind + 1;

        /* _total = range value */
        emit_indent(sb, inner);
        iron_strbuf_appendf(sb, "int64_t _total = ");
        emit_val(sb, instr->parallel_for.range_val);
        iron_strbuf_appendf(sb, ";\n");

        const char *pool = "Iron_global_pool";
        if (instr->parallel_for.pool_val != IRON_LIR_VALUE_INVALID) {
            emit_indent(sb, inner);
            iron_strbuf_appendf(sb, "Iron_Pool *iron__pool = (Iron_Pool *)%s.handle;\n",
                                emit_vname(instr->parallel_for.pool_val));
            pool = "iron__pool";
        }
        /* Thread count and chunk size */
        emit_indent(sb, inner);
        iron_strbuf_appendf(sb,
            "int64_t _nthreads = (int64_t)Iron_pool_thread_count(%s);\n", pool);
        emit_indent(sb, inner);
        iron_strbuf_appendf(sb, "if (_nthreads < 1) _nthreads = 1;\n");
        emit_indent(sb, inner);
        iron_strbuf_appendf(sb,
            "int64_t _chunk_size = (_total + _nthreads - 1) / _nthreads;\n");
        emit_indent(sb, inner);
        iron_strbuf_appendf(sb, "if (_chunk_size < 1) _chunk_size = 1;\n");

        /* The loop's own completion group: a pool-wide barrier would also
         * wait for the chunk running this loop (nested parallel for) or for
         * unrelated work, and deadlock. */
        emit_indent(sb, inner);
        iron_strbuf_appendf(sb, "Iron_PoolGroup _pgrp = {0};\n");

        /* Submission loop */
        emit_indent(sb, inner);
        iron_strbuf_appendf(sb,
            "for (int64_t _c = 0; _c < _total; _c += _chunk_size) {\n");
        int inner2 = inner + 1;
        emit_indent(sb, inner2);
        iron_strbuf_appendf(sb,
            "int64_t _end = (_c + _chunk_size > _total) ? _total : _c + _chunk_size;\n");
        emit_indent(sb, inner2);
        iron_strbuf_appendf(sb,
            "%s *_pctx = (%s *)iron_mem_alloc(sizeof(%s));\n",
            ctx_type, ctx_type, ctx_type);
        /* FIX-02 Phase 67-02: OOM guard on parallel-for ctx */
        emit_indent(sb, inner2);
        iron_strbuf_appendf(sb,
            "if (!_pctx) iron_oom_abort(\"emit_c parallel-for ctx\");\n");
        emit_indent(sb, inner2);
        iron_strbuf_appendf(sb, "_pctx->start = _c;\n");
        emit_indent(sb, inner2);
        iron_strbuf_appendf(sb, "_pctx->end = _end;\n");
        /* Populate env fields in ctx */
        if (pfor_cap_count > 0 && pfor_cap_meta) {
            for (int ci = 0; ci < pfor_cap_count; ci++) {
                emit_indent(sb, inner2);
                iron_strbuf_appendf(sb, "_pctx->%s = ", cap_c_name(pfor_cap_meta[ci].name, ctx));
                if (pfor_cap_meta[ci].is_mutable) {
                    emit_receiver_addr(sb, fn, ctx, instr->parallel_for.captures[ci],
                                       ctx->current_block_id);
                } else {
                    emit_capture_rhs(sb, instr->parallel_for.captures[ci],
                                     &pfor_cap_meta[ci], ctx);
                }
                iron_strbuf_appendf(sb, ";\n");
            }
        }
        emit_indent(sb, inner2);
        iron_strbuf_appendf(sb,
            "Iron_pool_submit_group(%s, %s, _pctx, &_pgrp);\n", pool, wrapper_name);
        emit_indent(sb, inner);
        iron_strbuf_appendf(sb, "}\n");

        /* Barrier */
        emit_indent(sb, inner);
        iron_strbuf_appendf(sb, "Iron_pool_group_wait(%s, &_pgrp);\n", pool);

        /* Close scope */
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "}\n");
        break;
    }

    case IRON_LIR_AWAIT:
        emit_indent(sb, ind);
        if (instr->type && instr->type->kind != IRON_TYPE_VOID &&
            !spawn_result_fits_pointer(instr->type)) {
            /* Boxed result: copy it out of the heap cell the wrapper filled. */
            const char *tc = emit_type_to_c(instr->type, ctx);
            iron_strbuf_appendf(sb, "%s *_box_%u = (%s *)iron_task_await(", tc, instr->id, tc);
            emit_expr_to_buf(sb, instr->await.handle, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ".ticket);\n");
            emit_indent(sb, ind);
            if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", tc);
            emit_val(sb, instr->id);
            iron_strbuf_appendf(sb, " = *_box_%u;\n", instr->id);
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "iron_mem_free_aligned(_box_%u);\n", instr->id);
            break;
        }
        if (instr->type && instr->type->kind != IRON_TYPE_VOID) {
            /* hoisted (used across blocks): declared at function entry */
            if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
            emit_val(sb, instr->id);
            /* back through intptr_t, as the wrapper published it: a direct
             * cast of void * to an enum or a narrow integer warned
             * (-Wvoid-pointer-to-enum-cast) */
            iron_strbuf_appendf(sb, " = (%s)(intptr_t)iron_task_await(",
                                emit_type_to_c(instr->type, ctx));
        } else {
            iron_strbuf_appendf(sb, "iron_task_await(");
        }
        emit_expr_to_buf(sb, instr->await.handle, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ".ticket);\n");
        break;

    /* ── SSA Phi (should be eliminated) ─────────────────────────────────── */

    case IRON_LIR_PHI:
        /* Should never reach here — phi_eliminate() runs before emission */
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "/* ERROR: phi not eliminated %s */\n",
                            emit_vname(instr->id));
        break;

    /* ── Poison ─────────────────────────────────────────────────────────── */

    case IRON_LIR_POISON:
        /* Skip poison instructions — they represent undefined behavior */
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "/* poison */\n");
        break;

    /* ── Phase 20 PTR-04/06/08/09 (Plan 20-02b): pointer ops ────────────── */

    /* IRON_LIR_ADDR_OF: emit `Iron_FatPtr _vN = (Iron_FatPtr){ .addr = &_vT,
     * .gen = SRC };` where SRC is iron_stack_gen for STACK source or the
     * IronAllocHdr-recovered gen for HEAP source. The cast on .addr keeps
     * the fat-pointer type-correct against `void *addr`.
     *
     * Plan 20-02b note: for the plumbing-and-tests scope of this plan the
     * ADDR_OF target is the LIR result-id of the operand; a future plan
     * (20-03 / Phase 21 follow-up) may grow a dedicated lvalue-chain
     * representation so emit_c can emit `&<expr>` without the underscore-v
     * indirection. Today's emit produces a syntactically-correct fat-ptr
     * literal: gen comes from the source tag; addr is `&_vT`. */
    case IRON_LIR_ADDR_OF: {
        g_addr_scope = instr->addr_of.scope_id;
        emit_indent(sb, ind);
        if (!is_hoisted)
            iron_strbuf_appendf(sb, "%s ", emit_debug_fatptr(ctx,
                emit_fat_ptr_pointee_type_c(fn, instr->id, ctx)));
        emit_val(sb, instr->id);
        /* 2026-07 remediation (4.2 boundary_field_pointer): `&container.field`
         * arrives as ADDR_OF targeting a GET_FIELD result. Emitting `&_vT`
         * either referenced a suppressed (inline-eligible) declaration —
         * invalid C — or took the address of a temporary COPY of the field.
         * Emit the field address IN PLACE instead: `&(<obj-lvalue>.field)`,
         * with the object chain unwrapped exactly like the GET_FIELD arms
         * (fat-ptr → ((T *)obj.addr)->field, rc/heap T* → obj->field, value
         * → obj.field). The generation keys to the PARENT allocation
         * (POINTER-CHECK-ELISION.md "field pointer keys to outermost
         * allocation"): parent fat ptr → parent .gen; else iron_stack_gen. */
        {
            IronLIR_ValueId tgt_vid = instr->addr_of.target;
            IronLIR_Instr *tgt_def =
                (tgt_vid != IRON_LIR_VALUE_INVALID &&
                 tgt_vid < (IronLIR_ValueId)arrlen(fn->value_table))
                    ? fn->value_table[tgt_vid] : NULL;
            if (tgt_def && tgt_def->kind == IRON_LIR_GET_FIELD &&
                tgt_def->field.field) {
                IronLIR_ValueId obj = tgt_def->field.object;
                const char *field_c = emit_c_user_member_path(tgt_def->field.field,
                                                              ctx->arena);
                bool obj_fat = emit_val_is_any_fat_ptr(fn, obj);
                if (!obj_fat && emit_val_is_checked_ptr_typed(fn, obj))
                    obj_fat = true;
                bool obj_ptr = !obj_fat &&
                    (emit_val_is_heap_ptr(fn, obj) ||
                     emit_val_is_unchecked_ptr_typed(fn, obj));
                if (!obj_fat && !obj_ptr) {
                    Iron_StrBuf col = iron_strbuf_create(128);
                    if (emit_column_field_addr(&col, fn, ctx, obj, tgt_def->field.field,
                                               ctx->current_block_id)) {
                        /* (The call that takes the pointer gives it the
                         * generation of the list's pin, #543.) */
                        iron_strbuf_appendf(sb, " = (Iron_FatPtr){ .addr = (void *)%s, .gen = ",
                                            iron_strbuf_get(&col));
                        emit_container_gen(sb, fn, ctx, obj, 0);
                        iron_strbuf_appendf(sb, " };\n");
                        iron_strbuf_free(&col);
                        break;
                    }
                    iron_strbuf_free(&col);
                }
                iron_strbuf_appendf(sb, " = (Iron_FatPtr){ .addr = (void *)&(");
                if (obj_fat) {
                    const char *ot = emit_fat_ptr_pointee_type_c(fn, obj, ctx);
                    if (!ot) ot = emit_checked_ptr_pointee_type_c(fn, obj, ctx);
                    iron_strbuf_appendf(sb, "((%s *)(", ot ? ot : "void");
                    emit_expr_to_buf(sb, obj, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ").addr)->%s", field_c);
                } else if (obj_ptr) {
                    emit_expr_to_buf(sb, obj, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, "->%s", field_c);
                } else if (emit_vid_is_storage_path(fn, obj)) {
                    /* The object is a binding (or a field chain rooted in
                     * one): its value is usually a LOAD, a copy, and the
                     * address of the copy's field loses every write made
                     * through the pointer. Address the binding's storage. */
                    iron_strbuf_appendf(sb, "(*");
                    emit_receiver_addr(sb, fn, ctx, obj, ctx->current_block_id);
                    iron_strbuf_appendf(sb, ").%s", field_c);
                } else {
                    emit_expr_to_buf(sb, obj, fn, ctx, ctx->current_block_id, 0);
                    iron_strbuf_appendf(sb, ".%s", field_c);
                }
                iron_strbuf_appendf(sb, "), .gen = ");
                emit_container_gen(sb, fn, ctx, obj, 0);
                iron_strbuf_appendf(sb, " };\n");
                break;
            }
        }
        bool target_is_heap_fp = emit_val_is_heap_fat_ptr(fn, instr->addr_of.target);
        if (fn->is_mut_receiver_method && instr->addr_of.target == 1) {
            /* `&self` (or self handed to a pointer parameter) in a
             * pointer-receiver method: the receiver parameter already is the
             * address; `&_v1` pointed at the parameter slot of this frame. */
            iron_strbuf_appendf(sb, " = (Iron_FatPtr){ .addr = (void *)");
            emit_val(sb, instr->addr_of.target);
            iron_strbuf_appendf(sb, ", .gen = %s };\n", emit_self_gen(fn));
        } else if (target_is_heap_fp) {
            /* HEAP: Phase 21 migration — the ADDR_OF target is an Iron_FatPtr
             * (result of IRON_LIR_HEAP_ALLOC). &world means "pointer to the
             * heap-allocated data", NOT a pointer to the fat-ptr struct itself.
             * Extract the type from the HEAP_ALLOC instruction so we can cast
             * through the void* slot: (void *)((T *)_vN.addr). */
            IronLIR_Instr *heap_instr = fn->value_table[instr->addr_of.target];
            const char *heap_type = emit_type_to_c(heap_instr->type, ctx);
            iron_strbuf_appendf(sb, " = (Iron_FatPtr){ .addr = (void *)((");
            iron_strbuf_appendf(sb, "%s *)", heap_type);
            emit_val(sb, instr->addr_of.target);
            iron_strbuf_appendf(sb, ".addr), .gen = ");
            emit_val(sb, instr->addr_of.target);
            iron_strbuf_appendf(sb, ".gen };\n");
        } else if (instr->addr_of.gen_source == IRON_LIR_GEN_STACK) {
            /* `&x`: the address of x's storage. The target is usually a
             * LOAD of the binding's slot, a copy; &copy made writes through
             * an unchecked pointer vanish. */
            iron_strbuf_appendf(sb, " = (Iron_FatPtr){ .addr = (void *)");
            if (emit_vid_is_storage_path(fn, instr->addr_of.target)) {
                emit_receiver_addr(sb, fn, ctx, instr->addr_of.target,
                                   ctx->current_block_id);
            } else {
                iron_strbuf_appendf(sb, "&");
                emit_val(sb, instr->addr_of.target);
            }
            iron_strbuf_appendf(sb, ", .gen = ");
            emit_place_gen(sb, fn, ctx, instr->addr_of.target, 0);
            iron_strbuf_appendf(sb, " };\n");
        } else {
            iron_strbuf_appendf(sb, " = (Iron_FatPtr){ .addr = (void *)&");
            emit_val(sb, instr->addr_of.target);
            iron_strbuf_appendf(sb, ", .gen = ");
            emit_val(sb, instr->addr_of.target);
            iron_strbuf_appendf(sb, ".gen };\n");
        }
        break;
    }

    /* IRON_LIR_PTR_LOAD: dispatch heap vs stack check, then load through
     * fp.addr. Pitfall 7 isomorphism: both check helpers are static-inline
     * with identical shapes so Phase 30 elision works on both with the
     * same template.
     * Phase 25 UNCK-03 (Plan 25-02): branch on is_unchecked — unchecked
     * pointers are bare C T* (8B); no gen check, no .addr indirection.
     * Pitfall 4 honored: checked ABI (Iron_FatPtr .addr) vs unchecked ABI
     * (bare T*) are structurally distinct in codegen. */
    case IRON_LIR_PTR_LOAD: {
        /* Recover fp's Iron_Type to check is_unchecked flag */
        IronLIR_Instr *fp_instr =
            (instr->ptr_load.fp < (IronLIR_ValueId)arrlen(fn->value_table))
                ? fn->value_table[instr->ptr_load.fp] : NULL;
        Iron_Type *fp_type = (fp_instr) ? fp_instr->type : NULL;
        /* (a parameter has no instruction) */
        if (!fp_instr && instr->ptr_load.fp >= 1 &&
            instr->ptr_load.fp <= (IronLIR_ValueId)fn->param_count)
            fp_type = fn->params[instr->ptr_load.fp - 1].type;
        bool is_unchecked_load = (fp_type &&
                                  fp_type->kind == IRON_TYPE_PTR &&
                                  fp_type->ptr.is_unchecked);
        /* The object behind a `shared` handle, read whole (#2419): the
         * handle is the address of the object. */
        if (fp_type && fp_type->kind == IRON_TYPE_RC) is_unchecked_load = true;

        if (is_unchecked_load) {
            /* Phase 25 UNCK-03: bare C dereference — no gen check.
             * fp holds raw T* (8B per UNCHECKED-LAYOUT.md ABI).
             * Pitfall 4: no .addr indirection — fp IS the bare pointer. */
            emit_indent(sb, ind);
            if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
            emit_val(sb, instr->id);
            /* The pointer may be an inlined expression (an element read
             * whose only other use, the generation check, was elided):
             * emit_val named a value that was never declared (#324). */
            iron_strbuf_appendf(sb, " = *(");
            emit_expr_to_buf(sb, instr->ptr_load.fp, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ");\n");
        } else {
            /* Existing Phase 20 checked path — load through .addr.
             * Phase 30 OPT-03 (Plan 30-02): the generation check is NO LONGER
             * emitted inline here. lower_genchecks() inserts an
             * IRON_LIR_GENCHECK immediately before this PTR_LOAD; the GENCHECK
             * arm expands it to the byte-identical iron_check_*_pointer_gen
             * string. This arm now emits ONLY the load body. */
            emit_indent(sb, ind);
            if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
            emit_val(sb, instr->id);
            const char *row = column_object(ctx, instr->type);
            if (row) iron_strbuf_appendf(sb, " = Iron_List_%s_read_ref((", row);
            else if (instr->type && instr->type->kind == IRON_TYPE_INTERFACE)
                iron_strbuf_appendf(sb, " = %s_read_ref((", emit_type_to_c(instr->type, ctx));
            else iron_strbuf_appendf(sb, " = *((%s *)(", emit_type_to_c(instr->type, ctx));
            emit_expr_to_buf(sb, instr->ptr_load.fp, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ").addr);\n");
        }
        break;
    }

    /* IRON_LIR_PTR_STORE (OQ-A write half): same dispatch as PTR_LOAD,
     * then store value through fp.addr.
     * Phase 25 UNCK-03 (Plan 25-02): symmetric is_unchecked branch — bare
     * C store `*fp = value;` for unchecked regime; checked path unchanged. */
    case IRON_LIR_PTR_STORE: {
        /* Recover fp's Iron_Type to check is_unchecked flag */
        IronLIR_Instr *fp_store_instr =
            (instr->ptr_store.fp < (IronLIR_ValueId)arrlen(fn->value_table))
                ? fn->value_table[instr->ptr_store.fp] : NULL;
        Iron_Type *fp_store_type = (fp_store_instr) ? fp_store_instr->type : NULL;
        bool is_unchecked_store = (fp_store_type &&
                                   fp_store_type->kind == IRON_TYPE_PTR &&
                                   fp_store_type->ptr.is_unchecked);

        if (is_unchecked_store) {
            /* Phase 25 UNCK-03: bare C store — no gen check.
             * Symmetric to PTR_LOAD unchecked branch. */
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "*(");
            emit_expr_to_buf(sb, instr->ptr_store.fp, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ") = ");
            emit_expr_to_buf(sb, instr->ptr_store.value, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ";\n");
        } else {
            /* Existing Phase 20 checked path — store through .addr.
             * Phase 30 OPT-03 (Plan 30-02): the generation check is NO LONGER
             * emitted inline here. lower_genchecks() inserts an
             * IRON_LIR_GENCHECK immediately before this PTR_STORE; the GENCHECK
             * arm expands it to the byte-identical iron_check_*_pointer_gen
             * string. This arm now emits ONLY the store body. */
            /* The pointee-type for the store is the type of the value being
             * stored; lower layer guarantees value's lir type matches. */
            IronLIR_Instr *vinstr =
                (instr->ptr_store.value < (IronLIR_ValueId)arrlen(fn->value_table))
                    ? fn->value_table[instr->ptr_store.value] : NULL;
            const char *value_c =
                (vinstr && vinstr->type) ? emit_type_to_c(vinstr->type, ctx)
                                         : "void *";
            emit_indent(sb, ind);
            iron_strbuf_appendf(sb, "*((%s *)(", value_c);
            emit_expr_to_buf(sb, instr->ptr_store.fp, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ").addr) = ");
            emit_expr_to_buf(sb, instr->ptr_store.value, fn, ctx, ctx->current_block_id, 0);
            iron_strbuf_appendf(sb, ";\n");
        }
        break;
    }

    /* Phase 25 UNCK-06 (Plan 25-02): pointer arithmetic on *unchecked T.
     * New opcodes (OQ-1 RESOLVED: cleaner than flag-on-CallExpr; gives Phase
     * 30 explicit pattern visibility for pointer-check elision pass). */
    case IRON_LIR_PTR_OFFSET: {
        /* C pointer arithmetic intrinsically scales by sizeof(T) — no explicit
         * * sizeof(T) needed. Bare arithmetic, no runtime check (UNCK-03). */
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = ");
        emit_expr_to_buf(sb, instr->ptr_offset.ptr, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, " + ");
        emit_expr_to_buf(sb, instr->ptr_offset.offset, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ";\n");
        break;
    }

    case IRON_LIR_PTR_DIFF: {
        /* C pointer subtraction returns ptrdiff_t (element count); cast to
         * Iron Int (int64_t). Bare subtraction, no runtime check (UNCK-03). */
        emit_indent(sb, ind);
        if (!is_hoisted) iron_strbuf_appendf(sb, "%s ", emit_type_to_c(instr->type, ctx));
        emit_val(sb, instr->id);
        iron_strbuf_appendf(sb, " = (int64_t)((");
        emit_expr_to_buf(sb, instr->ptr_diff.a, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, ") - (");
        emit_expr_to_buf(sb, instr->ptr_diff.b, fn, ctx, ctx->current_block_id, 0);
        iron_strbuf_appendf(sb, "));\n");
        break;
    }

    /* Phase 30 OPT-03 (Plan 30-02): generation-check intrinsic EXPANSION.
     * lower_genchecks() (lir_optimize.c) inserts an IRON_LIR_GENCHECK
     * immediately before each checked deref; the deref arms (GET_FIELD :1499,
     * PTR_LOAD :5152, PTR_STORE :5191) no longer emit the inline check. A
     * SURVIVING gencheck here expands to the BYTE-IDENTICAL 3-way check string
     * the inline path emitted: `<check_fn>(<ptr>, "<file>", <line>);` routed on
     * gencheck.gen_source (STACK→stack, ARENA→arena, else HEAP→pointer_gen).
     *
     * The ptr is rendered via emit_val (`_vN`) — exactly as the pre-refactor
     * PTR_LOAD/PTR_STORE sites rendered `fp` and (because lower_genchecks keeps
     * `ptr` multi-use via the GENCHECK operand, so it is never inline-eligible)
     * exactly as the GET_FIELD site's emit_expr_to_buf(object) rendered too.
     * With nothing elided the emitted C is byte-identical to today; only the
     * generation *site* moved (separate instr vs inline). */
    case IRON_LIR_GENCHECK: {
        const char *check_fn =
            (instr->gencheck.gen_source == IRON_LIR_GEN_STACK)
                ? "iron_check_stack_pointer_gen"
            : (instr->gencheck.gen_source == IRON_LIR_GEN_ARENA)
                ? "iron_check_arena_pointer_gen"
            : (instr->gencheck.gen_source == IRON_LIR_GEN_ANY)
                ? "iron_check_ptr"
                : "iron_check_pointer_gen";
        const char *df = instr->span.filename ? instr->span.filename : "<unknown>";
        emit_indent(sb, ind);
        iron_strbuf_appendf(sb, "%s(", check_fn);
        emit_val(sb, instr->gencheck.ptr);
        /* The path is a C string literal: Windows paths carry backslashes
         * ("C:\\work\\tests" would print as "C:work<TAB>ests"). */
        iron_strbuf_appendf(sb, ", \"");
        for (const char *c = df; *c; c++) {
            if (*c == '\\' || *c == '"') iron_strbuf_appendf(sb, "\\%c", *c);
            else iron_strbuf_appendf(sb, "%c", *c);
        }
        iron_strbuf_appendf(sb, "\", %u);\n", (unsigned)instr->span.line);
        break;
    }

    /* ── Sentinel ───────────────────────────────────────────────────────── */

    case IRON_LIR_INSTR_COUNT:
        /* Should never appear */
        break;
    }

    (void)emit_type_is_pointer; /* suppress unused warning */
}

/* ── Function emission ────────────────────────────────────────────────────── */

/* Determine if a function is a "lifted" function (any __ prefix: __pfor_, __lambda_, __spawn_, etc.) */
static bool is_lifted_func(const char *name) {
    if (!name) return false;
    return strncmp(name, "__", 2) == 0;
}

/* A function that calls itself and takes a parameter passed as a C struct
 * by value (see IRON_NO_TRE in iron_runtime.h). */
static bool emit_func_needs_no_tre(IronLIR_Func *fn) {
    if (fn->is_extern || !fn->name) return false;
    bool struct_param = false;
    for (int i = 0; i < fn->param_count && !struct_param; i++) {
        Iron_Type *pt = fn->params[i].type;
        if (!pt || (fn->param_is_var && fn->param_is_var[i])) continue;
        switch ((int)pt->kind) {
        case IRON_TYPE_STRING: case IRON_TYPE_OBJECT: case IRON_TYPE_ARRAY:
        case IRON_TYPE_ENUM: case IRON_TYPE_NULLABLE: case IRON_TYPE_INTERFACE:
        case IRON_TYPE_FUNC: case IRON_TYPE_TUPLE:
            struct_param = true;
            break;
        default:
            break;
        }
    }
    if (!struct_param) return false;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind != IRON_LIR_CALL) continue;
            const char *callee = emit_direct_callee_name(fn, in);
            if (callee && strcmp(callee, fn->name) == 0) return true;
        }
    }
    return false;
}

typedef struct {
    unsigned feature;
    const char *arch;
    const char *attr;
    unsigned query_bits;
} SimdTarget;

static const SimdTarget simd_targets[] = {
    {IRON_CPU_X86_V2, "defined(__x86_64__)", "arch=x86-64-v2", 3},
    {IRON_CPU_X86_V3, "defined(__x86_64__)", "arch=x86-64-v3", 7},
    {IRON_CPU_X86_V3_PCLMUL, "defined(__x86_64__)", "arch=x86-64-v3,pclmul", 135},
    {IRON_CPU_X86_V4, "defined(__x86_64__)", "arch=x86-64-v4", 15},
    {IRON_CPU_ARM_AES, "defined(__aarch64__)", "aes", 48},
};

enum { SIMD_TARGET_COUNT = sizeof(simd_targets) / sizeof(simd_targets[0]) };

/* The Win64 ABI passes these aggregates indirectly. Both Windows LLDB PDB
 * readers can lose their parameter locations. Give a source-named argument
 * a real local stack slot in the debugging build. */
static bool debug_parameter_home(EmitCtx *ctx, IronLIR_Func *fn, int i) {
    Iron_Type *pt = fn->params[i].type;
    /* (A parameter that is given the caller's place has its value in a
     * variable of the function already.) */
    if (!pt || (fn->param_is_var && fn->param_is_var[i]) ||
        (fn->param_lends_source && fn->param_lends_source[i]) ||
        (fn->is_mut_receiver_method && i == 0)) return false;
    if (pt->kind == IRON_TYPE_PTR) return !pt->ptr.is_unchecked && pt->ptr.pointee;
    return pt->kind == IRON_TYPE_ARRAY && emit_get_array_param_mode(ctx, fn->name, i) == ARRAY_PARAM_LIST;
}

static void emit_signature(Iron_StrBuf *sb, IronLIR_Func *fn,
                         EmitCtx *ctx, bool with_newline, bool windows_homes) {
    const char *c_name = fn->is_extern && fn->extern_c_name
                        ? fn->extern_c_name
                        : emit_mangle_func_name(fn->name, ctx->arena);
    for (size_t i = 0; fn->target_features && i < SIMD_TARGET_COUNT; i++) {
        if (fn->target_features != simd_targets[i].feature) continue;
        iron_strbuf_appendf(sb, "\n#if %s && !defined(IRON_SIMD_SCALAR)\n"
                            "__attribute__((target(\"%s\")))\n#endif\n",
                            simd_targets[i].arch, simd_targets[i].attr);
    }
    /* Each archive and its consumer synthesize independent closure/worker
     * entries and Pool lifecycle bodies. Keep those copies TU-local. */
    if (!fn->is_extern && !fn->public_api && (is_lifted_func(fn->name) ||
        strcmp(c_name, "Iron_pool_init") == 0 || strcmp(c_name, "Iron_pool_drop") == 0))
        iron_strbuf_appendf(sb, "IRON_ARCHIVE_LOCAL ");
    /* (A function of a library stub is declared as its library defined it.) */
    if ((!fn->is_extern || fn->is_library_decl) && !fn->public_api && !is_lifted_func(fn->name)) {
        bool simd_signature = fn->return_type && fn->return_type->kind == IRON_TYPE_SIMD;
        for (int i = 0; !simd_signature && i < fn->param_count; i++)
            simd_signature = fn->params[i].type && fn->params[i].type->kind == IRON_TYPE_SIMD;
        if (simd_signature) iron_strbuf_appendf(sb, "IRON_SIMD_VECTORCALL ");
    }
    if (emit_func_needs_no_tre(fn)) iron_strbuf_appendf(sb, "IRON_NO_TRE ");
    if (fn->hints & IRON_HINT_INLINE)   iron_strbuf_appendf(sb, "__attribute__((always_inline)) ");
    if (fn->hints & IRON_HINT_NOINLINE) iron_strbuf_appendf(sb, "__attribute__((noinline)) ");
    if (fn->hints & IRON_HINT_COLD)     iron_strbuf_appendf(sb, "__attribute__((cold)) ");
    /* Phase 22 READ-08: sret ABI — readonly functions returning a fixed-size
     * array use `void fn(T_array *_sret, ...args)` instead of
     * `T_array fn(...args)`. Both decl and call sites must agree (Pitfall 6). */
    if (emit_func_use_sret(fn)) {
        const char *array_c_type = emit_type_to_c(fn->return_type, ctx);
        iron_strbuf_appendf(sb, "void %s(%s *_sret", c_name, array_c_type);
        for (int i = 0; i < fn->param_count; i++) {
            iron_strbuf_appendf(sb, ", ");
            Iron_Type *pt = fn->params[i].type;
            char incoming[32];
            const char *arg = emit_vname(i + 1);
            if (windows_homes && debug_parameter_home(ctx, fn, i)) {
                snprintf(incoming, sizeof(incoming), "_iron_arg_%d", i + 1);
                arg = incoming;
            }
            /* PARM-02: `var` params use the mutable-reference ABI — the C
             * slot is a pointer to the caller's binding. Checked before the
             * ARRAY pointer-mode branch (the analysis skips var params, but
             * keep the precedence explicit). */
            if (fn->param_lends_source && fn->param_lends_source[i]) {
                iron_strbuf_appendf(sb, "%s const *_iron_src_%d", emit_type_to_c(pt, ctx), i + 1);
                continue;
            }
            if (fn->param_is_lent && fn->param_is_lent[i]) {
                iron_strbuf_appendf(sb, "%s const *%s", emit_type_to_c(pt, ctx), arg);
                continue;
            }
            if (fn->param_is_var && fn->param_is_var[i]) {
                iron_strbuf_appendf(sb, "%s *%s",
                                    pt ? emit_type_to_c(pt, ctx) : "void*",
                                    arg);
            } else if (pt && pt->kind == IRON_TYPE_ARRAY) {
                ArrayParamMode pmode = emit_get_array_param_mode(ctx, fn->name, i);
                if (pmode == ARRAY_PARAM_CONST_PTR) {
                    const char *elem_c = emit_type_to_c(pt->array.elem, ctx);
                    iron_strbuf_appendf(sb, "%s const *%s, int64_t %s_len",
                                        elem_c, arg, arg);
                } else if (pmode == ARRAY_PARAM_MUT_PTR) {
                    const char *elem_c = emit_type_to_c(pt->array.elem, ctx);
                    iron_strbuf_appendf(sb, "%s *%s, int64_t %s_len",
                                        elem_c, arg, arg);
                } else {
                    iron_strbuf_appendf(sb, "%s %s",
                                        emit_type_to_c(pt, ctx), arg);
                }
            } else if (fn->is_mut_receiver_method && i == 0) {
                iron_strbuf_appendf(sb, fn->is_readonly ? "%s const *%s" : "%s *%s",
                                    pt ? emit_type_to_c(pt, ctx) : "void*",
                                    arg);
            } else {
                iron_strbuf_appendf(sb, "%s %s",
                                    pt ? emit_type_to_c(pt, ctx) : "void*",
                                    arg);
            }
        }
        if (fn->param_count == 0) {
            /* _sret is the only param; no additional params to emit */
        }
        iron_strbuf_appendf(sb, ")");
        if (with_newline) iron_strbuf_appendf(sb, ";\n");
        return;
    }
    const char *ret_c = fn->return_type
                        ? emit_type_to_c(fn->return_type, ctx)
                        : "void";
    iron_strbuf_appendf(sb, "%s %s(", ret_c, c_name);
    for (int i = 0; i < fn->param_count; i++) {
        if (i > 0) iron_strbuf_appendf(sb, ", ");
        /* HIR pipeline param ID convention:
         * All param synthetic IDs are allocated contiguously first (IDs 1..N),
         * then allocas follow (IDs N+1..2N).  So param i has synthetic id = i+1.
         * The C signature uses the synthetic id so the STORE in the entry
         * block (store alloca_slot = param_val_id) resolves correctly. */
        Iron_Type *pt = fn->params[i].type;
        char incoming[32];
        const char *arg = emit_vname(i + 1);
        if (windows_homes && debug_parameter_home(ctx, fn, i)) {
            snprintf(incoming, sizeof(incoming), "_iron_arg_%d", i + 1);
            arg = incoming;
        }
        /* PARM-02: `var` params use the mutable-reference ABI — the C slot
         * is a pointer to the caller's binding. Checked before the ARRAY
         * pointer-mode branch (the analysis skips var params, but keep the
         * precedence explicit). */
        if (fn->param_lends_source && fn->param_lends_source[i]) {
            iron_strbuf_appendf(sb, "%s const *_iron_src_%d", emit_type_to_c(pt, ctx), i + 1);
            continue;
        }
        if (fn->param_is_lent && fn->param_is_lent[i]) {
            iron_strbuf_appendf(sb, "%s const *%s", emit_type_to_c(pt, ctx), arg);
            continue;
        }
        if (fn->param_is_var && fn->param_is_var[i]) {
            iron_strbuf_appendf(sb, "%s *%s",
                                pt ? emit_type_to_c(pt, ctx) : "void*",
                                arg);
            continue;
        }
        /* PARAM-01/02: Check if this array param uses pointer mode */
        ArrayParamMode pmode = ARRAY_PARAM_LIST;
        if (pt && pt->kind == IRON_TYPE_ARRAY)
            pmode = emit_get_array_param_mode(ctx, fn->name, i);
        if (pmode == ARRAY_PARAM_CONST_PTR) {
            const char *elem_c = emit_type_to_c(pt->array.elem, ctx);
            iron_strbuf_appendf(sb, "%s const *%s, int64_t %s_len",
                                elem_c, arg, arg);
        } else if (pmode == ARRAY_PARAM_MUT_PTR) {
            const char *elem_c = emit_type_to_c(pt->array.elem, ctx);
            iron_strbuf_appendf(sb, "%s *%s, int64_t %s_len",
                                elem_c, arg, arg);
        } else if (pt) {
            /* Phase 80 MUT-07: mut-receiver methods take self by pointer so
             * field mutations persist to the caller's binding. The AST/HIR
             * gate (is_mut_receiver_method) fires only for user-declared
             * receiver-form methods, so this code path never affects free
             * functions, classic-form methods, or stdlib externs. */
            if (fn->is_mut_receiver_method && i == 0) {
                iron_strbuf_appendf(sb, fn->is_readonly ? "%s const *%s" : "%s *%s",
                                    emit_type_to_c(pt, ctx), arg);
            } else if (pt->kind == IRON_TYPE_PTR && !pt->ptr.is_unchecked && pt->ptr.pointee) {
                iron_strbuf_appendf(sb, "%s %s",
                                    emit_debug_fatptr(ctx, emit_type_to_c(pt->ptr.pointee, ctx)),
                                    arg);
            } else {
                iron_strbuf_appendf(sb, "%s %s",
                                    emit_type_to_c(pt, ctx), arg);
            }
        } else {
            iron_strbuf_appendf(sb, "void* %s", arg);
        }
    }
    if (fn->param_count == 0) {
        iron_strbuf_appendf(sb, "void");
    }
    iron_strbuf_appendf(sb, ")");
    if (with_newline) {
        iron_strbuf_appendf(sb, ";\n");
    }
}

void emit_defined_func_prototypes(EmitCtx *ctx, const IronLIR_Func *replaced) {
    for (int i = 0; i < ctx->module->func_count; i++) {
        IronLIR_Func *fn = ctx->module->funcs[i];
        if (fn && !fn->is_extern && fn != replaced) emit_func_signature(&ctx->prototypes, fn, ctx, true);
    }
}

void emit_func_signature(Iron_StrBuf *sb, IronLIR_Func *fn, EmitCtx *ctx, bool with_newline) {
    emit_signature(sb, fn, ctx, with_newline, false);
}

/* Phase 33 STDLIB-02 (Plan 33-04): true when `instr` is a CALL to a
 * Iron_List_<T>_create / _create_with_capacity whose element type T owns a
 * per-element destructor (FileHandle nocopy surface, or a user object whose
 * drop lowered to LIR).  Used to track empty-`[]` lists for scope-exit _free
 * so contained elements get dropped.  Returns false (fast path) for primitive
 * / trivial element types — they keep create-without-free, unchanged. */
static bool instr_list_create_has_managed_elem(EmitCtx *ctx, IronLIR_Func *fn,
                                               IronLIR_Instr *instr,
                                               IronLIR_ValueId fptr) {
    if (!instr || !instr->type || instr->type->kind != IRON_TYPE_ARRAY)
        return false;
    if (fptr == IRON_LIR_VALUE_INVALID ||
        fptr >= (IronLIR_ValueId)arrlen(fn->value_table) ||
        fn->value_table[fptr] == NULL ||
        fn->value_table[fptr]->kind != IRON_LIR_FUNC_REF)
        return false;
    const char *fname = fn->value_table[fptr]->func_ref.func_name;
    if (!fname) return false;
    /* Match Iron_List_<...>_create or _create_with_capacity. */
    if (strncmp(fname, "Iron_List_", 10) != 0) return false;
    size_t flen = strlen(fname);
    bool is_create =
        (flen >= 7 && strcmp(fname + flen - 7, "_create") == 0) ||
        (strstr(fname, "_create_with_capacity") != NULL);
    if (!is_create) return false;

    Iron_Type *elem = instr->type->array.elem;
    if (!elem || elem->kind != IRON_TYPE_OBJECT || !elem->object.decl)
        return false;
    struct Iron_ObjectDecl *od = elem->object.decl;
    if (od->name && strcmp(od->name, "FileHandle") == 0) return true;
    return od_needs_drop(ctx, od);
}

/* ── Structured natural-loop reconstruction (P6) ──────────────────────── */

typedef struct {
    int header_bi;
    int body_bi;
    int exit_bi;
    bool *members;
    bool enabled;
} EmitStructuredLoop;

/* True when `instr` is a call of the fill(count, value) built-in. */
static bool emit_is_fill_call(IronLIR_Func *fn, const IronLIR_Instr *instr) {
    if (!instr || instr->kind != IRON_LIR_CALL || instr->call.arg_count != 2) return false;
    IronLIR_ValueId fptr = instr->call.func_ptr;
    return fptr != IRON_LIR_VALUE_INVALID &&
           fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
           fn->value_table[fptr] != NULL &&
           fn->value_table[fptr]->kind == IRON_LIR_FUNC_REF &&
           strcmp(fn->value_table[fptr]->func_ref.func_name, "__builtin_fill") == 0;
}

static int emit_cfg_block_index(IronLIR_Func *fn, IronLIR_BlockId id) {
    for (int i = 0; i < fn->block_count; i++)
        if (fn->blocks[i]->id == id) return i;
    return -1;
}

/* True when block `bi` can run more than once in one activation: some path
 * of jumps, branches and switches leads from it back to itself. The edges
 * are read from the terminators, not from the stored successor lists. A
 * target that is not a block of the function counts as a way back. */
static bool emit_cfg_block_in_cycle(IronLIR_Func *fn, int bi) {
    int n = fn->block_count;
    bool *seen = (bool *)calloc((size_t)(n > 0 ? n : 1), sizeof(bool));
    if (!seen) iron_oom_abort("emit_c.c:block_in_cycle");
    int *work = NULL;
    bool found = false;
    arrput(work, bi);
    while (arrlen(work) > 0 && !found) {
        int cur = arrpop(work);
        IronLIR_Block *blk = fn->blocks[cur];
        IronLIR_BlockId *targets = NULL;
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *t = blk->instrs[ii];
            if (t->kind == IRON_LIR_JUMP) {
                arrput(targets, t->jump.target);
            } else if (t->kind == IRON_LIR_BRANCH) {
                arrput(targets, t->branch.then_block);
                arrput(targets, t->branch.else_block);
            } else if (t->kind == IRON_LIR_SWITCH) {
                arrput(targets, t->sw.default_block);
                for (int ci = 0; ci < t->sw.case_count; ci++)
                    arrput(targets, t->sw.case_blocks[ci]);
            }
        }
        for (ptrdiff_t ti = 0; ti < arrlen(targets) && !found; ti++) {
            int succ = emit_cfg_block_index(fn, targets[ti]);
            if (succ < 0 || succ == bi) { found = true; break; }
            if (!seen[succ]) { seen[succ] = true; arrput(work, succ); }
        }
        arrfree(targets);
    }
    arrfree(work);
    free(seen);
    return found;
}

/* Row B, column A means A dominates B. */
static bool *emit_cfg_dominators(IronLIR_Func *fn, const bool *reachable) {
    int n = fn->block_count;
    bool *dom = (bool *)calloc((size_t)n * (size_t)n, sizeof(bool));
    if (!dom) iron_oom_abort("emit_c.c:structured_loop_dominators");
    for (int b = 0; b < n; b++) {
        if (!reachable[b]) continue;
        if (b == 0) dom[0] = true;
        else for (int d = 0; d < n; d++) dom[b * n + d] = reachable[d];
    }
    bool changed;
    do {
        changed = false;
        for (int b = 1; b < n; b++) {
            if (!reachable[b]) continue;
            bool *next = (bool *)calloc((size_t)n, sizeof(bool));
            if (!next) iron_oom_abort("emit_c.c:structured_loop_dom_row");
            bool first = true;
            IronLIR_Block *blk = fn->blocks[b];
            for (ptrdiff_t pi = 0; pi < arrlen(blk->preds); pi++) {
                int pred = emit_cfg_block_index(fn, blk->preds[pi]);
                if (pred < 0 || !reachable[pred]) continue;
                if (first) {
                    memcpy(next, &dom[pred * n], (size_t)n * sizeof(bool));
                    first = false;
                } else {
                    for (int d = 0; d < n; d++)
                        next[d] = next[d] && dom[pred * n + d];
                }
            }
            if (first) memset(next, 0, (size_t)n * sizeof(bool));
            next[b] = true;
            if (memcmp(next, &dom[b * n], (size_t)n * sizeof(bool)) != 0) {
                memcpy(&dom[b * n], next, (size_t)n * sizeof(bool));
                changed = true;
            }
            free(next);
        }
    } while (changed);
    return dom;
}

static bool emit_is_canonical_loop_header(const char *label) {
    return label && (strstr(label, "while_header") != NULL ||
                     strstr(label, "for_header") != NULL);
}

static EmitStructuredLoop *emit_find_structured_loops(IronLIR_Func *fn,
                                                       const bool *reachable) {
    int n = fn->block_count;
    bool *dom = emit_cfg_dominators(fn, reachable);
    EmitStructuredLoop *loops = NULL;

    for (int hi = 0; hi < n; hi++) {
        IronLIR_Block *header = fn->blocks[hi];
        if (!reachable[hi] || !emit_is_canonical_loop_header(header->label) ||
            header->instr_count == 0) continue;
        IronLIR_Instr *term = header->instrs[header->instr_count - 1];
        if (term->kind != IRON_LIR_BRANCH) continue;

        bool *members = (bool *)calloc((size_t)n, sizeof(bool));
        int *work = NULL;
        if (!members) iron_oom_abort("emit_c.c:structured_loop_members");
        members[hi] = true;
        bool has_backedge = false;
        for (ptrdiff_t pi = 0; pi < arrlen(header->preds); pi++) {
            int pred = emit_cfg_block_index(fn, header->preds[pi]);
            if (pred < 0 || !dom[pred * n + hi]) continue;
            has_backedge = true;
            if (!members[pred]) { members[pred] = true; arrput(work, pred); }
        }
        while (arrlen(work) > 0) {
            int bi = arrpop(work);
            IronLIR_Block *blk = fn->blocks[bi];
            for (ptrdiff_t pi = 0; pi < arrlen(blk->preds); pi++) {
                int pred = emit_cfg_block_index(fn, blk->preds[pi]);
                if (pred >= 0 && dom[pred * n + hi] && !members[pred]) {
                    members[pred] = true;
                    arrput(work, pred);
                }
            }
        }
        arrfree(work);

        int body = emit_cfg_block_index(fn, term->branch.then_block);
        int exit_bi = emit_cfg_block_index(fn, term->branch.else_block);
        int outside_preds = 0;
        for (ptrdiff_t pi = 0; pi < arrlen(header->preds); pi++) {
            int pred = emit_cfg_block_index(fn, header->preds[pi]);
            if (pred >= 0 && !members[pred]) outside_preds++;
        }
        bool valid = has_backedge && outside_preds == 1 && body >= 0 &&
                     members[body] && exit_bi >= 0 && !members[exit_bi];

        /* The HIR lowerer creates canonical headers before their member
         * blocks.  Requiring that order avoids partially emitting a member
         * before discovering its structured header; unusual hand-built CFGs
         * retain the original goto form. */
        for (int bi = 0; bi < hi && valid; bi++)
            if (members[bi]) valid = false;

        /* Require exactly one CFG entry and one normal CFG exit.  Returns from
         * inside the loop remain legal because they have no successor edge. */
        for (int bi = 0; bi < n && valid; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (ptrdiff_t si = 0; si < arrlen(blk->succs); si++) {
                int succ = emit_cfg_block_index(fn, blk->succs[si]);
                if (succ < 0) { valid = false; break; }
                if (!members[bi] && members[succ] && succ != hi) {
                    valid = false;
                    break;
                }
                if (members[bi] && !members[succ] &&
                    !(bi == hi && succ == exit_bi)) {
                    valid = false;
                    break;
                }
            }
        }
        if (!valid) { free(members); continue; }

        EmitStructuredLoop loop = {
            .header_bi = hi,
            .body_bi = body,
            .exit_bi = exit_bi,
            .members = members,
            .enabled = true,
        };
        arrput(loops, loop);
    }
    free(dom);
    return loops;
}

static EmitStructuredLoop *emit_loop_for_header(EmitStructuredLoop *loops,
                                                 int header_bi) {
    for (ptrdiff_t i = 0; i < arrlen(loops); i++)
        if (loops[i].enabled && loops[i].header_bi == header_bi)
            return &loops[i];
    return NULL;
}

/* Count the terminator edges into block `target` and report whether each
 * comes from a block in `allowed` (block indices, `n` of them, every one of
 * which must contribute at least one edge). */
static bool emit_block_preds_are(IronLIR_Func *fn, int target,
                                 const int *allowed, int n) {
    IronLIR_BlockId tid = fn->blocks[target]->id;
    bool seen[2] = { false, false };
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        if (blk->instr_count == 0) continue;
        IronLIR_Instr *t = blk->instrs[blk->instr_count - 1];
        bool edge = false;
        if (t->kind == IRON_LIR_JUMP) {
            edge = t->jump.target == tid;
        } else if (t->kind == IRON_LIR_BRANCH) {
            edge = t->branch.then_block == tid || t->branch.else_block == tid;
        } else if (t->kind == IRON_LIR_SWITCH) {
            edge = t->sw.default_block == tid;
            for (int ci = 0; ci < t->sw.case_count && !edge; ci++)
                edge = t->sw.case_blocks[ci] == tid;
        }
        if (!edge) continue;
        int ai = 0;
        while (ai < n && allowed[ai] != bi) ai++;
        if (ai == n) return false;
        seen[ai] = true;
    }
    for (int ai = 0; ai < n; ai++)
        if (!seen[ai]) return false;
    return true;
}

/* True when pre, header, body and inc are four distinct blocks forming the
 * whole loop pre -> header -> body -> inc -> header: the header is entered
 * only from pre and inc, the body only from the header, the inc only from
 * the body, and the inc jumps back to the header. The per-implementor
 * rewrite of a for loop over an `[I, unordered]` list is valid only then. */
static bool emit_split_loop_is_closed(IronLIR_Func *fn, int pre_bi,
                                      int header_bi, int body_bi, int inc_bi) {
    if (pre_bi == header_bi || pre_bi == body_bi || pre_bi == inc_bi ||
        header_bi == body_bi || header_bi == inc_bi || body_bi == inc_bi)
        return false;
    IronLIR_Block *inc = fn->blocks[inc_bi];
    if (inc->instr_count == 0) return false;
    IronLIR_Instr *inc_term = inc->instrs[inc->instr_count - 1];
    if (inc_term->kind != IRON_LIR_JUMP ||
        inc_term->jump.target != fn->blocks[header_bi]->id)
        return false;
    int header_preds[2] = { pre_bi, inc_bi };
    return emit_block_preds_are(fn, header_bi, header_preds, 2) &&
           emit_block_preds_are(fn, body_bi, &header_bi, 1) &&
           emit_block_preds_are(fn, inc_bi, &body_bi, 1);
}

static bool emit_loop_conflicts_with_split(EmitStructuredLoop *loop,
                                            void *split_replaced_blocks,
                                            int block_count) {
    if (!split_replaced_blocks) return false;
    struct { int key; int value; } *replaced = split_replaced_blocks;
    for (int bi = 0; bi < block_count; bi++)
        if (loop->members[bi] && hmgeti(replaced, bi) >= 0) return true;
    return false;
}

static void emit_structured_loop(Iron_StrBuf *sb, IronLIR_Func *fn,
                                 EmitCtx *ctx, EmitStructuredLoop *loops,
                                 EmitStructuredLoop *loop, bool *emitted);

static void emit_structured_member_block(Iron_StrBuf *sb, IronLIR_Func *fn,
                                         EmitCtx *ctx,
                                         EmitStructuredLoop *loops,
                                         EmitStructuredLoop *owner,
                                         int bi, bool *emitted) {
    if (emitted[bi]) return;
    EmitStructuredLoop *nested = emit_loop_for_header(loops, bi);
    if (nested && nested != owner) {
        emit_structured_loop(sb, fn, ctx, loops, nested, emitted);
        return;
    }

    IronLIR_Block *blk = fn->blocks[bi];
    emitted[bi] = true;
    ctx->current_block_id = blk->id;
    emit_indent(sb, ctx->indent);
    iron_strbuf_appendf(sb, "%s:;\n",
        emit_make_block_label(blk->id, blk->label, ctx->arena));
    for (int ii = 0; ii < blk->instr_count; ii++) {
        IronLIR_Instr *in = blk->instrs[ii];
        bool last = ii == blk->instr_count - 1;
        if (last && in->kind == IRON_LIR_JUMP &&
            in->jump.target == fn->blocks[owner->header_bi]->id) {
            emit_indent(sb, ctx->indent);
            iron_strbuf_appendf(sb, "continue;\n");
        } else if (last && in->kind == IRON_LIR_BRANCH &&
                   (in->branch.then_block == fn->blocks[owner->header_bi]->id ||
                    in->branch.else_block == fn->blocks[owner->header_bi]->id)) {
            emit_indent(sb, ctx->indent);
            iron_strbuf_appendf(sb, "if (");
            ctx->bare_cond = true;
            emit_expr_to_buf(sb, in->branch.cond, fn, ctx,
                             ctx->current_block_id, 0);
            if (in->branch.then_block == fn->blocks[owner->header_bi]->id) {
                iron_strbuf_appendf(sb, ") continue; else goto %s;\n",
                    emit_resolve_label(fn, in->branch.else_block, ctx->arena));
            } else {
                iron_strbuf_appendf(sb, ") goto %s; else continue;\n",
                    emit_resolve_label(fn, in->branch.then_block, ctx->arena));
            }
        } else {
            emit_instr(sb, in, fn, ctx);
        }
    }
}

static void emit_structured_loop(Iron_StrBuf *sb, IronLIR_Func *fn,
                                 EmitCtx *ctx, EmitStructuredLoop *loops,
                                 EmitStructuredLoop *loop, bool *emitted) {
    int hi = loop->header_bi;
    if (emitted[hi]) return;
    IronLIR_Block *header = fn->blocks[hi];
    IronLIR_Instr *branch = header->instrs[header->instr_count - 1];
    emitted[hi] = true;
    ctx->current_block_id = header->id;

    /* --debug: clang puts a branch on `while (1)`: on the loop's own line,
     * not the line of whatever C was emitted before it. */
    if (g_emit_line_directives && fn->end_file) {
        unsigned l = emit_target_line(fn, header->id);
        if (l) emit_line_directive(sb, l, fn->end_file);
    }
    emit_indent(sb, ctx->indent);
    iron_strbuf_appendf(sb, "%s:;\n",
        emit_make_block_label(header->id, header->label, ctx->arena));
    emit_indent(sb, ctx->indent);
    iron_strbuf_appendf(sb, "while (1) {\n");
    int saved_indent = ctx->indent;
    ctx->indent = saved_indent + 1;
    for (int ii = 0; ii < header->instr_count - 1; ii++)
        emit_instr(sb, header->instrs[ii], fn, ctx);
    emit_indent(sb, ctx->indent);
    iron_strbuf_appendf(sb, "if (!( ");
    emit_expr_to_buf(sb, branch->branch.cond, fn, ctx,
                     ctx->current_block_id, 0);
    iron_strbuf_appendf(sb, " )) break;\n");

    /* The true successor is emitted first, so the proven header edge becomes
     * ordinary structured fallthrough.  Remaining members retain their labels
     * for internal branches; nested natural loops recurse into their own while. */
    emit_structured_member_block(sb, fn, ctx, loops, loop,
                                 loop->body_bi, emitted);
    for (int bi = 0; bi < fn->block_count; bi++) {
        if (bi != hi && bi != loop->body_bi && loop->members[bi])
            emit_structured_member_block(sb, fn, ctx, loops, loop, bi, emitted);
    }
    ctx->indent = saved_indent;
    /* --debug: the loop's exit (its `break` lands after this brace) runs
     * as part of what follows the loop, not the line emitted last. */
    if (g_emit_line_directives && fn->end_file) {
        unsigned l = emit_target_line(fn, fn->blocks[loop->exit_bi]->id);
        if (l) emit_line_directive(sb, l, fn->end_file);
    }
    emit_indent(sb, ctx->indent);
    iron_strbuf_appendf(sb, "}\n");
    emit_indent(sb, ctx->indent);
    iron_strbuf_appendf(sb, "goto %s;\n",
        emit_resolve_label(fn, fn->blocks[loop->exit_bi]->id, ctx->arena));
}

static bool emit_structured_value_can_hoist(IronLIR_Instr *in, EmitCtx *ctx) {
    if (in->id == IRON_LIR_VALUE_INVALID || !in->type ||
        in->type->kind == IRON_TYPE_VOID) return true;
    if (get_stack_array_origin(ctx, in->id) != IRON_LIR_VALUE_INVALID)
        return false;
    switch ((int)in->kind) {
    case IRON_LIR_MAKE_CLOSURE:
    case IRON_LIR_SPAWN:
    case IRON_LIR_PARALLEL_FOR:
    case IRON_LIR_AWAIT:
        return false; /* these multi-statement emitters own declarations */
    case IRON_LIR_ALLOCA:
        return !(in->alloca.alloc_type &&
                 in->alloca.alloc_type->kind == IRON_TYPE_ARRAY &&
                 in->alloca.alloc_type->array.is_bounded);
    default:
        return true;
    }
}

/* Structured emission moves every natural-loop member next to its header,
 * even when an earlier transformation (notably function inlining) appended a
 * member block near the end of the function.  Model that textual order during
 * backward-use analysis: an outside value defined after the header must be
 * declared at function scope before a moved member can reference it. */
static int emit_structured_lexical_rank(EmitStructuredLoop *loops, int bi) {
    int rank = bi;
    for (ptrdiff_t li = 0; li < arrlen(loops); li++) {
        if (loops[li].enabled && loops[li].members[bi] &&
            loops[li].header_bi < rank) {
            rank = loops[li].header_bi;
        }
    }
    return rank;
}

static void emit_func_body_into(EmitCtx *ctx, IronLIR_Func *fn, Iron_StrBuf *sb);
static void emit_func_body_named(EmitCtx *ctx, IronLIR_Func *fn);

/* --debug (#312): `#line` directives map each instruction to its Iron
 * source line, so the C compiler's debug info (-g) puts breakpoints and
 * stepping on .iron lines. */
void iron_lir_emit_set_line_directives(bool on) {
    g_emit_line_directives = on;
}

bool iron_lir_emit_debug_build(void) {
    return g_emit_line_directives;
}

/* After a function body: code that follows (helpers, the next declarations)
 * is generated, not Iron source; a debugger steps over it. */
static void emit_line_reset(Iron_StrBuf *sb) {
    if (g_emit_line_directives) iron_strbuf_appendf(sb, "#line 1 \"<iron-generated>\"\n");
}

/* Copy a function body to `out`, restating the current `#line` before every
 * C line that does not follow one. A `#line N` also numbers the lines after
 * it N+1, N+2...; lines emitted outside an instruction (phi copies, loop
 * scaffolding) or after a directive such as `#undef` would land on whatever
 * Iron line that count reaches. Lines continuing a macro (`\`) are left
 * alone. */
static void emit_restate_lines(Iron_StrBuf *out, const char *body, size_t len) {
    char cur[4224] = "";
    bool prev_directive = false, prev_continues = false;
    size_t i = 0;
    while (i < len) {
        size_t e = i;
        while (e < len && body[e] != '\n') e++;
        size_t ll = e - i;
        const char *ln = body + i;
        size_t k = 0;
        while (k < ll && (ln[k] == ' ' || ln[k] == '\t')) k++;
        bool directive = k < ll && ln[k] == '#';
        if (directive && ll - k > 6 && strncmp(ln + k, "#line ", 6) == 0 &&
            ll - k < sizeof(cur)) {
            memcpy(cur, ln + k, ll - k);
            cur[ll - k] = '\0';
        }
        if (!directive && !prev_directive && !prev_continues && cur[0]) {
            iron_strbuf_appendf(out, "%s\n", cur);
        }
        iron_strbuf_append(out, ln, ll);
        if (e < len) iron_strbuf_append(out, "\n", 1);
        /* A directive other than #line shifts the numbering too. */
        prev_directive = directive && strncmp(ln + k, "#line ", 6) == 0;
        prev_continues = ll > 0 && ln[ll - 1] == '\\';
        i = e + 1;
    }
}

/* --debug (#388): the compiler's own locals carry no debug info, so no
 * debugger lists them: not the Visual Studio debugger (which has no rule to
 * hide them), not gdb or lldb used directly. A temporary is a C local whose
 * name starts with `_` (`_vN`, `_vN_len`, `_vN_box`, `_e`, `_env_N`...) or
 * `iron__`; Iron bindings never do (debug_value_names). `_ref_<name>` stays:
 * it is how a debugger reaches a var a closure captures. The attribute is
 * added to every declaration in the emitted body, so no emission path can
 * miss it. IRON_DEBUG_TEMPORARIES=1 keeps the temporaries visible, for
 * debugging the compiler. clang accepts `nodebug` on variables, not on
 * parameters: synthetic parameters (a closure's env) stay listed. */
static bool debug_hide_temporaries(void) {
    static int hide = -1;
    if (hide < 0) {
        const char *e = getenv("IRON_DEBUG_TEMPORARIES");
        hide = !(e && *e && strcmp(e, "0") != 0);
    }
    return hide == 1;
}

static bool debug_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static bool debug_temporary_name(const char *s, size_t n) {
    if (n > 0 && s[0] == '_') return !(n > 5 && strncmp(s, "_ref_", 5) == 0);
    return n > 6 && strncmp(s, "iron__", 6) == 0;
}

static bool debug_word_is(const char *s, size_t n, const char *w) {
    return strlen(w) == n && strncmp(s, w, n) == 0;
}

/* The declaration starting at `p` (a statement start) declares a temporary:
 * `T _vN = ...;`, `T *_vN;`, `T _vN[] = {...};`, `__typeof__(x) *_vN = ...;`,
 * `T (*_vN)(args) = ...;`. Anything else (an assignment, a call, a label,
 * `return _vN;`) is not a declaration. */
static bool debug_declares_temporary(const char *s, size_t p, size_t end) {
    static const char *const not_types[] = {
        "return", "goto", "else", "case", "default", "do", "break", "continue",
        "if", "while", "for", "switch", "sizeof", NULL };
    const char *name = NULL;
    size_t name_len = 0;
    int tokens = 0;
    size_t q = p;
    for (;;) {
        while (q < end && (s[q] == ' ' || s[q] == '\t')) q++;
        if (q >= end) return false;
        char c = s[q];
        if (debug_ident_char(c) && !(c >= '0' && c <= '9')) {
            size_t b = q;
            while (q < end && debug_ident_char(s[q])) q++;
            size_t n = q - b;
            if (tokens == 0)
                for (int i = 0; not_types[i]; i++)
                    if (debug_word_is(s + b, n, not_types[i])) return false;
            tokens++;
            if (debug_word_is(s + b, n, "__typeof__") || debug_word_is(s + b, n, "typeof") ||
                debug_word_is(s + b, n, "__typeof")) {
                while (q < end && (s[q] == ' ' || s[q] == '\t')) q++;
                if (q >= end || s[q] != '(') return false;
                int depth = 0;
                for (; q < end && s[q] != '\n'; q++) {
                    if (s[q] == '(') depth++;
                    else if (s[q] == ')' && --depth == 0) break;
                }
                if (q >= end || s[q] != ')') return false;
                q++;
                name = NULL;
                continue;
            }
            name = s + b;
            name_len = n;
            continue;
        }
        if (c == '*') {
            if (tokens == 0) return false;
            tokens++;
            name = NULL;
            q++;
            continue;
        }
        if (c == '(') {
            /* `T (*name)(args)`: a function pointer. */
            if (tokens == 0) return false;
            q++;
            while (q < end && (s[q] == ' ' || s[q] == '\t')) q++;
            if (q >= end || s[q] != '*') return false;
            q++;
            while (q < end && (s[q] == ' ' || s[q] == '\t')) q++;
            size_t b = q;
            while (q < end && debug_ident_char(s[q])) q++;
            if (q == b) return false;
            size_t n = q - b;
            while (q < end && (s[q] == ' ' || s[q] == '\t')) q++;
            if (q + 1 >= end || s[q] != ')') return false;
            q++;
            while (q < end && (s[q] == ' ' || s[q] == '\t')) q++;
            if (q >= end || s[q] != '(') return false;
            return debug_temporary_name(s + b, n);
        }
        if (c == '=' || c == ';' || c == '[' || c == ',')
            return tokens >= 2 && name && debug_temporary_name(name, name_len);
        return false;
    }
}

/* Copy a function body to `out`, marking every declaration of a temporary
 * `__attribute__((nodebug))`. A declaration starts a statement: after `;`,
 * `{` or `}` outside parentheses, or right after `for (`. Preprocessor
 * lines, comments and literals are copied as they are. */
static void emit_hide_temporaries(Iron_StrBuf *out, const char *s, size_t len) {
    int depth = 0;              /* parentheses open in the current braces */
    int saved[256];             /* depth outside each open brace */
    int nsaved = 0;
    bool stmt = true, line_start = true, prev_for = false;
    size_t copied = 0, i = 0;
    while (i < len) {
        char c = s[i];
        if (line_start) {
            size_t k = i;
            while (k < len && (s[k] == ' ' || s[k] == '\t')) k++;
            if (k < len && s[k] == '#') {
                /* A directive, with its continuation lines. */
                while (k < len) {
                    if (s[k] == '\n' && s[k - 1] != '\\') break;
                    k++;
                }
                i = k;
                continue;
            }
            line_start = false;
        }
        if (c == '\n') { line_start = true; i++; continue; }
        if (c == ' ' || c == '\t' || c == '\r') { i++; continue; }
        if (c == '/' && i + 1 < len && s[i + 1] == '*') {
            const char *e = strstr(s + i + 2, "*/");
            i = e ? (size_t)(e - s) + 2 : len;
            continue;
        }
        if (c == '/' && i + 1 < len && s[i + 1] == '/') {
            while (i < len && s[i] != '\n') i++;
            continue;
        }
        if (c == '"' || c == '\'') {
            i++;
            while (i < len && s[i] != c && s[i] != '\n') i += (s[i] == '\\') ? 2 : 1;
            i++;
            stmt = false;
            prev_for = false;
            continue;
        }
        if (debug_ident_char(c)) {
            if (stmt && !(c >= '0' && c <= '9') && debug_declares_temporary(s, i, len)) {
                iron_strbuf_append(out, s + copied, i - copied);
                iron_strbuf_appendf(out, "__attribute__((nodebug)) ");
                copied = i;
            }
            size_t b = i;
            while (i < len && debug_ident_char(s[i])) i++;
            prev_for = debug_word_is(s + b, i - b, "for");
            stmt = false;
            continue;
        }
        if (c == '(') {
            depth++;
            stmt = prev_for;
        } else if (c == ')') {
            if (depth > 0) depth--;
            stmt = false;
        } else if (c == ';') {
            stmt = depth == 0;
        } else if (c == '{') {
            if (nsaved < (int)(sizeof(saved) / sizeof(saved[0]))) saved[nsaved] = depth;
            nsaved++;
            depth = 0;
            stmt = true;
        } else if (c == '}') {
            if (nsaved > 0) {
                nsaved--;
                depth = nsaved < (int)(sizeof(saved) / sizeof(saved[0])) ? saved[nsaved] : 0;
            }
            stmt = depth == 0;
        } else {
            stmt = false;
        }
        prev_for = false;
        i++;
    }
    iron_strbuf_append(out, s + copied, len - copied);
}

/* --debug: `n` is a plain C identifier (letters, digits, `_`). */
static bool debug_c_ident(const char *n) {
    if (!n || !*n || (n[0] >= '0' && n[0] <= '9')) return false;
    for (const char *c = n; *c; c++) {
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
              (*c >= '0' && *c <= '9') || *c == '_')) return false;
    }
    return strlen(n) < 100;
}

/* --debug: name `id` after the Iron binding `name`, using the central C
 * spelling and adding the value id only when two live bindings need the same
 * spelling. Debugger support decodes the central spelling for display. */
typedef struct { char *key; int value; } DebugTakenName;

static void debug_name_value(EmitValueName **map, DebugTakenName **taken,
                             IronLIR_ValueId id, const char *name, Iron_Arena *arena) {
    if (!name || !*name || hmgeti(*map, id) >= 0) return;
    /* `iron__...`: a binding the parser made up (assert_eq's operands), a
     * temporary rather than one of the program's names. */
    if (strncmp(name, "iron__", 6) == 0) return;
    if (strncmp(name, "__", 2) == 0) return;
    char buf[320];
    const char *c_name = emit_c_user_identifier(name, arena);
    if (shgeti(*taken, c_name) < 0) {
        snprintf(buf, sizeof(buf), "%s", c_name);
    } else {
        snprintf(buf, sizeof(buf), "%s_%u", c_name, id);
    }
    if (shgeti(*taken, buf) >= 0) snprintf(buf, sizeof(buf), "v_%u", id);
    const char *dup = iron_arena_strdup(arena, buf, strlen(buf));
    shput(*taken, dup, 1);
    hmput(*map, id, dup);
}

/* --debug: the Iron names of a function's parameters, `var` slots and
 * `val` values, for emit_vname. */
static EmitValueName *debug_value_names(EmitCtx *ctx, IronLIR_Func *fn, Iron_Arena *arena,
                                        EmitValueName **ref_names) {
    EmitValueName *map = NULL;
    DebugTakenName *taken = NULL;
    EmitValueName *param_slots = NULL;  /* slots whose parameter took the name */
    /* A list kept as a C array has its length beside it, `<name>_len`: a
     * binding of that name (`val xs_len = ...` next to `xs`) is suffixed
     * instead of redeclaring it. */
    {
        const char **cands = NULL;
        for (int i = 0; i < fn->param_count; i++) arrput(cands, fn->params[i].name);
        for (int bi = 0; bi < fn->block_count; bi++)
            for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                if (in->kind == IRON_LIR_ALLOCA && !in->alloca.global_name)
                    arrput(cands, in->alloca.name_hint);
            }
        for (ptrdiff_t i = 0; i < hmlen(fn->value_names); i++)
            arrput(cands, fn->value_names[i].value);
        for (ptrdiff_t i = 0; i < arrlen(cands); i++) {
            const char *n = cands[i];
            if (!n || strlen(n) > 150) continue;
            const char *cn = emit_c_user_identifier(n, arena);
            char lb[320];
            snprintf(lb, sizeof(lb), "%s_len", cn);
            if (shgeti(taken, lb) < 0)
                shput(taken, iron_arena_strdup(arena, lb, strlen(lb)), 1);
        }
        arrfree(cands);
    }
    for (int i = 0; i < fn->param_count; i++) {
        const char *pn = fn->params[i].name;
        /* A closure's environment: C cannot leave a parameter out of the
         * debug info (`nodebug` does not apply to parameters, and an
         * unnamed one is still listed), so it is called `_env`, which
         * debuggers driven by iron dap or lib/debug hide. */
        if (pn && strcmp(pn, "_env") == 0 && i == 0) {
            hmput(map, (IronLIR_ValueId)1, "_env");
            continue;
        }
        /* The other synthetic parameters keep `_vN`: a C name starting
         * with `_` is never an Iron binding (lib/debug hides it). */
        if (pn && pn[0] == '_') continue;
        /* The body uses the caller's storage for a var parameter. Its
         * reference slot supplies the debug name below. */
        if (fn->param_is_var && fn->param_is_var[i]) continue;
        /* A list passed as a C array has both a pointer and a length.
         * If the slot is never rebound, name the parameter so DAP can
         * fold `xs` and `xs_len` into one list. Otherwise name the slot
         * that holds the current value. */
        IronLIR_ValueId slot = IRON_LIR_VALUE_INVALID;
        bool c_array = fn->params[i].type &&
                       fn->params[i].type->kind == IRON_TYPE_ARRAY &&
                       emit_get_array_param_mode(ctx, fn->name, i) != ARRAY_PARAM_LIST;
        for (int bi = 0; c_array && bi < fn->block_count && !slot; bi++) {
            IronLIR_Block *b = fn->blocks[bi];
            for (int ii = 0; ii < b->instr_count; ii++) {
                IronLIR_Instr *in = b->instrs[ii];
                if (in->kind == IRON_LIR_ALLOCA && !in->alloca.global_name &&
                    !in->alloca.is_boxed && in->alloca.name_hint && pn &&
                    strcmp(in->alloca.name_hint, pn) == 0) {
                    slot = in->id;
                    break;
                }
            }
        }
        if (slot) {
            int stores = 0;
            bool from_param = false;
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *b = fn->blocks[bi];
                for (int ii = 0; ii < b->instr_count; ii++) {
                    IronLIR_Instr *in = b->instrs[ii];
                    if (in->kind != IRON_LIR_STORE || in->store.ptr != slot) continue;
                    stores++;
                    from_param = in->store.value == (IronLIR_ValueId)(i + 1);
                }
            }
            if (stores != 1 || !from_param) continue;
            hmput(param_slots, slot, pn);
        }
        debug_name_value(&map, &taken, (IronLIR_ValueId)(i + 1), pn, arena);
    }
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *b = fn->blocks[bi];
        for (int ii = 0; ii < b->instr_count; ii++) {
            IronLIR_Instr *in = b->instrs[ii];
            if (in->kind != IRON_LIR_ALLOCA || in->alloca.global_name) continue;
            if (hmgeti(param_slots, in->id) >= 0) continue;
            const char *h = in->alloca.name_hint;
            if (!h || h[0] == '_') continue;
            /* A boxed slot (a var a closure captures) is reached through a
             * `#define _vN (*_vN_box)` macro: a macro named after the
             * binding would also rewrite struct fields of that name. It
             * keeps `_vN`, and a `_ref_<name>` pointer to the cell names it
             * for the debugger. */
            if (in->alloca.is_boxed || in->alloca.reference_param) {
                debug_name_value(ref_names, &taken, in->id, h, arena);
                continue;
            }
            debug_name_value(&map, &taken, in->id, h, arena);
        }
    }
    for (ptrdiff_t i = 0; i < hmlen(fn->value_names); i++) {
        debug_name_value(&map, &taken, fn->value_names[i].key, fn->value_names[i].value, arena);
    }
    hmfree(param_slots);
    shfree(taken);
    return map;
}

/* CodeView encodes a local's canonical record, dropping the typedef that
 * carries the pointee of Iron_FatPtr or the payload of Iron_Mutex. Keep a
 * per-function record with the concrete C types, keyed by the same debug
 * names that are used for the variables themselves. */
static void emit_windows_binding_types(EmitCtx *ctx, IronLIR_Func *fn, EmitValueName *names) {
    Iron_StrBuf fields = iron_strbuf_create(128);
    for (ptrdiff_t i = 0; i < hmlen(names); i++) {
        IronLIR_ValueId id = names[i].key;
        IronLIR_Instr *in = id < (IronLIR_ValueId)arrlen(fn->value_table) ? fn->value_table[id] : NULL;
        Iron_Type *type = in && in->kind == IRON_LIR_ALLOCA ? in->alloca.alloc_type :
                          in ? in->type : NULL;
        if (id > 0 && id <= (IronLIR_ValueId)fn->param_count)
            type = fn->params[id - 1].type;
        const char *payload = NULL;
        if (type && type->kind == IRON_TYPE_PTR && !type->ptr.is_unchecked && type->ptr.pointee)
            payload = emit_type_to_c(type->ptr.pointee, ctx);
        else if (type && type->kind == IRON_TYPE_OBJECT && type->object.decl &&
                 type->object.decl->name && type->object.elem &&
                 strcmp(type->object.decl->name, "Mutex") == 0)
            payload = emit_type_to_c(type->object.elem, ctx);
        else if (in && (in->kind == IRON_LIR_HEAP_ALLOC || in->kind == IRON_LIR_ARENA_ALLOC))
            payload = emit_type_to_c(in->type, ctx);
        else if (in && emit_val_is_any_fat_ptr(fn, id))
            payload = emit_fat_ptr_pointee_type_c(fn, id, ctx);
        if (payload)
            iron_strbuf_appendf(&fields, "    %s *%s;\n", payload, names[i].value);
    }
    if (fields.len) {
        const char *name = emit_mangle_func_name(fn->name, ctx->arena);
        iron_strbuf_appendf(&ctx->struct_bodies,
            "#ifdef _WIN32\nstruct iron_dbg_bindings_%s {\n%s};\n"
            "__attribute__((used)) static const struct iron_dbg_bindings_%s "
            "iron_dbg_bindings_%s = {0};\n#endif\n", name, iron_strbuf_get(&fields), name, name);
    }
    iron_strbuf_free(&fields);
}

void emit_func_body(EmitCtx *ctx, IronLIR_Func *fn) {
    EmitValueName *names = NULL, *refs = NULL;
    if (g_emit_line_directives) {
        names = debug_value_names(ctx, fn, ctx->arena, &refs);
        emit_set_value_names(names);
        g_debug_ref_names = refs;
        emit_windows_binding_types(ctx, fn, names);
    }
    emit_func_body_named(ctx, fn);
    emit_set_value_names(NULL);
    g_debug_ref_names = NULL;
    hmfree(names);
    hmfree(refs);
}

/* --debug: a function body as it goes out, temporaries without debug info
 * and the Iron line restated on every C line. */
static void emit_debug_body(Iron_StrBuf *out, Iron_StrBuf *body) {
    if (!debug_hide_temporaries()) {
        emit_restate_lines(out, iron_strbuf_get(body), body->len);
        return;
    }
    Iron_StrBuf hidden = iron_strbuf_create(body->len + 1024);
    emit_hide_temporaries(&hidden, iron_strbuf_get(body), body->len);
    emit_restate_lines(out, iron_strbuf_get(&hidden), hidden.len);
    iron_strbuf_free(&hidden);
}

/* --debug: the C function's closing brace on the Iron function's closing
 * `}`. Clang gives every return one shared epilogue at the closing brace:
 * on the last statement's line, stepping out of `return 0` showed the
 * other `return` below it. */
static void emit_closing_line(Iron_StrBuf *body, IronLIR_Func *fn) {
    if (!fn->end_line || !fn->end_file || body->len < 2) return;
    const char *s = iron_strbuf_get(body);
    size_t n = body->len;
    while (n > 0 && s[n - 1] == '\n') n--;
    if (n == 0 || s[n - 1] != '}' || (n > 1 && s[n - 2] != '\n')) return;
    Iron_StrBuf out = iron_strbuf_create(body->len + 128);
    iron_strbuf_append(&out, s, n - 1);
    emit_line_directive(&out, fn->end_line, fn->end_file);
    iron_strbuf_append(&out, s + n - 1, body->len - (n - 1));
    iron_strbuf_free(body);
    *body = out;
}

/* Both dispatchers consult the same CPU capabilities in the same order when
 * their declared target sets agree. Bind only direct calls inside these
 * clones. Taking the address of the callee still gives its public dispatcher. */
static IronLIR_Func **simd_direct_callees(EmitCtx *ctx, IronLIR_Func *caller) {
    IronLIR_Func **callees = NULL;
    for (int i = 0; i < caller->block_count; i++) {
        IronLIR_Block *block = caller->blocks[i];
        for (int j = 0; j < block->instr_count; j++) {
            IronLIR_Instr *in = block->instrs[j];
            if (in->kind != IRON_LIR_CALL) continue;
            const char *name = emit_direct_callee_name(caller, in);
            IronLIR_Func *callee = emit_find_lir_func_by_name(ctx, name);
            if (!callee || callee == caller || callee->is_extern ||
                callee->multiversion != caller->multiversion) continue;
            int k = 0;
            while (k < arrlen(callees) && callees[k] != callee) k++;
            if (k == arrlen(callees)) arrput(callees, callee);
        }
    }
    return callees;
}

static void emit_simd_clone_body(EmitCtx *ctx, Iron_StrBuf *out, Iron_StrBuf *body,
                                 IronLIR_Func **callees, const char *suffix) {
    for (int i = 0; i < arrlen(callees); i++) {
        const char *name = emit_mangle_func_name(callees[i]->name, ctx->arena);
        iron_strbuf_appendf(out, "#define %s iron__simd_%s_%s\nIRON_SIMD_CLONE ", name, name, suffix);
        emit_func_signature(out, callees[i], ctx, true);
        iron_strbuf_appendf(out, "#undef %s\n#define %s(...) iron__simd_%s_%s(__VA_ARGS__)\n",
                            name, name, name, suffix);
    }
    iron_strbuf_append(out, iron_strbuf_get(body), body->len);
    for (int i = 0; i < arrlen(callees); i++) {
        const char *name = emit_mangle_func_name(callees[i]->name, ctx->arena);
        iron_strbuf_appendf(out, "\n#undef %s\n", name);
    }
}

/* A dispatcher's address and ABI stay constant. Each clone compiles the same
 * body with its architecture's target attribute. Renaming the symbol in the
 * clone also keeps recursive calls within the selected implementation. */
static void emit_multiversion(EmitCtx *ctx, IronLIR_Func *fn) {
    const char *name = emit_mangle_func_name(fn->name, ctx->arena);
    Iron_StrBuf raw = iron_strbuf_create(4096);
    emit_func_body_into(ctx, fn, &raw);
    if (g_emit_line_directives) {
        Iron_StrBuf debug = iron_strbuf_create(raw.len + 256);
        emit_closing_line(&raw, fn);
        emit_debug_body(&debug, &raw);
        iron_strbuf_free(&raw);
        raw = debug;
    }
    Iron_StrBuf *out = &ctx->implementations;
    IronLIR_Func **callees = simd_direct_callees(ctx, fn);
    iron_strbuf_appendf(out, "\n#if defined(IRON_SIMD_BASELINE) || !(0");
    for (size_t i = 0; i < SIMD_TARGET_COUNT; i++)
        if (fn->multiversion & simd_targets[i].feature)
            iron_strbuf_appendf(out, " || %s", simd_targets[i].arch);
    iron_strbuf_appendf(out, ")\n#define IRON_SIMD_CLONE\n");
    iron_strbuf_append(out, iron_strbuf_get(&raw), raw.len);
    iron_strbuf_appendf(out, "\n#undef IRON_SIMD_CLONE\n#else\n"
                             "#define %s iron__simd_%s_base\n#define IRON_SIMD_CLONE static\n", name, name);
    emit_simd_clone_body(ctx, out, &raw, callees, "base");
    iron_strbuf_appendf(out, "\n#undef %s\n#undef IRON_SIMD_CLONE\n", name);
    for (size_t i = 0; i < SIMD_TARGET_COUNT; i++) {
        const SimdTarget *t = &simd_targets[i];
        if (!(fn->multiversion & t->feature)) continue;
        iron_strbuf_appendf(out, "#if %s\n#define %s iron__simd_%s_%u\n"
                                 "#define IRON_SIMD_CLONE static __attribute__((target(\"%s\")))\n",
                                 t->arch, name, name, t->feature, t->attr);
        iron_strbuf_appendf(out, "#undef IRON_SIMD_LOCAL_FEATURES\n#define IRON_SIMD_LOCAL_FEATURES %uu\n", t->query_bits);
        char suffix[12];
        snprintf(suffix, sizeof(suffix), "%u", t->feature);
        emit_simd_clone_body(ctx, out, &raw, callees, suffix);
        iron_strbuf_appendf(out, "\n#undef IRON_SIMD_LOCAL_FEATURES\n#define IRON_SIMD_LOCAL_FEATURES 0u\n");
        iron_strbuf_appendf(out, "\n#undef %s\n#undef IRON_SIMD_CLONE\n#endif\n", name);
    }
    arrfree(callees);
    iron_strbuf_free(&raw);
    emit_func_signature(out, fn, ctx, false);
    iron_strbuf_appendf(out, " {\n    typedef __typeof__(&iron__simd_%s_base) __iron_simd_impl_t;\n"
                             "    static _Atomic(__iron_simd_impl_t) __iron_simd_cached;\n"
                             "    __iron_simd_impl_t __iron_simd_f = __c11_atomic_load(&__iron_simd_cached, __ATOMIC_RELAXED);\n"
                             "    if (!__iron_simd_f) {\n"
                             "        unsigned __iron_simd_caps = iron_simd_cpu_features();\n"
                             "        __iron_simd_f = iron__simd_%s_base;\n", name, name);
    for (size_t i = 0; i < SIMD_TARGET_COUNT; i++) {
        const SimdTarget *t = &simd_targets[i];
        if (!(fn->multiversion & t->feature)) continue;
        iron_strbuf_appendf(out, "#if %s\n        if (__iron_simd_caps & %u) __iron_simd_f = iron__simd_%s_%u;\n#endif\n",
                            t->arch, t->feature, name, t->feature);
    }
    bool sret = emit_func_use_sret(fn);
    bool returns = fn->return_type && fn->return_type->kind != IRON_TYPE_VOID && !sret;
    iron_strbuf_appendf(out, "        __c11_atomic_store(&__iron_simd_cached, __iron_simd_f, __ATOMIC_RELAXED);\n    }\n    %s__iron_simd_f(%s",
                        returns ? "return " : "", sret ? "_sret" : "");
    for (int i = 0; i < fn->param_count; i++) {
        const char *arg = emit_vname(i + 1);
        iron_strbuf_appendf(out, "%s%s", i || sret ? ", " : "", arg);
        if (fn->param_is_var && fn->param_is_var[i]) continue;
        if (fn->params[i].type && fn->params[i].type->kind == IRON_TYPE_ARRAY) {
            ArrayParamMode mode = emit_get_array_param_mode(ctx, fn->name, i);
            if (mode == ARRAY_PARAM_CONST_PTR || mode == ARRAY_PARAM_MUT_PTR)
                iron_strbuf_appendf(out, ", %s_len", arg);
        }
    }
    iron_strbuf_appendf(out, ");\n}\n#endif\n");
    emit_line_reset(out);
}

static void emit_func_body_named(EmitCtx *ctx, IronLIR_Func *fn) {
    if (fn->multiversion) {
        emit_multiversion(ctx, fn);
        return;
    }
    if (!is_lifted_func(fn->name)) {
        for (size_t i = 0; fn->target_features && i < SIMD_TARGET_COUNT; i++) {
            const SimdTarget *t = &simd_targets[i];
            if (t->feature != fn->target_features) continue;
            iron_strbuf_appendf(&ctx->implementations,
                "#if %s && !defined(IRON_SIMD_SCALAR)\n#undef IRON_SIMD_LOCAL_FEATURES\n"
                "#define IRON_SIMD_LOCAL_FEATURES %uu\n#endif\n", t->arch, t->query_bits);
        }
        if (g_emit_line_directives) {
            Iron_StrBuf body = iron_strbuf_create(4096);
            emit_func_body_into(ctx, fn, &body);
            emit_closing_line(&body, fn);
            emit_debug_body(&ctx->implementations, &body);
            iron_strbuf_free(&body);
        } else {
            emit_func_body_into(ctx, fn, &ctx->implementations);
        }
        if (fn->target_features)
            iron_strbuf_appendf(&ctx->implementations, "\n#undef IRON_SIMD_LOCAL_FEATURES\n#define IRON_SIMD_LOCAL_FEATURES 0u\n");
        emit_line_reset(&ctx->implementations);
        return;
    }
    /* Lifted functions (closure and spawn bodies) go to lifted_funcs, but
     * so do the helpers synthesized on first use (drop functions, spawn
     * wrappers): written straight into that buffer they would land in the
     * middle of the function being emitted. Collect the body first. */
    Iron_StrBuf body = iron_strbuf_create(4096);
    emit_func_body_into(ctx, fn, &body);
    if (g_emit_line_directives) {
        emit_closing_line(&body, fn);
        emit_debug_body(&ctx->lifted_funcs, &body);
    }
    else
        iron_strbuf_append(&ctx->lifted_funcs, iron_strbuf_get(&body), body.len);
    emit_line_reset(&ctx->lifted_funcs);
    iron_strbuf_free(&body);
}

/* ── Loop fusion: which calls may become stages of one loop ─────────────────
 *
 * A fused loop runs every stage on one element before it reads the next
 * element, where the list methods finish one stage before starting the next.
 * Fusion is therefore only done when no program can tell the two apart:
 *
 *   1. every callback is a closure made in this function, captures nothing
 *      it can write, and its body and everything it calls is proven free of
 *      effects and panics (fusion_safety.c);
 *   2. every value that flows from one stage to the next is trivial (no
 *      copy, drop or reference count to keep in step), and so is the
 *      accumulator of a reduce;
 *   3. nothing but argument setup sits between two linked stages, so
 *      running the earlier stage at the position of the last one reads the
 *      same source list, globals and captures;
 *   4. the intermediate list has no other reader.
 *
 * Anything else keeps the ordinary calls. Interface lists are never fused:
 * their per-type storage would be visited type by type, not in list order. */

static IronLIR_FusionSafety *fusion_safety(EmitCtx *ctx) {
    if (!ctx->fusion_safety) ctx->fusion_safety = iron_lir_fusion_safety_new(ctx->module);
    return ctx->fusion_safety;
}

static IronLIR_Instr *fusion_def(IronLIR_Func *fn, IronLIR_ValueId v) {
    if (v == IRON_LIR_VALUE_INVALID || v >= (IronLIR_ValueId)arrlen(fn->value_table))
        return NULL;
    return fn->value_table[v];
}

/* Rule 1. NULL when the callback may run in a fused loop, else why not
 * (a phrase that completes "its callback ..."). */
static const char *fusion_callback_unsafe(EmitCtx *ctx, IronLIR_Func *owner,
                                          IronLIR_ValueId value) {
    IronLIR_Instr *closure = fusion_def(owner, value);
    if (!closure || closure->kind != IRON_LIR_MAKE_CLOSURE ||
        !closure->make_closure.lifted_func_name)
        return "is not a function or lambda the compiler can see at the call";
    for (int i = 0; i < closure->make_closure.capture_count; i++) {
        if (!closure->make_closure.capture_metadata ||
            closure->make_closure.capture_metadata[i].is_mutable)
            return "captures a `var`, which it shares with the enclosing function";
    }
    IronLIR_FusionSafety *fs = fusion_safety(ctx);
    IronLIR_Func *lifted = iron_lir_fusion_find_func(fs, closure->make_closure.lifted_func_name);
    if (!lifted) return "is not a function of this program";
    return iron_lir_fusion_unsafe_reason(fs, lifted);
}

/* Rule 2: numbers, Bool, and objects and tuples made only of those. */
static bool fusion_type_is_trivial(EmitCtx *ctx, const Iron_Type *type, int depth) {
    if (!type || depth > 8) return false;
    if (iron_type_is_numeric(type) || type->kind == IRON_TYPE_BOOL) return true;
    if (type->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < type->tuple.elem_count; i++)
            if (!fusion_type_is_trivial(ctx, type->tuple.elem_types[i], depth + 1))
                return false;
        return true;
    }
    if (type->kind == IRON_TYPE_OBJECT && type->object.decl)
        return !type->object.decl->is_nocopy &&
               !type->object.decl->generic_param_count &&
               !od_needs_drop(ctx, type->object.decl) &&
               !od_needs_copy_fixup(ctx, type->object.decl);
    return false;
}

static bool fusion_is_drop_glue(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (!in || in->kind != IRON_LIR_CALL || in->call.func_decl || in->call.arg_count != 1)
        return false;
    IronLIR_Instr *ref = fusion_def(fn, in->call.func_ptr);
    return ref && ref->kind == IRON_LIR_FUNC_REF && ref->func_ref.func_name &&
           strcmp(ref->func_ref.func_name, "$drop") == 0;
}

/* A plain local slot: not a global, not shared with a closure. */
static bool fusion_is_local_slot(IronLIR_Func *fn, IronLIR_ValueId v) {
    IronLIR_Instr *slot = fusion_def(fn, v);
    return slot && slot->kind == IRON_LIR_ALLOCA && !slot->alloca.global_name &&
           !slot->alloca.is_boxed;
}

/* The one value stored into a slot, or INVALID when it has none or several. */
static IronLIR_ValueId fusion_slot_single_store(IronLIR_Func *fn, IronLIR_ValueId slot) {
    IronLIR_ValueId found = IRON_LIR_VALUE_INVALID;
    int stores = 0;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *block = fn->blocks[bi];
        for (int ii = 0; ii < block->instr_count; ii++) {
            IronLIR_Instr *in = block->instrs[ii];
            if (in->kind == IRON_LIR_STORE && in->store.ptr == slot) {
                found = in->store.value;
                stores++;
            }
        }
    }
    return stores == 1 ? found : IRON_LIR_VALUE_INVALID;
}

/* Rules 3 and 4 for the link pred -> next: both calls are in `block`, at
 * instruction indexes pa < na. On success the slots that hold the
 * intermediate and the load that reads it (if any) are appended to
 * `holders`. */
static bool fusion_link_is_sound(IronLIR_UseCountEntry *use_counts, IronLIR_Func *fn,
                                 IronLIR_Block *block, int pa, int na,
                                 IronLIR_ValueId **holders, const char **why) {
    IronLIR_Instr *pred = block->instrs[pa];
    IronLIR_Instr *next = block->instrs[na];
    IronLIR_ValueId P = pred->id;
    IronLIR_ValueId self = next->call.args[0];
    IronLIR_ValueId *slots = NULL;   /* slots that hold P */
    IronLIR_ValueId via_load = IRON_LIR_VALUE_INVALID;
    bool ok = true;
    int direct_uses = 0, stores_of_p = 0;
    *why = "the intermediate list has another reader";

    /* Every use of P: the consumer's receiver, or a store into a local slot. */
    for (int bi = 0; bi < fn->block_count && ok; bi++) {
        IronLIR_Block *b2 = fn->blocks[bi];
        for (int ii = 0; ii < b2->instr_count && ok; ii++) {
            IronLIR_Instr *in = b2->instrs[ii];
            if (in->kind == IRON_LIR_STORE && in->store.value == P) {
                if (!fusion_is_local_slot(fn, in->store.ptr) ||
                    fusion_slot_single_store(fn, in->store.ptr) != P)
                    ok = false;
                else
                    arrput(slots, in->store.ptr);
                stores_of_p++;
            }
        }
    }
    if (ok && self == P) direct_uses = 1;
    if (ok && self != P) {
        IronLIR_Instr *ld = fusion_def(fn, self);
        bool held = false;
        if (ld && ld->kind == IRON_LIR_LOAD)
            for (int i = 0; i < (int)arrlen(slots); i++)
                if (slots[i] == ld->load.ptr) held = true;
        if (!held) ok = false;
        else via_load = self;
    }
    if (ok) {
        ptrdiff_t ui = hmgeti(use_counts, P);
        int uses = ui >= 0 ? use_counts[ui].value : 0;
        if (uses != direct_uses + stores_of_p) ok = false;
    }
    if (ok && via_load != IRON_LIR_VALUE_INVALID) {
        ptrdiff_t ui = hmgeti(use_counts, via_load);
        if (ui < 0 || use_counts[ui].value != 1) ok = false;
    }
    /* Every use of a holding slot: its store, its $drop glue, and the one
     * load the consumer reads. */
    for (int si = 0; ok && si < (int)arrlen(slots); si++) {
        int expected = 1, drops = 0, loads = 0;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *b2 = fn->blocks[bi];
            for (int ii = 0; ii < b2->instr_count; ii++) {
                IronLIR_Instr *in = b2->instrs[ii];
                if (fusion_is_drop_glue(fn, in) && in->call.args[0] == slots[si]) drops++;
                if (in->kind == IRON_LIR_LOAD && in->load.ptr == slots[si]) {
                    ptrdiff_t lu = hmgeti(use_counts, in->id);
                    bool dead = lu < 0 || use_counts[lu].value == 0;
                    if (in->id == via_load) loads++;
                    else if (!dead) ok = false;
                    expected++;
                }
            }
        }
        ptrdiff_t ui = hmgeti(use_counts, slots[si]);
        int uses = ui >= 0 ? use_counts[ui].value : 0;
        if (uses != expected + drops) ok = false;
        (void)loads;
    }
    /* Rule 3: only argument setup between the two calls. */
    if (ok) *why = "something between them may change what the earlier stage reads";
    for (int ii = pa + 1; ok && ii < na; ii++) {
        IronLIR_Instr *in = block->instrs[ii];
        if (iron_lir_fusion_instr_is_value_only(fn, in)) continue;
        if (in->kind == IRON_LIR_ALLOCA || in->kind == IRON_LIR_MAKE_CLOSURE ||
            in->kind == IRON_LIR_CONSTRUCT)
            continue;
        if (in->kind == IRON_LIR_LOAD) {
            IronLIR_Instr *slot = fusion_def(fn, in->load.ptr);
            if (slot && slot->kind == IRON_LIR_ALLOCA) continue;
            ok = false;
        } else if (in->kind == IRON_LIR_STORE) {
            if (!fusion_is_local_slot(fn, in->store.ptr)) { ok = false; break; }
            if (in->store.value == P) continue;
            Iron_Type *vt = emit_get_value_type(fn, in->store.value);
            if (!vt || vt->kind == IRON_TYPE_ARRAY) ok = false;
        } else if (fusion_is_drop_glue(fn, in)) {
            IronLIR_ValueId slot = in->call.args[0];
            bool mine = false;
            for (int si = 0; si < (int)arrlen(slots); si++)
                if (slots[si] == slot) mine = true;
            if (mine) continue;
            IronLIR_ValueId held = fusion_is_local_slot(fn, slot)
                ? fusion_slot_single_store(fn, slot) : IRON_LIR_VALUE_INVALID;
            IronLIR_Instr *hd = fusion_def(fn, held);
            /* The closure of an earlier stage, or the temporary list the
             * first stage reads: both are released after the fused loop. */
            if (held != IRON_LIR_VALUE_INVALID &&
                ((hd && hd->kind == IRON_LIR_MAKE_CLOSURE) || held == pred->call.args[0]))
                continue;
            ok = false;
        } else {
            ok = false;
        }
    }
    if (ok) {
        for (int si = 0; si < (int)arrlen(slots); si++) arrput(*holders, slots[si]);
        if (via_load != IRON_LIR_VALUE_INVALID) arrput(*holders, via_load);
    }
    arrfree(slots);
    return ok;
}

static void emit_func_body_into(EmitCtx *ctx, IronLIR_Func *fn, Iron_StrBuf *sb) {
    emit_build_def_instrs(fn);

    /* Phase 24 DROP-05 (Plan 24-03): partial-init cleanup tracking.
     * Detect init methods by name suffix "_init" (per hir_lower.c mangling:
     * "<TypeName>_init"). Reset cleanup counter per function. */
    ctx->in_init_method = (fn->name &&
                           strlen(fn->name) > 5 &&
                           strcmp(fn->name + strlen(fn->name) - 5, "_init") == 0);
    ctx->init_cleanup_counter = 0;

    /* Phase 24 DROP-04 (Plan 24-03): detect user drop body by name suffix "_drop".
     * hir_lower.c mangles drop methods as "<lowercase_type_name>_drop".
     * Prologue: iron_in_destructor=true + iron_current_dropping_type.
     * Epilogue: iron_in_destructor=false (emitted at IRON_LIR_RETURN).
     * This covers ALL paths that invoke the drop body (scope exit, free,
     * future rc last-ref) without modifying each call site. */
    ctx->in_drop_method = false;
    ctx->drop_method_type_name = NULL;
    if (fn->name) {
        size_t nlen = strlen(fn->name);
        if (nlen > 5 && strcmp(fn->name + nlen - 5, "_drop") == 0) {
            ctx->in_drop_method = true;
            ctx->drop_method_type_name = fn->name; /* entire name; "_drop" suffix known */
        }
    }

    /* Reset per-function ADT boxed-alloca tracking map (Phase 38) */
    hmfree(ctx->adt_boxed_allocas);
    ctx->adt_boxed_allocas = NULL;

    /* Reset per-function stack-array tracking map */
    hmfree(ctx->opt_info->stack_array_ids);
    ctx->opt_info->stack_array_ids = NULL;

    /* Reset per-function heap-array lifecycle tracking */
    hmfree(ctx->opt_info->heap_array_ids);
    ctx->opt_info->heap_array_ids = NULL;
    hmfree(ctx->opt_info->escaped_heap_ids);
    ctx->opt_info->escaped_heap_ids = NULL;

    /* Reset per-function parameter alias tracking */
    hmfree(ctx->param_alias_ids);
    ctx->param_alias_ids = NULL;

    /* Reset per-function split collection tracking */
    hmfree(ctx->split_collection_ids);
    ctx->split_collection_ids = NULL;

    /* Reset per-function fusion chain tracking */
    if (ctx->fusion_chains) {
        for (int fci = 0; fci < (int)arrlen(ctx->fusion_chains); fci++) {
            arrfree(ctx->fusion_chains[fci].nodes);
        }
        arrfree(ctx->fusion_chains);
        ctx->fusion_chains = NULL;
    }
    hmfree(ctx->fusion_chain_member);
    ctx->fusion_chain_member = NULL;
    hmfree(ctx->fusion_dead);
    ctx->fusion_dead = NULL;
    hmfree(ctx->fusion_chain_position);
    ctx->fusion_chain_position = NULL;

    /* Pre-scan: identify allocas that receive stack arrays via STORE.
     * Build a mapping from STORE(alloca_ptr, stack_array_val) so that
     * the alloca can be emitted as elem_type* instead of Iron_List_T,
     * and LOADs from it are propagated as stack array references.
     * We also build the set: stack-array-literal IDs. */
    {
        /* Phase A: collect all stack-array literal IDs and fill() with constant count */
        struct { IronLIR_ValueId key; IronLIR_ValueId value; } *sa_pre = NULL;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *block = fn->blocks[bi];
            for (int ii = 0; ii < block->instr_count; ii++) {
                IronLIR_Instr *instr = block->instrs[ii];
                if (instr->kind == IRON_LIR_ARRAY_LIT && instr->array_lit.use_stack_repr) {
                    hmput(sa_pre, instr->id, instr->id);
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
                        /* Skip if revoked by escape analysis */
                        if (hmgeti(ctx->opt_info->revoked_fill_ids, instr->id) < 0) {
                            hmput(sa_pre, instr->id, instr->id);
                        }
                    }
                }
            }
        }
        /* Phase A2 (PARAM-01/02): inject pointer-mode array params so
         * propagation in Phase B reaches allocas receiving param values. */
        for (int ppi = 0; ppi < fn->param_count; ppi++) {
            Iron_Type *ppt = fn->params[ppi].type;
            if (!ppt || ppt->kind != IRON_TYPE_ARRAY) continue;
            ArrayParamMode pmode = emit_get_array_param_mode(ctx, fn->name, ppi);
            if (pmode == ARRAY_PARAM_CONST_PTR || pmode == ARRAY_PARAM_MUT_PTR) {
                IronLIR_ValueId pvid = (IronLIR_ValueId)(ppi + 1);
                hmput(sa_pre, pvid, pvid);
            }
        }
        /* Phase B: propagate through STORE and LOAD chains */
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *block = fn->blocks[bi];
            for (int ii = 0; ii < block->instr_count; ii++) {
                IronLIR_Instr *instr = block->instrs[ii];
                if (instr->kind == IRON_LIR_STORE) {
                    ptrdiff_t vi = hmgeti(sa_pre, instr->store.value);
                    if (vi >= 0) hmput(sa_pre, instr->store.ptr, sa_pre[vi].value);
                } else if (instr->kind == IRON_LIR_LOAD) {
                    ptrdiff_t vi = hmgeti(sa_pre, instr->load.ptr);
                    if (vi >= 0) hmput(sa_pre, instr->id, sa_pre[vi].value);
                }
            }
        }
        /* Seed the ctx map with the pre-scan results */
        for (ptrdiff_t i = 0; i < hmlen(sa_pre); i++) {
            hmput(ctx->opt_info->stack_array_ids, sa_pre[i].key, sa_pre[i].value);
        }
        hmfree(sa_pre);
    }

    /* ── Heap-array lifecycle pre-scan (COLL-04) ────────────────────────────
     * Collect all heap-allocated ARRAY_LIT instructions (!use_stack_repr)
     * and __builtin_fill CALL instructions.  Propagate through STORE/LOAD
     * chains.  Then determine which escape (via RETURN, SET_FIELD,
     * CONSTRUCT, CALL arg, or MAKE_CLOSURE capture). */
    {
        struct { IronLIR_ValueId key; IronLIR_ValueId value; } *ha_pre = NULL;

        /* Phase A: collect all heap-array literal IDs and builtin_fill results */
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *block = fn->blocks[bi];
            for (int ii = 0; ii < block->instr_count; ii++) {
                IronLIR_Instr *instr = block->instrs[ii];
                if (instr->kind == IRON_LIR_ARRAY_LIT && !instr->array_lit.use_stack_repr &&
                    !(instr->type && instr->type->kind == IRON_TYPE_ARRAY &&
                      instr->type->array.is_bounded)) {
                    /* (a bounded-vector literal is an inline value, not a
                     * heap list to free) */
                    hmput(ha_pre, instr->id, instr->id);
                }
                /* __builtin_fill calls produce heap lists ONLY if not stack-eligible */
                if (instr->kind == IRON_LIR_CALL && instr->type &&
                    instr->type->kind == IRON_TYPE_ARRAY) {
                    IronLIR_ValueId fptr = instr->call.func_ptr;
                    if (fptr != IRON_LIR_VALUE_INVALID &&
                        fptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                        fn->value_table[fptr] != NULL &&
                        fn->value_table[fptr]->kind == IRON_LIR_FUNC_REF &&
                        strcmp(fn->value_table[fptr]->func_ref.func_name,
                               "__builtin_fill") == 0) {
                        /* Only track as heap if NOT in stack_array_ids (already stack) */
                        if (hmgeti(ctx->opt_info->stack_array_ids, instr->id) < 0) {
                            hmput(ha_pre, instr->id, instr->id);
                        }
                    }
                    /* Phase 33 STDLIB-02 (Plan 33-04): an empty `[]` list lowers
                     * to Iron_List_<T>_create()/_create_with_capacity() (a CALL
                     * with array result type), NOT an ARRAY_LIT — so the scan
                     * above misses it.  Track these AS heap origins ONLY when the
                     * element type owns a per-element destructor (FileHandle /
                     * user drop), so scope-exit _free runs each element's drop.
                     * Gating on managed elements keeps the primitive fast path
                     * untouched (no behavior change for List[Int] etc.). */
                    else if (instr_list_create_has_managed_elem(ctx, fn,
                                                                instr, fptr)) {
                        if (hmgeti(ctx->opt_info->stack_array_ids, instr->id) < 0) {
                            hmput(ha_pre, instr->id, instr->id);
                        }
                    }
                }
            }
        }

        /* Phase B: propagate through STORE/LOAD chains */
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *block = fn->blocks[bi];
            for (int ii = 0; ii < block->instr_count; ii++) {
                IronLIR_Instr *instr = block->instrs[ii];
                if (instr->kind == IRON_LIR_STORE) {
                    ptrdiff_t vi = hmgeti(ha_pre, instr->store.value);
                    /* Module-global slot (2026-07 remediation): storing a
                     * heap list into a global transfers ownership to the
                     * static — the scope-exit _free must NOT run (freeing
                     * the buffer the global now points at was observed as
                     * garbage reads after __iron_module_init returned). */
                    if (vi >= 0 &&
                        emit_vid_global_slot(fn, instr->store.ptr)) {
                        hmput(ctx->opt_info->escaped_heap_ids,
                              ha_pre[vi].value, true);
                        continue;
                    }
                    if (vi >= 0) hmput(ha_pre, instr->store.ptr, ha_pre[vi].value);
                } else if (instr->kind == IRON_LIR_LOAD) {
                    ptrdiff_t vi = hmgeti(ha_pre, instr->load.ptr);
                    if (vi >= 0) hmput(ha_pre, instr->id, ha_pre[vi].value);
                }
            }
        }

        /* Phase B2: remove any ha_pre entries whose origin is a stack array.
         * This handles fill() calls that were promoted to stack arrays. */
        {
            IronLIR_ValueId *to_remove = NULL;
            for (ptrdiff_t i = 0; i < hmlen(ha_pre); i++) {
                IronLIR_ValueId orig = ha_pre[i].value;
                if (hmgeti(ctx->opt_info->stack_array_ids, orig) >= 0) {
                    arrput(to_remove, ha_pre[i].key);
                }
            }
            for (int i = 0; i < (int)arrlen(to_remove); i++) {
                hmdel(ha_pre, to_remove[i]);
            }
            arrfree(to_remove);
        }

        /* Phase C: mark escaping arrays */
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *block = fn->blocks[bi];
            for (int ii = 0; ii < block->instr_count; ii++) {
                IronLIR_Instr *instr = block->instrs[ii];
                /* Escapes via RETURN */
                if (instr->kind == IRON_LIR_RETURN && !instr->ret.is_void) {
                    ptrdiff_t vi = hmgeti(ha_pre, instr->ret.value);
                    if (vi >= 0) hmput(ctx->opt_info->escaped_heap_ids, ha_pre[vi].value, true);
                }
                /* Escapes via SET_FIELD (stored into object) */
                if (instr->kind == IRON_LIR_SET_FIELD) {
                    ptrdiff_t vi = hmgeti(ha_pre, instr->field.value);
                    if (vi >= 0) hmput(ctx->opt_info->escaped_heap_ids, ha_pre[vi].value, true);
                }
                /* Escapes via CONSTRUCT (embedded in struct) */
                if (instr->kind == IRON_LIR_CONSTRUCT) {
                    for (int fi2 = 0; fi2 < instr->construct.field_count; fi2++) {
                        ptrdiff_t vi = hmgeti(ha_pre, instr->construct.field_vals[fi2]);
                        if (vi >= 0) hmput(ctx->opt_info->escaped_heap_ids, ha_pre[vi].value, true);
                    }
                }
                /* A spawned thread may outlive the scope: a captured list
                 * is not freed here. */
                if (instr->kind == IRON_LIR_SPAWN) {
                    for (int ci = 0; ci < instr->spawn.capture_count; ci++) {
                        ptrdiff_t vi = hmgeti(ha_pre, instr->spawn.captures[ci]);
                        if (vi >= 0) hmput(ctx->opt_info->escaped_heap_ids, ha_pre[vi].value, true);
                    }
                }
                /* Call arguments are borrowed (#174): the callee never keeps
                 * a list it was passed, so a call is not an escape. Only a
                 * constructor stores its arguments, and that is a CONSTRUCT. */
                /* Escapes via MAKE_CLOSURE capture */
                if (instr->kind == IRON_LIR_MAKE_CLOSURE) {
                    for (int ci = 0; ci < instr->make_closure.capture_count; ci++) {
                        ptrdiff_t vi = hmgeti(ha_pre, instr->make_closure.captures[ci]);
                        if (vi >= 0) hmput(ctx->opt_info->escaped_heap_ids, ha_pre[vi].value, true);
                    }
                }
            }
        }

        /* Seed the ctx heap_array_ids map (skip stack arrays) */
        for (ptrdiff_t i = 0; i < hmlen(ha_pre); i++) {
            IronLIR_ValueId orig = ha_pre[i].value;
            if (hmgeti(ctx->opt_info->stack_array_ids, orig) >= 0) continue;
            hmput(ctx->opt_info->heap_array_ids, ha_pre[i].key, ha_pre[i].value);
        }
        hmfree(ha_pre);
    }

    /* ── ADT boxed-alloca pre-scan (Phase 38) ─────────────────────────────
     * Collect ALLOCA instructions whose alloc_type is a recursive ADT enum
     * (i.e. payload_is_boxed is non-NULL and at least one slot is boxed).
     * These locals will be freed at every RETURN site (unless returned). */
    {
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *block = fn->blocks[bi];
            for (int ii = 0; ii < block->instr_count; ii++) {
                IronLIR_Instr *in = block->instrs[ii];
                if (in->kind != IRON_LIR_ALLOCA) continue;
                /* Module-global slots have static storage duration — never
                 * free their boxed payloads at function RETURN. */
                if (in->alloca.global_name || in->alloca.reference_param) continue;
                Iron_Type *atype = in->alloca.alloc_type;
                if (!atype || atype->kind != IRON_TYPE_ENUM) continue;
                if (!atype->enu.payload_is_boxed) continue;
                Iron_EnumDecl *aed = atype->enu.decl;
                if (!aed) continue;
                bool any_boxed = false;
                for (int avi = 0; avi < aed->variant_count && !any_boxed; avi++) {
                    if (!atype->enu.payload_is_boxed[avi]) continue;
                    /* PROT-03 unenumerated bonus (AUDIT-01 M-severity sibling
                     * of rows 25/26/34): loop-bound + non-NULL assert before
                     * the Iron_EnumVariant cast in the boxed-alloca scan. */
                    assert(avi >= 0 && avi < aed->variant_count);
                    assert(aed->variants[avi] != NULL);
                    Iron_EnumVariant *aev = (Iron_EnumVariant *)aed->variants[avi];
                    for (int ak = 0; ak < aev->payload_count; ak++) {
                        if (atype->enu.payload_is_boxed[avi][ak]) {
                            any_boxed = true;
                            break;
                        }
                    }
                }
                /* Free only slots that own their value: every store into the
                 * slot is a fresh construction or a call result. A slot
                 * holding a parameter, a copy of another binding or a
                 * payload extracted by a pattern borrows boxes someone else
                 * frees (the `__match_scrut` of a recursive function stores
                 * its parameter), and freeing it was a double free. */
                if (any_boxed && emit_slot_owns_stored_values(fn, in->id)) {
                    hmput(ctx->adt_boxed_allocas, in->id, atype);
                }
            }
        }
    }

    /* ── Read-only parameter alias pre-scan ────────────────────────────────
     * Detect parameter allocas that are:
     *   1. Stored to exactly once (the initial param store in the entry block)
     *   2. Never stored to again in any other block
     *   3. Not already handled by pointer-mode array params (stack_array_ids)
     * For such allocas, we skip the alloca decl and store, and make loads
     * reference the parameter value ID directly. */
    {
        for (int pi = 0; pi < fn->param_count; pi++) {
            /* HIR pipeline: params 1..N, allocas N+1..2N */
            IronLIR_ValueId param_val = (IronLIR_ValueId)(pi + 1);
            IronLIR_ValueId alloca_id = (IronLIR_ValueId)(fn->param_count + pi + 1);

            /* PARM-02: never alias `var` params — their C slot is a
             * pointer (`T *_vN`); loads must go through the real alloca
             * copy, which the entry store fills via `*_vN`. */
            if (fn->param_is_var && fn->param_is_var[pi]) continue;

            /* Skip if this alloca is already tracked as a stack array (pointer-mode param) */
            if (hmgeti(ctx->opt_info->stack_array_ids, alloca_id) >= 0) continue;

            /* Count stores to this alloca across ALL blocks */
            int store_count = 0;
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *block = fn->blocks[bi];
                for (int ii = 0; ii < block->instr_count; ii++) {
                    IronLIR_Instr *instr = block->instrs[ii];
                    if (instr->kind == IRON_LIR_STORE &&
                        instr->store.ptr == alloca_id) {
                        store_count++;
                    }
                }
            }

            /* Only alias if stored exactly once (the initial param store) */
            if (store_count == 1) {
                hmput(ctx->param_alias_ids, alloca_id, param_val);
            }
        }
    }

    /* ── Expression inlining pre-scan ────────────────────────────────────────
     * Build per-function inline_eligible and value_block maps.
     * Only runs when the optimizer has populated func_purity (module-wide analysis). */
    {
        /* Reset per-function inlining maps */
        hmfree(ctx->inline_eligible);
        ctx->inline_eligible = NULL;
        hmfree(ctx->value_block);
        ctx->value_block = NULL;

        if (ctx->opt_info) {
            /* Block ownership is also required by structured-loop lexical
             * hoisting when --no-optimize leaves expression inlining off. */
            hmfree(ctx->opt_info->value_block);
            ctx->opt_info->value_block = NULL;
            iron_lir_compute_value_block(fn, ctx->opt_info);
            ctx->value_block = ctx->opt_info->value_block;
        }

        if (ctx->opt_info && ctx->opt_info->func_purity != NULL) {
            /* Compute per-function expression-inlining analysis. */
            hmfree(ctx->opt_info->use_counts);
            ctx->opt_info->use_counts = NULL;
            iron_lir_compute_use_counts(fn, ctx->opt_info);

            hmfree(ctx->opt_info->inline_eligible);
            ctx->opt_info->inline_eligible = NULL;
            iron_lir_compute_inline_eligible(fn, ctx->opt_info);

            /* Copy maps to ctx for emit_instr/emit_expr_to_buf access */
            ctx->inline_eligible = ctx->opt_info->inline_eligible;
        }
        emit_note_view_places(ctx, fn);
        emit_note_held_elements(ctx, fn);
        emit_note_round_keys(ctx, fn);
    }

    /* -- Phase 49: Pre-populate split_collection_ids for ARRAY_LIT instructions
     * (needed before fusion chain detection so chains on split collections
     * can be identified as split).  The Phase 41 scan below is a duplicate
     * but safe — hmput is idempotent for same key. */
    if (ctx->iface_reg) {
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in2 = blk->instrs[ii];
                if (in2->kind == IRON_LIR_ARRAY_LIT &&
                    !(in2->type && in2->type->kind == IRON_TYPE_ARRAY &&
                      in2->type->array.size >= 0) &&
                    in2->array_lit.elem_type &&
                    in2->array_lit.elem_type->kind == IRON_TYPE_INTERFACE &&
                    in2->array_lit.elem_type->interface.decl) {
                    const char *im = emit_mangle_name(
                        in2->array_lit.elem_type->interface.decl->name, ctx->arena);
                    const char *im_copy = iron_arena_strdup(ctx->arena, im, strlen(im));
                    if (!im_copy) iron_oom_abort("emit_c.c:emit_func_body array_lit iface_mangled (A)");
                    hmput(ctx->split_collection_ids, in2->id, im_copy);
                }
                /* Phase 53: CALL instructions returning interface-typed arrays.
                 * The callee returns Iron_SplitList_<Iface>, so the CALL result
                 * must also be tracked as a split collection. */
                /* (Also a field read or load of an [Iface] value, e.g. an
                 * object's list field: every [Iface] value is a split
                 * collection, #180.) */
                if (emit_instr_yields_split_list(in2)) {
                    const char *im = emit_mangle_name(
                        in2->type->array.elem->interface.decl->name, ctx->arena);
                    const char *im_copy = iron_arena_strdup(ctx->arena, im, strlen(im));
                    if (!im_copy) iron_oom_abort("emit_c.c:emit_func_body iface list value");
                    hmput(ctx->split_collection_ids, in2->id, im_copy);
                }
            }
        }
        /* [Iface] parameters arrive as Iron_SplitList values. */
        for (int pi = 0; pi < fn->param_count; pi++) {
            Iron_Type *pt = fn->params[pi].type;
            if (pt && pt->kind == IRON_TYPE_ARRAY && pt->array.size < 0 && pt->array.elem &&
                pt->array.elem->kind == IRON_TYPE_INTERFACE &&
                pt->array.elem->interface.decl) {
                const char *im = emit_mangle_name(
                    pt->array.elem->interface.decl->name, ctx->arena);
                const char *im_copy = iron_arena_strdup(ctx->arena, im, strlen(im));
                if (!im_copy) iron_oom_abort("emit_c.c:emit_func_body param iface_mangled");
                hmput(ctx->split_collection_ids, (IronLIR_ValueId)(pi + 1), im_copy);
            }
        }
        /* Propagate split_collection_ids through STORE/LOAD chains so that
         * fusion chain detection can find split sources after val assignment. */
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in2 = blk->instrs[ii];
                if (in2->kind == IRON_LIR_STORE) {
                    ptrdiff_t si = hmgeti(ctx->split_collection_ids, in2->store.value);
                    if (si >= 0) hmput(ctx->split_collection_ids, in2->store.ptr,
                                       ctx->split_collection_ids[si].value);
                } else if (in2->kind == IRON_LIR_LOAD) {
                    ptrdiff_t si = hmgeti(ctx->split_collection_ids, in2->load.ptr);
                    if (si >= 0) hmput(ctx->split_collection_ids, in2->id,
                                       ctx->split_collection_ids[si].value);
                }
            }
        }
    }

    /* -- Phase 49: Fusion chain detection pre-scan ----------------------------
     * Identify sequences of fusible collection method CALLs where each
     * method's result feeds directly (or through STORE/LOAD) into the next
     * method's self argument.  Build fusion_chains array and membership map.
     */
    {
        /* Step A: Collect the calls that may be a stage: one of the five
         * list methods on a list that is not an interface list, with a
         * callback that passes rule 1 and a result that passes rule 2.
         * Only an optimizing build fuses (it has the use counts rule 4
         * needs, and --no-optimize keeps every stage as written). */
        typedef struct {
            IronLIR_ValueId call_vid;
            const char *method;
            IronLIR_ValueId self_arg;
            IronLIR_ValueId *lambda_args;
            int lambda_arg_count;
            IronLIR_ValueId init_arg;
            int block_index;
            int instr_index;
        } FusibleCallInfo;
        FusibleCallInfo *fusible_calls = NULL;
        bool fusing = ctx->opt_info && ctx->opt_info->optimizing;
        IronLIR_OptimizeInfo fusion_uses;
        memset(&fusion_uses, 0, sizeof(fusion_uses));

        for (int bi = 0; fusing && bi < fn->block_count; bi++) {
            IronLIR_Block *block = fn->blocks[bi];
            for (int ii = 0; ii < block->instr_count; ii++) {
                IronLIR_Instr *instr = block->instrs[ii];
                if (instr->kind != IRON_LIR_CALL || instr->call.arg_count < 1) continue;

                IronLIR_ValueId fptr = instr->call.func_ptr;
                if (fptr == IRON_LIR_VALUE_INVALID ||
                    fptr >= (IronLIR_ValueId)arrlen(fn->value_table) ||
                    fn->value_table[fptr] == NULL ||
                    fn->value_table[fptr]->kind != IRON_LIR_FUNC_REF) continue;

                const char *fname = emit_resolve_func_c_name(ctx, fn->value_table[fptr]->func_ref.func_name);
                if (!fname || strncmp(fname, "Iron_List_", 10) != 0) continue;

                const char *suffix = strrchr(fname, '_');
                if (!suffix) continue;

                const char *method = NULL;
                if (strcmp(suffix, "_map") == 0) method = "map";
                else if (strcmp(suffix, "_filter") == 0) method = "filter";
                else if (strcmp(suffix, "_reduce") == 0) method = "reduce";
                else if (strcmp(suffix, "_forEach") == 0) method = "forEach";
                else if (strcmp(suffix, "_sum") == 0) method = "sum";
                if (!method) continue;

                /* --warn-fusion-break: say why a call is not a stage. */
#define FUSION_NOT_A_STAGE(...) do { \
                    if (ctx->warn_fusion_break) { \
                        fprintf(stderr, "note: --warn-fusion-break: %s:%u: .%s() is not fused: ", \
                                instr->span.filename ? instr->span.filename : "?", \
                                (unsigned)instr->span.line, method); \
                        fprintf(stderr, __VA_ARGS__); \
                        fprintf(stderr, "\n"); \
                    } } while (0)
                Iron_Type *self_t = emit_get_value_type(fn, instr->call.args[0]);
                if (!self_t || self_t->kind != IRON_TYPE_ARRAY || !self_t->array.elem) continue;
                if (self_t->array.elem->kind == IRON_TYPE_INTERFACE ||
                    hmgeti(ctx->split_collection_ids, instr->call.args[0]) >= 0) {
                    FUSION_NOT_A_STAGE("it reads a list of an interface type");
                    continue;
                }
                if (strcmp(method, "map") == 0 &&
                    !(instr->type && instr->type->kind == IRON_TYPE_ARRAY &&
                      fusion_type_is_trivial(ctx, instr->type->array.elem, 0))) {
                    FUSION_NOT_A_STAGE("its results own memory or have a copy or drop hook");
                    continue;
                }
                if ((strcmp(method, "reduce") == 0 || strcmp(method, "sum") == 0) &&
                    !fusion_type_is_trivial(ctx, instr->type, 0)) {
                    FUSION_NOT_A_STAGE("its result owns memory or has a copy or drop hook");
                    continue;
                }

                FusibleCallInfo fci;
                fci.call_vid = instr->id;
                fci.method = method;
                fci.self_arg = instr->call.args[0];
                fci.lambda_args = NULL;
                fci.lambda_arg_count = 0;
                fci.init_arg = IRON_LIR_VALUE_INVALID;
                fci.block_index = bi;
                fci.instr_index = ii;

                bool shape_ok = true;
                if (strcmp(method, "reduce") == 0) {
                    if (instr->call.arg_count == 3) {
                        fci.init_arg = instr->call.args[1];
                        arrput(fci.lambda_args, instr->call.args[2]);
                        fci.lambda_arg_count = 1;
                    } else {
                        shape_ok = false;
                    }
                } else if (strcmp(method, "sum") == 0) {
                    shape_ok = instr->call.arg_count == 1;
                } else if (instr->call.arg_count == 2) {
                    arrput(fci.lambda_args, instr->call.args[1]);
                    fci.lambda_arg_count = 1;
                } else {
                    shape_ok = false;
                }

                for (int ai = 0; shape_ok && ai < fci.lambda_arg_count; ai++) {
                    const char *unsafe = fusion_callback_unsafe(ctx, fn, fci.lambda_args[ai]);
                    if (unsafe) {
                        FUSION_NOT_A_STAGE("its callback %s", unsafe);
                        shape_ok = false;
                    }
                }
#undef FUSION_NOT_A_STAGE
                if (!shape_ok) {
                    arrfree(fci.lambda_args);
                    continue;
                }

                arrput(fusible_calls, fci);
            }
        }

        if (arrlen(fusible_calls) > 0) {
            /* Step B: Build result-to-call reverse map */
            struct { IronLIR_ValueId key; int value; } *result_to_call = NULL;
            for (int i = 0; i < (int)arrlen(fusible_calls); i++) {
                hmput(result_to_call, fusible_calls[i].call_vid, i);
            }

            /* Steps C and D: link each stage to the stage that produced its
             * receiver, when that link passes rules 2 to 4. val_origin maps
             * a linked intermediate, the slots that hold it and the load
             * that reads it back to the call that made it. */
            struct { IronLIR_ValueId key; IronLIR_ValueId value; } *val_origin = NULL;
            int *next = (int *)calloc((size_t)arrlen(fusible_calls), sizeof(int));
            int *prev = (int *)calloc((size_t)arrlen(fusible_calls), sizeof(int));
            for (int i = 0; i < (int)arrlen(fusible_calls); i++) {
                next[i] = -1;
                prev[i] = -1;
            }
            for (int i = 0; i < (int)arrlen(fusible_calls); i++) {
                IronLIR_ValueId sa = fusible_calls[i].self_arg;
                IronLIR_ValueId origin_vid = sa;
                IronLIR_Instr *sd = fusion_def(fn, sa);
                if (sd && sd->kind == IRON_LIR_LOAD && fusion_is_local_slot(fn, sd->load.ptr))
                    origin_vid = fusion_slot_single_store(fn, sd->load.ptr);
                ptrdiff_t ri = hmgeti(result_to_call, origin_vid);
                if (ri < 0) continue;
                int pred_idx = result_to_call[ri].value;
                if (pred_idx == i) continue;
                /* Only map and filter produce a list. */
                IronLIR_Instr *pred = fn->value_table[origin_vid];
                IronLIR_Instr *self_call = fn->value_table[fusible_calls[i].call_vid];
                const char *why = NULL;
                IronLIR_ValueId *holders = NULL;
                if (!pred || !pred->type || pred->type->kind != IRON_TYPE_ARRAY) continue;
                if (next[pred_idx] >= 0) {
                    why = "the intermediate list has another reader";
                } else if (fusible_calls[pred_idx].block_index != fusible_calls[i].block_index ||
                           fusible_calls[pred_idx].instr_index >= fusible_calls[i].instr_index) {
                    why = "a branch or a loop is between them";
                } else if (!fusion_type_is_trivial(ctx, pred->type->array.elem, 0)) {
                    why = "the values between them own memory or have a copy or drop hook";
                } else {
                    if (!fusion_uses.use_counts) iron_lir_compute_use_counts(fn, &fusion_uses);
                    if (fusion_link_is_sound(fusion_uses.use_counts, fn,
                                             fn->blocks[fusible_calls[i].block_index],
                                             fusible_calls[pred_idx].instr_index,
                                             fusible_calls[i].instr_index, &holders, &why)) {
                        why = NULL;
                        next[pred_idx] = i;
                        prev[i] = pred_idx;
                        hmput(val_origin, origin_vid, origin_vid);
                        for (int hi = 0; hi < (int)arrlen(holders); hi++)
                            hmput(val_origin, holders[hi], origin_vid);
                    }
                }
                if (why && ctx->warn_fusion_break && self_call)
                    fprintf(stderr, "note: --warn-fusion-break: %s:%u: .%s() is not fused with "
                                    "the .%s() before it: %s\n",
                            self_call->span.filename ? self_call->span.filename : "?",
                            (unsigned)self_call->span.line, fusible_calls[i].method,
                            fusible_calls[pred_idx].method, why);
                arrfree(holders);
            }

            /* The $drop glue calls of the function: a fused intermediate's
             * are removed with it, a moved temporary's run after the loop. */
            IronLIR_Instr **glue_drops = NULL;
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *block = fn->blocks[bi];
                for (int ii = 0; ii < block->instr_count; ii++)
                    if (fusion_is_drop_glue(fn, block->instrs[ii]))
                        arrput(glue_drops, block->instrs[ii]);
            }

            /* Walk chains: start from nodes with no predecessor */
            for (int i = 0; i < (int)arrlen(fusible_calls); i++) {
                if (prev[i] >= 0) continue; /* not a chain start */
                if (next[i] < 0) continue;  /* isolated node — no chain */

                /* Build chain from i -> next[i] -> ... */
                FusionChain chain;
                memset(&chain, 0, sizeof(chain));
                chain.nodes = NULL;
                chain.post_drops = NULL;
                chain.source = fusible_calls[i].self_arg;

                int cur = i;
                while (cur >= 0) {
                    FusionChainNode node;
                    node.call_vid = fusible_calls[cur].call_vid;
                    node.method = fusible_calls[cur].method;
                    node.self_arg = fusible_calls[cur].self_arg;
                    node.lambda_args = fusible_calls[cur].lambda_args;
                    node.lambda_arg_count = fusible_calls[cur].lambda_arg_count;
                    node.init_arg = fusible_calls[cur].init_arg;
                    arrput(chain.nodes, node);
                    cur = next[cur];
                }
                chain.node_count = (int)arrlen(chain.nodes);

                /* Step F: Filter out single-node chains */
                if (chain.node_count < 2) {
                    arrfree(chain.nodes);
                    continue;
                }

                int chain_idx = (int)arrlen(ctx->fusion_chains);
                arrput(ctx->fusion_chains, chain);

                for (int ni = 0; ni < chain.node_count; ni++) {
                    hmput(ctx->fusion_chain_member, chain.nodes[ni].call_vid, chain_idx);
                    hmput(ctx->fusion_chain_position, chain.nodes[ni].call_vid, ni);
                }
                /* Intermediates (every node but the terminal) never
                 * materialise: drop the stores of their results into
                 * binding slots and those slots' $drop glue. */
                for (int ni = 0; ni + 1 < chain.node_count; ni++) {
                    IronLIR_ValueId cv = chain.nodes[ni].call_vid;
                    for (int bi = 0; bi < fn->block_count; bi++) {
                        IronLIR_Block *block = fn->blocks[bi];
                        for (int ii = 0; ii < block->instr_count; ii++) {
                            IronLIR_Instr *in = block->instrs[ii];
                            if (in->kind != IRON_LIR_STORE) continue;
                            ptrdiff_t oi = hmgeti(val_origin, in->store.value);
                            if (oi >= 0 && val_origin[oi].value == cv)
                                hmput(ctx->fusion_dead, (const void *)in, true);
                        }
                    }
                    for (int gi = 0; gi < (int)arrlen(glue_drops); gi++) {
                        ptrdiff_t oi = hmgeti(val_origin, glue_drops[gi]->call.args[0]);
                        if (oi >= 0 && val_origin[oi].value == cv)
                            hmput(ctx->fusion_dead, (const void *)glue_drops[gi], true);
                    }
                    /* The interior node's lambda temporaries: their $drop
                     * moves after the fused loop. A temporary is a slot
                     * stored once with the closure value. */
                    for (int li = 0; li < chain.nodes[ni].lambda_arg_count; li++) {
                        IronLIR_ValueId lv = chain.nodes[ni].lambda_args[li];
                        for (int gi = 0; gi < (int)arrlen(glue_drops); gi++) {
                            IronLIR_ValueId slot = glue_drops[gi]->call.args[0];
                            bool holds = false;
                            for (int bi = 0; bi < fn->block_count && !holds; bi++) {
                                IronLIR_Block *block = fn->blocks[bi];
                                for (int ii = 0; ii < block->instr_count; ii++) {
                                    IronLIR_Instr *st = block->instrs[ii];
                                    if (st->kind == IRON_LIR_STORE && st->store.ptr == slot &&
                                        st->store.value == lv) { holds = true; break; }
                                }
                            }
                            if (!holds) continue;
                            hmput(ctx->fusion_dead, (const void *)glue_drops[gi], true);
                            arrput(ctx->fusion_chains[chain_idx].post_drops, glue_drops[gi]);
                        }
                    }
                }
                /* A temporary source list (`[1, 2, 3].map(f).sum()`) is
                 * dropped right after the first call, but the fused loop
                 * reads it at the terminal: its $drop moves after the loop
                 * too. Only a drop that precedes the terminal in its block
                 * moves; a binding's scope-exit drop stays where it is. */
                {
                    IronLIR_ValueId term_vid = chain.nodes[chain.node_count - 1].call_vid;
                    for (int bi = 0; bi < fn->block_count; bi++) {
                        IronLIR_Block *block = fn->blocks[bi];
                        int term_at = -1;
                        for (int ii = 0; ii < block->instr_count; ii++)
                            if (block->instrs[ii]->id == term_vid) { term_at = ii; break; }
                        if (term_at < 0) continue;
                        for (int ii = 0; ii < term_at; ii++) {
                            IronLIR_Instr *dr = block->instrs[ii];
                            bool is_glue = false;
                            for (int gi = 0; gi < (int)arrlen(glue_drops); gi++)
                                if (glue_drops[gi] == dr) { is_glue = true; break; }
                            if (!is_glue || hmgeti(ctx->fusion_dead, (const void *)dr) >= 0)
                                continue;
                            IronLIR_ValueId slot = dr->call.args[0];
                            bool holds = false;
                            for (int ij = 0; ij < ii && !holds; ij++) {
                                IronLIR_Instr *st = block->instrs[ij];
                                if (st->kind == IRON_LIR_STORE && st->store.ptr == slot &&
                                    st->store.value == chain.source) holds = true;
                            }
                            if (!holds) continue;
                            hmput(ctx->fusion_dead, (const void *)dr, true);
                            arrput(ctx->fusion_chains[chain_idx].post_drops, dr);
                        }
                        break;
                    }
                }
                /* A slot all of whose stores vanished is never written, so
                 * its loads (read only by the fused chain) vanish too. */
                for (int bi = 0; bi < fn->block_count; bi++) {
                    IronLIR_Block *block = fn->blocks[bi];
                    for (int ii = 0; ii < block->instr_count; ii++) {
                        IronLIR_Instr *ld = block->instrs[ii];
                        if (ld->kind != IRON_LIR_LOAD) continue;
                        bool any_store = false, all_dead = true;
                        for (int bj = 0; bj < fn->block_count && all_dead; bj++) {
                            IronLIR_Block *b2 = fn->blocks[bj];
                            for (int ij = 0; ij < b2->instr_count; ij++) {
                                IronLIR_Instr *st = b2->instrs[ij];
                                if (st->kind != IRON_LIR_STORE || st->store.ptr != ld->load.ptr)
                                    continue;
                                any_store = true;
                                if (hmgeti(ctx->fusion_dead, (const void *)st) < 0) {
                                    all_dead = false;
                                    break;
                                }
                            }
                        }
                        if (any_store && all_dead)
                            hmput(ctx->fusion_dead, (const void *)ld, true);
                    }
                }
            }

            hmfree(result_to_call);
            hmfree(val_origin);
            hmfree(fusion_uses.use_counts);
            free(next);
            free(prev);
            arrfree(glue_drops);
        }

        /* Free lambda_args for candidates not adopted into chains */
        for (int i = 0; i < (int)arrlen(fusible_calls); i++) {
            if (hmgeti(ctx->fusion_chain_member, fusible_calls[i].call_vid) < 0) {
                arrfree(fusible_calls[i].lambda_args);
            }
        }
        arrfree(fusible_calls);
    }

    bool windows_homes = false;
    for (int i = 0; g_emit_line_directives && i < fn->param_count; i++)
        if (debug_parameter_home(ctx, fn, i)) windows_homes = true;
    if (windows_homes) {
        iron_strbuf_appendf(sb, "#ifdef _WIN32\n");
        if (fn->multiversion) iron_strbuf_appendf(sb, "IRON_SIMD_CLONE ");
        emit_signature(sb, fn, ctx, false, true);
        iron_strbuf_appendf(sb, " {\n");
        for (int i = 0; i < fn->param_count; i++) {
            if (debug_parameter_home(ctx, fn, i))
                iron_strbuf_appendf(sb, "    __typeof__(_iron_arg_%d) %s = _iron_arg_%d;\n",
                                    i + 1, emit_vname(i + 1), i + 1);
        }
        iron_strbuf_appendf(sb, "#else\n");
    }
    if (fn->multiversion) iron_strbuf_appendf(sb, "IRON_SIMD_CLONE ");
    emit_func_signature(sb, fn, ctx, false);
    iron_strbuf_appendf(sb, " {\n");
    if (windows_homes) iron_strbuf_appendf(sb, "#endif\n");

    ctx->indent = 1;
    emit_set_lent_parameters(fn);
    /* A parameter that is given the address of the caller's place (#2781):
     * its value is the copy made here, as a parameter passed by value is
     * a copy. A view is taken at the address (IronLIR alloca source_param). */
    for (int i = 0; fn->param_lends_source && i < fn->param_count; i++) {
        if (!fn->param_lends_source[i]) continue;
        iron_strbuf_appendf(sb, "    %s %s = *_iron_src_%d;\n", emit_type_to_c(fn->params[i].type, ctx),
                            emit_vname(i + 1), i + 1);
    }

    /* ── A method that changes its receiver, on an object declared nocopy
     * (#2391). An operation that was lent an interface value reads a copy
     * of its bytes. When the receiver is, or is a part of, an object such
     * a copy was made of (an implementor that is or holds a `nocopy`
     * object, of which there is one), the operation would go on reading
     * the object as it was: the program stops before the method changes anything (IRON_LENT_CHANGE_CHECK;
     * the bytes are recorded at the hold, `$match_hold`). Every way to the
     * method comes through here: a call on the place, the dispatcher of the
     * interface, a `var` parameter, the binding of a type match. An init
     * builds a value and a `drop` block ends one: neither changes one
     * that is read. A method that does not change its receiver is not
     * asked, nor is a type that neither is nor holds such a part. */
    if (fn->is_mut_receiver_method && !fn->is_readonly && !fn->is_extern &&
        !ctx->in_init_method && !ctx->in_drop_method && fn->param_count > 0) {
        Iron_Type *self_t = fn->params[0].type;
        if (self_t && self_t->kind == IRON_TYPE_PTR) self_t = self_t->ptr.pointee;
        if (self_t && self_t->kind == IRON_TYPE_OBJECT && emit_type_lent_single(ctx, self_t)) {
            emit_indent(sb, 1);
            /* The name of the first parameter as the signature wrote it
             * (a debug build names it). */
            const char *self_c = emit_vname(1);
            iron_strbuf_appendf(sb, "IRON_LENT_CHANGE_CHECK(%s, sizeof(*%s));\n", self_c, self_c);
        }
    }

    /* ── Phase 24 DROP-04 (Plan 24-03): drop-method panic-trap prologue ──────
     * If this function is a user-written drop body (name ends "_drop"), set
     * iron_in_destructor=true and iron_current_dropping_type to the type name
     * so that any iron_panic_* call inside the destructor body re-routes to
     * iron_panic_destructor_aborted rather than aborting with a generic message.
     * The epilogue (iron_in_destructor=false) is emitted at IRON_LIR_RETURN. */
    if (ctx->in_drop_method && ctx->drop_method_type_name) {
        /* Derive a printable type name: strip the trailing "_drop" suffix */
        size_t dn_len = strlen(ctx->drop_method_type_name);
        size_t type_len = dn_len > 5 ? dn_len - 5 : 0;
        emit_indent(sb, 1);
        iron_strbuf_appendf(sb, "iron_current_dropping_type = \"%.*s\";\n",
                            (int)type_len, ctx->drop_method_type_name);
        emit_indent(sb, 1);
        iron_strbuf_appendf(sb, "iron_in_destructor = true;\n");
    }

    /* ── Phase 20 PTR-10 (Plan 20-02b): stack-frame TLS counter prologue ─────
     * For functions whose body takes the address of a stack-local (set by
     * Plan 20-02a's mark_takes_local_addr_pass and propagated to LIR via
     * hir_to_lir.c), emit `iron_stack_gen += 1;` so any &local site inside
     * this frame snapshots a per-call gen value. The matching bump on each
     * IRON_LIR_RETURN is emitted in emit_instr's RETURN case. OQ-E lock:
     * per-call (not per-function-name) — recursive functions get fresh gen
     * per recursive entry. RESEARCH Pattern 6 codegen template. */
    if (fn->takes_local_addr) {
        emit_indent(sb, 1);
        iron_strbuf_appendf(sb, "uint64_t _iron_stack_saved = iron_stack_enter();\n");
        emit_indent(sb, 1);
        iron_strbuf_appendf(sb, "uint64_t _iron_sg0 = iron_stack_gen;\n");
        emit_indent(sb, 1);
        iron_strbuf_appendf(sb, "(void)_iron_sg0;\n");
    }
    /* A function whose pointers to locals never leave it has no scope of
     * its own; they carry the generation live at its entry (a scope of the
     * caller, or static storage), which outlives every use of them. */
    if (!fn->takes_local_addr && fn->has_addr_of) {
        emit_indent(sb, 1);
        iron_strbuf_appendf(sb, "uint64_t _iron_fg = iron_stack_gen; (void)_iron_fg;\n");
    }
    for (int i = 0; fn->param_is_var && i < fn->param_count; i++) {
        if (!fn->param_is_var[i]) continue;
        emit_indent(sb, 1);
        iron_strbuf_appendf(sb, "const uint64_t *_iron_var_gens = iron_stk.var_gens; "
                                "iron_stk.var_gens = NULL; (void)_iron_var_gens;\n");
        break;
    }
    /* Receiver provenance (#542): the generation the caller handed over,
     * cleared so no later call reads it; a caller that did not hand one
     * over (an indirect call) leaves 0 and the method's own scope is used,
     * which only lets such a pointer die early. */
    if (fn->needs_self_gen) {
        emit_indent(sb, 1);
        iron_strbuf_appendf(sb, "uint64_t _iron_self_gen = iron_self_gen ? iron_self_gen : _iron_sg0;\n");
        emit_indent(sb, 1);
        iron_strbuf_appendf(sb, "iron_self_gen = 0;\n");
    }
    /* Inner block scopes (#537): their saved and current gens. */
    {
        struct { int key; bool value; } *seen = NULL;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind != IRON_LIR_SCOPE_ENTER || hmgeti(seen, in->scope.id) >= 0) continue;
                hmput(seen, in->scope.id, true);
                emit_indent(sb, 1);
                iron_strbuf_appendf(sb, "uint64_t _iron_ss%d = 0, _iron_sg%d = 0; (void)_iron_sg%d;\n",
                                    in->scope.id, in->scope.id, in->scope.id);
            }
        }
        hmfree(seen);
    }
    /* --debug: where a task was spawned, for the debugger to show under
     * the task's stack: "<file>|<line>|<function>|<name>". */
    if (g_emit_line_directives && fn->spawn_span.filename && fn->spawn_span.line > 0) {
        iron_strbuf_appendf(&ctx->forward_decls,
                            "__attribute__((used)) static const char iron_dbg_spawn_%s[] = \"",
                            fn->name);
        char site[1200];
        snprintf(site, sizeof(site), "%s|%u|%s|%s", fn->spawn_span.filename,
                 (unsigned)fn->spawn_span.line, fn->spawn_parent ? fn->spawn_parent : "",
                 fn->task_name ? fn->task_name : "");
        for (const char *c = site; *c; c++) {
            unsigned char ch = (unsigned char)*c;
            if (ch == '\\' || ch == '"') iron_strbuf_appendf(&ctx->forward_decls, "\\%c", ch);
            else if (ch < 0x20 || ch == 0x7f)
                iron_strbuf_appendf(&ctx->forward_decls, "\\%03o", ch);
            else iron_strbuf_appendf(&ctx->forward_decls, "%c", ch);
        }
        iron_strbuf_appendf(&ctx->forward_decls, "\";\n");
    }
    /* A spawned task names its thread after `spawn("name")` (the debugger's
     * threads view, crash reports). */
    if (fn->task_name && *fn->task_name) {
        emit_indent(sb, 1);
        iron_strbuf_appendf(sb, "iron_thread_set_name(\"");
        for (const char *c = fn->task_name; *c; c++) {
            unsigned char ch = (unsigned char)*c;
            if (ch == '\\' || ch == '"') iron_strbuf_appendf(sb, "\\%c", ch);
            else if (ch < 0x20 || ch == 0x7f) iron_strbuf_appendf(sb, "\\%03o", ch);
            else iron_strbuf_appendf(sb, "%c", ch);
        }
        iron_strbuf_appendf(sb, "\");\n");
    }

    /* ── Capture alias setup for lifted lambda functions ─────────────────────
     * For lifted functions with captures, build a map from alloca ValueId to
     * capture index, and emit the env cast prologue.
     * The _env parameter is _v1 (first parameter, synthetic ID 1). */
    hmfree(ctx->capture_alias_map);
    ctx->capture_alias_map    = NULL;
    ctx->current_captures     = NULL;
    ctx->current_capture_count = 0;

    if (fn->capture_count > 0 && fn->capture_metadata && fn->param_count > 0) {
        ctx->current_captures      = fn->capture_metadata;
        ctx->current_capture_count = fn->capture_count;

        /* Build capture_alias_map: alloca ValueId -> capture index.
         * Scan all ALLOCAs in the function; if name_hint matches a capture name,
         * record the mapping. */
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *ins = blk->instrs[ii];
                if (ins->kind != IRON_LIR_ALLOCA) continue;
                /* Module-global slots are never captures (hir_lower filters
                 * globals out of capture lists); a slot whose global shares a
                 * capture's name must not be redirected into the env. */
                if (ins->alloca.global_name) continue;
                const char *hint = ins->alloca.name_hint;
                if (!hint) continue;
                for (int ci = 0; ci < fn->capture_count; ci++) {
                    if (strcmp(hint, fn->capture_metadata[ci].name) == 0) {
                        hmput(ctx->capture_alias_map, ins->id, ci);
                        break;
                    }
                }
            }
        }

        /* Emit env cast prologue: `<func_name>_env_t *_e = (<func_name>_env_t *)_v1;`
         * _v1 is the synthetic param ID for _env (first parameter). */
        emit_indent(sb, 1);
        iron_strbuf_appendf(sb, "%s_env_t *_e = (%s_env_t *)%s;\n",
                            fn->name, fn->name, emit_vname(1));
        /* --debug: the captured bindings live in the env; a `_ref_<name>`
         * pointer to each lets the debugger show them under their Iron
         * names (lib/debug). */
        for (int ci = 0; g_emit_line_directives && ci < fn->capture_count; ci++) {
            Iron_CaptureEntry *cap = &fn->capture_metadata[ci];
            if (!debug_c_ident(cap->name)) continue;
            const char *f = cap_c_name(cap->name, ctx);
            if (cap->is_heap_handle) {
                if (!cap->type) continue;
                const char *t = emit_type_to_c(cap->type, ctx);
                emit_indent(sb, 1);
                iron_strbuf_appendf(sb, "%s *_ref_%s = ((%s *)(%s_e->%s).addr);\n", t,
                                    cap->name, t, cap->is_mutable ? "*" : "", f);
            } else if (cap->is_mutable) {
                emit_indent(sb, 1);
                iron_strbuf_appendf(sb, "__typeof__(*_e->%s) *_ref_%s = _e->%s;\n", f, cap->name, f);
            } else {
                emit_indent(sb, 1);
                iron_strbuf_appendf(sb, "__typeof__(_e->%s) *_ref_%s = &_e->%s;\n", f, cap->name, f);
            }
        }
    }

    /* Compute reachable blocks via BFS from entry to avoid emitting dead code
     * that triggers C compiler warnings (e.g. void return in non-void function). */
    bool *blk_reachable = (bool *)calloc((size_t)fn->block_count, sizeof(bool));
    if (blk_reachable && fn->block_count > 0) {
        IronLIR_BlockId *wl = NULL;
        blk_reachable[0] = true;
        arrput(wl, fn->blocks[0]->id);
        while (arrlen(wl) > 0) {
            IronLIR_BlockId cid = arrpop(wl);
            for (int bi2 = 0; bi2 < fn->block_count; bi2++) {
                if (fn->blocks[bi2]->id != cid) continue;
                IronLIR_Block *cb = fn->blocks[bi2];
                for (int si = 0; si < (int)arrlen(cb->succs); si++) {
                    IronLIR_BlockId sid = cb->succs[si];
                    for (int bi3 = 0; bi3 < fn->block_count; bi3++) {
                        if (fn->blocks[bi3]->id == sid && !blk_reachable[bi3]) {
                            blk_reachable[bi3] = true;
                            arrput(wl, sid);
                        }
                    }
                }
                break;
            }
        }
        arrfree(wl);
    }

    EmitStructuredLoop *structured_loops = blk_reachable
        ? emit_find_structured_loops(fn, blk_reachable) : NULL;
    bool *structured_emitted = arrlen(structured_loops) > 0
        ? (bool *)calloc((size_t)fn->block_count, sizeof(bool)) : NULL;
    if (arrlen(structured_loops) > 0 && !structured_emitted)
        iron_oom_abort("emit_c.c:structured_loop_emitted");

    /* Hoist backward-referenced values: detect values defined in later blocks
     * but used in earlier blocks (backward gotos in loops) and pre-declare them. */
    hmfree(ctx->phi_hoisted);
    ctx->phi_hoisted = NULL;

    /* A whole element of a list that may hold columns is lent as a
     * gathered copy (emit_receiver_addr): the copy, the list it came from
     * and its index live in function-scope temporaries, so a pointer to
     * the copy is as good as a pointer to a local. */
    arrfree(ctx->soa_borrows);
    ctx->soa_borrows = NULL;
    if (ctx->soa_object_types) {
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind != IRON_LIR_GET_INDEX || in->id == IRON_LIR_VALUE_INVALID) continue;
                Iron_Type *lt = emit_get_value_type(fn, in->index.array);
                if (!emit_list_has_columns(ctx, lt) ||
                    get_stack_array_origin(ctx, in->index.array) != IRON_LIR_VALUE_INVALID) continue;
                emit_indent(sb, 1);
                iron_strbuf_appendf(sb, "IronRowRef _sb%u_ref __attribute__((cleanup(iron_row_end))) = {0}; "
                                    "%s _sb%u_src; (void)_sb%u_src;\n",
                                    (unsigned)in->id, emit_type_to_c(lt, ctx), (unsigned)in->id, (unsigned)in->id);
                emit_indent(sb, 1);
                iron_strbuf_appendf(sb,
                    "%s _sb%u; %s *_sb%u_l; int64_t _sb%u_i; (void)_sb%u; (void)_sb%u_l; (void)_sb%u_i;\n",
                    emit_type_to_c(lt->array.elem, ctx), (unsigned)in->id,
                    emit_type_to_c(lt, ctx), (unsigned)in->id, (unsigned)in->id,
                    (unsigned)in->id, (unsigned)in->id, (unsigned)in->id);
            }
        }
    }

    emit_split_read_copy_slots(sb, ctx, fn);

    /* The buffer of every fill that stays in the function with a count
     * that is not a small constant (see the fill arm of the call emitter):
     * declared here, before any label, so that no jump crosses it and its
     * cleanup frees it on every way out of the function. */
    hmfree(ctx->dyn_fill_sites);
    ctx->dyn_fill_sites = NULL;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        int in_cycle = -1;
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (!emit_is_fill_call(fn, in) ||
                get_stack_array_origin(ctx, in->id) == IRON_LIR_VALUE_INVALID ||
                iron_lir_fill_count_fits_stack(fn, in)) continue;
            if (in_cycle < 0) in_cycle = emit_cfg_block_in_cycle(fn, bi) ? 1 : 0;
            hmput(ctx->dyn_fill_sites, in->id, in_cycle ? 2 : 1);
            emit_indent(sb, 1);
            iron_strbuf_appendf(sb,
                "void *_fh%u __attribute__((cleanup(iron_fill_heap_free))) = NULL;\n",
                (unsigned)in->id);
        }
    }

    /* A C while introduces a lexical scope that the label-only backend did
     * not have.  Predeclare loop-produced values at function scope so nested
     * loop exits and later CFG blocks retain the original SSA visibility.
     * Complex declaration-owning opcodes conservatively disable reconstruction
     * for the containing natural loop. */
    for (ptrdiff_t li = 0; li < arrlen(structured_loops); li++) {
        EmitStructuredLoop *loop = &structured_loops[li];
        for (int bi = 0; bi < fn->block_count && loop->enabled; bi++) {
            if (!loop->members[bi]) continue;
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                if (!emit_structured_value_can_hoist(blk->instrs[ii], ctx)) {
                    loop->enabled = false;
                    break;
                }
            }
        }
    }
    for (ptrdiff_t li = 0; li < arrlen(structured_loops); li++) {
        EmitStructuredLoop *loop = &structured_loops[li];
        if (!loop->enabled) continue;
        for (int bi = 0; bi < fn->block_count; bi++) {
            if (!loop->members[bi]) continue;
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->id == IRON_LIR_VALUE_INVALID ||
                    iron_lir_is_terminator(in->kind) ||
                    in->kind == IRON_LIR_FUNC_REF ||
                    (ctx->inline_eligible &&
                     hmgeti(ctx->inline_eligible, in->id) >= 0) ||
                    (ctx->phi_hoisted &&
                     hmgeti(ctx->phi_hoisted, in->id) >= 0)) continue;

                if (in->kind == IRON_LIR_ALLOCA) {
                    if (!in->alloca.alloc_type ||
                        hmgeti(ctx->param_alias_ids, in->id) >= 0 ||
                        (ctx->capture_alias_map &&
                         hmgeti(ctx->capture_alias_map, in->id) >= 0)) continue;
                    const char *c_type = emit_local_decl_type(
                        fn, in, in->alloca.alloc_type, ctx);
                    hmput(ctx->phi_hoisted, in->id, true);
                    emit_indent(sb, 1);
                    if (in->alloca.global_name) {
                        iron_strbuf_appendf(sb, "%s *%s = (%s *)&%s;\n", c_type,
                            emit_vname(in->id), c_type,
                            emit_global_static_name(ctx, in->alloca.global_name));
                    } else {
                        iron_strbuf_appendf(sb, "%s %s;\n", c_type, emit_vname(in->id));
                    }
                } else if (in->type && in->type->kind != IRON_TYPE_VOID) {
                    hmput(ctx->phi_hoisted, in->id, true);
                    emit_indent(sb, 1);
                    iron_strbuf_appendf(sb, "%s %s;\n",
                        emit_hoisted_decl_type(fn, in, ctx), emit_vname(in->id));
                }
            }
        }
    }
    if (ctx->value_block) {
        /* use_block_min[vid] = earliest block index where vid is used as operand.
         * Tracks both value operands (store.value, binop operands, etc.) and
         * pointer operands (load.ptr, store.ptr) for ALLOCA hoisting. */
        struct { IronLIR_ValueId key; int value; } *use_block_min = NULL;

        /* Helper macro: record that value V is used in block BI2 */
#define TRACK_USE(v, bi2_) do { \
    if ((v) != IRON_LIR_VALUE_INVALID) { \
        ptrdiff_t _idx = hmgeti(use_block_min, (v)); \
        if (_idx < 0 || (bi2_) < use_block_min[_idx].value) \
            hmput(use_block_min, (v), (bi2_)); \
    } \
} while (0)

        for (int bi2 = 0; bi2 < fn->block_count; bi2++) {
            IronLIR_Block *blk = fn->blocks[bi2];
            int lexical_bi = emit_structured_lexical_rank(structured_loops, bi2);
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                /* Track all value operand uses for backward-reference detection. */
                switch ((int)(in->kind)) {
                case IRON_LIR_STORE:
                    TRACK_USE(in->store.value, lexical_bi);
                    TRACK_USE(in->store.ptr, lexical_bi);
                    break;
                case IRON_LIR_LOAD:
                    TRACK_USE(in->load.ptr, lexical_bi);
                    break;
                case IRON_LIR_GET_INDEX:
                    TRACK_USE(in->index.array, lexical_bi);
                    TRACK_USE(in->index.index, lexical_bi);
                    break;
                case IRON_LIR_SET_INDEX:
                    TRACK_USE(in->index.array, lexical_bi);
                    TRACK_USE(in->index.index, lexical_bi);
                    TRACK_USE(in->index.value, lexical_bi);
                    break;
                case IRON_LIR_ADD: case IRON_LIR_SUB: case IRON_LIR_MUL:
                case IRON_LIR_DIV: case IRON_LIR_MOD:
                case IRON_LIR_EQ: case IRON_LIR_NEQ: case IRON_LIR_LT:
                case IRON_LIR_LTE: case IRON_LIR_GT: case IRON_LIR_GTE:
                case IRON_LIR_AND: case IRON_LIR_OR:
                case IRON_LIR_SHL: case IRON_LIR_SHR:
                case IRON_LIR_BAND: case IRON_LIR_BOR: case IRON_LIR_BXOR:
                    TRACK_USE(in->binop.left, lexical_bi);
                    TRACK_USE(in->binop.right, lexical_bi);
                    break;
                case IRON_LIR_NEG: case IRON_LIR_NOT: case IRON_LIR_BNOT:
                    TRACK_USE(in->unop.operand, lexical_bi);
                    break;
                case IRON_LIR_CALL:
                    for (int ai = 0; ai < in->call.arg_count; ai++)
                        TRACK_USE(in->call.args[ai], lexical_bi);
                    break;
                case IRON_LIR_BRANCH:
                    TRACK_USE(in->branch.cond, lexical_bi);
                    break;
                case IRON_LIR_RETURN:
                    if (!in->ret.is_void) TRACK_USE(in->ret.value, lexical_bi);
                    break;
                case IRON_LIR_GET_FIELD:
                    TRACK_USE(in->field.object, lexical_bi);
                    break;
                case IRON_LIR_SET_FIELD:
                    TRACK_USE(in->field.object, lexical_bi);
                    TRACK_USE(in->field.value, lexical_bi);
                    break;
                case IRON_LIR_INTERP_STRING:
                    for (int pi2 = 0; pi2 < in->interp_string.part_count; pi2++)
                        TRACK_USE(in->interp_string.parts[pi2], lexical_bi);
                    break;
                case IRON_LIR_CAST:
                    TRACK_USE(in->cast.value, lexical_bi);
                    break;
                case IRON_LIR_IS_NULL: case IRON_LIR_IS_NOT_NULL:
                    TRACK_USE(in->null_check.value, lexical_bi);
                    break;
                /* -Wswitch-enum opt-out: use-site hoist tracker only needs to
                 * inspect opcodes that consume a typed operand; opcodes with
                 * no value dependency (labels, nop-like markers) are safely
                 * skipped. */
                default:
                    break;
                }
            }
        }
#undef TRACK_USE

        /* For each non-entry-block value used before its definition block, hoist */
        for (int bi2 = 1; bi2 < fn->block_count; bi2++) {
            IronLIR_Block *blk = fn->blocks[bi2];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->id == IRON_LIR_VALUE_INVALID) continue;
                if (ctx->inline_eligible && hmgeti(ctx->inline_eligible, in->id) >= 0) continue;
                if (iron_lir_is_terminator(in->kind)) continue;
                if (ctx->phi_hoisted && hmgeti(ctx->phi_hoisted, in->id) >= 0) continue;

                ptrdiff_t um = hmgeti(use_block_min, in->id);
                if (um < 0 || use_block_min[um].value >= bi2) continue;

                if (in->kind == IRON_LIR_ALLOCA) {
                    /* Hoist ALLOCA: pre-declare at function entry, skip at definition site.
                     * Skip stack arrays (handled separately by fill_hoisted machinery). */
                    if (get_stack_array_origin(ctx, in->id) != IRON_LIR_VALUE_INVALID) continue;
                    if (!in->alloca.alloc_type) continue;
                    hmput(ctx->phi_hoisted, in->id, true);
                    const char *c_type = emit_local_decl_type(
                        fn, in, in->alloca.alloc_type, ctx);
                    emit_indent(sb, 1);
                    /* Module-global slot (2026-07 remediation): the pre-decl
                     * must carry the full pointer-alias initializer; the
                     * ALLOCA arm then no-ops on is_hoisted. */
                    if (in->alloca.global_name) {
                        iron_strbuf_appendf(sb, "%s *%s = (%s *)&%s;\n", c_type,
                            emit_vname(in->id), c_type,
                            emit_global_static_name(ctx, in->alloca.global_name));
                    } else {
                        iron_strbuf_appendf(sb, "%s %s;\n", c_type, emit_vname(in->id));
                    }
                } else {
                    /* Hoist any other value-producing instruction (LOAD, CALL, binop, etc.)
                     * that is used in an earlier block.  Pre-declare the result variable at
                     * function entry; at the definition site, emit assignment without type
                     * prefix (is_hoisted=true path in emit_instr). */
                    if (!in->type || in->type->kind == IRON_TYPE_VOID) continue;
                    /* Don't hoist stack arrays — they need special initialization. */
                    if (get_stack_array_origin(ctx, in->id) != IRON_LIR_VALUE_INVALID) continue;
                    /* Phase 49: Don't hoist chain-interior fusible calls (they emit no code) */
                    if (ctx->fusion_chain_member) {
                        ptrdiff_t fc_hoist = hmgeti(ctx->fusion_chain_member, in->id);
                        if (fc_hoist >= 0) {
                            int ci_h = ctx->fusion_chain_member[fc_hoist].value;
                            ptrdiff_t fp_h = hmgeti(ctx->fusion_chain_position, in->id);
                            int pos_h = (fp_h >= 0) ? ctx->fusion_chain_position[fp_h].value : 0;
                            if (pos_h < ctx->fusion_chains[ci_h].node_count - 1) continue;
                        }
                    }
                    hmput(ctx->phi_hoisted, in->id, true);
                    emit_indent(sb, 1);
                    iron_strbuf_appendf(sb, "%s %s;\n",
                        emit_hoisted_decl_type(fn, in, ctx), emit_vname(in->id));
                }
            }
        }
        hmfree(use_block_min);
    }

    /* ── Phase 41: Pre-scan for interface-typed ARRAY_LITs and CALL results ─
     * Populate split_collection_ids before the block emission loop so that
     * split-eligible for-loops can be detected. */
    if (ctx->iface_reg) {
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in2 = blk->instrs[ii];
                if (in2->kind == IRON_LIR_ARRAY_LIT &&
                    !(in2->type && in2->type->kind == IRON_TYPE_ARRAY &&
                      in2->type->array.size >= 0) &&
                    in2->array_lit.elem_type &&
                    in2->array_lit.elem_type->kind == IRON_TYPE_INTERFACE &&
                    in2->array_lit.elem_type->interface.decl) {
                    const char *im = emit_mangle_name(
                        in2->array_lit.elem_type->interface.decl->name, ctx->arena);
                    const char *im_copy = iron_arena_strdup(ctx->arena, im, strlen(im));
                    if (!im_copy) iron_oom_abort("emit_c.c:emit_func_body array_lit iface_mangled (B)");
                    hmput(ctx->split_collection_ids, in2->id, im_copy);
                }
                /* Phase 53: CALL returning interface array -> split collection */
                /* (Also a field read or load of an [Iface] value, e.g. an
                 * object's list field: every [Iface] value is a split
                 * collection, #180.) */
                if (emit_instr_yields_split_list(in2)) {
                    const char *im = emit_mangle_name(
                        in2->type->array.elem->interface.decl->name, ctx->arena);
                    const char *im_copy = iron_arena_strdup(ctx->arena, im, strlen(im));
                    if (!im_copy) iron_oom_abort("emit_c.c:emit_func_body iface list value");
                    hmput(ctx->split_collection_ids, in2->id, im_copy);
                }
            }
        }
    }

    /* ── Phase 49: Monomorphic collapse ─────────────────────────────────────
     * If a split collection has only one concrete type (monomorphic_collections),
     * remove it from split_collection_ids so it falls through to the plain
     * typed array emission path. */
    if (ctx->monomorphic_collections && ctx->split_collection_ids) {
        int fn_index = 0;
        while (fn_index < ctx->module->func_count && ctx->module->funcs[fn_index] != fn)
            fn_index++;
        IronLIR_ValueId *to_unsplit = NULL;
        for (ptrdiff_t i = 0; i < hmlen(ctx->split_collection_ids); i++) {
            IronLIR_ValueId vid = ctx->split_collection_ids[i].key;
            ptrdiff_t mi = hmgeti(ctx->monomorphic_collections, emit_mono_key(fn_index, vid));
            if (mi >= 0) {
                arrput(to_unsplit, vid);
            }
        }
        for (int i = 0; i < (int)arrlen(to_unsplit); i++) {
            hmdel(ctx->split_collection_ids, to_unsplit[i]);
        }
        arrfree(to_unsplit);
    }

    /* ── Phase 41: Detect split-eligible for-loops ─────────────────────────
     * Scan for for-loop patterns over split collections. For each detected
     * pattern, mark the blocks (pre, header, body, inc) as replaced by
     * per-type unordered loops.
     *
     * Structure: pre → header → body → inc → (back to header) / exit
     *   pre: GET_FIELD .count on split collection, JUMP to header
     *   header: LOAD idx, LOAD count, LT compare, BRANCH body/exit
     *   body: LOAD idx, GET_INDEX array[idx], STORE loop_var, <user code>, JUMP inc
     *   inc: LOAD idx, ADD 1, STORE idx, JUMP header
     */
    struct { int key; int value; } *split_replaced_blocks = NULL;  /* bi -> 1 */
    typedef struct {
        int pre_bi, header_bi, body_bi, inc_bi, exit_bi;
        IronLIR_ValueId iterable_vid;
        IronLIR_ValueId get_index_vid;
        int body_start_ii;  /* first user instruction index in body */
    } SplitLoopInfo;
    SplitLoopInfo *split_loops = NULL;

    if (ctx->split_collection_ids && hmlen(ctx->split_collection_ids) > 0) {
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            if (!blk->label || strncmp(blk->label, "for_pre", 7) != 0) continue;
            /* Found a for_pre block. Check if it references a split collection via GET_FIELD .count */
            IronLIR_ValueId split_arr_vid = IRON_LIR_VALUE_INVALID;
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in2 = blk->instrs[ii];
                if (in2->kind == IRON_LIR_GET_FIELD && in2->field.field &&
                    strcmp(in2->field.field, "count") == 0) {
                    if (hmgeti(ctx->split_collection_ids, in2->field.object) >= 0) {
                        split_arr_vid = in2->field.object;
                        break;
                    }
                }
            }
            if (split_arr_vid == IRON_LIR_VALUE_INVALID) continue;
            /* Iterating one implementor type at a time reorders the loop:
             * only a collection declared `[T, unordered]` allows it. Any
             * other loop keeps insertion order (a body that prints, or a
             * floating-point sum, observes the order). */
            {
                Iron_Type *it = emit_get_value_type(fn, split_arr_vid);
                if (!it || it->kind != IRON_TYPE_ARRAY || !it->array.is_unordered) continue;
            }

            /* Find header block (JUMP target of pre) */
            IronLIR_Instr *pre_term = blk->instrs[blk->instr_count - 1];
            if (pre_term->kind != IRON_LIR_JUMP) continue;
            int header_bi = -1;
            for (int bi2 = 0; bi2 < fn->block_count; bi2++) {
                if (fn->blocks[bi2]->id == pre_term->jump.target) { header_bi = bi2; break; }
            }
            if (header_bi < 0) continue;

            /* Header should end with BRANCH to body (true) and exit (false) */
            IronLIR_Block *header = fn->blocks[header_bi];
            IronLIR_Instr *hdr_term = header->instrs[header->instr_count - 1];
            if (hdr_term->kind != IRON_LIR_BRANCH) continue;
            int body_bi2 = -1, exit_bi2 = -1;
            for (int bi2 = 0; bi2 < fn->block_count; bi2++) {
                if (fn->blocks[bi2]->id == hdr_term->branch.then_block) body_bi2 = bi2;
                if (fn->blocks[bi2]->id == hdr_term->branch.else_block) exit_bi2 = bi2;
            }
            if (body_bi2 < 0 || exit_bi2 < 0) continue;

            /* Body should have a simple structure: no BRANCH (no if/else inside) */
            IronLIR_Block *body = fn->blocks[body_bi2];
            IronLIR_Instr *body_term = body->instrs[body->instr_count - 1];
            if (body_term->kind != IRON_LIR_JUMP) continue;  /* Must be simple JUMP to inc */

            /* Find inc block (JUMP target of body) */
            int inc_bi2 = -1;
            for (int bi2 = 0; bi2 < fn->block_count; bi2++) {
                if (fn->blocks[bi2]->id == body_term->jump.target) { inc_bi2 = bi2; break; }
            }
            if (inc_bi2 < 0) continue;
            /* The rewrite emits the body block's instructions once per
             * implementor and drops the header, body and inc blocks, so
             * the loop must be exactly those blocks: body -> inc -> header
             * and nothing else entering any of them. A body that holds a
             * nested loop, a `break` or any other control flow ends in a
             * JUMP too, but to a block that is not this loop's increment;
             * taking that block for the increment dropped the rest of the
             * body (#1674). Such a loop keeps the plain indexed form. */
            if (!emit_split_loop_is_closed(fn, bi, header_bi, body_bi2, inc_bi2))
                continue;

            /* Find GET_INDEX instruction in body and the first user instruction */
            IronLIR_ValueId get_index_vid2 = IRON_LIR_VALUE_INVALID;
            int body_start2 = 0;
            for (int ii = 0; ii < body->instr_count; ii++) {
                IronLIR_Instr *in2 = body->instrs[ii];
                if (in2->kind == IRON_LIR_GET_INDEX &&
                    in2->index.array == split_arr_vid) {
                    get_index_vid2 = in2->id;
                    /* Skip GET_INDEX and the following STORE to loop var */
                    body_start2 = ii + 1;
                    if (body_start2 < body->instr_count &&
                        body->instrs[body_start2]->kind == IRON_LIR_STORE) {
                        body_start2++;
                    }
                    break;
                }
                /* Skip LOAD instructions that load the loop index */
                if (in2->kind == IRON_LIR_LOAD) continue;
            }
            if (get_index_vid2 == IRON_LIR_VALUE_INVALID) continue;

            /* Record this loop for replacement */
            SplitLoopInfo info = {
                .pre_bi = bi, .header_bi = header_bi,
                .body_bi = body_bi2, .inc_bi = inc_bi2,
                .exit_bi = exit_bi2,
                .iterable_vid = split_arr_vid,
                .get_index_vid = get_index_vid2,
                .body_start_ii = body_start2,
            };
            arrput(split_loops, info);
            hmput(split_replaced_blocks, bi, 1);
            hmput(split_replaced_blocks, header_bi, 1);
            hmput(split_replaced_blocks, body_bi2, 1);
            hmput(split_replaced_blocks, inc_bi2, 1);
        }
    }

    /* Phase 53: Hoist split loop iterable_vid declarations when the iterable
     * is defined in a block after the for-pre block (e.g., from an inlined
     * function return).  The standard hoisting mechanism may not catch these
     * because the split loop emission bypasses normal instruction references. */
    for (int si = 0; si < (int)arrlen(split_loops); si++) {
        IronLIR_ValueId ivid = split_loops[si].iterable_vid;
        if (ivid == IRON_LIR_VALUE_INVALID) continue;
        if (ctx->phi_hoisted && hmgeti(ctx->phi_hoisted, ivid) >= 0) continue;
        /* Find which block defines this ValueId */
        int def_block = -1;
        for (int db = 0; db < fn->block_count; db++) {
            IronLIR_Block *dblk = fn->blocks[db];
            for (int dii = 0; dii < dblk->instr_count; dii++) {
                if (dblk->instrs[dii]->id == ivid) { def_block = db; break; }
            }
            if (def_block >= 0) break;
        }
        if (def_block > split_loops[si].pre_bi) {
            /* Iterable defined after the for-pre block — hoist its declaration */
            IronLIR_Instr *ivin = (ivid < (IronLIR_ValueId)arrlen(fn->value_table))
                                  ? fn->value_table[ivid] : NULL;
            if (ivin && ivin->type) {
                hmput(ctx->phi_hoisted, ivid, true);
                emit_indent(sb, 1);
                iron_strbuf_appendf(sb, "%s %s;\n",
                    emit_type_to_c(ivin->type, ctx), emit_vname(ivid));
            }
        }
    }

    for (int bi = 0; bi < fn->block_count; bi++) {
        if (structured_emitted && structured_emitted[bi]) continue;
        EmitStructuredLoop *structured =
            emit_loop_for_header(structured_loops, bi);
        if (structured &&
            !emit_loop_conflicts_with_split(structured,
                                            split_replaced_blocks,
                                            fn->block_count)) {
            emit_structured_loop(sb, fn, ctx, structured_loops, structured,
                                 structured_emitted);
            continue;
        }
        IronLIR_Block *block = fn->blocks[bi];
        ctx->current_block_id = block->id;  /* for block-boundary enforcement in emit_expr_to_buf */

        /* Emit block label — unique per block to avoid duplicate-label errors.
         * Unreachable blocks still need their label emitted (for goto targets
         * that might resolve elsewhere), but we follow with __builtin_unreachable(). */
        iron_strbuf_appendf(sb, "%s:;\n",
                            emit_make_block_label(block->id, block->label, ctx->arena));

        /* Phase 41: Check if this block is replaced by split iteration */
        if (hmgeti(split_replaced_blocks, bi) >= 0) {
            /* Check if this is the pre block of a split loop */
            SplitLoopInfo *matched = NULL;
            for (int si = 0; si < (int)arrlen(split_loops); si++) {
                if (split_loops[si].pre_bi == bi) { matched = &split_loops[si]; break; }
            }
            if (matched) {
                /* Emit per-type unordered loops */
                const char *sp_iface = ctx->split_collection_ids[
                    hmgeti(ctx->split_collection_ids, matched->iterable_vid)].value;
                Iron_IfaceEntry *sp_entry2 = NULL;
                if (ctx->iface_reg) {
                    for (int ri = 0; ri < (int)shlen(ctx->iface_reg->map); ri++) {
                        const char *mc = emit_mangle_name(
                            ctx->iface_reg->map[ri].value.iface_name, ctx->arena);
                        if (strcmp(mc, sp_iface) == 0) {
                            sp_entry2 = &ctx->iface_reg->map[ri].value;
                            break;
                        }
                    }
                }
                if (sp_entry2) {
                    IronLIR_Block *body_blk = fn->blocks[matched->body_bi];
                    /* Emit any non-GET_INDEX, non-STORE instructions from pre block
                     * (like initial value assignments) */
                    for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                        IronLIR_Instr *in2 = fn->blocks[bi]->instrs[ii];
                        if (in2->kind == IRON_LIR_JUMP) break;
                        /* The iterable's `.count` read is emitted too (as
                         * `._total_count`): unoptimized builds still store it
                         * into the loop's count slot, and skipping it left
                         * that store reading an undeclared temporary. */
                        emit_instr(sb, in2, fn, ctx);
                    }

                    for (int ji = 0; ji < sp_entry2->impl_count; ji++) {
                        Iron_IfaceImpl *impl2 = &sp_entry2->impls[ji];
                        if (!impl2->is_alive) continue;
                        const char *lower_name = emit_c_lower_user_identifier(
                            impl2->type_name, ctx->arena);
                        /* Phase 48: Check if this type uses reduced storage */
                        bool type_is_reduced = emit_split_impl_is_reduced(
                            ctx, sp_iface, impl2->type_name);
                        /* Phase 48-02: Check if this type uses SoA layout */
                        char loop_soa_key[768];
                        snprintf(loop_soa_key, sizeof(loop_soa_key), "%s:%s",
                            sp_iface, impl2->type_name);
                        bool type_is_soa = (shgeti(ctx->soa_types, loop_soa_key) >= 0);

                        /* Emit per-type for-loop */
                        emit_indent(sb, ctx->indent);
                        iron_strbuf_appendf(sb, "{ /* unordered split: %s */\n", impl2->type_name);
                        emit_indent(sb, ctx->indent + 1);
                        iron_strbuf_appendf(sb, "for (int64_t _sp_i = 0; _sp_i < ");
                        emit_val(sb, matched->iterable_vid);
                        iron_strbuf_appendf(sb, ".%s_count; _sp_i++) {\n", lower_name);
                        if (!type_is_soa) {
                        /* Prefetch hint — warm next cache line (AoS only) */
                        emit_indent(sb, ctx->indent + 2);
                        iron_strbuf_appendf(sb, "IRON_PREFETCH(&");
                        emit_val(sb, matched->iterable_vid);
                        iron_strbuf_appendf(sb, ".%s_items[_sp_i + 8]);\n", lower_name);
                        }

                        if (type_is_soa && impl2->decl) {
                            /* Phase 48-02: Reconstruct from SoA per-type field arrays.
                             * Each used field has its own array: <lower>_<field>[_sp_i] */
                            const char *im2 = emit_mangle_name(impl2->type_name, ctx->arena);
                            emit_indent(sb, ctx->indent + 2);
                            iron_strbuf_appendf(sb, "%s _tmp_%s = {0};\n", im2, lower_name);
                            Iron_ObjectDecl *od = impl2->decl;
                            for (int fi = 0; fi < od->field_count; fi++) {
                                Iron_Field *f = (Iron_Field *)od->fields[fi];
                                bool any_used = iron_layout_is_field_used(&ctx->layout,
                                    impl2->type_name, f->name);
                                if (!any_used) continue;
                                /* Phase 50: Widening cast for SoA field read */
                                const char *narrowed_sw = iron_vr_get_narrowed_type(
                                    &ctx->value_range, impl2->type_name, f->name);
                                emit_indent(sb, ctx->indent + 2);
                                if (narrowed_sw) {
                                    const char *orig_type = "int64_t";
                                    if (f->type_ann) {
                                        Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)f->type_ann;
                                        if (!ta->is_func && !ta->is_nullable && !ta->is_array)
                                            orig_type = emit_annotation_to_c(ta->name, ctx);
                                    }
                                    iron_strbuf_appendf(sb, "_tmp_%s.%s = (%s)",
                                        lower_name,
                                        emit_c_user_identifier(f->name, ctx->arena), orig_type);
                                } else {
                                    iron_strbuf_appendf(sb, "_tmp_%s.%s = ",
                                        lower_name,
                                        emit_c_user_identifier(f->name, ctx->arena));
                                }
                                emit_val(sb, matched->iterable_vid);
                                iron_strbuf_appendf(sb, ".%s_%s[_sp_i];\n",
                                    lower_name, emit_c_user_identifier(f->name, ctx->arena));
                            }
                            emit_indent(sb, ctx->indent + 2);
                            iron_strbuf_appendf(sb, "%s ", sp_iface);
                            emit_val(sb, matched->get_index_vid);
                            iron_strbuf_appendf(sb, " = %s_from_%s(_tmp_%s);\n",
                                sp_iface, emit_c_user_identifier(
                                    impl2->type_name, ctx->arena), lower_name);
                        } else if (type_is_reduced && impl2->decl) {
                            /* Phase 48: Reconstruct from reduced storage */
                            const char *im2 = emit_mangle_name(impl2->type_name, ctx->arena);
                            emit_indent(sb, ctx->indent + 2);
                            iron_strbuf_appendf(sb, "%s _tmp_%s = {0};\n", im2, lower_name);
                            Iron_ObjectDecl *od = impl2->decl;
                            for (int fi = 0; fi < od->field_count; fi++) {
                                Iron_Field *f = (Iron_Field *)od->fields[fi];
                                bool any_used = iron_layout_is_field_used(&ctx->layout,
                                    impl2->type_name, f->name);
                                if (!any_used) continue;
                                /* Phase 50: Widening cast for AoS reduced field read */
                                const char *narrowed_aw = iron_vr_get_narrowed_type(
                                    &ctx->value_range, impl2->type_name, f->name);
                                emit_indent(sb, ctx->indent + 2);
                                if (narrowed_aw) {
                                    const char *orig_type = "int64_t";
                                    if (f->type_ann) {
                                        Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)f->type_ann;
                                        if (!ta->is_func && !ta->is_nullable && !ta->is_array)
                                            orig_type = emit_annotation_to_c(ta->name, ctx);
                                    }
                                    iron_strbuf_appendf(sb, "_tmp_%s.%s = (%s)",
                                        lower_name,
                                        emit_c_user_identifier(f->name, ctx->arena), orig_type);
                                } else {
                                    iron_strbuf_appendf(sb, "_tmp_%s.%s = ",
                                        lower_name,
                                        emit_c_user_identifier(f->name, ctx->arena));
                                }
                                emit_val(sb, matched->iterable_vid);
                                iron_strbuf_appendf(sb, ".%s_items[_sp_i].%s;\n",
                                    lower_name, emit_c_user_identifier(f->name, ctx->arena));
                            }
                            emit_indent(sb, ctx->indent + 2);
                            iron_strbuf_appendf(sb, "%s ", sp_iface);
                            emit_val(sb, matched->get_index_vid);
                            iron_strbuf_appendf(sb, " = %s_from_%s(_tmp_%s);\n",
                                sp_iface, emit_c_user_identifier(
                                    impl2->type_name, ctx->arena), lower_name);
                        } else {
                            /* Emit element wrapping assignment (original behavior) */
                            emit_indent(sb, ctx->indent + 2);
                            iron_strbuf_appendf(sb, "%s ", sp_iface);
                            emit_val(sb, matched->get_index_vid);
                            iron_strbuf_appendf(sb, " = ");
                            emit_split_elem_read_open(sb, ctx, sp_iface, impl2);
                            emit_val(sb, matched->iterable_vid);
                            iron_strbuf_appendf(sb, ".%s_items[_sp_i]", lower_name);
                            emit_split_elem_read_close(sb, ctx, sp_iface, impl2);
                            iron_strbuf_appendf(sb, ";\n");
                        }

                        /* Emit body instructions (user code).
                         * The loop variable's slot is never written in this
                         * specialised loop (the STORE before body_start_ii is
                         * skipped); the per-branch item IS the element. Record
                         * slot -> item so loads of the slot (and pointer-
                         * receiver calls rooted at it) render the item. */
                        ctx->split_loop_var_alloca = IRON_LIR_VALUE_INVALID;
                        ctx->split_loop_item_vid   = matched->get_index_vid;
                        for (int pi = 0; pi < matched->body_start_ii && pi < body_blk->instr_count; pi++) {
                            IronLIR_Instr *pin = body_blk->instrs[pi];
                            if (pin && pin->kind == IRON_LIR_STORE &&
                                pin->store.value == matched->get_index_vid) {
                                ctx->split_loop_var_alloca = pin->store.ptr;
                                break;
                            }
                        }
                        ctx->in_split_loop = true;
                        int saved_indent = ctx->indent;
                        ctx->indent = saved_indent + 2;
                        for (int ii = matched->body_start_ii; ii < body_blk->instr_count; ii++) {
                            IronLIR_Instr *in2 = body_blk->instrs[ii];
                            if (in2->kind == IRON_LIR_JUMP) break;  /* Skip jump to inc */
                            emit_instr(sb, in2, fn, ctx);
                        }
                        ctx->indent = saved_indent;
                        ctx->in_split_loop = false; /* restore after body */
                        ctx->split_loop_var_alloca = IRON_LIR_VALUE_INVALID;
                        ctx->split_loop_item_vid   = IRON_LIR_VALUE_INVALID;
                        emit_indent(sb, ctx->indent + 1);
                        iron_strbuf_appendf(sb, "}\n");
                        emit_indent(sb, ctx->indent);
                        iron_strbuf_appendf(sb, "}\n");
                    }
                    /* Jump to exit block */
                    iron_strbuf_appendf(sb, "    goto %s;\n",
                        emit_make_block_label(fn->blocks[matched->exit_bi]->id,
                                          fn->blocks[matched->exit_bi]->label,
                                          ctx->arena));
                }
            }
            /* For non-pre blocks in split loops (header, body, inc), emit as
             * unreachable since the per-type loops handle everything */
            else {
                iron_strbuf_appendf(sb, "    __builtin_unreachable();\n");
            }
            continue;
        }

        bool is_reachable = !blk_reachable || blk_reachable[bi];
        if (!is_reachable || block->instr_count == 0) {
            /* Dead / unreachable block — suppress all instructions and use
             * __builtin_unreachable() so C compilers don't warn about
             * missing returns and optimizers can prune the dead path. */
            iron_strbuf_appendf(sb, "    __builtin_unreachable();\n");
        } else {
            for (int ii = 0; ii < block->instr_count; ii++) {
                emit_instr(sb, block->instrs[ii], fn, ctx);
            }
        }
    }
    arrfree(split_loops);
    hmfree(split_replaced_blocks);
    for (ptrdiff_t i = 0; i < arrlen(structured_loops); i++)
        free(structured_loops[i].members);
    arrfree(structured_loops);
    free(structured_emitted);

    if (blk_reachable) free(blk_reachable);

    ctx->indent = 0;
    iron_strbuf_appendf(sb, "}\n");
    emit_set_lent_parameters(NULL);
    /* The value names of boxed slots (#210) are function-local macros. */
    for (ptrdiff_t bi = 0; bi < arrlen(ctx->boxed_vids); bi++)
        iron_strbuf_appendf(sb, "#undef %s\n", emit_vname(ctx->boxed_vids[bi]));
    arrsetlen(ctx->boxed_vids, 0);
    iron_strbuf_appendf(sb, "\n");

    /* Cleanup per-function inlining maps */
    ctx->inline_eligible = NULL;
    ctx->value_block = NULL;

    /* Cleanup per-function capture alias map */
    hmfree(ctx->capture_alias_map);
    ctx->capture_alias_map     = NULL;
    ctx->current_captures      = NULL;
    ctx->current_capture_count = 0;

    /* Note: opt_info maps are owned by opt_info and freed by iron_lir_optimize_info_free() */

    /* Cleanup per-function ADT boxed-alloca map (Phase 38) */
    hmfree(ctx->adt_boxed_allocas);
    ctx->adt_boxed_allocas = NULL;
}

void emit_interface_dispatchers(EmitCtx *ctx) {
    if (ctx->iface_reg) {
        /* The dispatch keys below are assembled in a reusable stack buffer. */
        sh_new_strdup(ctx->specialization_registry);
        for (int ri = 0; ri < shlen(ctx->iface_reg->map); ri++) {
            Iron_IfaceEntry *entry = &ctx->iface_reg->map[ri].value;
            /* (emitted even without implementors; see emit_structs.c) */

            const char *iface_mangled = emit_mangle_name(entry->iface_name, ctx->arena);

            /* Phase 49: Register interface dispatch functions in specialization
             * registry to prevent duplicate emission of the same (func, type) pair */
            {
                char spec_key[512];
                snprintf(spec_key, sizeof(spec_key), "__dispatch:%s", entry->iface_name);
                if (shgeti(ctx->specialization_registry, spec_key) >= 0) continue;
                shput(ctx->specialization_registry, spec_key, iface_mangled);
            }

            /* Build lowercased dispatch function name prefix:
             * Iron_Shape → Iron_shape (matches hir_to_lir method call mangling) */
            size_t iml = strlen(entry->iface_name);
            char *iface_lower = (char *)iron_arena_alloc(ctx->arena, 5 + iml + 1, 1);
            if (!iface_lower) iron_oom_abort("emit_c.c:iron_lir_emit_c iface_dispatch_lower");
            memcpy(iface_lower, "Iron_", 5);
            for (size_t ci = 0; ci < iml; ci++) {
                char ch = entry->iface_name[ci];
                iface_lower[5 + ci] = (ch >= 'A' && ch <= 'Z')
                    ? (char)(ch + ('a' - 'A')) : ch;
            }
            iface_lower[5 + iml] = '\0';

            /* Generate one dispatch function per interface method */
            for (int mi = 0; mi < entry->iface_decl->method_count; mi++) {
                Iron_Node *sig_node = entry->iface_decl->method_sigs[mi];
                if (!sig_node || sig_node->kind != IRON_NODE_FUNC_DECL) continue;
                Iron_FuncDecl *sig = (Iron_FuncDecl *)sig_node;
                /* Static functions and signatures built from Self are not
                 * callable through an interface value (E0354). */
                if (!iron_iface_sig_dispatchable(sig)) continue;

                const char *ret_type_c = "void";
                bool has_return = false;
                /* `-> Self`: each implementor returns itself; the dispatcher
                 * returns the interface, boxing the concrete result. */
                bool returns_self = sig->return_type &&
                    sig->return_type->kind == IRON_NODE_TYPE_ANNOTATION &&
                    (((Iron_TypeAnnotation *)sig->return_type)->is_self_type ||
                     (((Iron_TypeAnnotation *)sig->return_type)->name &&
                      strcmp(((Iron_TypeAnnotation *)sig->return_type)->name, "Self") == 0));
                if (returns_self) {
                    ret_type_c = iface_mangled;
                    has_return = true;
                } else if (sig->resolved_return_type) {
                    ret_type_c = emit_type_to_c(sig->resolved_return_type, ctx);
                    has_return = (sig->resolved_return_type->kind != IRON_TYPE_VOID);
                } else if (sig->return_type) {
                    /* Fall back to type annotation for interface method signatures
                     * where resolved_return_type may not be set */
                    if (sig->return_type->kind == IRON_NODE_TYPE_ANNOTATION) {
                        Iron_TypeAnnotation *rta = (Iron_TypeAnnotation *)sig->return_type;
                        ret_type_c = emit_annotation_to_c(rta->name, ctx);
                        has_return = (strcmp(ret_type_c, "void") != 0);
                    }
                }

                /* Build parameter list: self + extra params.
                 * Mutating interface methods (not readonly/pure) take the
                 * union by POINTER so the implementor mutates the caller's
                 * storage in place; readonly/pure keep the by-value form so
                 * rvalues and val bindings dispatch unchanged. Call sites
                 * pass `&slot` via self_by_addr (hir_to_lir.c). */
                bool sig_is_mut = !(sig->is_readonly || sig->is_pure);
                Iron_StrBuf param_buf = iron_strbuf_create(128);
                iron_strbuf_appendf(&param_buf, "%s %sself", iface_mangled,
                                    sig_is_mut ? "*" : "");
                for (int pi = 0; pi < sig->param_count; pi++) {
                    Iron_Param *p = (Iron_Param *)sig->params[pi];
                    const char *pt = "void*";
                    /* The resolved type spells `String?` and `[Int]`; the
                     * annotation's bare name gave Iron_String for a String?
                     * parameter, which the implementor takes as an
                     * Iron_Optional_Iron_String. */
                    if (p->resolved_type) {
                        pt = emit_type_to_c(p->resolved_type, ctx);
                    } else if (p->type_ann) {
                        Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)p->type_ann;
                        pt = emit_annotation_to_c(ta->name, ctx);
                    }
                    iron_strbuf_appendf(&param_buf, ", %s %s%s", pt,
                                        p->is_var ? "*" :
                                        iron_type_lent_part(p->resolved_type) ||
                                        iron_params_lend_source(sig->params, sig->param_count,
                                                                sig->resolved_return_type, pi) ? "const *" : "",
                                        emit_c_user_identifier(p->name, ctx->arena));
                }
                const char *params = iron_arena_strdup(ctx->arena,
                    iron_strbuf_get(&param_buf), param_buf.len);
                if (!params) iron_oom_abort("emit_c.c:iron_lir_emit_c iface_dispatch_params");
                iron_strbuf_free(&param_buf);

                /* Prototype — use lowercased name to match call site mangling */
                iron_strbuf_appendf(&ctx->prototypes,
                    "static inline %s %s_%s(%s);\n",
                    ret_type_c, iface_lower, sig->name, params);

                /* Implementation — use lowercased name */
                iron_strbuf_appendf(&ctx->lifted_funcs,
                    "static inline %s %s_%s(%s) {\n", ret_type_c, iface_lower, sig->name, params);
                if (shgeti(ctx->iface_elem_lent, iface_mangled) >= 0) {
                    if (sig_is_mut) iron_strbuf_appendf(&ctx->lifted_funcs,
                        "    %s resolved; if (self->tag == IRON_IFACE_ROW) { resolved = %s_project_row(self->data._iron_source); self = &resolved; }\n",
                        iface_mangled, iface_mangled);
                    else iron_strbuf_appendf(&ctx->lifted_funcs,
                        "    if (self.tag == IRON_IFACE_ROW) self = %s_project_row(self.data._iron_source);\n", iface_mangled);
                }
                iron_strbuf_appendf(&ctx->lifted_funcs, "    switch(self%stag & ~IRON_IFACE_REF) {\n",
                                    sig_is_mut ? "->" : ".");

                for (int ji = 0; ji < entry->impl_count; ji++) {
                    Iron_IfaceImpl *impl = &entry->impls[ji];
                    if (!impl->is_alive) continue;
                    const char *impl_c = emit_c_user_identifier(
                        impl->type_name, ctx->arena);
                    /* Build lowercased concrete method name: Iron_circle_area */
                    size_t tnl = strlen(impl->type_name);
                    char *impl_lower = (char *)iron_arena_alloc(ctx->arena, 5 + tnl + 1, 1);
                    if (!impl_lower) iron_oom_abort("emit_c.c:iron_lir_emit_c iface_dispatch_impl_lower");
                    memcpy(impl_lower, "Iron_", 5);
                    /* Up to the first `_`, as hir_to_lir.c names methods:
                     * an instance of a generic implementor keeps its type
                     * arguments (`Iron_tagged__String_hash`). */
                    bool impl_low = true;
                    for (size_t ci = 0; ci < tnl; ci++) {
                        char ch = impl->type_name[ci];
                        if (ch == '_') impl_low = false;
                        impl_lower[5 + ci] = (impl_low && ch >= 'A' && ch <= 'Z')
                            ? (char)(ch + ('a' - 'A')) : ch;
                    }
                    impl_lower[5 + tnl] = '\0';
                    /* The receiver ABI is the callee's to decide: Phase 82
                     * default-mutating methods take a pointer receiver, while
                     * readonly/pure take the value (MUTTIER-05). Read it off the
                     * concrete method's LIR signature — the same source this
                     * emitter uses for its prototype — rather than assuming a
                     * value receiver, which passed a struct where a pointer was
                     * expected and failed to compile for every mutating impl. */
                    bool recv_is_ptr = false;
                    const char *callee = NULL;
                    const char *callee_ir = NULL;
                    bool wants_self_gen = false;
                    {
                        char want[512];
                        snprintf(want, sizeof(want), "%s_%s", impl_lower, sig->name);
                        char ir_want[512];
                        snprintf(ir_want, sizeof(ir_want), "%s_%s",
                                 impl->type_name, sig->name);
                        for (int fi = 0; fi < ctx->module->func_count; fi++) {
                            IronLIR_Func *f = ctx->module->funcs[fi];
                            if (!f || !f->name) continue;
                            const char *cname = emit_mangle_func_name(f->name, ctx->arena);
                            /* The method of a generic instance keeps the case
                             * of its type arguments (Iron_gh__Gp__Int_show for
                             * GH[Gp[Int]]), and the method of a type whose
                             * name collides with a C keyword is encoded whole
                             * (`_Alignas.h`): call it by its own name. */
                            if (cname && (strcmp(f->name, ir_want) == 0 ||
                                          emit_ascii_caseeq(cname, want))) {
                                callee = cname;
                                callee_ir = f->name;
                                /* Same predicate emit_func_signature uses to
                                 * decide `T *_v1` for the receiver slot. */
                                recv_is_ptr = f->is_mut_receiver_method &&
                                              f->param_count > 0;
                                wants_self_gen = f->needs_self_gen;
                                break;
                            }
                        }
                    }
                    /* Forward the extra parameters. The dispatcher takes a
                     * list as the list itself; an implementor whose list
                     * parameter only reads or writes elements takes it as
                     * pointer and length instead (analyze_array_param_modes),
                     * so pass that implementor the list's items and count,
                     * as a direct call does (#1171). */
                    Iron_StrBuf fwd_buf = iron_strbuf_create(64);
                    for (int pi = 0; pi < sig->param_count; pi++) {
                        Iron_Param *p = (Iron_Param *)sig->params[pi];
                        const char *pname = emit_c_user_identifier(p->name, ctx->arena);
                        ArrayParamMode pmode = callee_ir
                            ? emit_get_array_param_mode(ctx, callee_ir, pi + 1)
                            : ARRAY_PARAM_LIST;
                        if (pmode == ARRAY_PARAM_CONST_PTR || pmode == ARRAY_PARAM_MUT_PTR)
                            iron_strbuf_appendf(&fwd_buf, ", %s.items, %s.count", pname, pname);
                        else
                            iron_strbuf_appendf(&fwd_buf, ", %s", pname);
                    }
                    const char *fwd_args = iron_arena_strdup(ctx->arena,
                        iron_strbuf_get(&fwd_buf), fwd_buf.len);
                    if (!fwd_args) iron_oom_abort("emit_c.c:iron_lir_emit_c iface_dispatch_fwd_args");
                    iron_strbuf_free(&fwd_buf);
                    if (!callee) {
                        size_t cl = strlen(impl_lower) + 1 + strlen(sig->name) + 1;
                        char *fallback = (char *)iron_arena_alloc(ctx->arena, cl, 1);
                        if (!fallback) iron_oom_abort("emit_c.c:iface dispatch impl name");
                        snprintf(fallback, cl, "%s_%s", impl_lower, sig->name);
                        callee = fallback;
                    }
                    /* The receiver's generation a caller handed over (#542)
                     * goes to an implementor that reads it; for any other
                     * it is cleared, so no later method reads it. */
                    const char *gen_reset = (sig_is_mut && !wants_self_gen) ? "iron_self_gen = 0; " : "";
                    const char *prefix = recv_is_ptr ? "" : "*";
                    iron_strbuf_appendf(&ctx->lifted_funcs, "        case %s_TAG_%s: %s%s",
                                        iface_mangled, impl_c, gen_reset, has_return ? "return " : "");
                    if (returns_self) iron_strbuf_appendf(&ctx->lifted_funcs, "%s_from_%s(", iface_mangled, impl_c);
                    iron_strbuf_appendf(&ctx->lifted_funcs, "%s(%s%s_ref_%s(%sself)%s)%s; break;\n",
                                        callee, prefix, iface_mangled, impl_c, sig_is_mut ? "" : "&",
                                        fwd_args, returns_self ? ")" : "");
                }

                {
                    const char *default_ret = "break;";
                    if (has_return && !returns_self) {
                        if (strcmp(ret_type_c, "Iron_String") == 0) {
                            default_ret = "return iron_string_from_literal(\"\", 0);";
                        } else if (strcmp(ret_type_c, "bool") == 0) {
                            default_ret = "return false;";
                        } else if (strcmp(ret_type_c, "double") == 0 ||
                                   strcmp(ret_type_c, "float") == 0) {
                            default_ret = "return 0.0;";
                        } else {
                            /* Unreachable, but it must type-check: a zeroed
                             * value of the return type (an enum, object or
                             * list returned through the interface is a
                             * struct, where `return 0` does not compile). */
                            size_t dl = strlen(ret_type_c) * 2 + 64;
                            char *z = (char *)iron_arena_alloc(ctx->arena, dl, 1);
                            if (!z) iron_oom_abort("emit_c.c:iface dispatch default return");
                            snprintf(z, dl, "{ %s zero; iron_mem_set(&zero, 0, sizeof zero); return zero; }",
                                     ret_type_c);
                            default_ret = z;
                        }
                    }
                    if (returns_self) {
                        iron_strbuf_appendf(&ctx->lifted_funcs,
                            "        default: { %s zero; iron_mem_set(&zero, 0, sizeof zero); return zero; }\n"
                            "    }\n"
                            "}\n\n",
                            iface_mangled);
                    } else {
                        iron_strbuf_appendf(&ctx->lifted_funcs,
                            "        default: %s\n"
                            "    }\n"
                            "}\n\n",
                            default_ret);
                    }
                }
            }
        }
    }
}

/* The package whose archive is being written; NULL for a program. */
static const char *g_emit_library_package = NULL;

void iron_lir_emit_set_library_package(const char *package) {
    g_emit_library_package = package;
}

/* The libraries a module uses through their stubs (#1612): a prototype of
 * each one's initialization, the calls that run them in the stubs' order,
 * and the call that ends them. A library initializes its globals once,
 * after the libraries it uses itself, and leaves with the runtime what
 * drops them; the runtime runs those last first. */
void emit_library_init_prototypes(EmitCtx *ctx) {
    const IronLIR_Module *module = ctx->module;
    for (int i = 0; i < module->library_init_count; i++)
        iron_strbuf_appendf(&ctx->prototypes, "void %s%s(void);\n",
                            IRON_LIBRARY_INIT_C_NAME, module->library_inits[i]);
}

void emit_library_init_calls(Iron_StrBuf *sb, const IronLIR_Module *module) {
    for (int i = 0; i < module->library_init_count; i++)
        iron_strbuf_appendf(sb, "    %s%s();\n", IRON_LIBRARY_INIT_C_NAME, module->library_inits[i]);
}

void emit_library_exit_call(Iron_StrBuf *sb, const IronLIR_Module *module) {
    if (module->library_init_count > 0)
        iron_strbuf_appendf(sb, "    iron_runtime_library_exits();\n");
}

static bool module_has_deinit(const IronLIR_Module *module) {
    for (int di = 0; di < module->func_count; di++)
        if (module->funcs[di] && module->funcs[di]->name &&
            strcmp(module->funcs[di]->name, "__iron_module_deinit") == 0)
            return true;
    return false;
}

/* The initialization of a library archive, which each program that uses
 * its stub calls before its own (and each library that uses it before its
 * own): the libraries it uses, then its globals, once. */
static void emit_library_init(EmitCtx *ctx) {
    const IronLIR_Module *module = ctx->module;
    char word[256];
    iron_origin_package_word(g_emit_library_package, word, sizeof(word));
    Iron_StrBuf *sb = &ctx->main_wrapper;
    iron_strbuf_appendf(sb, "IRON_LIBRARY_INIT_LINKAGE void %s%s(void);\n",
                        IRON_LIBRARY_INIT_C_NAME, word);
    iron_strbuf_appendf(sb, "IRON_LIBRARY_INIT_LINKAGE void %s%s(void) {\n"
                            "    static bool done = false;\n"
                            "    if (done) return;\n"
                            "    done = true;\n", IRON_LIBRARY_INIT_C_NAME, word);
    emit_library_init_calls(sb, module);
    if (module->global_count > 0)
        iron_strbuf_appendf(sb, "    __iron_module_init();\n");
    if (module_has_deinit(module))
        iron_strbuf_appendf(sb, "    iron_runtime_library_exit(__iron_module_deinit);\n");
    iron_strbuf_appendf(sb, "}\n");
}

void emit_program_main(EmitCtx *ctx) {
    const IronLIR_Module *module = ctx->module;
    /* Module-global lifecycle (2026-07 remediation):
     *   __iron_module_init   — runs every referenced top-level binding's
     *                          initializer in DECLARATION order, after
     *                          iron_runtime_init and BEFORE Iron_main,
     *                          so init side effects precede main's first
     *                          statement and run exactly once.
     *   __iron_module_deinit — synthesized only when some global owns a
     *                          droppable/rc resource; releases in REVERSE
     *                          declaration order after Iron_main returns
     *                          (module-scope DROP-02 mirror), before
     *                          runtime shutdown and before any atexit
     *                          handler (e.g. the debug rc leak dump).
     *                          Not reached on panic/abort paths — no
     *                          drop guarantees exist on panic. */
    bool has_module_deinit = false;
    for (int di = 0; di < module->func_count; di++) {
        if (module->funcs[di] && module->funcs[di]->name &&
            strcmp(module->funcs[di]->name, "__iron_module_deinit") == 0) {
            has_module_deinit = true;
            break;
        }
    }
    iron_strbuf_appendf(&ctx->main_wrapper,
                         "int main(int argc, char** argv) {\n");
    iron_strbuf_appendf(&ctx->main_wrapper,
                         "    iron_runtime_init(argc, argv);\n");
    emit_library_init_calls(&ctx->main_wrapper, module);
    if (module->global_count > 0) {
        iron_strbuf_appendf(&ctx->main_wrapper,
                             "    __iron_module_init();\n");
    }
    /* `func main(args: [String])` receives the command-line arguments
     * after the program name; main borrows the list, freed here. */
    bool main_takes_args = false;
    for (int di = 0; di < module->func_count; di++) {
        if (module->funcs[di] && module->funcs[di]->name &&
            strcmp(module->funcs[di]->name, "main") == 0) {
            main_takes_args = module->funcs[di]->param_count == 1;
            break;
        }
    }
    if (main_takes_args) {
        iron_strbuf_appendf(&ctx->main_wrapper,
                             "    Iron_List_Iron_String iron_main_args = iron_runtime_args();\n"
                             "    Iron_main(iron_main_args);\n"
                             "    Iron_List_Iron_String_free(&iron_main_args);\n");
    } else {
        iron_strbuf_appendf(&ctx->main_wrapper,
                             "    Iron_main();\n");
    }
    /* The globals are released only when no task is still running: one
     * that is, is stopped with the program and reads them until then
     * (#1929). */
    if (has_module_deinit) {
        iron_strbuf_appendf(&ctx->main_wrapper,
                             "    if (!iron_runtime_tasks_running()) __iron_module_deinit();\n");
    }
    emit_library_exit_call(&ctx->main_wrapper, module);
    iron_strbuf_appendf(&ctx->main_wrapper,
                         "    iron_runtime_shutdown();\n");
    iron_strbuf_appendf(&ctx->main_wrapper,
                         "    return 0;\n");
    iron_strbuf_appendf(&ctx->main_wrapper, "}\n");
}

/* Whether every element of an interface list literal is a concrete object,
 * so the literal's implementors are known. */
/* A list literal of an interface type: a split collection
 * (emit_prescan_split_collections). */
static bool iface_list_literal(const IronLIR_Instr *in) {
    return in->kind == IRON_LIR_ARRAY_LIT && in->array_lit.elem_type &&
           in->array_lit.elem_type->kind == IRON_TYPE_INTERFACE &&
           in->array_lit.elem_type->interface.decl;
}

static bool array_lit_elems_all_objects(IronLIR_Func *fn, IronLIR_Instr *lit) {
    for (int i = 0; i < lit->array_lit.element_count; i++) {
        Iron_Type *et = emit_get_value_type(fn, lit->array_lit.elements[i]);
        if (!et || et->kind != IRON_TYPE_OBJECT || !et->object.decl) return false;
    }
    return true;
}

/* ── Main entry point ─────────────────────────────────────────────────────── */

const char *iron_lir_emit_c(IronLIR_Module *module, Iron_Arena *arena,
                            Iron_DiagList *diags,
                            IronLIR_OptimizeInfo *opt_info,
                            Iron_IfaceRegistry *iface_reg,
                            bool warn_fusion_break,
                            bool report_compression) {
    if (!module) return NULL;
    if (diags && diags->error_count > 0) return NULL;
    emit_plan_func_renames(module);

    /* Initialize context */
    EmitCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.arena         = arena;
    ctx.diags         = diags;
    ctx.module        = module;
    ctx.next_type_tag = 1;
    ctx.opt_info      = opt_info;
    ctx.iface_reg     = iface_reg;
    emit_mark_viewed_ifaces(&ctx, module);
    ctx.warn_fusion_break = warn_fusion_break;
    ctx.report_compression = report_compression;

    ctx.includes        = iron_strbuf_create(512);
    ctx.forward_decls   = iron_strbuf_create(256);
    ctx.struct_bodies   = iron_strbuf_create(1024);
    ctx.enum_defs       = iron_strbuf_create(256);
    ctx.global_consts   = iron_strbuf_create(64);
    ctx.prototypes      = iron_strbuf_create(512);
    ctx.lifted_funcs    = iron_strbuf_create(1024);
    ctx.implementations = iron_strbuf_create(4096);
    ctx.main_wrapper    = iron_strbuf_create(256);

    ctx.emitted_optionals = NULL;
    ctx.literal_cache = NULL;
    ctx.literal_cache_count = 0;
    ctx.boxed_vids = NULL;
    ctx.cell_drop_fns = NULL;
    ctx.mono_registry     = NULL;
    ctx.indent            = 0;

    /* ── Phase 1: Includes ───────────────────────────────────────────────── */
    /* --debug: a panic raised by a check stops an attached debugger on the
     * Iron line (#388; IRON_DEBUG_TRAPS in iron_runtime.h). */
    if (g_emit_line_directives)
        iron_strbuf_appendf(&ctx.includes, "#define IRON_DEBUG_TRAPS 1\n");
    iron_strbuf_appendf(&ctx.includes,
                         "#include \"runtime/iron_runtime.h\"\n");

    /* Phase 28 ARENA (Plan 28-04): arena runtime API + Iron_Arena_RT type used
     * by IRON_LIR_ARENA_ALLOC/PUSH/POP and the Arena drop -> iron_arena_rt_destroy. */
    iron_strbuf_appendf(&ctx.includes,
                         "#include \"runtime/iron_arena_rt.h\"\n");
    /* Arena runtime IMPLEMENTATION is linked by cli/build.c: build_src_list
     * compiles runtime/iron_arena_rt.c into every user binary (Phase 37 arena
     * link consolidation), so every iron_arena_rt_* reference (ARENA_ALLOC/
     * PUSH/POP, the Arena FREE arm, and the ir_emit_arena_stub_glue bridges)
     * resolves at link time. The historical workaround #include of the .c
     * inside the generated TU was removed in the same change (duplicate
     * non-static definitions otherwise). */
    /* The generated unit is freestanding (#235): no libc or platform
     * headers. Memory, formatting, output and threads come from the
     * runtime library through the iron_* functions iron_runtime.h declares;
     * tests/oracles/freestanding.sh compiles the corpus with -nostdinc. */
    iron_strbuf_appendf(&ctx.includes, "#include <stdint.h>\n");
    iron_strbuf_appendf(&ctx.includes, "#include <stdbool.h>\n");
    iron_strbuf_appendf(&ctx.includes, "#include \"stdlib/iron_math.h\"\n");
    iron_strbuf_appendf(&ctx.includes, "#define IRON_IO_GENERATED_OBJECTS\n");
    iron_strbuf_appendf(&ctx.includes, "#include \"stdlib/iron_io.h\"\n");
    iron_strbuf_appendf(&ctx.includes, "#define IRON_TIMER_STRUCT_DEFINED\n");
    iron_strbuf_appendf(&ctx.includes, "#include \"stdlib/iron_time.h\"\n");
    iron_strbuf_appendf(&ctx.includes, "#include \"stdlib/iron_log.h\"\n");
    iron_strbuf_appendf(&ctx.includes, "#include \"stdlib/iron_hint.h\"\n");
    /* iron_net.h is not included: the functions net.iron declares
     * without a body get their prototypes from
     * emit_foreign_method_prototypes, after the structs of the objects
     * they take and return. */

    /* Phase 44: Portable prefetch macro for split collection hot loops */
    iron_strbuf_appendf(&ctx.includes,
        "#ifdef __GNUC__\n"
        "  #define IRON_PREFETCH(addr) __builtin_prefetch(addr, 0, 3)\n"
        "#else\n"
        "  #define IRON_PREFETCH(addr) ((void)0)\n"
        "#endif\n\n");

    /* ── Phase 48: Module-level prescan for split collections & layout analysis */
    emit_prescan_object_soa(&ctx);
    emit_prescan_split_collections(&ctx);

    /* ── Phase 53: Interprocedural return type collection ────────────────────
     * Pre-pass ("Phase 0"): For each function, collect the concrete types of
     * split collections returned via RETURN instructions.  This enables the
     * monomorphic detection scan below to recognise CALL results as single-type
     * collections at call sites.
     *
     * func_return_types: maps function name -> stb_ds array of concrete type
     * names found in the function's RETURN instructions. */
    struct { char *key; const char **value; } *func_return_types = NULL;
    /* Functions returning a literal whose concrete types are unknown. */
    struct { char *key; bool value; } *ret_unknown = NULL;

    if (ctx.split_collection_ids && hmlen(ctx.split_collection_ids) > 0 && ctx.iface_reg) {
        for (int fi = 0; fi < module->func_count; fi++) {
            IronLIR_Func *fn = module->funcs[fi];
            if (!fn || fn->is_extern || fn->block_count == 0) continue;

            /* Build local propagation map: vid -> origin ARRAY_LIT vid */
            struct { IronLIR_ValueId key; IronLIR_ValueId value; } *vid_origin = NULL;

            /* Find ARRAY_LIT instructions that are split collections */
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    IronLIR_Instr *in2 = blk->instrs[ii];
                    if (iface_list_literal(in2)) {
                        hmput(vid_origin, in2->id, in2->id);
                    }
                }
            }
            /* Propagate through STORE/LOAD chains */
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    IronLIR_Instr *in2 = blk->instrs[ii];
                    if (in2->kind == IRON_LIR_STORE) {
                        ptrdiff_t vi = hmgeti(vid_origin, in2->store.value);
                        if (vi >= 0) hmput(vid_origin, in2->store.ptr, vid_origin[vi].value);
                    } else if (in2->kind == IRON_LIR_LOAD) {
                        ptrdiff_t vi = hmgeti(vid_origin, in2->load.ptr);
                        if (vi >= 0) hmput(vid_origin, in2->id, vid_origin[vi].value);
                    }
                }
            }

            /* Check RETURN instructions for tracked split collections */
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    IronLIR_Instr *in2 = blk->instrs[ii];
                    if (in2->kind == IRON_LIR_RETURN && !in2->ret.is_void) {
                        ptrdiff_t vi = hmgeti(vid_origin, in2->ret.value);
                        if (vi < 0) continue;
                        IronLIR_ValueId origin_vid = vid_origin[vi].value;
                        /* Look up the ARRAY_LIT instruction to extract concrete types */
                        IronLIR_Instr *arr_lit = NULL;
                        if (origin_vid < (IronLIR_ValueId)arrlen(fn->value_table))
                            arr_lit = fn->value_table[origin_vid];
                        if (!arr_lit || arr_lit->kind != IRON_LIR_ARRAY_LIT) continue;

                        /* Collect concrete types from the ARRAY_LIT elements.
                         * An interface-typed element can be any implementor:
                         * the function's result has no known type set. */
                        if (!array_lit_elems_all_objects(fn, arr_lit)) {
                            shput(ret_unknown, fn->name, true);
                            continue;
                        }
                        const char **ret_types = NULL;
                        ptrdiff_t rt_idx = shgeti(func_return_types, fn->name);
                        if (rt_idx >= 0) ret_types = func_return_types[rt_idx].value;

                        for (int ei = 0; ei < arr_lit->array_lit.element_count; ei++) {
                            IronLIR_ValueId eid = arr_lit->array_lit.elements[ei];
                            Iron_Type *et = emit_get_value_type(fn, eid);
                            if (et && et->kind == IRON_TYPE_OBJECT && et->object.decl) {
                                const char *tname = et->object.decl->name;
                                bool found = false;
                                for (int ti = 0; ti < (int)arrlen(ret_types); ti++) {
                                    if (strcmp(ret_types[ti], tname) == 0) { found = true; break; }
                                }
                                if (!found) arrput(ret_types, tname);
                            }
                        }
                        shput(func_return_types, fn->name, ret_types);
                    }
                }
            }
            hmfree(vid_origin);
        }
        for (ptrdiff_t i = 0; i < shlen(ret_unknown); i++) {
            ptrdiff_t rt_idx = shgeti(func_return_types, ret_unknown[i].key);
            if (rt_idx >= 0) {
                arrfree(func_return_types[rt_idx].value);
                shdel(func_return_types, ret_unknown[i].key);
            }
        }
        shfree(ret_unknown);
    }

    /* ── Phase 49: Monomorphic collection detection ─────────────────────────
     * Whole-program scan: for each interface-typed ARRAY_LIT, determine the
     * set of concrete types pushed to it.  If exactly one concrete type is
     * found, mark the collection as monomorphic.  Collections passed as CALL
     * args escape (conservative for args).  Collections returned from a
     * function are NOT escaped when tracked.
     *
     * ValueIds are numbered per function: every map here keys a value with
     * its function (emit_mono_key). Keyed by ValueId alone, a literal of one
     * function marked the value with the same id in every other one: with
     * --no-optimize, an [I3] parameter (id 1) was emitted as a plain list
     * while it arrives as a split list (#1221). (So were CALL results
     * matched, with the id of a literal elsewhere: a CALL is never a
     * literal, and only the literals are tracked.) */
    if (ctx.split_collection_ids && hmlen(ctx.split_collection_ids) > 0 && ctx.iface_reg) {
        /* Tracking map: collection (function, ValueId) -> set of concrete
         * type names. */
        struct { uint64_t key; const char **value; } *coll_types = NULL;

        for (int fi = 0; fi < module->func_count; fi++) {
            IronLIR_Func *fn = module->funcs[fi];
            if (!fn || fn->is_extern || fn->block_count == 0) continue;

            /* Build local propagation map for this function:
             * maps ValueIds to the original ARRAY_LIT ValueId through STORE/LOAD */
            struct { IronLIR_ValueId key; IronLIR_ValueId value; } *vid_origin = NULL;

            /* Phase A: Find ARRAY_LIT instructions that are split collections */
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    IronLIR_Instr *in2 = blk->instrs[ii];
                    if (iface_list_literal(in2)) {
                        hmput(vid_origin, in2->id, in2->id);
                        uint64_t ck = emit_mono_key(fi, in2->id);

                        /* Record concrete types from ARRAY_LIT elements; a
                         * literal with an interface-typed element (any
                         * implementor) records none, so it never collapses. */
                        bool known_elems = array_lit_elems_all_objects(fn, in2);
                        for (int ei = 0; known_elems && ei < in2->array_lit.element_count; ei++) {
                            IronLIR_ValueId eid = in2->array_lit.elements[ei];
                            Iron_Type *et = emit_get_value_type(fn, eid);
                            if (et && et->kind == IRON_TYPE_OBJECT && et->object.decl) {
                                /* Initialize type set for this collection if needed */
                                ptrdiff_t ct_idx = hmgeti(coll_types, ck);
                                if (ct_idx < 0) {
                                    const char **types = NULL;
                                    hmput(coll_types, ck, types);
                                    ct_idx = hmgeti(coll_types, ck);
                                }
                                /* Add type if not already present */
                                const char *tname = et->object.decl->name;
                                bool found = false;
                                for (int ti = 0; ti < (int)arrlen(coll_types[ct_idx].value); ti++) {
                                    if (strcmp(coll_types[ct_idx].value[ti], tname) == 0) {
                                        found = true;
                                        break;
                                    }
                                }
                                if (!found) {
                                    arrput(coll_types[ct_idx].value, tname);
                                }
                            }
                        }
                    }
                }
            }

            /* Phase B: Propagate through STORE/LOAD chains */
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    IronLIR_Instr *in2 = blk->instrs[ii];
                    if (in2->kind == IRON_LIR_STORE) {
                        ptrdiff_t vi = hmgeti(vid_origin, in2->store.value);
                        if (vi >= 0) hmput(vid_origin, in2->store.ptr, vid_origin[vi].value);
                    } else if (in2->kind == IRON_LIR_LOAD) {
                        ptrdiff_t vi = hmgeti(vid_origin, in2->load.ptr);
                        if (vi >= 0) hmput(vid_origin, in2->id, vid_origin[vi].value);
                    }
                }
            }

            /* Phase C: Check for escaping collections (passed as args to calls).
             * If a collection escapes, remove it from consideration for
             * monomorphic detection (the collection itself still emits as a
             * SplitList; escaping only prevents monomorphic collapse). */
            struct { IronLIR_ValueId key; bool value; } *escaped = NULL;
            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    IronLIR_Instr *in2 = blk->instrs[ii];
                    if (in2->kind == IRON_LIR_CALL) {
                        for (int ai = 0; ai < in2->call.arg_count; ai++) {
                            ptrdiff_t vi = hmgeti(vid_origin, in2->call.args[ai]);
                            if (vi >= 0) {
                                hmput(escaped, vid_origin[vi].value, true);
                            }
                        }
                    }
                    /* Also check RETURN, SET_FIELD, MAKE_CLOSURE */
                    if (in2->kind == IRON_LIR_RETURN && !in2->ret.is_void) {
                        ptrdiff_t vi = hmgeti(vid_origin, in2->ret.value);
                        if (vi >= 0) hmput(escaped, vid_origin[vi].value, true);
                    }
                    if (in2->kind == IRON_LIR_SET_FIELD) {
                        ptrdiff_t vi = hmgeti(vid_origin, in2->field.value);
                        if (vi >= 0) hmput(escaped, vid_origin[vi].value, true);
                    }
                    if (in2->kind == IRON_LIR_MAKE_CLOSURE) {
                        for (int ci2 = 0; ci2 < in2->make_closure.capture_count; ci2++) {
                            ptrdiff_t vi = hmgeti(vid_origin, in2->make_closure.captures[ci2]);
                            if (vi >= 0) hmput(escaped, vid_origin[vi].value, true);
                        }
                    }
                }
            }

            /* Remove escaped collections from coll_types */
            if (escaped) {
                for (ptrdiff_t i = 0; i < hmlen(escaped); i++) {
                    uint64_t ek = emit_mono_key(fi, escaped[i].key);
                    ptrdiff_t ct_idx = hmgeti(coll_types, ek);
                    if (ct_idx >= 0) {
                        arrfree(coll_types[ct_idx].value);
                        hmdel(coll_types, ek);
                    }
                }
                hmfree(escaped);
            }

            hmfree(vid_origin);
        }

        /* Phase D: Mark monomorphic collections (exactly 1 concrete type, non-empty) */
        for (ptrdiff_t i = 0; i < hmlen(coll_types); i++) {
            if (arrlen(coll_types[i].value) == 1) {
                hmput(ctx.monomorphic_collections, coll_types[i].key,
                      coll_types[i].value[0]);
            }
            arrfree(coll_types[i].value);
        }
        hmfree(coll_types);
    }

    /* ── Phase E (Phase 53): Parameter type collection from call sites ──────
     * For each function parameter that receives split collections from all
     * callers, collect the union of concrete types.  If exactly one concrete
     * type and the specialization heuristic approves, mark the parameter's
     * collection as monomorphic inside the callee. */
    if (ctx.split_collection_ids && hmlen(ctx.split_collection_ids) > 0 && ctx.iface_reg) {
        /* param_types: "func_name:param_idx" -> stb_ds array of type names */
        struct { char *key; const char **value; } *param_types = NULL;
        /* call_site_counts: "func_name" -> number of CALL sites found */
        struct { char *key; int value; } *call_site_counts = NULL;

        /* Scan ALL call instructions across all functions */
        for (int fi = 0; fi < module->func_count; fi++) {
            IronLIR_Func *fn = module->funcs[fi];
            if (!fn || fn->is_extern || fn->block_count == 0) continue;

            for (int bi = 0; bi < fn->block_count; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                for (int ii = 0; ii < blk->instr_count; ii++) {
                    IronLIR_Instr *in2 = blk->instrs[ii];
                    if (in2->kind != IRON_LIR_CALL) continue;

                    /* Resolve callee name */
                    const char *callee_name = NULL;
                    if (in2->call.func_decl) {
                        callee_name = in2->call.func_decl->name;
                    } else if (in2->call.func_ptr != IRON_LIR_VALUE_INVALID &&
                               in2->call.func_ptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
                               fn->value_table[in2->call.func_ptr] &&
                               fn->value_table[in2->call.func_ptr]->kind == IRON_LIR_FUNC_REF) {
                        callee_name = fn->value_table[in2->call.func_ptr]->func_ref.func_name;
                    }
                    if (!callee_name) continue;

                    /* Count call sites per function */
                    {
                        ptrdiff_t cs = shgeti(call_site_counts, callee_name);
                        int cnt = (cs >= 0) ? call_site_counts[cs].value + 1 : 1;
                        shput(call_site_counts, callee_name, cnt);
                    }

                    /* Check each argument for monomorphic collection info */
                    for (int ai = 0; ai < in2->call.arg_count; ai++) {
                        IronLIR_ValueId arg_vid = in2->call.args[ai];
                        /* Check if this argument has known monomorphic type */
                        ptrdiff_t mc_idx = hmgeti(ctx.monomorphic_collections,
                                                  emit_mono_key(fi, arg_vid));
                        if (mc_idx >= 0) {
                            /* Argument is a monomorphic collection with a known type */
                            const char *concrete_type = ctx.monomorphic_collections[mc_idx].value;
                            char param_key[512];
                            snprintf(param_key, sizeof(param_key), "%s:%d", callee_name, ai);
                            ptrdiff_t pt_idx = shgeti(param_types, param_key);
                            const char **types = (pt_idx >= 0) ? param_types[pt_idx].value : NULL;
                            bool found = false;
                            for (int ti = 0; ti < (int)arrlen(types); ti++) {
                                if (strcmp(types[ti], concrete_type) == 0) { found = true; break; }
                            }
                            if (!found) arrput(types, concrete_type);
                            shput(param_types, param_key, types);
                        }
                        /* Also check func_return_types for CALL results used as args */
                        if (mc_idx < 0) {
                            /* Check if the arg is a CALL result with known return types */
                            IronLIR_Instr *arg_instr = NULL;
                            if (arg_vid < (IronLIR_ValueId)arrlen(fn->value_table))
                                arg_instr = fn->value_table[arg_vid];
                            if (arg_instr && arg_instr->kind == IRON_LIR_CALL) {
                                const char *inner_callee = NULL;
                                if (arg_instr->call.func_decl)
                                    inner_callee = arg_instr->call.func_decl->name;
                                if (inner_callee) {
                                    ptrdiff_t rt_idx = shgeti(func_return_types, inner_callee);
                                    if (rt_idx >= 0) {
                                        char param_key[512];
                                        snprintf(param_key, sizeof(param_key), "%s:%d", callee_name, ai);
                                        ptrdiff_t pt_idx = shgeti(param_types, param_key);
                                        const char **types = (pt_idx >= 0) ? param_types[pt_idx].value : NULL;
                                        const char **ret_types = func_return_types[rt_idx].value;
                                        for (int rti = 0; rti < (int)arrlen(ret_types); rti++) {
                                            bool found = false;
                                            for (int ti = 0; ti < (int)arrlen(types); ti++) {
                                                if (strcmp(types[ti], ret_types[rti]) == 0) { found = true; break; }
                                            }
                                            if (!found) arrput(types, ret_types[rti]);
                                        }
                                        shput(param_types, param_key, types);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        /* Apply specialization heuristic for single-type parameters */
        for (ptrdiff_t pi = 0; pi < shlen(param_types); pi++) {
            if (arrlen(param_types[pi].value) != 1) {
                arrfree(param_types[pi].value);
                continue;
            }
            /* Single concrete type for this parameter position */
            const char *concrete_type = param_types[pi].value[0];
            const char *param_key = param_types[pi].key;

            /* Parse "func_name:param_idx" */
            char func_name_buf[512];
            int param_idx = 0;
            {
                const char *colon = strrchr(param_key, ':');
                if (!colon) { arrfree(param_types[pi].value); continue; }
                size_t fnlen = (size_t)(colon - param_key);
                if (fnlen >= sizeof(func_name_buf)) fnlen = sizeof(func_name_buf) - 1;
                memcpy(func_name_buf, param_key, fnlen);
                func_name_buf[fnlen] = '\0';
                param_idx = atoi(colon + 1);
            }

            /* Find the callee function in the module */
            IronLIR_Func *callee_fn = emit_find_ir_func(&ctx, func_name_buf);
            if (!callee_fn || callee_fn->is_extern || callee_fn->block_count == 0) {
                arrfree(param_types[pi].value);
                continue;
            }

            /* Specialization heuristic: specialize ONLY when ALL conditions met:
             *   1. Function has <= 50 LIR instructions
             *   2. There are 1-2 call sites for this function
             *   3. Function body has at least 1 dispatch-related BRANCH/SWITCH */
            int total_instrs = 0;
            int dispatch_branches = 0;
            for (int bi = 0; bi < callee_fn->block_count; bi++) {
                total_instrs += callee_fn->blocks[bi]->instr_count;
                for (int ii = 0; ii < callee_fn->blocks[bi]->instr_count; ii++) {
                    IronLIR_Instr *in2 = callee_fn->blocks[bi]->instrs[ii];
                    if (in2->kind == IRON_LIR_SWITCH || in2->kind == IRON_LIR_BRANCH)
                        dispatch_branches++;
                }
            }

            ptrdiff_t cs_idx = shgeti(call_site_counts, func_name_buf);
            int num_call_sites = (cs_idx >= 0) ? call_site_counts[cs_idx].value : 0;

            bool eligible = (total_instrs <= 50) &&
                            (num_call_sites >= 1 && num_call_sites <= 2) &&
                            (dispatch_branches >= 1);

            if (!eligible) {
                /* Conservative: don't specialize large or multi-caller functions */
                if (ctx.warn_fusion_break) {
                    char diag_msg[512];
                    snprintf(diag_msg, sizeof(diag_msg),
                        "specialization heuristic rejected %s for %s "
                        "(instrs=%d, callers=%d, dispatch=%d)",
                        func_name_buf, concrete_type,
                        total_instrs, num_call_sites, dispatch_branches);
                    iron_diag_emit(ctx.diags, ctx.arena, IRON_DIAG_NOTE, 0,
                        (Iron_Span){NULL,0,0,0,0}, diag_msg, NULL);
                }
                arrfree(param_types[pi].value);
                continue;
            }

            /* Check specialization_registry to prevent duplicate bodies */
            if (ctx.specialization_registry) {
                char spec_key[512];
                snprintf(spec_key, sizeof(spec_key), "%s:%s", func_name_buf, concrete_type);
                if (shgeti(ctx.specialization_registry, spec_key) >= 0) {
                    arrfree(param_types[pi].value);
                    continue;  /* Already specialized for this type */
                }
            }

            /* Mark the callee's parameter collection as monomorphic.
             * The parameter ValueId in the callee is (param_idx + 1) per convention
             * (params get IDs 1..N, allocas get N+1..2N). */
            IronLIR_ValueId param_vid = (IronLIR_ValueId)(param_idx + 1);
            /* Also check the alloca for this parameter: param_idx alloca is at
             * id = param_count + param_idx + 1. */
            IronLIR_ValueId alloca_vid = (IronLIR_ValueId)(callee_fn->param_count + param_idx + 1);

            /* Propagate: mark both the param and its alloca chain */
            int callee_fi = 0;
            while (callee_fi < module->func_count && module->funcs[callee_fi] != callee_fn)
                callee_fi++;
            hmput(ctx.monomorphic_collections, emit_mono_key(callee_fi, param_vid), concrete_type);
            hmput(ctx.monomorphic_collections, emit_mono_key(callee_fi, alloca_vid), concrete_type);

            /* Also try to find LOAD from alloca in the callee's entry block */
            if (callee_fn->block_count > 0) {
                IronLIR_Block *entry_blk = callee_fn->blocks[0];
                for (int ii = 0; ii < entry_blk->instr_count; ii++) {
                    IronLIR_Instr *in2 = entry_blk->instrs[ii];
                    if (in2->kind == IRON_LIR_LOAD && in2->load.ptr == alloca_vid) {
                        hmput(ctx.monomorphic_collections, emit_mono_key(callee_fi, in2->id),
                              concrete_type);
                    }
                }
            }

            arrfree(param_types[pi].value);
        }

        /* Clean up */
        for (ptrdiff_t pi = 0; pi < shlen(param_types); pi++) {
            arrfree(param_types[pi].value);
        }
        shfree(param_types);
        shfree(call_site_counts);
    }

    /* Clean up func_return_types */
    for (ptrdiff_t i = 0; i < shlen(func_return_types); i++) {
        arrfree(func_return_types[i].value);
    }
    shfree(func_return_types);

    /* Phase 49: Specialization registry initialization */
    ctx.specialization_registry = NULL;

    /* ── Phase 2: Type declarations (forward decls, structs, enums) ───────── */
    emit_type_decls(&ctx);
    emit_settle_lent_holds(&ctx);

    /* Map / Set tables (#193): resolve the symbolic callee names and emit
     * each instantiation after the object structs it stores. */
    emit_resolve_hash_calls(&ctx);
    emit_resolve_resource_calls(&ctx);

    /* ── Phase 3: Function prototypes ────────────────────────────────────── */
    emit_defined_func_prototypes(&ctx, NULL);

    /* Auto-generate C prototypes for extern functions whose parameter types
     * are resolved. Shared with emit_web_module so the web target also
     * declares raylib and other C library bindings. */
    emit_extern_prototypes(&ctx);

    /* Phase 61 B: Auto-generate prototypes for foreign-method stubs in
     * stdlib .iron files whose C symbols are NOT already declared by an
     * included header or by a hand-maintained block above. Implementation
     * lives in emit_structs.c so emit_web.c can share it; see the header
     * for the skip-list and hir_to_lir contract. */
    emit_foreign_method_prototypes(&ctx);
    emit_library_init_prototypes(&ctx);

    if (ctx.prototypes.len > 0) {
        iron_strbuf_appendf(&ctx.prototypes, "\n");
    }

    emit_interface_dispatchers(&ctx);

    /* ── Phase 3.9 (2026-07 remediation): module-global statics ───────────
     * One zero-initialized file-scope static per referenced top-level
     * binding (declaration order). Real initializers run in the synthesized
     * __iron_module_init (called from the main() wrapper below); a bare
     * `var g: T` declaration simply keeps the zero state. Placed in the
     * global_consts section, which lands after struct bodies (types are
     * complete) and before prototypes/bodies. */
    for (int gi = 0; gi < module->global_count; gi++) {
        const IronLIR_Global *g = &module->globals[gi];
        if (!g->name) continue;
        emit_module_global_decl(&ctx.global_consts, &ctx, g);
    }
    if (module->global_count > 0) {
        iron_strbuf_appendf(&ctx.global_consts, "\n");
    }

    /* ── Phase 4: Function bodies ─────────────────────────────────────────── */
    bool has_main = false;
    for (int i = 0; i < module->func_count; i++) {
        IronLIR_Func *fn = module->funcs[i];
        if (fn->is_extern) continue;
        /* Accept "main" (from IR lowerer) or "Iron_main" (from unit tests / direct IR) */
        if (strcmp(fn->name, "main") == 0 ||
            strcmp(fn->name, "Iron_main") == 0) {
            has_main = true;
        }
        emit_func_body(&ctx, fn);
    }
    emit_unbuilt_closure_envs(&ctx, module);

    /* ── Test build: a main that lists and runs the `test` functions ──── */
    if (module->test_mode) {
        bool has_module_deinit = false;
        for (int di = 0; di < module->func_count; di++)
            if (module->funcs[di] && module->funcs[di]->name &&
                strcmp(module->funcs[di]->name, "__iron_module_deinit") == 0)
                has_module_deinit = true;
        Iron_StrBuf *mw = &ctx.main_wrapper;
        iron_strbuf_appendf(mw, "static const char *const iron_test_names[] = {\n");
        for (int t = 0; t < module->test_count; t++) {
            /* One name per line on --iron-list: a newline becomes a space. */
            iron_strbuf_appendf(mw, "    \"");
            for (const unsigned char *c = (const unsigned char *)module->test_names[t]; *c; c++) {
                if (*c == '\\' || *c == '"') iron_strbuf_appendf(mw, "\\%c", *c);
                else if (*c == '\n' || *c == '\r') iron_strbuf_appendf(mw, " ");
                else if (*c < 0x20) iron_strbuf_appendf(mw, "\\%03o", *c);
                else iron_strbuf_appendf(mw, "%c", *c);
            }
            iron_strbuf_appendf(mw, "\",\n");
        }
        iron_strbuf_appendf(mw, "    0\n};\n\n");
        iron_strbuf_appendf(mw,
            "/* --iron-list prints the test names, one per line; --iron-test <n>\n"
            " * runs test n; no argument runs them all in order. */\n"
            "int main(int argc, char** argv) {\n"
            "    iron_runtime_init(argc, argv);\n");
        emit_library_init_calls(mw, module);
        if (module->global_count > 0)
            iron_strbuf_appendf(mw, "    __iron_module_init();\n");
        iron_strbuf_appendf(mw,
            "    if (argc >= 2 && iron_cstr_cmp(argv[1], \"--iron-list\") == 0) {\n"
            "        for (int i = 0; iron_test_names[i]; i++)\n"
            "            Iron_println(iron_string_from_cstr(iron_test_names[i], iron_cstr_len(iron_test_names[i])));\n"
            "        iron_runtime_shutdown();\n"
            "        return 0;\n"
            "    }\n"
            "    int which = -1;\n"
            "    if (argc >= 3 && iron_cstr_cmp(argv[1], \"--iron-test\") == 0) {\n"
            "        which = 0;\n"
            "        for (const char *c = argv[2]; *c >= '0' && *c <= '9'; c++) which = which * 10 + (*c - '0');\n"
            "    }\n"
            "    for (int i = 0; iron_test_names[i]; i++) {\n"
            "        if (which >= 0 && i != which) continue;\n"
            "        switch (i) {\n");
        for (int t = 0; t < module->test_count; t++)
            /* iron_test_current: the test the borrow audit reports on. */
            iron_strbuf_appendf(mw, "        case %d: iron_test_current = %d; %s(); break;\n", t, t,
                                emit_mangle_func_name(module->test_funcs[t], ctx.arena));
        iron_strbuf_appendf(mw, "        default: break;\n        }\n    }\n");
        if (has_module_deinit)
            iron_strbuf_appendf(mw, "    if (!iron_runtime_tasks_running()) __iron_module_deinit();\n");
        emit_library_exit_call(mw, module);
        iron_strbuf_appendf(mw,
            "    iron_runtime_shutdown();\n"
            "    return 0;\n"
            "}\n");
    }

    /* ── Phase 5: main() wrapper ──────────────────────────────────────────── */
    if (has_main && !module->test_mode) {
        emit_program_main(&ctx);
    }
    if (g_emit_library_package && !has_main && !module->test_mode) {
        emit_library_init(&ctx);
    }

    /* ── Concatenate all sections ─────────────────────────────────────────── */
    Iron_StrBuf output = iron_strbuf_create(8192);

    iron_strbuf_appendf(&output, "/* Generated by Iron compiler (IR backend) */\n\n");
    iron_strbuf_append(&output, iron_strbuf_get(&ctx.includes),
                        ctx.includes.len);
    emit_split_order_defines(&ctx, &output);
    iron_strbuf_append(&output, iron_strbuf_get(&ctx.forward_decls),
                        ctx.forward_decls.len);
    iron_strbuf_append(&output, iron_strbuf_get(&ctx.enum_defs),
                        ctx.enum_defs.len);
    iron_strbuf_append(&output, iron_strbuf_get(&ctx.struct_bodies),
                        ctx.struct_bodies.len);
    iron_strbuf_append(&output, iron_strbuf_get(&ctx.global_consts),
                        ctx.global_consts.len);
    iron_strbuf_append(&output, iron_strbuf_get(&ctx.prototypes),
                        ctx.prototypes.len);
    if (ctx.lifted_funcs.len > 0) {
        iron_strbuf_append(&output, iron_strbuf_get(&ctx.lifted_funcs),
                            ctx.lifted_funcs.len);
    }
    iron_strbuf_append(&output, iron_strbuf_get(&ctx.implementations),
                        ctx.implementations.len);
    iron_strbuf_append(&output, iron_strbuf_get(&ctx.main_wrapper),
                        ctx.main_wrapper.len);

    /* Arena-dup the final string */
    const char *result = iron_arena_strdup(arena, iron_strbuf_get(&output),
                                            output.len);
    if (!result) iron_oom_abort("emit_c.c:iron_lir_emit_c result");

    /* Free all working buffers and maps via consolidated cleanup */
    emit_ctx_cleanup(&ctx);
    iron_strbuf_free(&output);

    return result;
}
