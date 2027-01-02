/* emit_structs.c -- Struct body, tagged union, and type declaration emission.
 *
 * Extracted from emit_c.c (Phase 52, Plan 02).
 *
 * Contains:
 *   - Topological sort for type declarations (IrTopoState)
 *   - Object struct body emission (emit_object_struct_body)
 *   - Interface tagged union generation (tag enums, data unions, constructors)
 *   - Split collection struct generation (per-type sub-arrays, push/free)
 *   - Enum and ADT enum layout emission
 *   - emit_type_decls() orchestrator (called from iron_lir_emit_c)
 */

#include "lir/emit_c.h"
#include "lir/emit_structs.h"
#include "lir/emit_native_rows.h"
#include "lir/emit_split.h"
#include "lir/shared_change.h"
#include "parser/ast.h"
#include "vendor/stb_ds.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* PROT-03 layout guard (Phase 66 Plan 05, AUDIT-01 row 27): emit_structs.c
 * casts entries from `Iron_ObjectDecl::fields` (a `void**`) to `Iron_Field *`
 * and from `Iron_Field::type_ann` (a `Iron_Node *`) to `Iron_TypeAnnotation *`.
 * The invariant is established by the parser: every fields[] entry is
 * allocated as an Iron_Field, and every f->type_ann (when non-NULL) is
 * allocated as an Iron_TypeAnnotation. The _Static_asserts below make the
 * layout assumption grep-visible — if a future change alters how fields[]
 * is populated (e.g., heterogeneous entries) or shrinks Iron_Field /
 * Iron_TypeAnnotation to a degenerate empty struct, the cast sites in this
 * file must be revisited. The asserts also pin Iron_TypeAnnotation as a
 * "real" Iron_Node derivative whose first member is Iron_NodeKind kind. */
_Static_assert(sizeof(Iron_Field) > 0, "Iron_Field layout sanity check");
_Static_assert(sizeof(Iron_TypeAnnotation) > 0, "Iron_TypeAnnotation layout sanity check");

/* ── Topological sort for IR type declarations ─────────────────────────────── */

#define IR_TOPO_WHITE 0
#define IR_TOPO_GRAY  1
#define IR_TOPO_BLACK 2

/* One entry of the order: an object or ADT enum, an interface's union, or
 * an interface's split list declared ahead of its union (split_only). */
typedef struct {
    IronLIR_TypeDecl *td;
    Iron_IfaceEntry  *iface;
    bool              split_only;
} IrTopoItem;

typedef struct {
    IrTopoItem         *sorted; /* stb_ds array */
    IronLIR_Module     *module;
    int                *colors;
    Iron_IfaceRegistry *iface_reg;
    int                *iface_colors; /* by index in iface_reg->map */
    int                *split_colors; /* by index in iface_reg->map */
    EmitCtx            *ctx;
    bool                has_cycle;
} IrTopoState;

/* Phase 33 OQ-02 / box-arena-codegen unblock: a small set of stdlib SURFACE
 * object decls (arena.iron's `object Arena` / `object ArenaSave`, box.iron's
 * `nocopy object Box[T]`) are Iron-side stand-ins for types the C RUNTIME
 * already defines in its own headers (src/util/arena.h `Iron_Arena`,
 * src/runtime/iron_arena_rt.h `Iron_ArenaSave`, and the emit_ensure_box-
 * synthesized Iron_Box storage). Emitting a forward typedef + a struct body
 * for these collides with the runtime-owned definitions the generated C
 * #includes — `typedef redefinition with different types ('struct Iron_Arena'
 * vs 'Iron_Arena')`, which fails clang for EVERY compilation (box.iron +
 * arena.iron are unconditionally prepended). Skip both the forward decl and
 * the struct body for these names so the runtime header owns the layout.
 * Keyed on the surface type NAME (pre-mangle); the matching C typedefs are
 * Iron_Arena / Iron_ArenaSave / Iron_Box. */
bool ir_is_runtime_provided_type(const char *name) {
    return iron_type_name_is_runtime_provided(name);
}

/* An ADT enum (payloads) is a struct that holds its payloads by value, so
 * it takes part in the struct ordering like an object (#259). */
static bool ir_type_decl_is_adt(IronLIR_TypeDecl *td) {
    return td && td->kind == IRON_LIR_TYPE_ENUM && td->type &&
           td->type->kind == IRON_TYPE_ENUM && td->type->enu.decl &&
           td->type->enu.decl->has_payloads;
}

/* Find the object or ADT enum type_decl index by type name */
static int find_ir_type_decl_idx(IronLIR_Module *module, const char *name) {
    for (int i = 0; i < module->type_decl_count; i++) {
        IronLIR_TypeDecl *td = module->type_decls[i];
        if ((td->kind == IRON_LIR_TYPE_OBJECT || ir_type_decl_is_adt(td)) &&
            td->name && strcmp(td->name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static void ir_topo_visit(IrTopoState *state, int idx);
static void ir_topo_visit_iface(IrTopoState *state, const char *name);

/* The split list of interface `name`, declared ahead of its union for a
 * type on the union's path (#1281). It holds its elements out of line: an
 * implementor stored whole is only pointed to, one stored in reduced or
 * per-field arrays (never one with drop or copy work, emit_split.c) needs
 * its fields' types first. */
static void ir_topo_visit_split(IrTopoState *state, const char *name) {
    if (!state->iface_reg || !state->split_colors || !name) return;
    ptrdiff_t k = shgeti(state->iface_reg->map, name);
    if (k < 0 || state->split_colors[k] != IR_TOPO_WHITE ||
        state->iface_colors[k] == IR_TOPO_BLACK) return;
    state->split_colors[k] = IR_TOPO_GRAY;
    Iron_IfaceEntry *entry = &state->iface_reg->map[k].value;
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl = &entry->impls[j];
        if (!impl->is_alive || !impl->type_name) continue;
        int dep = find_ir_type_decl_idx(state->module, impl->type_name);
        if (dep < 0 || state->colors[dep] != IR_TOPO_WHITE) continue;
        if (impl->decl && (od_needs_drop(state->ctx, impl->decl) ||
                           od_needs_copy_fixup(state->ctx, impl->decl))) continue;
        ir_topo_visit(state, dep);
    }
    state->split_colors[k] = IR_TOPO_BLACK;
    IrTopoItem item = { NULL, entry, true };
    arrput(state->sorted, item);
}

/* What a type needs of a type it only points to (a list, a table, a lock):
 * its name, which is declared ahead of every struct, and functions, which
 * are written once the struct is (unwritten_struct in emit_helpers.c). So
 * nothing comes first, except the split list of an interface: `[I]` is a
 * struct of its own, which the list of lists, the optional or the table that
 * names it takes by size. Not the interface's union: the type being visited
 * may be held by an implementor (#1281, #1668). */
static void ir_topo_visit_behind(IrTopoState *state, const Iron_Type *t, int depth) {
    if (!t || depth > 12) return;
    if (t->kind == IRON_TYPE_NULLABLE) {
        ir_topo_visit_behind(state, t->nullable.inner, depth + 1);
    } else if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            ir_topo_visit_behind(state, t->tuple.elem_types[i], depth + 1);
    } else if (t->kind == IRON_TYPE_ARRAY) {
        if (t->array.size < 0 && t->array.elem && t->array.elem->kind == IRON_TYPE_INTERFACE &&
            t->array.elem->interface.decl)
            ir_topo_visit_split(state, t->array.elem->interface.decl->name);
        else
            ir_topo_visit_behind(state, t->array.elem, depth + 1);
    } else if (t->kind == IRON_TYPE_OBJECT && t->object.elem) {
        ir_topo_visit_behind(state, t->object.elem, depth + 1);
        ir_topo_visit_behind(state, t->object.elem2, depth + 1);
    }
}

/* The types a value of resolved type t holds inline come first: the struct
 * of an object or of an ADT enum (a generic enum instance is registered
 * under its mangled name, which the annotation does not spell), the union of
 * an interface, each through an optional, a tuple or an array of fixed
 * size. */
static void ir_topo_visit_type(IrTopoState *state, int idx, const Iron_Type *t) {
    for (int guard = 0; t && guard < 12; guard++) {
        if (t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        else if (t->kind == IRON_TYPE_ARRAY && t->array.size >= 0) t = t->array.elem;
        else break;
    }
    if (!t) return;
    if (t->kind == IRON_TYPE_INTERFACE) {
        if (t->interface.decl) ir_topo_visit_iface(state, t->interface.decl->name);
        return;
    }
    if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            ir_topo_visit_type(state, idx, t->tuple.elem_types[i]);
        return;
    }
    if (t->kind == IRON_TYPE_ARRAY || (t->kind == IRON_TYPE_OBJECT && t->object.elem)) {
        ir_topo_visit_behind(state, t, 0);
        return;
    }
    const char *name = NULL;
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl) name = t->object.decl->name;
    else if (t->kind == IRON_TYPE_ENUM)
        name = t->enu.mangled_name ? t->enu.mangled_name
                                   : (t->enu.decl ? t->enu.decl->name : NULL);
    if (!name) return;
    int dep = find_ir_type_decl_idx(state->module, name);
    if (dep >= 0 && dep != idx) ir_topo_visit(state, dep);
}

static void ir_topo_visit(IrTopoState *state, int idx) {
    if (state->colors[idx] == IR_TOPO_BLACK) return;
    if (state->colors[idx] == IR_TOPO_GRAY) {
        state->has_cycle = true;
        return;
    }

    state->colors[idx] = IR_TOPO_GRAY;

    IronLIR_TypeDecl *td = state->module->type_decls[idx];
    if (ir_type_decl_is_adt(td)) {
        /* An ADT enum's payload structs hold their values inline. */
        Iron_EnumDecl *ed = td->type->enu.decl;
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            for (int k = 0; k < ev->payload_count; k++) {
                Iron_Node *ann = ev->payload_type_anns ? ev->payload_type_anns[k] : NULL;
                if (!ann || ann->kind != IRON_NODE_TYPE_ANNOTATION) continue;
                Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)ann;
                if (ta->is_rc || ta->is_weak_rc || ta->is_pointer) continue;
                bool boxed = td->type->enu.payload_is_boxed && td->type->enu.payload_is_boxed[j] &&
                             td->type->enu.payload_is_boxed[j][k];
                if (boxed) continue;
                /* (also a nameless payload: a tuple, `[E?]`, whose
                 * components are inline) */
                if (td->type->enu.variant_payload_types && td->type->enu.variant_payload_types[j])
                    ir_topo_visit_type(state, idx, td->type->enu.variant_payload_types[j][k]);
                if (!ta->name || ta->is_array) continue;
                int dep = find_ir_type_decl_idx(state->module, ta->name);
                if (dep >= 0 && dep != idx) ir_topo_visit(state, dep);
            }
        }
    }
    if (td->kind == IRON_LIR_TYPE_OBJECT && td->type &&
        td->type->kind == IRON_TYPE_OBJECT && td->type->object.decl) {
        Iron_ObjectDecl *od = td->type->object.decl;

        /* Visit parent first */
        if (od->extends_name) {
            int dep = find_ir_type_decl_idx(state->module, od->extends_name);
            if (dep >= 0) ir_topo_visit(state, dep);
        }

        /* Visit value-type field dependencies */
        for (int i = 0; i < od->field_count; i++) {
            /* PROT-03 row 27 (AUDIT-01 M-severity): loop-bound + non-NULL
             * assert before the Iron_Field cast from the void** fields array
             * in the topological-sort field walker. */
            assert(i >= 0 && i < od->field_count);
            assert(od->fields[i] != NULL);
            Iron_Field *f = (Iron_Field *)od->fields[i];
            if (!f->type_ann) continue;
            /* PROT-03 row 28 (AUDIT-01 M-severity): assert kind on
             * f->type_ann before the Iron_TypeAnnotation cast — TypeAnnotation
             * IS an Iron_Node-derived sub-struct (first field is kind). */
            IRON_NODE_ASSERT_KIND(f->type_ann, IRON_NODE_TYPE_ANNOTATION);
            Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)f->type_ann;
            /* rc / weak rc / pointer fields hold a pointer: no value
             * dependency (and their wrapper annotation has no name). A
             * `T?` field holds T inline (Iron_Optional_T), so it depends
             * on T like a plain field. */
            if (ta->is_rc || ta->is_weak_rc || ta->is_pointer) continue;
            /* (also for a nameless annotation: a tuple, `[E?]`) */
            ir_topo_visit_type(state, idx, f->resolved_type);
            /* (A list names its element only through a pointer: an enum whose
             * payload is the object that lists it came before the object,
             * #2312.) */
            if (!ta->name || ta->is_array) continue;
            int dep = find_ir_type_decl_idx(state->module, ta->name);
            if (dep >= 0 && dep != idx) ir_topo_visit(state, dep);
        }
    }

    state->colors[idx] = IR_TOPO_BLACK;
    IrTopoItem item = { td, NULL, false };
    arrput(state->sorted, item);
}

/* An interface's union holds each live implementor inline, and its
 * constructors and split list take them by value: the implementors come
 * first, with what they hold (#1239: an implementor of I1 holding an I2 was
 * emitted after I1's union). */
static void ir_topo_visit_iface(IrTopoState *state, const char *name) {
    if (!state->iface_reg || !state->iface_colors || !name) return;
    ptrdiff_t k = shgeti(state->iface_reg->map, name);
    if (k < 0) return;
    if (state->iface_colors[k] == IR_TOPO_BLACK) return;
    if (state->iface_colors[k] == IR_TOPO_GRAY) {
        state->has_cycle = true;
        return;
    }
    state->iface_colors[k] = IR_TOPO_GRAY;
    Iron_IfaceEntry *entry = &state->iface_reg->map[k].value;
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl = &entry->impls[j];
        if (!impl->is_alive || !impl->type_name) continue;
        int dep = find_ir_type_decl_idx(state->module, impl->type_name);
        if (dep >= 0) ir_topo_visit(state, dep);
    }
    state->iface_colors[k] = IR_TOPO_BLACK;
    IrTopoItem item = { NULL, entry, false };
    arrput(state->sorted, item);
}

/* ── Phase 56: Monomorphic list type decl emission ──────────────────────
 * Emit Iron_List_<mangled> struct typedef plus IRON_LIST_DECL and
 * IRON_LIST_IMPL macro expansions for every concrete object type that
 * appears as an array element type somewhere in the module.  Dedups via
 * a file-local stb_ds hash set keyed on the mangled type name.
 *
 * WHY this scan exists: Phase 49 mono collapse (emit_c.c:4797-4814)
 * removes single-type collections from split_collection_ids and lets them
 * fall through to the plain-typed-array codegen path (emit_c.c:3066-3096)
 * which references Iron_List_Iron_<Type> symbols.  Only primitive list
 * types are pre-declared in iron_runtime.h:640-645 (int64_t, int32_t,
 * double, bool, Iron_String, Iron_Closure); concrete object types were
 * never declared, and clang failed with
 *   "use of undeclared identifier 'Iron_List_Iron_Circle'".
 *
 * WHY we scan ARRAY_LIT elem_types directly instead of iterating
 * ctx->monomorphic_collections: the mono detection scan at
 * emit_c.c:5378 only runs against collections that were first added to
 * ctx->split_collection_ids (which requires interface-typed array
 * literals).  When Iron's type inference gives a literal a concrete
 * object type directly — e.g. `val circles = [Circle(1), Circle(2)]`
 * resolves to `[Circle]` (concrete) rather than `[Shape]` (interface) —
 * the ARRAY_LIT is NEVER added to split_collection_ids and therefore
 * NEVER added to monomorphic_collections either, yet the plain-typed-
 * array codegen path still emits `Iron_List_Iron_Circle_create()`.  The
 * robust fix is to scan the module's ARRAY_LIT instructions directly
 * and emit a decl for every concrete object element type we find,
 * regardless of whether mono detection saw it.
 *
 * Must be called at the END of emit_type_decls() so that the Iron_<Type>
 * struct body has already been emitted by emit_object_struct_body;
 * IRON_LIST_DECL and IRON_LIST_IMPL expand into function prototypes and
 * bodies that reference Iron_<Type> as a complete type. */
/* ── Phase 33 STDLIB-02 (Plan 33-04): element-destructor-aware list lifecycle ──
 *
 * Emit the IRON_LIST_DECL + the list IMPL for a mono-list whose mangled name is
 * `mangled` (e.g. "Iron_Tracked") and whose element C type is also `mangled`.
 *
 * `has_drop`  : the element type has a per-element destructor named
 *               "<mangled>_drop(<mangled> *)".  When true, _free iterates and
 *               calls it on every element BEFORE free(items) (Pattern 4).
 * `has_copy`  : the element type has a per-element copy hook named
 *               "<mangled>_copy(<mangled> *dest, const <mangled> *src)".  When
 *               true, _clone deep-copies each element instead of bulk memcpy.
 *
 * When neither flag is set this collapses to IRON_LIST_IMPL (the fast path:
 * free(items) / memcpy — Pitfall 5: no spurious per-element calls for
 * primitives / trivial structs).
 *
 * The DECL + struct typedef are the caller's responsibility (emitted just
 * before calling this); this routine appends only the IMPL bodies. */
static void emit_list_impl_lifecycle(EmitCtx *ctx, const char *mangled,
                                     bool has_drop, bool has_copy, bool copy_runs) {
    if (!has_drop && !has_copy) {
        iron_strbuf_appendf(&ctx->struct_bodies,
            "IRON_LIST_IMPL(%s, %s)\n\n", mangled, mangled);
        return;
    }

    /* Forward prototypes: the per-element <mangled>_drop / _copy helpers are
     * synthesized into ctx->lifted_funcs (which renders AFTER struct_bodies),
     * but the list _free/_clone bodies below live in struct_bodies and call
     * them — declare them first to avoid implicit-declaration / static-after-
     * nonstatic errors. */
    if (has_drop) {
        iron_strbuf_appendf(&ctx->struct_bodies,
            "static void %s_drop(%s *self);\n", mangled, mangled);
    }
    if (has_copy) {
        iron_strbuf_appendf(&ctx->struct_bodies,
            "static void %s_copied(%s *self);\n",
            mangled, mangled);
    }

    /* Core surface (create/push/get/set/pop/len) is always the macro body. */
    iron_strbuf_appendf(&ctx->struct_bodies,
        "IRON_LIST_IMPL_CORE(%s, %s)\n", mangled, mangled);

    /* Custom _clone: deep element copy when the element has a copy hook,
     * else the trivial memcpy body. */
    if (has_copy) {
        iron_strbuf_appendf(&ctx->struct_bodies,
            "/* Phase 33 STDLIB-02: element-copy _clone for %s */\n"
            "Iron_List_%s Iron_List_%s_clone(const Iron_List_%s *src) {\n"
            "    Iron_List_%s dst;\n"
            "    dst.count = src->count;\n"
            "    dst.storage_align = iron_list_copy_alignment(src->storage_align); dst.capacity = src->count;\n"
            "    if (src->count > 0) {\n"
            "        dst.items = (%s *)IRON_LIST_ALLOC(__typeof__(*dst.items), dst.storage_align, (size_t)src->count * sizeof(%s));\n"
            "        if (!dst.items) iron_oom_abort(\"Iron_List_%s_clone\");\n"
            "        const __typeof__(*dst.items) *_from = src->items;\n"
            "%s"
            "        for (int64_t _i = 0; _i < dst.count; _i++) {\n"
            "            dst.items[_i] = _from[_i];\n"
            "            %s_copied(&dst.items[_i]);\n"
            "        }\n"
            "%s"
            "    } else {\n"
            "        dst.items = NULL;\n"
            "    }\n"
            "    return dst;\n"
            "}\n",
            mangled,
            mangled, mangled, mangled,
            mangled,
            mangled, mangled,
            mangled,
            copy_runs ? IRON_EMIT_COPY_PIN : "",
            mangled,
            copy_runs ? IRON_EMIT_COPY_UNPIN : "");
    } else {
        /* nocopy / drop-only element: keep memcpy clone (the binding-copy is a
         * compile error upstream for nocopy types, but the _clone symbol must
         * still exist to satisfy the link). */
        iron_strbuf_appendf(&ctx->struct_bodies,
            "Iron_List_%s Iron_List_%s_clone(const Iron_List_%s *src) {\n"
            "    Iron_List_%s dst;\n"
            "    dst.count = src->count;\n"
            "    dst.storage_align = iron_list_copy_alignment(src->storage_align); dst.capacity = src->count;\n"
            "    if (src->count > 0) {\n"
            "        dst.items = (%s *)IRON_LIST_ALLOC(__typeof__(*dst.items), dst.storage_align, (size_t)src->count * sizeof(%s));\n"
            "        if (!dst.items) iron_oom_abort(\"Iron_List_%s_clone\");\n"
            "        iron_mem_copy(dst.items, src->items, (size_t)src->count * sizeof(%s));\n"
            "    } else {\n"
            "        dst.items = NULL;\n"
            "    }\n"
            "    return dst;\n"
            "}\n",
            mangled, mangled, mangled,
            mangled,
            mangled, mangled,
            mangled,
            mangled);
    }

    /* Custom _free: per-element destructor loop (Pattern 4) when has_drop,
     * else trivial free(items). */
    if (has_drop) {
        iron_strbuf_appendf(&ctx->struct_bodies,
            "/* Phase 33 STDLIB-02: per-element destructor _free for %s */\n"
            "void Iron_List_%s_free(Iron_List_%s *self) {\n"
            "    IRON_LIST_WALK_BEGIN(self);\n"
            "    if (_walk.items) {\n"
            "        for (int64_t _i = 0; _i < _walk.count; _i++) {\n"
            "            %s_drop(&_walk.items[_i]);\n"
            "        }\n"
            "    }\n"
            "    IRON_LIST_FREE(__typeof__(*_walk.items), _walk.storage_align, _walk.items);\n"
            "    IRON_LIST_WALK_END(self);\n"
            "}\n"
            "void Iron_List_%s_clear(Iron_List_%s *self) {\n"
            "    IRON_LIST_PIN_CHECK(self->items);\n"
            "    IRON_LIST_CANCEL_SPARE(self);\n"
            "    IRON_LIST_WALK_BEGIN(self);\n"
            "    for (int64_t _i = 0; _i < _walk.count; _i++) {\n"
            "        %s_drop(&_walk.items[_i]);\n"
            "    }\n"
            "    IRON_LIST_WALK_END(self);\n"
            "    self->items = _walk.items; self->capacity = _walk.capacity;\n"
            "    IRON_SLOT_LEFT(self->items, (size_t)_walk.count * sizeof(*self->items));\n"
            "}\n\n",
            mangled,
            mangled, mangled,
            mangled,
            mangled, mangled,
            mangled);
    } else {
        iron_strbuf_appendf(&ctx->struct_bodies,
            "void Iron_List_%s_free(Iron_List_%s *self) {\n"
            "    IRON_LIST_SLOTS_LEAVE(self->items, (size_t)self->count * sizeof(*self->items));\n"
            "    IRON_LIST_FREE(__typeof__(*self->items), self->storage_align, self->items);\n"
            "    self->items = NULL; self->count = 0; self->capacity = 0;\n"
            "}\n"
            "void Iron_List_%s_clear(Iron_List_%s *self) {\n"
            "    IRON_LIST_PIN_CHECK(self->items);\n"
            "    IRON_VIEW_RANGE_CHECK(self->items, (size_t)self->count * sizeof(*self->items));\n"
            "    IRON_LENT_BYTES_GONE(self->items, (size_t)self->count * sizeof(*self->items));\n"
            "    IRON_LIST_SLOTS_LEAVE(self->items, (size_t)self->count * sizeof(*self->items));\n"
            "    IRON_LIST_CANCEL_SPARE(self);\n"
            "    self->count = 0;\n"
            "}\n\n",
            mangled, mangled, mangled, mangled);
    }
}

/* Detect whether a synthesized "<mangled>_drop" / "<mangled>_copy" function
 * applies to the given element object type.  Covers BOTH the user-object path
 * (od_has_drop_lir / has_user_copy) AND the nocopy resource surfaces
 * (FileHandle), whose drop is emit-synthesized by emit_ensure_filehandle
 * rather than lowered through od_has_drop_lir. */
static void elem_lifecycle_flags(EmitCtx *ctx, Iron_Type *et,
                                 const char *bare_name,
                                 bool *out_has_drop, bool *out_has_copy) {
    bool has_drop = false, has_copy = false;
    if (bare_name && strcmp(bare_name, "FileHandle") == 0) {
        /* nocopy fd wrapper: drop closes the fd; no element copy. */
        has_drop = true;
    } else if (et && et->kind == IRON_TYPE_OBJECT && et->object.decl) {
        struct Iron_ObjectDecl *od = et->object.decl;
        if (od_needs_drop(ctx, od)) has_drop = true;
        /* Copying an element runs its copy glue: rc fields are retained,
         * nested objects fixed up, then the user copy block runs. */
        if (!od->is_nocopy && od_needs_copy_fixup(ctx, od)) has_copy = true;
    }
    *out_has_drop = has_drop;
    *out_has_copy = has_copy;
}

/* True when the Iron_List_<mangled> struct was already defined with the
 * forward declarations (every non-runtime object type gets one there). */
static bool list_struct_predeclared(EmitCtx *ctx, const char *mangled) {
    IronLIR_Module *module = ctx->module;
    for (int i = 0; module && i < module->type_decl_count; i++) {
        IronLIR_TypeDecl *td = module->type_decls[i];
        if (td->kind != IRON_LIR_TYPE_OBJECT || ir_is_runtime_provided_type(td->name))
            continue;
        if (strcmp(emit_object_type_name(td->name, ctx), mangled) == 0) return true;
    }
    return false;
}

/* layout: soa lists of a concrete object type (#679).
 *
 * Every list of an element type that is used with layout: soa somewhere in
 * the module, or that a library and its program share (the other build may
 * use it so, iron_lir_object_crosses_library), has one C type, Iron_List_<T>, so a list of either layout
 * can be passed, returned and stored wherever a [T] is expected. The
 * layout travels with the value in the header's `soa` flag:
 *
 *   soa == false   items points at capacity whole elements
 *   soa == true    items points at one block holding a column per member:
 *                  capacity values of the first member, then capacity
 *                  values of the next, and so on
 *
 * Columns are ordered by decreasing alignment (declaration order among
 * equals), so column m starts at byte capacity * K_m of the block, where
 * K_m is the total size of the members placed before it: a compile-time
 * constant of the C program, and every column is aligned without padding.
 * The header is a plain value like that of any other list: a copy of it
 * (a borrowed parameter, a captured list) reads the same storage.
 *
 * Gathering and scattering move member bits only. Ownership stays with the
 * list, exactly as for items[]: copy and drop glue run where the element
 * array runs them (clone, clear, free), never on a gather.
 *
 * _read, _write and _field_<m> do not check the index: the emitter wraps
 * it in iron_bounds_idx at the call site, so a panic names the Iron line.
 * _get, _set, _remove and _insert check it and name themselves with line
 * 0, like the runtime list bodies, so the panic shows the line the emitter
 * recorded for the call. */

typedef struct {
    const char *name;      /* C member name */
    bool        is_array;  /* a C array member: copied with memcpy */
    const Iron_Type *type; /* of the field; NULL for a tag */
} SoaMember;

/* The members of the element's C struct, in declaration order (see
 * emit_object_struct_body): the hidden parent or type tag, then the
 * fields. */
static SoaMember *soa_members(EmitCtx *ctx, Iron_ObjectDecl *od, const char *bare) {
    SoaMember *ms = NULL;
    if (od->extends_name) {
        SoaMember m = { "_base", false, NULL };
        arrput(ms, m);
    } else if (ir_has_subtype(ctx->module, bare)) {
        SoaMember m = { "iron_type_tag", false, NULL };
        arrput(ms, m);
    }
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        if (!f || !f->name) continue;
        Iron_Type *ft = f->resolved_type;
        SoaMember m = { emit_c_user_identifier(f->name, ctx->arena),
                        ft && ft->kind == IRON_TYPE_ARRAY &&
                                 ft->array.size >= 0 && !ft->array.is_bounded, ft };
        arrput(ms, m);
    }
    return ms;
}

/* The number of columns a list of `od` has when it is kept in columns. */
int emit_soa_column_count(EmitCtx *ctx, Iron_ObjectDecl *od) {
    SoaMember *ms = soa_members(ctx, od, od->name);
    int n = (int)arrlen(ms);
    arrfree(ms);
    return n;
}

const Iron_Type *emit_soa_column_type(EmitCtx *ctx, Iron_ObjectDecl *od, int at) {
    SoaMember *ms = soa_members(ctx, od, od->name);
    const Iron_Type *t = ms[at].type;
    arrfree(ms);
    return t;
}

/* Appends `text` with @ replaced by the list type and $ by the element. */
static void soa_template(Iron_StrBuf *sb, const char *text, const char *elem) {
    for (const char *p = text; *p; p++) {
        if (*p == '@') iron_strbuf_appendf(sb, "Iron_List_%s", elem);
        else if (*p == '$') iron_strbuf_appendf(sb, "%s", elem);
        else { char c[2] = {*p, 0}; iron_strbuf_appendf(sb, "%s", c); }
    }
}

/* The element at index i is read by the variable of a `for` loop and is
 * guarded for the round (iron_lent_guard_round_live, #2382, #2659): member
 * by member in a list kept in columns, where the guards follow the members
 * to the copy an assignment releases the element from (`_moved`). An
 * element that runs a `drop` block itself is guarded by every member as
 * well, each of which stands for the whole (iron_lent_guard_round_own). */
const char *emit_columns_round_guard_fn(EmitCtx *ctx, const Iron_Type *elem) {
    const char *m = emit_type_to_c((Iron_Type *)elem, ctx);
    size_t cap = strlen(m) + 32;
    char *fn = (char *)iron_arena_alloc(ctx->arena, cap, 1);
    if (!fn) iron_oom_abort("emit_structs.c:emit_columns_round_guard_fn");
    snprintf(fn, cap, "Iron_List_%s_round_guard", m);
    for (int i = 0; i < (int)arrlen(ctx->emitted_lent); i++)
        if (strcmp(ctx->emitted_lent[i], fn) == 0) return fn;
    arrput(ctx->emitted_lent, fn);
    const char *live = emit_round_live_fn(ctx, elem);
    SoaMember *ms = soa_members(ctx, elem->object.decl, elem->object.decl->name);
    bool own = od_has_drop_lir(ctx, elem->object.decl);
    Iron_StrBuf body = iron_strbuf_create(256);
    for (int f = 0; f < (int)arrlen(ms); f++) {
        const char *part = ms[f].type ? emit_round_live_fn(ctx, ms[f].type) : NULL;
        for (int k = part ? 0 : 1; k < (own ? 2 : 1); k++)
            iron_strbuf_appendf(&body,
                "  iron_lent_guard_round_%s(key, Iron_List_%s_field_%s(self, i), sizeof(((%s *)0)->%s), slot, slot_size%s%s);\n",
                k ? "own" : "live", m, ms[f].name, m, ms[f].name, k ? "" : ", ", k ? "" : part);
    }
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static void %s(Iron_List_%s self, int64_t i, const void *key, const void *slot, size_t slot_size) {\n"
        "  if (!self.soa) { iron_lent_guard_round_live(key, &self.items[i], sizeof(%s), slot, slot_size, %s); return; }\n"
        "%s}\n\n",
        fn, m, m, live, iron_strbuf_get(&body));
    iron_strbuf_free(&body);
    arrfree(ms);
    return fn;
}

static void emit_object_soa_impl(EmitCtx *ctx, const char *m, Iron_ObjectDecl *od,
                                 const char *bare, bool drop, bool copy, bool copy_runs) {
    Iron_StrBuf *sb = &ctx->struct_bodies;
    SoaMember *ms = soa_members(ctx, od, bare);
    const int n = (int)arrlen(ms);
#define SOA(text) soa_template(sb, text, m)
#define EACH for (int f = 0; f < n; f++)
    if (drop) iron_strbuf_appendf(sb, "static void %s_drop(%s *);\n", m, m);
    if (copy) iron_strbuf_appendf(sb, "static void %s_copied(%s *);\n", m, m);

    /* Sizes, alignments and column offsets per element of capacity. */
    iron_strbuf_appendf(sb, "enum {\n");
    EACH iron_strbuf_appendf(sb,
        "  Iron_List_%s_S%d = sizeof(((%s *)0)->%s),"
        " Iron_List_%s_A%d = _Alignof(__typeof__(((%s *)0)->%s)),\n",
        m, f, m, ms[f].name, m, f, m, ms[f].name);
    iron_strbuf_appendf(sb, "  Iron_List_%s_ROW = 0", m);
    EACH iron_strbuf_appendf(sb, " + Iron_List_%s_S%d", m, f);
    iron_strbuf_appendf(sb, "\n};\nenum {\n");
    EACH {
        iron_strbuf_appendf(sb, "  Iron_List_%s_K%d = 0", m, f);
        for (int g = 0; g < n; g++) {
            if (g == f) continue;
            iron_strbuf_appendf(sb, " + (Iron_List_%s_A%d %s Iron_List_%s_A%d ? Iron_List_%s_S%d : 0)",
                                m, g, g < f ? ">=" : ">", m, f, m, g);
        }
        iron_strbuf_appendf(sb, ",\n");
    }
    iron_strbuf_appendf(sb, "  Iron_List_%s_NCOL = %d\n};\n", m, n);

    /* Column m of a soa list. */
    EACH iron_strbuf_appendf(sb,
        "static inline __typeof__(((%s *)0)->%s) *Iron_List_%s_col%d(const Iron_List_%s *self) {\n"
        "  return (__typeof__(((%s *)0)->%s) *)((char *)self->items +"
        " (size_t)self->capacity * Iron_List_%s_K%d);\n}\n",
        m, ms[f].name, m, f, m, m, ms[f].name, m, f);

    /* Element access. */
    SOA("static inline $ @_read(@ self, int64_t i) {\n"
        "  if (!self.soa) return self.items[i];\n"
        "  $ out;\n  __builtin_memset(&out, 0, sizeof out);\n");
    EACH {
        if (ms[f].is_array)
            iron_strbuf_appendf(sb, "  __builtin_memcpy(&out.%s, &Iron_List_%s_col%d(&self)[i], sizeof out.%s);\n",
                                ms[f].name, m, f, ms[f].name);
        else
            iron_strbuf_appendf(sb, "  out.%s = Iron_List_%s_col%d(&self)[i];\n", ms[f].name, m, f);
    }
    SOA("  return out;\n}\n"
        "static inline void @_write(@ *self, int64_t i, $ v) {\n"
        "  if (!self->soa) { self->items[i] = v; return; }\n");
    EACH {
        if (ms[f].is_array)
            iron_strbuf_appendf(sb, "  __builtin_memcpy(&Iron_List_%s_col%d(self)[i], &v.%s, sizeof v.%s);\n",
                                m, f, ms[f].name, ms[f].name);
        else
            iron_strbuf_appendf(sb, "  Iron_List_%s_col%d(self)[i] = v.%s;\n", m, f, ms[f].name);
    }
    SOA("}\n");

    /* An element written over one that is there: the write, after a look for
     * a view of bytes that lie in the element itself (#3081), and before one
     * for a view of more elements than a bounded vector in it has now
     * (#3167). Every function that assigns a whole element asks both:
     * `_viewed` and `_shortened` of an element of a list in either layout,
     * `_viewed_at` and `_shortened_at` of a value at an address, which is an
     * element in rows or what a `var` parameter names. */
    Iron_StrBuf before = iron_strbuf_create(256), before_at = iron_strbuf_create(256);
    Iron_StrBuf after = iron_strbuf_create(256), after_at = iron_strbuf_create(256);
    EACH {
        if (!ms[f].type) continue;
        char base[256], lv[300], row[300];
        snprintf(base, sizeof(base), "_c%d", f);
        snprintf(lv, sizeof(lv), "_c%d[0]", f);
        snprintf(row, sizeof(row), "_r[0].%s", ms[f].name);
        Iron_StrBuf cols = iron_strbuf_create(128);
        if (emit_view_rows_check(&cols, 1, ctx, base, "n", ms[f].type, lv, 0, 0)) {
            iron_strbuf_appendf(&before,
                "  __typeof__(((%s *)0)->%s) *_c%d = &Iron_List_%s_col%d(self)[i];\n%s",
                m, ms[f].name, f, m, f, iron_strbuf_get(&cols));
            emit_view_rows_check(&before_at, 1, ctx, "_r", "n", ms[f].type, row, 0, 0);
        }
        iron_strbuf_free(&cols);
        if (!emit_may_run_under_view_pin(ctx)) continue;
        if (emit_view_left_check(NULL, 0, ctx, ms[f].type, "", 0)) {
            iron_strbuf_appendf(&after, "  __typeof__(((%s *)0)->%s) *_c%d = &Iron_List_%s_col%d(self)[i];\n",
                                m, ms[f].name, f, m, f);
            emit_view_left_check(&after, 1, ctx, ms[f].type, lv, 0);
            emit_view_left_check(&after_at, 1, ctx, ms[f].type, row, 0);
        }
    }
    SOA("static inline void @_viewed_at(const $ *_r, int64_t n) {\n  (void)_r; (void)n;\n");
    iron_strbuf_appendf(sb, "%s", iron_strbuf_get(&before_at));
    SOA("}\n"
        "static inline void @_viewed(const @ *self, int64_t i, int64_t n) {\n"
        "  if (!self->soa) { @_viewed_at(&self->items[i], n); return; }\n");
    iron_strbuf_appendf(sb, "%s", iron_strbuf_get(&before));
    SOA("}\n"
        "static inline void @_shortened_at(const $ *_r) {\n  (void)_r;\n");
    if (after_at.len > 0)
        iron_strbuf_appendf(sb, "  if (!atomic_load_explicit(&iron_view_pin_count, memory_order_relaxed)) return;\n%s",
                            iron_strbuf_get(&after_at));
    SOA("}\n"
        "static inline void @_shortened(const @ *self, int64_t i) {\n"
        "  if (!self->soa) { @_shortened_at(&self->items[i]); return; }\n");
    if (after.len > 0)
        iron_strbuf_appendf(sb, "  if (!atomic_load_explicit(&iron_view_pin_count, memory_order_relaxed)) return;\n%s",
                            iron_strbuf_get(&after));
    SOA("}\n"
        "static inline void @_store(@ *self, int64_t i, $ v) {\n"
        "  @_viewed(self, i, 1);\n  @_write(self, i, v);\n  @_shortened(self, i);\n}\n");
    iron_strbuf_free(&before);
    iron_strbuf_free(&before_at);
    iron_strbuf_free(&after);
    iron_strbuf_free(&after_at);

    /* The address of one member of an element: inside its column. */
    EACH iron_strbuf_appendf(sb,
        "static inline __typeof__(((%s *)0)->%s) *Iron_List_%s_field_%s(Iron_List_%s self, int64_t i) {\n"
        "  return self.soa ? &Iron_List_%s_col%d(&self)[i] : &self.items[i].%s;\n}\n",
        m, ms[f].name, m, ms[f].name, m, m, f, ms[f].name);

    /* The element at index i was copied to `*to` and will be released
     * there (the element an assignment replaces): the holds on places
     * inside it follow, member by member, since each member has its own
     * address in a list kept in columns (#2020). */
    SOA("static inline void @_moved(@ self, int64_t i, $ *to) {\n"
        "  if (!iron_match_held_any()) return;\n"
        "  if (!self.soa) { iron_match_moved_slow(&self.items[i], to, sizeof($)); return; }\n");
    EACH iron_strbuf_appendf(sb,
        "  IRON_MATCH_MOVED(Iron_List_%s_field_%s(self, i), &to->%s, sizeof to->%s);\n",
        m, ms[f].name, ms[f].name, ms[f].name);
    SOA("}\n");

    /* The element at index i is lent to an operation by value and its
     * bytes are guarded while the operation runs (iron_lent_guard_object,
     * #2390): member by member in a list kept in columns (#2580). */
    SOA("static inline void @_lent_guard(@ self, int64_t i, const void *key) {\n"
        "  if (!self.soa) { iron_lent_guard_object(key, &self.items[i], sizeof($)); return; }\n");
    EACH iron_strbuf_appendf(sb,
        "  iron_lent_guard_object(key, Iron_List_%s_field_%s(self, i), sizeof(((%s *)0)->%s));\n",
        m, ms[f].name, m, ms[f].name);
    SOA("}\n");

    /* A round of a loop over the list notes where the element at index i
     * is (iron_lent_track_row, #3106): member by member in columns. */
    SOA("static inline void @_lent_track(@ self, int64_t i, const void *key, IronLentParts parts) {\n"
        "  if (!self.soa) { iron_lent_track_span(key, (const void *)&self.items[i], sizeof($), 1, (const void *)self.items, parts); return; }\n");
    EACH iron_strbuf_appendf(sb,
        "  iron_lent_track_row(key, (const void *)Iron_List_%s_field_%s(self, i), sizeof(((%s *)0)->%s), offsetof(%s, %s), sizeof(%s), (const void *)self.items, parts);\n",
        m, ms[f].name, m, ms[f].name, m, ms[f].name, m);
    SOA("}\n");

    /* Does the element at index i lie inside bytes an operation reads a
     * copy of (iron_lent_copy_holds, #2391)? An element kept in columns is
     * its members, each in its own column: it lies inside such bytes when
     * every member that has bytes does (#2938; an object without fields
     * has none). `@_lent_holds` asks for the receiver of a
     * method, which is the element where it lies or a reference to a row. */
    SOA("static inline bool @_lent_holds_at(@ self, int64_t i) {\n"
        "  if (!self.soa) return iron_lent_copy_holds((const void *)&self.items[i], sizeof($));\n");
    /* (One that left its array by value is known by its bytes, which are
     * gathered for the question, #3104.) */
    if (od->is_nocopy)
        SOA("  if (IRON_LENT_GUARDS()) {\n"
            "    $ v = @_read(self, i);\n"
            "    if (iron_lent_gone_changes((const void *)&v, sizeof v)) return true;\n  }\n");
    EACH iron_strbuf_appendf(sb,
        "  if (sizeof(((%s *)0)->%s) && !iron_lent_copy_holds((const void *)Iron_List_%s_field_%s(self, i), sizeof(((%s *)0)->%s))) return false;\n",
        m, ms[f].name, m, ms[f].name, m, ms[f].name);
    SOA("  return sizeof($) != 0;\n}\n");
    SOA("static inline bool @_lent_holds(const $ *p) { IronRowRef r; "
        "return iron_row_find(p, &r) ? @_lent_holds_at(*(const @ *)r.list, r.index) "
        ": iron_lent_copy_holds((const void *)p, sizeof($)); }\n");
    /* Are bytes of an object declared `nocopy` that an operation reads a
     * copy of in the element at index i, which is about to be replaced
     * (iron_lent_copy_replaced, #2420)? In any of its members. */
    SOA("static inline bool @_lent_replaced_at(@ self, int64_t i) {\n"
        "  if (!self.soa) return iron_lent_copy_replaced((const void *)&self.items[i], sizeof($));\n");
    EACH iron_strbuf_appendf(sb,
        "  if (iron_lent_copy_replaced((const void *)Iron_List_%s_field_%s(self, i), sizeof(((%s *)0)->%s))) return true;\n",
        m, ms[f].name, m, ms[f].name);
    SOA("  return false;\n}\n");
    /* (The same through an address that may be a row lent to a `var`
     * parameter.) */
    SOA("static inline bool @_lent_replaced(const $ *p) { IronRowRef r; "
        "return iron_row_find(p, &r) ? @_lent_replaced_at(*(const @ *)r.list, r.index) "
        ": iron_lent_copy_replaced((const void *)p, sizeof($)); }\n");

    /* The element at index i is about to be released from a copy (the
     * element an assignment replaces): is it, or a part of it, guarded for
     * an operation or a round (#2320, #2382)? Asked before the guards
     * follow the members to the copy (@_moved). `how` names the question
     * the type of the element asks where it lies at one address
     * (IRON_LENT_PART_CHECK, _HELD_CHECK, _HELD_PARTS_CHECK,
     * _GUARD_CHECK); in columns it is asked of each member (#2938). */
    SOA("static inline bool @_lent_released_one(const void *p, size_t n, int how) {\n"
        "  return how == 0 ? iron_lent_guarded_part(p, n) : how == 1 ? iron_lent_guarded_held(p, n)\n"
        "       : how == 2 ? iron_lent_guarded_held_parts(p, n) : iron_lent_guarded_in(p, n);\n}\n"
        "static inline bool @_lent_released_at(@ self, int64_t i, int how) {\n"
        "  if (!self.soa) return @_lent_released_one((const void *)&self.items[i], sizeof($), how);\n");
    EACH iron_strbuf_appendf(sb,
        "  if (Iron_List_%s_lent_released_one((const void *)Iron_List_%s_field_%s(self, i), sizeof(((%s *)0)->%s), how)) return true;\n",
        m, m, ms[f].name, m, ms[f].name);
    SOA("  return false;\n}\n");

    /* Project a place lent as a whole row back into the physical columns. */
    SOA("static inline $ @_read_ref($ *p) { IronRowRef r; "
        "return iron_row_find(p, &r) ? @_read(*(const @ *)r.list, r.index) : *p; }\n"
        /* (The same as a place, for a parameter that is lent by value: of
         * a row the value is gathered into `room`, #3240.) */
        "static inline $ *@_seen_ref($ *p, $ *room) { IronRowRef r; "
        "if (!iron_row_find(p, &r)) return p; *room = @_read(*(const @ *)r.list, r.index); return room; }\n"
        "static inline void @_store_ref($ *p, $ value) { IronRowRef r; "
        "if (iron_row_find(p, &r)) { @_store((@ *)r.list, r.index, value); return; } "
        "@_viewed_at(p, 1); *p = value; @_shortened_at(p); }\n"
        /* C wrote the element it was given by its address, which may be the
         * copy of one in columns; anywhere else it is written already. */
        "static inline void @_put_ref($ *p) { IronRowRef r; "
        "if (iron_row_find(p, &r)) @_store((@ *)r.list, r.index, *p); }\n");
    /* The assignment of a whole element whose old value a pointer or a
     * running method may still use: what an assignment of any other place
     * asks where it is written (emit_instr, #2105, #2848), asked of each
     * member in columns (#3117). `what` has 1 for an interface value in the
     * element, 2 for an optional or a bounded vector that may be emptied. */
    SOA("static inline void @_replacing(const void *p, size_t n, int what) {\n"
        "  if (what & 1) { IRON_RECV_PIN_CHECK_IN(p, n); iron_payload_replaced(p, n); }\n}\n"
        "static inline void @_replaced(const void *p, size_t n, int what) {\n"
        "  if (what & 2) IRON_PLACE_WRITTEN(p, n);\n}\n"
        "static inline void @_replace(@ *self, int64_t i, $ value, int what) {\n"
        "  @_viewed(self, i, 1);\n"
        "  if (!self->soa) {\n"
        "    @_replacing(&self->items[i], sizeof($), what);\n"
        "    self->items[i] = value;\n"
        "    @_replaced(&self->items[i], sizeof($), what);\n"
        "    @_shortened_at(&self->items[i]);\n"
        "    return;\n  }\n");
    EACH iron_strbuf_appendf(sb,
        "  Iron_List_%s_replacing(&Iron_List_%s_col%d(self)[i], Iron_List_%s_S%d, what);\n", m, m, f, m, f);
    SOA("  @_write(self, i, value);\n");
    EACH iron_strbuf_appendf(sb,
        "  Iron_List_%s_replaced(&Iron_List_%s_col%d(self)[i], Iron_List_%s_S%d, what);\n", m, m, f, m, f);
    SOA("  @_shortened(self, i);\n}\n"
        "static inline void @_replace_ref($ *p, $ value, int what) { IronRowRef r; "
        "if (iron_row_find(p, &r)) { @_replace((@ *)r.list, r.index, value, what); return; } "
        "@_viewed_at(p, 1); @_replacing(p, sizeof($), what); *p = value; "
        "@_replaced(p, sizeof($), what); @_shortened_at(p); }\n");
    /* What a write through such a place writes into, for the question a
     * store asks about memory an operation reads (#2876): the row where
     * its first member lies, the place itself otherwise. */
    SOA("static inline const void *@_row_at(@ self, int64_t i) {\n"
        "  if (!self.soa) return (const void *)((uintptr_t)self.items + (uintptr_t)i * sizeof($));\n");
    if (n > 0)
        iron_strbuf_appendf(sb,
            "  return (const void *)((uintptr_t)Iron_List_%s_field_%s(self, 0) + (uintptr_t)i * sizeof(((%s *)0)->%s));\n}\n",
            m, ms[0].name, m, ms[0].name);
    else
        SOA("  return NULL;\n}\n");
    SOA("static inline const void *@_row_base(const $ *p) { IronRowRef r; "
        "return iron_row_find(p, &r) ? @_row_at(*(const @ *)r.list, r.index) : (const void *)p; }\n");
    /* The rows an operation reads through a copy of the owner of the
     * list: the first `count` of each column. */
    SOA("static inline void @_lent_block(@ self) {\n"
        "  if (!self.soa) { IRON_LENT_RANGE_PIN(self.items, (size_t)self.count * sizeof($)); return; }\n");
    EACH iron_strbuf_appendf(sb,
        "  IRON_LENT_RANGE_PIN(Iron_List_%s_field_%s(self, 0), (size_t)self.count * sizeof(((%s *)0)->%s));\n",
        m, ms[f].name, m, ms[f].name);
    SOA("}\n");
    /* The same for what reaches the row as a whole through its address
     * (#2924): the copy the caller gathered is only the name of the row,
     * and it goes stale with the first write to a column. `_fresh_ref`
     * gathers it again for a reader that is given the address; `_drop_ref`
     * releases what the columns own before the row is assigned, as an
     * assignment of the element does (the holds on its members follow the
     * old value, @_moved, and so do those taken on the address of the
     * copy: the release of a part that is guarded there stops the program
     * as it does for a list in rows; whether a call reads a copy of the
     * element is asked first, while the records name the columns, #2938);
     * `_lent_guard_ref` guards the
     * members where they lie. */
    SOA("static inline $ *@_fresh_ref($ *p) { IronRowRef r; "
        "if (iron_row_find(p, &r)) *p = @_read(*(const @ *)r.list, r.index); return p; }\n"
        "static inline void @_lent_guard_ref($ *p, const void *key) { IronRowRef r; "
        "if (iron_row_find(p, &r)) @_lent_guard(*(const @ *)r.list, r.index, key); "
        "else iron_lent_guard_object(key, (const void *)p, sizeof($)); }\n");
    /* The bytes an operation reads a copy of, recorded through such an
     * address (iron_lent_copy_guard, #2391): behind it, where a method
     * asks by its receiver, and in the columns, where every other way to
     * the element asks (#2938). */
    SOA("static inline void @_lent_copy_guard_ref($ *p, const void *key) { IronRowRef r;\n"
        "  iron_lent_copy_guard(key, (const void *)p, sizeof($));\n"
        "  if (!iron_row_find(p, &r)) return;\n");
    EACH iron_strbuf_appendf(sb,
        "  if (sizeof(((%s *)0)->%s)) iron_lent_copy_guard(key, (const void *)Iron_List_%s_field_%s(*(const Iron_List_%s *)r.list, r.index), sizeof(((%s *)0)->%s));\n",
        m, ms[f].name, m, ms[f].name, m, m, ms[f].name);
    SOA("}\n");
    if (drop)
        SOA("static inline void @_drop_ref($ *p) { IronRowRef r; "
            "if (!iron_row_find(p, &r)) { $_drop(p); return; } "
            "if (IRON_LENT_GUARDS() && "
            "@_lent_replaced_at(*(const @ *)r.list, r.index)) iron_lent_changed_panic(); "
            "$ old = @_read(*(const @ *)r.list, r.index); "
            "@_moved(*(const @ *)r.list, r.index, &old); "
            "if (iron_match_held_any()) iron_match_moved_slow(p, &old, sizeof($)); $_drop(&old); }\n");
    /* (the same without the release: the row leaves the columns for `to`,
     * #2805. An object that owns nothing can be replaced so too.) */
    SOA("static inline void @_replaced_ref($ *p, $ *to, const void *slot) { IronRowRef r; "
            "if (!iron_row_find(p, &r)) { IRON_REPLACED(p, to, slot); return; } "
            "if (IRON_LENT_GUARDS() && "
            "@_lent_replaced_at(*(const @ *)r.list, r.index)) iron_lent_changed_panic(); "
            "*to = @_read(*(const @ *)r.list, r.index); "
            "@_moved(*(const @ *)r.list, r.index, to); "
            "if (iron_match_held_any()) iron_replaced_slow(p, to, sizeof($), slot); }\n");
    EACH iron_strbuf_appendf(sb,
        "static inline __typeof__(((%s *)0)->%s) *Iron_List_%s_ref_%s(%s *p) { IronRowRef r; "
        "return iron_row_find(p, &r) ? Iron_List_%s_field_%s(*(const Iron_List_%s *)r.list, r.index) : &p->%s; }\n",
        m, ms[f].name, m, ms[f].name, m, m, ms[f].name, m, ms[f].name);

    /* Moves count elements from index src to index dst inside the list's
     * storage (the ranges may overlap): one memmove per column. What holds,
     * guards or notes an element, or a part of one, goes by an address in
     * the column of that member and follows it there, as it follows an
     * element in rows (IRON_MATCH_SHIFTED, #2917). It ends for the one that
     * leaves the list (`_left`, #3042), which `pop()` and `remove(i)` ask
     * about first (`_leaving`): under the pin of an element lent by value
     * every other element may go (IRON_LIST_HANDOUT_CHECK). */
    SOA("static void @_leaving(@ *self, int64_t i, const char *op) {\n  (void)i; (void)op;\n");
    EACH iron_strbuf_appendf(sb,
        "  IRON_LIST_HANDOUT_CHECK(self->items, &Iron_List_%s_col%d(self)[i], Iron_List_%s_S%d, op);\n"
        "  IRON_LENT_HANDOUT_CHECK(&Iron_List_%s_col%d(self)[i], Iron_List_%s_S%d, op);\n",
        m, f, m, f, m, f, m, f);
    SOA("}\n");
    /* The slots from `from` on are given up: an address `Ptr.of` made in one,
     * which is an address in a column here (#4372). */
    SOA("static inline void @_given_up(@ *self, int64_t from) {\n"
        "  size_t n = (size_t)(self->count - from); (void)n;\n"
        "  if (!self->soa) { IRON_LIST_SLOTS_LEAVE(self->items + from, n * sizeof($)); return; }\n");
    EACH iron_strbuf_appendf(sb,
        "  IRON_LIST_SLOTS_LEAVE(Iron_List_%s_col%d(self) + from, n * Iron_List_%s_S%d);\n", m, f, m, f);
    SOA("}\n");
    SOA("static inline void @_left(@ *self, int64_t i) {\n");
    EACH iron_strbuf_appendf(sb,
        "  IRON_VIEW_RANGE_CHECK(&Iron_List_%s_col%d(self)[i], Iron_List_%s_S%d);\n"
        "  IRON_LENT_TRACK_LEFT(&Iron_List_%s_col%d(self)[i], Iron_List_%s_S%d);\n",
        m, f, m, f, m, f, m, f);
    SOA("}\n");
    SOA("static void @_move(@ *self, int64_t dst, int64_t src, int64_t count) {\n"
        "  if (count <= 0) return;\n"
        "  if (!self->soa) {\n"
        "    iron_mem_move(&self->items[dst], &self->items[src], (size_t)count * sizeof($));\n"
        "    return;\n  }\n");
    EACH iron_strbuf_appendf(sb,
        "  IRON_MATCH_SHIFTED(&Iron_List_%s_col%d(self)[src], &Iron_List_%s_col%d(self)[dst],"
        " (size_t)count * Iron_List_%s_S%d);\n"
        "  iron_mem_move(&Iron_List_%s_col%d(self)[dst], &Iron_List_%s_col%d(self)[src],"
        " (size_t)count * Iron_List_%s_S%d);\n", m, f, m, f, m, f, m, f, m, f, m, f);
    SOA("}\n");

    /* Construction and capacity. Growing a soa list moves every column to
     * its place in a block of the new capacity, and what goes by an address
     * in it (IRON_LIST_COLUMN_GROWN). The old block is freed last, when the
     * pin of an element lent by value is on the new one: until then no other
     * thread can be given its address (iron_list_grow_slow). */
    SOA("@ @_create(void) {\n"
        "  @ out;\n  out.items = NULL; out.count = 0; out.capacity = 0; out.soa = false; out.storage_align = 0;\n"
        "  return out;\n}\n"
        "IRON_ARCHIVE_LOCAL @ @_create_soa(void) {\n  @ out = @_create();\n");
    if (emit_shares_lists(ctx)) SOA("  out.soa = iron_columns_kept(\"$\");\n  return out;\n}\n");
    else SOA("  out.soa = true;\n  return out;\n}\n");
    SOA(
        "static void @_reserve_impl(@ *self, int64_t cap) {\n"
        "  if (cap <= self->capacity) return;\n"
        "  if ((uint64_t)cap > SIZE_MAX / (sizeof($) ? sizeof($) : 1))\n"
        "    iron_oom_abort(\"Iron_List_$_push: capacity overflow\");\n"
        "  if (!self->soa) {\n"
        "    $ *items = ($ *)IRON_LIST_REALLOC($, self->storage_align, self->items, (size_t)self->capacity * sizeof($), (size_t)cap * sizeof($));\n"
        "    if (!items) iron_oom_abort(\"Iron_List_$_push\");\n"
        "    self->items = items;\n"
        "    self->capacity = cap;\n"
        "    return;\n  }\n"
        "  IRON_LIST_GROW_CHECK(self->items);\n"
        "  @ grown = *self;\n"
        "  grown.capacity = cap;\n"
        "  grown.items = ($ *)IRON_LIST_ALLOC($, self->storage_align, (size_t)cap * (@_ROW ? @_ROW : 1));\n"
        "  if (!grown.items) iron_oom_abort(\"Iron_List_$_push\");\n"
        "  if (self->count > 0) {\n");
    EACH iron_strbuf_appendf(sb,
        "    iron_mem_copy(Iron_List_%s_col%d(&grown), Iron_List_%s_col%d(self),"
        " (size_t)self->count * Iron_List_%s_S%d);\n"
        "    IRON_LIST_COLUMN_GROWN(Iron_List_%s_col%d(self), Iron_List_%s_col%d(&grown),"
        " (size_t)self->count * Iron_List_%s_S%d);\n", m, f, m, f, m, f, m, f, m, f, m, f);
    SOA("  }\n"
        "  IRON_LIST_COLUMNS_GROWN(self->items, grown.items);\n"
        "  IRON_LIST_FREE($, self->storage_align, self->items);\n"
        "  *self = grown;\n}\n"
        "@ @_create_with_capacity(int64_t cap) {\n"
        "  @ out = @_create();\n  if (cap > 0) @_reserve_impl(&out, cap);\n  return out;\n}\n");

    /* Mutation. Under the pin of an element lent by value (#2310,
     * iron_list_grow_pin) a list grows and has other elements inserted and
     * removed, and the holds follow the values, in columns member by member
     * (@_move, #2917). */
    SOA("void @_push(@ *self, $ v) {\n"
        "  if (self->count >= self->capacity) {\n"
        "    int64_t cap = self->capacity ? self->capacity * 2 : 8;\n"
        "    if (cap < self->capacity) iron_oom_abort(\"Iron_List_$_push: capacity overflow\");\n"
        "    @_reserve_impl(self, cap);\n"
        "  }\n"
        "  @_write(self, self->count++, v);\n}\n"
        "$ @_get(const @ *self, int64_t i) {\n"
        "  if ((uint64_t)i >= (uint64_t)self->count)\n"
        "    iron_panic_index_oob(\"Iron_List_$_get\", 0, i, self->count);\n"
        "  return @_read(*self, i);\n}\n"
        "void @_set(@ *self, int64_t i, $ v) {\n"
        "  if ((uint64_t)i >= (uint64_t)self->count)\n"
        "    iron_panic_index_oob(\"Iron_List_$_set\", 0, i, self->count);\n"
        "  @_store(self, i, v);\n}\n"
        "$ @_pop(@ *self) {\n"
        "  if (self->count <= 0) iron_panic_index_oob(\"Iron_List_$_pop\", 0, -1, self->count);\n"
        "  if (self->soa) @_leaving(self, self->count - 1, \"pop\");\n"
        "  else IRON_LIST_HANDOUT_CHECK(self->items, &self->items[self->count - 1], sizeof($), \"pop\");\n"
        "  if (!self->soa) IRON_LENT_HANDOUT_CHECK(&self->items[self->count - 1], sizeof($), \"pop\");\n"
        "  else IRON_LENT_VALUE_OUT(NULL, 0);\n"
        "  @_given_up(self, self->count - 1);\n"
        "  $ out = @_read(*self, --self->count);\n"
        "  if (!self->soa) IRON_SLOT_LEFT(&self->items[self->count], sizeof($));\n"
        "  return out;\n}\n"
        "$ @_remove(@ *self, int64_t i) {\n"
        "  if ((uint64_t)i >= (uint64_t)self->count)\n"
        "    iron_panic_index_oob(\"Iron_List_$_remove\", 0, i, self->count);\n"
        "  if (self->soa) @_leaving(self, i, \"remove\");\n"
        "  else IRON_LIST_HANDOUT_CHECK(self->items, &self->items[i], sizeof($), \"remove\");\n"
        "  if (!self->soa) IRON_LENT_HANDOUT_CHECK(&self->items[i], sizeof($), \"remove\");\n"
        "  else IRON_LENT_VALUE_OUT(NULL, 0);\n"
        "  @_given_up(self, self->count - 1);\n"
        "  $ out = @_read(*self, i);\n"
        "  if (!self->soa) IRON_MATCH_SHIFTED(&self->items[i + 1], &self->items[i], (size_t)(self->count - i - 1) * sizeof($));\n"
        "  @_move(self, i, i + 1, self->count - i - 1);\n"
        "  self->count--;\n"
        "  if (!self->soa) IRON_SLOT_LEFT(&self->items[self->count], sizeof($));\n"
        "  return out;\n}\n"
        "void @_insert(@ *self, int64_t i, $ v) {\n"
        "  if ((uint64_t)i > (uint64_t)self->count)\n"
        "    iron_panic_index_oob(\"Iron_List_$_insert\", 0, i, self->count + 1);\n"
        "  IRON_LIST_GROW_CHECK(self->items);\n"
        "  @_push(self, v);\n"
        "  if (!self->soa) IRON_MATCH_SHIFTED(&self->items[i], &self->items[i + 1], (size_t)(self->count - 1 - i) * sizeof($));\n"
        "  @_move(self, i + 1, i, self->count - 1 - i);\n"
        "  @_write(self, i, v);\n}\n"
        "void @_reverse(@ *self) {\n"
        /* (The columns stay where they are, and the row a call was given
         * reads another element: the pin is by `items` in both layouts.) */
        "  if (self->soa) IRON_LIST_ROW_CHECK(self->items, self->count, true);\n"
        "  if (!self->soa) IRON_LIST_REVERSING(self->items, self->count, sizeof($));\n");
    /* Each column is reversed where it is: what is held in one follows
     * its value there (#2020). */
    EACH iron_strbuf_appendf(sb,
        "  if (self->soa) IRON_LIST_REVERSING(Iron_List_%s_col%d(self), self->count, Iron_List_%s_S%d);\n",
        m, f, m, f);
    SOA("  for (int64_t i = 0, j = self->count - 1; i < j; i++, j--) {\n"
        "    $ t = @_read(*self, i);\n"
        "    @_store(self, i, @_read(*self, j));\n"
        "    @_store(self, j, t);\n"
        "  }\n}\n"
        "int64_t @_len(const @ *self) { return self->count; }\n");

    /* Ownership: clear and free drop each element once, clone copies each
     * one into a list of the same layout, take leaves an empty list of the
     * same layout behind. */
    /* (A list with an element lent to a call in progress cannot lose
     * elements, in either layout, #543.) */
    SOA("void @_clear(@ *self) {\n"
        "  IRON_LIST_PIN_CHECK(self->items);\n");
    EACH iron_strbuf_appendf(sb,
        "  if (self->soa) IRON_VIEW_RANGE_CHECK(Iron_List_%s_col%d(self), (size_t)self->count * Iron_List_%s_S%d);\n",
        m, f, m, f);
    /* The elements end out of the list's reach (#2009, IRON_LIST_WALK_BEGIN). */
    if (drop)
        SOA("  @_given_up(self, 0);\n"
            "  IRON_LIST_WALK_TAKE(self);\n"
            /* An element kept in rows ends where it lies: the guard of
             * one lent by value names those bytes (#2580). */
            "  if (!_walk.soa) { for (int64_t i = 0; i < _walk.count; i++) $_drop(&_walk.items[i]); }\n"
            "  else for (int64_t i = 0; i < _walk.count; i++) { $ v = @_read(_walk, i); $_drop(&v); }\n"
            "  IRON_LIST_WALK_END(self);\n"
            "  self->items = _walk.items; self->capacity = _walk.capacity;\n"
            /* (The rows are left owning nothing, IRON_SLOT_LEFT, #2772.
             * The count is the walk's: the list was left empty for it.) */
            "  if (!_walk.soa) IRON_SLOT_LEFT(self->items, (size_t)_walk.count * sizeof($));\n");
    if (!drop)
        SOA("  if (!self->soa) {\n"
            "    IRON_VIEW_RANGE_CHECK(self->items, (size_t)self->count * sizeof($));\n"
            "    IRON_LENT_BYTES_GONE(self->items, (size_t)self->count * sizeof($));\n  }\n"
            "  @_given_up(self, 0);\n");
    SOA("  self->count = 0;\n}\n"
        "void @_free(@ *self) {\n"
        "  @_clear(self);\n"
        "  IRON_LIST_FREE($, self->storage_align, self->items);\n"
        "  self->items = NULL; self->capacity = 0;\n}\n"
        "@ @_take(@ *self) {\n"
        "  @ out = *self;\n"
        "  self->items = NULL; self->count = 0; self->capacity = 0;\n"
        "  return out;\n}\n"
        "@ @_clone(const @ *self) {\n"
        "  @ out = @_create();\n"
        "  out.soa = self->soa; out.storage_align = self->storage_align;\n"
        "  if (self->count <= 0) return out;\n"
        "  @_reserve_impl(&out, self->count);\n"
        "  out.count = self->count;\n"
        "  if (!self->soa) {\n"
        "    iron_mem_copy(out.items, self->items, (size_t)self->count * sizeof($));\n"
        "  } else {\n");
    EACH iron_strbuf_appendf(sb,
        "    iron_mem_copy(Iron_List_%s_col%d(&out), Iron_List_%s_col%d(self),"
        " (size_t)self->count * Iron_List_%s_S%d);\n", m, f, m, f, m, f);
    SOA("  }\n");
    /* Each element is read where the list keeps it now, right before its
     * copy glue runs: a `copy` block may have replaced a later element,
     * and the bytes copied above would name what that element owned
     * (#2009). The buffer is pinned for the walk when the glue may run
     * code of the program. */
    if (copy) {
        SOA("  const void *_from = self->items;\n  (void)_from;\n");
        if (copy_runs) SOA("  iron_list_iter_pin(_from);\n");
        SOA("  for (int64_t i = 0; i < out.count; i++) {\n"
            "    $ v = @_read(*self, i);\n"
            "    $_copied(&v);\n"
            "    @_write(&out, i, v);\n  }\n");
        if (copy_runs) SOA("  iron_list_iter_unpin(_from);\n");
    }
    SOA("  return out;\n}\n");
#undef EACH
#undef SOA
    arrfree(ms);
}

int emit_list_columns(EmitCtx *ctx, const Iron_ObjectDecl *od, const char ***names, const Iron_Type ***types) {
    SoaMember *ms = soa_members(ctx, (Iron_ObjectDecl *)od, od->name);
    const int n = (int)arrlen(ms);
    for (int i = 0; i < n; i++) arrput(*names, ms[i].name);
    arrfree(ms);
    /* (The hidden first member, the parent or the tag, has no field.) */
    int fields = 0;
    for (int i = 0; i < od->field_count; i++)
        if (od->fields[i] && ((const Iron_Field *)od->fields[i])->name) fields++;
    for (int i = fields; i < n; i++) arrput(*types, NULL);
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && f->name) arrput(*types, f->resolved_type);
    }
    return n;
}

/* The Iron_List_<Obj> typedef, prototypes and implementation for a list
 * of a concrete object type, once per type. Called for every object
 * ARRAY_LIT in the module and by the Map/Set glue for keys() / values(). */
void emit_ensure_object_list(EmitCtx *ctx, const Iron_Type *et) {
    if (!et || et->kind != IRON_TYPE_OBJECT || !et->object.decl) return;
    /* Maps, sets and channels have their own C value type (#307). */
    if (emit_type_is_container_elem(et)) { (void)emit_ensure_container_list(ctx, et); return; }
    const char *bare_type = et->object.decl->name;
    if (!bare_type) return;
    /* A list of Box[T] is the list of the per-T cell type Iron_Box_<T>
     * (emit_type_to_c), not of a generic Iron_Box (#576). */
    if (strcmp(bare_type, "Box") == 0) {
        if (!et->object.elem) return;
        const char *box_c = emit_type_to_c(et, ctx);   /* emits the cell glue */
        if (!box_c || shgeti(ctx->emitted_mono_list_types, box_c) >= 0) return;
        shput(ctx->emitted_mono_list_types, box_c, true);
        iron_strbuf_appendf(&ctx->struct_bodies,
            "/* #576: Iron_List type for Box cells %s */\n"
            "typedef struct Iron_List_%s {\n"
            "    %s    *items;\n"
            "    int64_t count;\n"
            "    int64_t capacity;\n    uint16_t storage_align;\n"
            "} Iron_List_%s;\n"
            "IRON_LIST_DECL(%s, %s)\n",
            box_c, box_c, box_c, box_c, box_c, box_c);
        /* each cell is freed with the list (its element dropped first) */
        emit_list_impl_lifecycle(ctx, box_c, true, false, false);
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "static void %s_drop(%s *self) { %s_free(self); }\n\n",
            box_c, box_c, box_c);
        return;
    }

    /* A list of Box[T] (#576): the element's C type is the per-T
     * Iron_Box_<T> (emit_type_to_c emits its typedef first), not the
     * surface name, and each element owns its heap cell, freed with the
     * list. */
    if (strcmp(bare_type, "Box") == 0 && et->object.elem) {
        const char *bname = emit_type_to_c((Iron_Type *)et, ctx);
        if (!bname || shgeti(ctx->emitted_mono_list_types, bname) >= 0) return;
        shput(ctx->emitted_mono_list_types, bname, true);
        iron_strbuf_appendf(&ctx->struct_bodies,
            "/* A list of %s (#576) */\n"
            "typedef struct Iron_List_%s {\n"
            "    %s    *items;\n"
            "    int64_t count;\n"
            "    int64_t capacity;\n    uint16_t storage_align;\n"
            "} Iron_List_%s;\n"
            "static void %s_free(%s *box);\n"
            "static inline void %s_drop(%s *box) { %s_free(box); }\n"
            "IRON_LIST_DECL(%s, %s)\n",
            bname, bname, bname, bname, bname, bname, bname, bname, bname, bname, bname);
        emit_list_impl_lifecycle(ctx, bname, true, false, false);
        return;
    }

    /* Mangle "Circle" -> "Iron_Circle".  Arena-allocated,
     * stable for the lifetime of the stb_ds dedup map. */
    const char *mangled = emit_mangle_name(bare_type, ctx->arena);

    if (shgeti(ctx->emitted_mono_list_types, mangled) >= 0) return;
    shput(ctx->emitted_mono_list_types, mangled, true);

    /* Phase 33 STDLIB-09 (Plan 33-04): for the FileHandle nocopy
     * surface the Iron_FileHandle typedef + Iron_FileHandle_drop are
     * emit-synthesized lazily — ensure they land in struct_bodies
     * BEFORE the Iron_List_Iron_FileHandle typedef references them
     * (Pitfall 5 ordering). */
    if (strcmp(bare_type, "FileHandle") == 0) {
        emit_ensure_filehandle(ctx);
    }

    /* Phase 33 STDLIB-02 (Plan 33-04): determine element drop/copy
     * so the list _free/_clone can run per-element destructors. */
    bool elem_has_drop = false, elem_has_copy = false;
    elem_lifecycle_flags(ctx, (Iron_Type *)et, bare_type,
                         &elem_has_drop, &elem_has_copy);
    /* Synthesize the per-object drop/copy helpers the list bodies
     * call (no-op for FileHandle whose drop is already emitted). */
    if (elem_has_drop && strcmp(bare_type, "FileHandle") != 0) {
        emit_ensure_drop(ctx, mangled, et->object.decl);
    }
    if (elem_has_copy) {
        emit_ensure_copy_fixup(ctx, mangled, et->object.decl);
    }

    /* Emit Iron_List_<mangled> struct typedef.  The
     * IRON_LIST_DECL and the IMPL bodies assume this struct is
     * already declared with fields
     *   { T *items; int64_t count; int64_t capacity; }. */
    if (!list_struct_predeclared(ctx, mangled))
    iron_strbuf_appendf(&ctx->struct_bodies,
        "/* Phase 56: Iron_List type for mono-collapsed %s */\n"
        "typedef struct Iron_List_%s {\n"
        "    %s    *items;\n"
        "    int64_t count;\n"
        "    int64_t capacity;\n    uint16_t storage_align;\n"
        "%s"
        "} Iron_List_%s;\n",
        mangled, mangled, mangled,
        shgeti(ctx->soa_object_types, mangled) >= 0 ? "    bool soa;\n" : "",
        mangled);

    /* Emit IRON_LIST_DECL(T, suffix) — function prototypes (unless a
     * table holding such a list declared them, early_nested_list_decls). */
    char early_key[256];
    snprintf(early_key, sizeof(early_key), "early:%s", mangled);
    if (shgeti(ctx->emitted_mono_list_types, early_key) < 0)
    iron_strbuf_appendf(&ctx->struct_bodies,
        "IRON_LIST_DECL(%s, %s)\n",
        mangled, mangled);

    /* Emit the IMPL — element-destructor-aware when the element
     * type owns a drop/copy, else the fast free(items)/memcpy path
     * (Pitfall 5).  Safe at TU level: each mangled name is unique
     * per compilation unit. */
    if (shgeti(ctx->soa_object_types, mangled) >= 0)
        emit_object_soa_impl(ctx, mangled, et->object.decl, bare_type, elem_has_drop, elem_has_copy,
                             iron_lir_copy_runs_code(ctx->module, et));
    else
        emit_list_impl_lifecycle(ctx, mangled, elem_has_drop, elem_has_copy,
                                 iron_lir_copy_runs_code(ctx->module, et));
}

/* The Iron_List_<Enum> typedef and implementation for a list of an ADT
 * enum, once per enum (#259). The element glue is the enum's own
 * <Enum>_drop / <Enum>_copied, emitted with its struct. The stdlib's
 * Address list is declared by the runtime header. */
static void emit_ensure_enum_list(EmitCtx *ctx, const Iron_Type *et) {
    if (!et || et->kind != IRON_TYPE_ENUM || !et->enu.decl) return;
    if (!et->enu.decl->has_payloads) {
        /* A list of a plain enum (`[Color]`): its struct wrapper has no
         * forward-declared list, and the list was never declared (the C
         * named an unknown Iron_List_Iron_Color, #643). */
        const char *mangled = et->enu.mangled_name ? et->enu.mangled_name
                                                   : emit_mangle_name(et->enu.decl->name, ctx->arena);
        if (shgeti(ctx->emitted_mono_list_types, mangled) >= 0) return;
        shput(ctx->emitted_mono_list_types, mangled, true);
        /* The typedef goes with the enum's (before every struct body: an
         * object field may be a [Color]); the functions at the end. */
        iron_strbuf_appendf(&ctx->enum_defs,
            "typedef struct Iron_List_%s {\n"
            "    %s    *items;\n"
            "    int64_t count;\n"
            "    int64_t capacity;\n    uint16_t storage_align;\n"
            "} Iron_List_%s;\n",
            mangled, mangled, mangled);
        iron_strbuf_appendf(&ctx->struct_bodies,
            "IRON_LIST_DECL(%s, %s)\n"
            "IRON_LIST_IMPL(%s, %s)\n\n",
            mangled, mangled, mangled, mangled);
        return;
    }
    const char *mangled = et->enu.mangled_name ? et->enu.mangled_name
                                               : emit_mangle_name(et->enu.decl->name, ctx->arena);
    if (shgeti(ctx->emitted_mono_list_types, mangled) >= 0) return;
    shput(ctx->emitted_mono_list_types, mangled, true);
    /* The struct is defined with the enum's forward declaration; an enum
     * payload may have declared the prototypes already (emit_enum_decl). */
    char early[256];
    snprintf(early, sizeof(early), "early:%s", mangled);
    if (shgeti(ctx->emitted_mono_list_types, early) < 0)
        iron_strbuf_appendf(&ctx->struct_bodies, "IRON_LIST_DECL(%s, %s)\n",
                            mangled, mangled);
    emit_list_impl_lifecycle(ctx, mangled, enum_needs_glue(ctx, et, false),
                             enum_needs_glue(ctx, et, true),
                             iron_lir_copy_runs_code(ctx->module, et));
}

/* `[[T; N]]` / `[[T; <=N]]`: the list of a vector stores the vectors by
 * value (VEC-01). The vector's typedef comes first (Pitfall 5), then the
 * list's struct, IRON_LIST_DECL and its IMPL; dropping and copying apply
 * the vector's glue when its elements own something (#245). Once per
 * vector type, whether a literal, a parameter or a value's type (a
 * table's values(), fill, map, #1312) names the list. */
void emit_ensure_bvec_list(EmitCtx *ctx, const Iron_Type *et2) {
    emit_ensure_bvec(ctx, et2);
    const char *bvec_name = emit_type_to_c((Iron_Type *)et2, ctx);
    if (!bvec_name) return;
    if (shgeti(ctx->emitted_mono_list_types, bvec_name) >= 0) return;
    shput(ctx->emitted_mono_list_types, bvec_name, true);
    iron_strbuf_appendf(&ctx->struct_bodies,
        "/* Phase 23 OQ-10: Iron_List for bounded vector element %s */\n"
        "typedef struct Iron_List_%s {\n"
        "    %s    *items;\n"
        "    int64_t count;\n"
        "    int64_t capacity;\n    uint16_t storage_align;\n"
        "} Iron_List_%s;\n",
        bvec_name, bvec_name, bvec_name, bvec_name);
    iron_strbuf_appendf(&ctx->struct_bodies, "IRON_LIST_DECL(%s, %s)\n", bvec_name, bvec_name);
    bool bv_drop = bvec_needs_glue(ctx, et2, false);
    bool bv_copy = bvec_needs_glue(ctx, et2, true);
    if (bv_drop) emit_ensure_bvec_glue(ctx, et2, true);
    if (bv_copy) emit_ensure_bvec_glue(ctx, et2, false);
    /* The functions take the vectors by size: with a vector of an
     * interface whose union is not out yet, they follow the union. */
    if (emit_type_waits_for_union(ctx, et2)) {
        Iron_StrBuf saved = ctx->struct_bodies;
        ctx->struct_bodies = iron_strbuf_create(512);
        emit_list_impl_lifecycle(ctx, bvec_name, bv_drop, bv_copy,
                                 iron_lir_copy_runs_code(ctx->module, et2));
        Iron_StrBuf impl = ctx->struct_bodies;
        ctx->struct_bodies = saved;
        emit_text_after_unions_of(ctx, iron_strbuf_get(&impl), et2);
        iron_strbuf_free(&impl);
        return;
    }
    emit_list_impl_lifecycle(ctx, bvec_name, bv_drop, bv_copy,
                                 iron_lir_copy_runs_code(ctx->module, et2));
}

/* An object that a library and its program share may be a row of a list the
 * other build keeps in columns (#3117), so code that reaches one goes
 * through the functions of its list, whether this build has such a list or
 * not. */
static void ensure_row_functions(EmitCtx *ctx, const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
    if (t && t->kind == IRON_TYPE_OBJECT && t->object.decl &&
        emit_object_in_columns(ctx, t->object.decl->name))
        emit_ensure_object_list(ctx, t);
}

/* emit_ensure_enum_list / emit_ensure_object_list for every growable list
 * of an enum or object inside t. */
static void ensure_lists_in_type(EmitCtx *ctx, const Iron_Type *t, int depth) {
    if (!t || depth > 12) return;
    switch ((int)t->kind) {
    case IRON_TYPE_ARRAY: {
        const Iron_Type *e = t->array.elem;
        if (e && t->array.size < 0 && !t->array.is_bounded) {
            if (e->kind == IRON_TYPE_ENUM) emit_ensure_enum_list(ctx, e);
            else if (e->kind == IRON_TYPE_OBJECT && e->object.decl &&
                     !ir_is_runtime_provided_type(e->object.decl->name))
                emit_ensure_object_list(ctx, e);
            else if (e->kind == IRON_TYPE_ARRAY && e->array.is_bounded && e->array.size >= 0)
                emit_ensure_bvec_list(ctx, (Iron_Type *)e);
        }
        ensure_lists_in_type(ctx, e, depth + 1);
        break;
    }
    case IRON_TYPE_NULLABLE: ensure_lists_in_type(ctx, t->nullable.inner, depth + 1); break;
    case IRON_TYPE_RC:       ensure_lists_in_type(ctx, t->rc.inner, depth + 1); break;
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            ensure_lists_in_type(ctx, t->tuple.elem_types[i], depth + 1);
        break;
    case IRON_TYPE_OBJECT:
        if (t->object.elem) {
            ensure_lists_in_type(ctx, t->object.elem, depth + 1);
            ensure_lists_in_type(ctx, t->object.elem2, depth + 1);
        }
        break;
    default:
        break;
    }
}

/* The prototypes of a list of an ADT enum nested in t below its top level
 * (a Map's value, an optional, a tuple component), declared early with the
 * same "early:" key emit_enum_decl uses for direct list payloads. */
static void emit_enum_decl(EmitCtx *ctx, IronLIR_TypeDecl *td);

static void early_nested_list_decls(EmitCtx *ctx, const Iron_Type *t, int depth) {
    if (!t || depth > 12) return;
    const Iron_Type *sub[2] = { NULL, NULL };
    if (t->kind == IRON_TYPE_NULLABLE) sub[0] = t->nullable.inner;
    else if (t->kind == IRON_TYPE_OBJECT && t->object.elem) {
        sub[0] = t->object.elem;
        sub[1] = t->object.elem2;
    } else if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            early_nested_list_decls(ctx, t->tuple.elem_types[i], depth + 1);
        return;
    } else if (t->kind == IRON_TYPE_ARRAY) sub[0] = t->array.elem;
    for (int s = 0; s < 2; s++) {
        const Iron_Type *x = sub[s];
        if (!x) continue;
        if (depth > 0 || t->kind != IRON_TYPE_ARRAY) {
            /* A list of objects too: `Map[String, [Gb[Int]]]` in a field
             * wrote the table's cell drop before the list's prototypes. */
            if (x->kind == IRON_TYPE_ARRAY && x->array.size < 0 && !x->array.is_bounded &&
                x->array.elem && x->array.elem->kind == IRON_TYPE_OBJECT &&
                x->array.elem->object.decl && x->array.elem->object.decl->name &&
                !emit_type_is_container_elem(x->array.elem) &&
                !ir_is_runtime_provided_type(x->array.elem->object.decl->name)) {
                const char *em = emit_mangle_name(x->array.elem->object.decl->name, ctx->arena);
                if (shgeti(ctx->emitted_mono_list_types, em) < 0 &&
                    list_struct_predeclared(ctx, em)) {
                    size_t kl = strlen(em) + 7;
                    char *key = (char *)iron_arena_alloc(ctx->arena, kl, 1);
                    if (!key) iron_oom_abort("emit_structs.c:early_nested_list_decls key");
                    snprintf(key, kl, "early:%s", em);
                    if (shgeti(ctx->emitted_mono_list_types, key) < 0) {
                        shput(ctx->emitted_mono_list_types, key, true);
                        iron_strbuf_appendf(&ctx->struct_bodies,
                                            "IRON_LIST_DECL(%s, %s)\n", em, em);
                    }
                }
            }
            /* A list of a plain enum: a plain enum depends on nothing, so
             * the enum and its whole list are defined here (`Map[String,
             * [E1]]` in a field named Iron_List_Iron_E1_free before
             * declaring it). */
            if (x->kind == IRON_TYPE_ARRAY && x->array.size < 0 && !x->array.is_bounded &&
                x->array.elem && x->array.elem->kind == IRON_TYPE_ENUM &&
                x->array.elem->enu.decl && !x->array.elem->enu.decl->has_payloads) {
                IronLIR_Module *module = ctx->module;
                for (int i = 0; module && i < module->type_decl_count; i++) {
                    IronLIR_TypeDecl *td = module->type_decls[i];
                    if (td && td->kind == IRON_LIR_TYPE_ENUM && td->type &&
                        td->type->kind == IRON_TYPE_ENUM &&
                        td->type->enu.decl == x->array.elem->enu.decl) {
                        emit_enum_decl(ctx, td);
                        break;
                    }
                }
                emit_ensure_enum_list(ctx, x->array.elem);
            }
            if (x->kind == IRON_TYPE_ARRAY && x->array.size < 0 && !x->array.is_bounded &&
                x->array.elem && x->array.elem->kind == IRON_TYPE_ENUM &&
                x->array.elem->enu.decl && x->array.elem->enu.decl->has_payloads) {
                const Iron_Type *el = x->array.elem;
                const char *em = el->enu.mangled_name ? el->enu.mangled_name
                                                      : emit_mangle_name(el->enu.decl->name, ctx->arena);
                if (shgeti(ctx->emitted_mono_list_types, em) < 0) {
                    size_t kl = strlen(em) + 7;
                    char *key = (char *)iron_arena_alloc(ctx->arena, kl, 1);
                    if (!key) iron_oom_abort("emit_structs.c:early_nested_list_decls key");
                    snprintf(key, kl, "early:%s", em);
                    if (shgeti(ctx->emitted_mono_list_types, key) < 0) {
                        shput(ctx->emitted_mono_list_types, key, true);
                        iron_strbuf_appendf(&ctx->struct_bodies,
                                            "IRON_LIST_DECL(%s, %s)\n", em, em);
                    }
                }
            }
        }
        early_nested_list_decls(ctx, x, depth + 1);
    }
}

void emit_early_list_decls(EmitCtx *ctx, const Iron_Type *t) {
    early_nested_list_decls(ctx, t, 0);
}

/* Iron_FileHandle, and the list of it, for a FileHandle anywhere inside t.
 * Both are declared when they are first needed, and a struct that holds
 * one by value (a field `h: FileHandle`, `hs: [FileHandle]`, a tuple or an
 * optional of either) needs them before its own body: without this the C
 * named a type that was declared further down ("unknown type name
 * 'Iron_FileHandle'", #2209). */
static void early_filehandle_decls(EmitCtx *ctx, const Iron_Type *t, int depth) {
    if (!t || depth > 12) return;
    switch ((int)t->kind) {
    case IRON_TYPE_OBJECT:
        if (t->object.decl && t->object.decl->name &&
            strcmp(t->object.decl->name, "FileHandle") == 0) {
            emit_ensure_filehandle(ctx);
            break;
        }
        early_filehandle_decls(ctx, t->object.elem, depth + 1);
        early_filehandle_decls(ctx, t->object.elem2, depth + 1);
        break;
    case IRON_TYPE_ARRAY: {
        const Iron_Type *e = t->array.elem;
        if (e && t->array.size < 0 && !t->array.is_bounded && e->kind == IRON_TYPE_OBJECT &&
            e->object.decl && e->object.decl->name &&
            strcmp(e->object.decl->name, "FileHandle") == 0) {
            emit_ensure_object_list(ctx, e);
            break;
        }
        early_filehandle_decls(ctx, e, depth + 1);
        break;
    }
    case IRON_TYPE_NULLABLE: early_filehandle_decls(ctx, t->nullable.inner, depth + 1); break;
    case IRON_TYPE_RC:       early_filehandle_decls(ctx, t->rc.inner, depth + 1); break;
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            early_filehandle_decls(ctx, t->tuple.elem_types[i], depth + 1);
        break;
    default:
        break;
    }
}

static void emit_mono_list_decls(EmitCtx *ctx) {
    IronLIR_Module *module = ctx->module;
    if (!module) return;


    /* Helper lambda via loop body: emit decls for a single concrete type. */
    /* We iterate all ARRAY_LIT instructions in every function and collect
     * their elem_type if it's a concrete object type.  The instruction's
     * elem_type field is set during LIR building and matches what the
     * codegen uses at emit_c.c:3069 to compute the Iron_List_<suffix> name
     * via emit_type_to_c(). */
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (!fn || fn->is_extern || fn->block_count == 0) continue;

        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind != IRON_LIR_ARRAY_LIT) continue;
                Iron_Type *et = in->array_lit.elem_type;
                if (!et) continue;
                /* Only concrete object element types need a decl from us.
                 * Interface-typed arrays go through Iron_SplitList_<Iface>
                 * which is already emitted by emit_split_collection_for_iface.
                 * Primitive element types use the pre-declared list types
                 * in iron_runtime.h:640-645. */
                if (et->kind == IRON_TYPE_ENUM) { emit_ensure_enum_list(ctx, et); continue; }
                if (et->kind != IRON_TYPE_OBJECT) continue;
                if (!et->object.decl) continue;

                emit_ensure_object_list(ctx, et);
            }
        }
    }
    /* Phase 23 OQ-10: handle ARRAY_LIT whose elem_type is a bounded vector
     * ([T; <=N]) — i.e. List[[T; <=N]].  The ARRAY_LIT scan above only
     * handles IRON_TYPE_OBJECT elem types.  For bounded-vector elem types
     * we must (a) call emit_ensure_bvec FIRST so Iron_BVec_T_N typedef
     * lands in struct_bodies before Iron_List_Iron_BVec_T_N references it
     * (Pitfall 5 mitigation), then (b) emit the Iron_List_Iron_BVec_T_N
     * struct typedef + IRON_LIST_DECL + IRON_LIST_IMPL.
     *
     * The dedup key is the mangled bvec name (e.g. "Iron_BVec_int64_t_4")
     * so duplicate ARRAY_LIT instructions for the same (T, N) only emit
     * one set of declarations. */
    for (int fi2 = 0; fi2 < module->func_count; fi2++) {
        IronLIR_Func *fn2 = module->funcs[fi2];
        if (!fn2 || fn2->is_extern || fn2->block_count == 0) continue;

        for (int bi2 = 0; bi2 < fn2->block_count; bi2++) {
            IronLIR_Block *blk2 = fn2->blocks[bi2];
            for (int ii2 = 0; ii2 < blk2->instr_count; ii2++) {
                IronLIR_Instr *in2 = blk2->instrs[ii2];
                if (in2->kind != IRON_LIR_ARRAY_LIT) continue;
                Iron_Type *et2 = in2->array_lit.elem_type;
                if (!et2) continue;
                /* Only bounded-vector element types are handled here;
                 * IRON_TYPE_OBJECT is handled by the scan above. */
                if (et2->kind != IRON_TYPE_ARRAY) continue;
                if (!et2->array.is_bounded || et2->array.size < 0) continue;

                emit_ensure_bvec_list(ctx, et2);
            }
        }
    }

    /* Also iterate ctx->monomorphic_collections to pick up any concrete
     * types that arrived via Phase 49/53 mono collapse (interface-typed
     * ARRAY_LIT that got collapsed to a concrete type at the Phase 49
     * detection scan).  These may not show up in the ARRAY_LIT scan above
     * because their elem_type is still IRON_TYPE_INTERFACE. */
    if (ctx->monomorphic_collections) {
        for (ptrdiff_t i = 0; i < hmlen(ctx->monomorphic_collections); i++) {
            const char *bare_type = ctx->monomorphic_collections[i].value;
            if (!bare_type) continue;

            const char *mangled = emit_mangle_name(bare_type, ctx->arena);

            if (shgeti(ctx->emitted_mono_list_types, mangled) >= 0) continue;
            ptrdiff_t cols = shgeti(ctx->soa_object_types, mangled);
            if (cols >= 0) {
                emit_ensure_object_list(ctx, ctx->soa_object_types[cols].value);
                continue;
            }
            shput(ctx->emitted_mono_list_types, mangled, true);

            if (!list_struct_predeclared(ctx, mangled))
            iron_strbuf_appendf(&ctx->struct_bodies,
                "/* Phase 56: Iron_List type for mono-collapsed %s (via monomorphic_collections) */\n"
                "typedef struct Iron_List_%s {\n"
                "    %s    *items;\n"
                "    int64_t count;\n"
                "    int64_t capacity;\n    uint16_t storage_align;\n"
                "} Iron_List_%s;\n",
                mangled, mangled, mangled, mangled);

            iron_strbuf_appendf(&ctx->struct_bodies,
                "IRON_LIST_DECL(%s, %s)\n",
                mangled, mangled);

            iron_strbuf_appendf(&ctx->struct_bodies,
                "IRON_LIST_IMPL(%s, %s)\n\n",
                mangled, mangled);
        }
    }

    /* Plan 63-04: also scan every extern decl AND every foreign-method
     * stub (is_extern funcs without extern_c_name, emitted as
     * prototypes at emit_c.c Phase 3) parameter and return type.
     * When user code never constructs a [T] literal and never triggers
     * mono collapse on it, the previous two scans miss the type, yet
     * the emitted prototype still references Iron_List_Iron_<T> ->
     * undeclared-identifier.  Scan these surfaces so the typedef gets
     * emitted whenever a stdlib foreign-method-stub signature demands
     * it.  A function of a library is one of them: the program owns the
     * list it returns, so the list is written with the glue of its
     * elements like any other (#2967). */
    /* Scan A: ctx->module->extern_decls (explicit `extern func` bindings
     * — raylib.iron doesn't use these today but other stdlib modules might). */
    for (int ei = 0; ei < module->extern_decl_count; ei++) {
        IronLIR_ExternDecl *ed = module->extern_decls[ei];
        if (!ed) continue;
        for (int pi = 0; pi < ed->param_count; pi++) {
            Iron_Type *pt = ed->param_types[pi];
            if (!pt || pt->kind != IRON_TYPE_ARRAY) continue;
            emit_ensure_object_list(ctx, pt->array.elem);
        }
        if (ed->return_type && ed->return_type->kind == IRON_TYPE_ARRAY) {
            emit_ensure_object_list(ctx, ed->return_type->array.elem);
        }
    }

    /* Scan B: ctx->module->funcs where fn->is_extern && !fn->extern_c_name
     * — foreign-method stubs (empty-body `func Draw.triangle_fan(points:
     * [Vector2], ...)` lowered by hir_to_lir.c). These are the prototypes
     * emitted by emit_c.c Phase 3 at line ~6718. */
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (!fn || !fn->is_extern || fn->extern_c_name) continue;
        for (int pi = 0; pi < fn->param_count; pi++) {
            Iron_Type *pt = fn->params[pi].type;
            if (!pt) continue;
            if (pt->kind == IRON_TYPE_ARRAY) {
                emit_ensure_object_list(ctx, pt->array.elem);
            } else if (pt->kind == IRON_TYPE_TUPLE) {
                /* Plan 67-04: tuple param may contain an array element type
                 * whose Iron_List_<T> typedef must be visible before the
                 * emitted tuple typedef references it. See Font.gen_image_atlas
                 * (Image, [Rectangle]) — same machinery applies to any future
                 * tuple stub with an array element. */
                for (int ti = 0; ti < pt->tuple.elem_count; ti++) {
                    Iron_Type *te = pt->tuple.elem_types[ti];
                    if (te && te->kind == IRON_TYPE_ARRAY) {
                        emit_ensure_object_list(ctx, te->array.elem);
                    }
                }
            }
        }
        if (fn->return_type) {
            if (fn->return_type->kind == IRON_TYPE_ARRAY) {
                emit_ensure_object_list(ctx, fn->return_type->array.elem);
            } else if (fn->return_type->kind == IRON_TYPE_TUPLE) {
                /* Plan 67-04: tuple return may contain an array element
                 * type — same as tuple-param case above. */
                for (int ti = 0; ti < fn->return_type->tuple.elem_count; ti++) {
                    Iron_Type *te = fn->return_type->tuple.elem_types[ti];
                    if (te && te->kind == IRON_TYPE_ARRAY) {
                        emit_ensure_object_list(ctx, te->array.elem);
                    }
                }
            }
        }
    }

    /* Scan C: lists of enums and objects reached only through types: a
     * field or payload `[Mb[String]]` of a generic instance, a parameter,
     * a value's type. Their typedef comes with the forward declarations;
     * the prototypes and bodies were never emitted (undeclared
     * Iron_List_Iron_Mb_String_free). */
    for (int i = 0; i < module->type_decl_count; i++) {
        IronLIR_TypeDecl *td = module->type_decls[i];
        if (!td || !td->type) continue;
        if (td->type->kind == IRON_TYPE_OBJECT && td->type->object.decl &&
            !ir_is_runtime_provided_type(td->name)) {
            Iron_ObjectDecl *od = td->type->object.decl;
            for (int fi = 0; fi < od->field_count; fi++) {
                Iron_Field *f = (Iron_Field *)od->fields[fi];
                if (f) ensure_lists_in_type(ctx, f->resolved_type, 0);
            }
        } else if (td->type->kind == IRON_TYPE_ENUM && td->type->enu.decl &&
                   td->type->enu.variant_payload_types) {
            Iron_EnumDecl *ed = td->type->enu.decl;
            for (int vi = 0; vi < ed->variant_count; vi++) {
                Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[vi];
                if (!ev || !td->type->enu.variant_payload_types[vi]) continue;
                for (int k = 0; k < ev->payload_count; k++)
                    ensure_lists_in_type(ctx, td->type->enu.variant_payload_types[vi][k], 0);
            }
        }
    }
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (!fn) continue;
        for (int pi = 0; pi < fn->param_count; pi++)
            ensure_lists_in_type(ctx, fn->params[pi].type, 0);
        ensure_lists_in_type(ctx, fn->return_type, 0);
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++)
                ensure_lists_in_type(ctx, blk->instrs[ii]->type, 0);
        }
        if (fn->is_extern || fn->block_count == 0) continue;
        for (int pi = 0; pi < fn->param_count; pi++)
            ensure_row_functions(ctx, fn->params[pi].type);
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                ensure_row_functions(ctx, in->type);
                if (in->kind == IRON_LIR_ALLOCA) ensure_row_functions(ctx, in->alloca.alloc_type);
            }
        }
    }
    /* (and the glue of an interface reaches each of its implementors) */
    for (int ri = 0; ctx->iface_reg && ri < shlen(ctx->iface_reg->map); ri++) {
        Iron_IfaceEntry *entry = &ctx->iface_reg->map[ri].value;
        for (int j = 0; j < entry->impl_count; j++) {
            const char *cols = entry->impls[j].is_alive
                               ? emit_object_in_columns(ctx, entry->impls[j].type_name) : NULL;
            if (cols) emit_ensure_object_list(ctx, shget(ctx->soa_object_types, cols));
        }
    }
    /* An interface method's signature is no function of the module, and its
     * dispatcher (emit_interface_dispatchers) spells the parameter and
     * return types all the same: `func cnt(xs: [E4]) -> Int` named
     * Iron_List_Iron_E4 with no declaration when nothing else used the
     * list, and `xs: [[D1]]` left Iron_List_Iron_D1_clone undefined
     * (#1803, #1804). */
    for (int ri = 0; ctx->iface_reg && ri < shlen(ctx->iface_reg->map); ri++) {
        Iron_IfaceEntry *entry = &ctx->iface_reg->map[ri].value;
        if (!entry->iface_decl) continue;
        for (int mi = 0; mi < entry->iface_decl->method_count; mi++) {
            Iron_Node *sig_node = entry->iface_decl->method_sigs[mi];
            if (!sig_node || sig_node->kind != IRON_NODE_FUNC_DECL) continue;
            Iron_FuncDecl *sig = (Iron_FuncDecl *)sig_node;
            if (!iron_iface_sig_dispatchable(sig)) continue;
            for (int pi = 0; pi < sig->param_count; pi++) {
                Iron_Param *p = (Iron_Param *)sig->params[pi];
                if (p) ensure_lists_in_type(ctx, p->resolved_type, 0);
            }
            ensure_lists_in_type(ctx, sig->resolved_return_type, 0);
        }
    }
}

/* Check if any type_decl's object extends the given name */
bool ir_has_subtype(IronLIR_Module *module, const char *name) {
    for (int i = 0; i < module->type_decl_count; i++) {
        IronLIR_TypeDecl *td = module->type_decls[i];
        if (td->kind != IRON_LIR_TYPE_OBJECT) continue;
        if (!td->type || td->type->kind != IRON_TYPE_OBJECT) continue;
        if (!td->type->object.decl) continue;
        if (td->type->object.decl->extends_name &&
            strcmp(td->type->object.decl->extends_name, name) == 0) {
            return true;
        }
    }
    return false;
}

/* ── Object struct body emission ───────────────────────────────────────────── */

/* `//iron:align=N` on a field: _Alignas raises its alignment (and so the
 * struct's); the analyzer rejected values below the natural alignment. */
static void emit_field_align(EmitCtx *ctx, const Iron_Field *f) {
    if (!f || !f->align) return;
    if (f->align == IRON_ALIGN_CACHELINE)
        iron_strbuf_appendf(&ctx->struct_bodies, "_Alignas(IRON_CACHELINE) ");
    else
        iron_strbuf_appendf(&ctx->struct_bodies, "_Alignas(%u) ", (unsigned)f->align);
}

static void emit_object_struct_body(EmitCtx *ctx, IronLIR_TypeDecl *td,
                                     int type_tag) {
    /* Phase 33: runtime-provided surface types (Arena/ArenaSave/Box) have their
     * struct layout owned by the runtime headers; skip the body so we don't
     * redefine the runtime's Iron_Arena / Iron_ArenaSave / Iron_Box struct. */
    if (ir_is_runtime_provided_type(td->name)) {
        return;
    }
    const char *mangled = emit_object_type_name(td->name, ctx);

    Iron_ObjectDecl *od = NULL;
    if (td->type && td->type->kind == IRON_TYPE_OBJECT && td->type->object.decl) {
        od = td->type->object.decl;
    }
    /* Fields spelled through their resolved type (see below) may need
     * helper definitions (Box[T] support code, optional structs); make them
     * appear before this struct rather than inside it. */
    for (int i = 0; od && i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        if (!f || !f->type_ann || !f->resolved_type ||
            f->resolved_type->kind == IRON_TYPE_ERROR) continue;
        Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)f->type_ann;
        early_nested_list_decls(ctx, f->resolved_type, 0);
        early_filehandle_decls(ctx, f->resolved_type, 0);
        /* (Any list: a list of Int16, UInt32... is declared on demand.) */
        if (ta->generic_arg_count > 0 || ta->is_weak_rc || ta->is_rc || ta->is_pointer ||
            ta->is_tuple || !ta->name || ta->is_array)
            (void)emit_type_to_c(f->resolved_type, ctx);
        /* A `T?` field of a user type: its Iron_Optional_T typedef wraps
         * T by value, so it is declared here, after T's struct (the
         * dependency walk orders T first) and before this one. */
        if (ta->is_nullable && f->resolved_type->kind == IRON_TYPE_NULLABLE &&
            f->resolved_type->nullable.inner)
            emit_ensure_optional(ctx, f->resolved_type->nullable.inner);
    }
    /* `//iron:align=N` on the object: every instance (stack, field, list
     * element) is at least N-aligned. */
    if (od && od->align == IRON_ALIGN_CACHELINE)
        iron_strbuf_appendf(&ctx->struct_bodies,
                            "struct __attribute__((aligned(IRON_CACHELINE))) %s {\n", mangled);
    else if (od && od->align > 1)
        iron_strbuf_appendf(&ctx->struct_bodies,
                            "struct __attribute__((aligned(%u))) %s {\n", (unsigned)od->align, mangled);
    else
        iron_strbuf_appendf(&ctx->struct_bodies, "struct %s {\n", mangled);

    if (od) {
        if (od->extends_name) {
            const char *parent_mangled = emit_mangle_name(od->extends_name, ctx->arena);
            iron_strbuf_appendf(&ctx->struct_bodies,
                                 "    %s _base;\n", parent_mangled);
        } else if (ir_has_subtype(ctx->module, td->name)) {
            iron_strbuf_appendf(&ctx->struct_bodies,
                                 "    int32_t iron_type_tag;\n");
        }

        for (int i = 0; i < od->field_count; i++) {
            /* PROT-03 row 29 (AUDIT-01 M-severity): loop-bound + non-NULL
             * assert before the Iron_Field cast in the struct-body emitter. */
            assert(i >= 0 && i < od->field_count);
            assert(od->fields[i] != NULL);
            Iron_Field *f = (Iron_Field *)od->fields[i];
            const char *field_c = emit_c_user_identifier(f->name, ctx->arena);
            const char *c_type = "int64_t";
            if (f->type_ann) {
                /* PROT-03 row 29b (AUDIT-01 M-severity): assert kind on
                 * f->type_ann before the Iron_TypeAnnotation cast. */
                IRON_NODE_ASSERT_KIND(f->type_ann, IRON_NODE_TYPE_ANNOTATION);
                Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)f->type_ann;
                /* (An interface list is a split collection, which only the
                 * resolved type spells: Iron_SplitList_<Iface>.) */
                bool iface_list = ta->is_array && f->resolved_type &&
                    f->resolved_type->kind == IRON_TYPE_ARRAY &&
                    f->resolved_type->array.elem &&
                    f->resolved_type->array.elem->kind == IRON_TYPE_INTERFACE;
                /* (A tuple field has no name: its resolved type spells
                 * Iron_Tuple_..., the annotation path dereferenced NULL.) */
                if ((ta->generic_arg_count > 0 || ta->is_weak_rc || ta->is_rc || iface_list ||
                     ta->is_array || ta->is_nullable ||
                     ta->is_pointer || ta->is_tuple || !ta->name ||
                     strcmp(ta->name, "Arena") == 0) &&
                    f->resolved_type && f->resolved_type->kind != IRON_TYPE_ERROR) {
                    /* Box[T], a generic enum, weak rc T, a pointer (`*T` is
                     * an Iron_FatPtr, `?*T` its optional), a bounded vector or
                     * fixed-size array: the name alone is not the C type
                     * (Box[Counter] was emitted as Iron_Box, [T; <=N] and
                     * [T; N] as a list, an Arena as Iron_Arena, #1872). */
                    c_type = emit_type_to_c(f->resolved_type, ctx);
                } else if (ta->is_func) {
                    /* func() -> Void field: emit as Iron_Closure fat pointer */
                    c_type = "Iron_Closure";
                } else if (ta->is_nullable) {
                    /* Build Optional type name from annotation */
                    const char *inner_c = emit_annotation_to_c(ta->name, ctx);
                    Iron_StrBuf opt_sb = iron_strbuf_create(64);
                    iron_strbuf_appendf(&opt_sb, "Iron_Optional_%s", inner_c);
                    c_type = iron_arena_strdup(ctx->arena,
                                               iron_strbuf_get(&opt_sb),
                                               opt_sb.len);
                    if (!c_type) iron_oom_abort("emit_structs.c:emit_object_struct_body optional_field");
                    iron_strbuf_free(&opt_sb);
                    /* Emit the optional struct if not already done */
                    iron_strbuf_appendf(&ctx->struct_bodies, "    ");
                    emit_field_align(ctx, f);
                    iron_strbuf_appendf(&ctx->struct_bodies,
                                         "    %s %s;\n", c_type, field_c);
                    continue;
                } else if (ta->is_array) {
                    /* Array field: emit Iron_List_<elem_c_type> */
                    const char *elem_c = emit_annotation_to_c(ta->name, ctx);
                    Iron_StrBuf list_sb = iron_strbuf_create(64);
                    iron_strbuf_appendf(&list_sb, "Iron_List_");
                    for (const char *p = elem_c; *p; p++) {
                        if (*p == ' ' || *p == '*') {
                            iron_strbuf_appendf(&list_sb, "_");
                        } else {
                            char ch[2] = { *p, '\0' };
                            iron_strbuf_appendf(&list_sb, "%s", ch);
                        }
                    }
                    c_type = iron_arena_strdup(ctx->arena,
                                               iron_strbuf_get(&list_sb), list_sb.len);
                    if (!c_type) iron_oom_abort("emit_structs.c:emit_object_struct_body array_field");
                    iron_strbuf_free(&list_sb);
                } else {
                    c_type = emit_annotation_to_c(ta->name, ctx);
                }
            }
            iron_strbuf_appendf(&ctx->struct_bodies, "    ");
            emit_field_align(ctx, f);
            iron_strbuf_appendf(&ctx->struct_bodies,
                                 "    %s %s;\n", c_type, field_c);
        }
    }
    /* A struct without members has size 0 in the C clang accepts. As the
     * first member of another one it takes no `0` of a `{0}` (#2628), a
     * list divides by its size (#3031), and its elements share one address:
     * it gets a byte, like a variant without a payload. */
    if (!od || (od->field_count == 0 && !od->extends_name &&
                !ir_has_subtype(ctx->module, td->name)))
        iron_strbuf_appendf(&ctx->struct_bodies, "    char _dummy;\n");

    iron_strbuf_appendf(&ctx->struct_bodies, "};\n");
    iron_strbuf_appendf(&ctx->struct_bodies,
                         "#define IRON_TAG_%s %d\n", mangled, type_tag);
    emit_struct_written(ctx, mangled);
}

/* ── Phase 48-03: Estimate size of a concrete type (in bytes) for variant split ── */

int emit_estimate_type_size(Iron_ObjectDecl *od) {
    if (!od) return 8;
    int total = 0;
    for (int i = 0; i < od->field_count; i++) {
        /* PROT-03 row 30 (AUDIT-01 M-severity): loop-bound + non-NULL assert
         * before the Iron_Field cast in emit_estimate_type_size. */
        assert(i >= 0 && i < od->field_count);
        assert(od->fields[i] != NULL);
        Iron_Field *f = (Iron_Field *)od->fields[i];
        if (f->type_ann) {
            /* PROT-03 row 30 (cont.): assert kind on f->type_ann before
             * the Iron_TypeAnnotation cast. */
            IRON_NODE_ASSERT_KIND(f->type_ann, IRON_NODE_TYPE_ANNOTATION);
            Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)f->type_ann;
            if (ta->is_array)       total += 24;  /* pointer + count + cap */
            else if (ta->is_func)   total += ta->is_nullable ? 24 : 16;
            else if (ta->name && strcmp(ta->name, "String") == 0) total += 16;  /* Iron_String */
            else total += 8;  /* Int, Bool, Float, etc. */
        } else {
            total += 8;
        }
    }
    return total > 0 ? total : 8;
}

/* ── Type declaration orchestrator ─────────────────────────────────────────── */

/* One enum's C definition: a plain enum goes to enum_defs; an ADT enum
 * (payloads) gets its tag enum, payload structs, union, struct and glue in
 * struct_bodies, in the order the dependency walk decides (#259). */
static void emit_enum_decl(EmitCtx *ctx, IronLIR_TypeDecl *td) {
    if (td->kind != IRON_LIR_TYPE_ENUM) return;
    if (!td->type || td->type->kind != IRON_TYPE_ENUM) return;
    Iron_EnumDecl *ed = td->type->enu.decl;
    if (!ed) return;

    /* Use mangled_name for monomorphized generics (e.g. "Iron_Option_Int"),
     * fall back to the standard mangle for non-generic enums. */
    const char *mangled;
    if (td->type->enu.mangled_name) {
        mangled = td->type->enu.mangled_name;
    } else {
        mangled = emit_mangle_name(ed->name, ctx->arena);
    }

    /* Deduplicate: skip if already emitted (relevant for monomorphized enums
     * that may be registered multiple times from different use sites). */
    if (shgeti(ctx->mono_registry, mangled) >= 0) return;
    const char *mangled_copy = iron_arena_strdup(ctx->arena, mangled, strlen(mangled));
    if (!mangled_copy) iron_oom_abort("emit_structs.c:emit_type_decls mono_registry_key");
    shput(ctx->mono_registry, mangled_copy, true);

    if (ed->has_payloads) {
        /* ADT enum: emit tagged-union struct layout into struct_bodies */

        /* Forward declaration for the outer struct */
        iron_strbuf_appendf(&ctx->forward_decls,
                             "typedef struct %s %s;\n", mangled, mangled);
        /* The list of this enum holds only a pointer to its elements, so it
         * is defined here, before any struct body, as an object's list is:
         * an object may then have a [Enum] field (it used the type before
         * its definition and the C did not compile). The prototypes and
         * the implementation still go where the list is needed. */
        iron_strbuf_appendf(&ctx->forward_decls,
            "typedef struct Iron_List_%s {\n"
            "    %s *items;\n"
            "    int64_t count;\n"
            "    int64_t capacity;\n    uint16_t storage_align;\n"
            "} Iron_List_%s;\n",
            mangled, mangled, mangled);

        /* Tag enum */
        iron_strbuf_appendf(&ctx->struct_bodies, "typedef enum %s_Tag {\n", mangled);
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            const char *variant_c = emit_c_user_identifier(ev->name, ctx->arena);
            iron_strbuf_appendf(&ctx->struct_bodies,
                                 "    %s_TAG_%s = %d,\n", mangled, variant_c, j);
        }
        iron_strbuf_appendf(&ctx->struct_bodies, "} %s_Tag;\n\n", mangled);

        /* Per-variant payload structs (only for variants with payloads) */
        Iron_Type ***vpt = td->type->enu.variant_payload_types;

        /* A payload that is a list of an ADT enum (`Node([Tree])`, the enum
         * itself included) holds only a pointer to its elements: define the
         * list struct and its prototypes here, before the payload structs
         * and the <Enum>_free / _copied glue that use them. They were
         * emitted with the other lists, after every struct, and the C did
         * not compile. */
        bool self_list = false;
        /* (Also a list inside a payload's Map, optional or tuple:
         * `C(Map[String, [W2]])` emitted the table's drop thunk naming
         * Iron_List_Iron_W2_free before its prototype.) */
        for (int j = 0; vpt && j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            for (int k = 0; vpt[j] && k < ev->payload_count; k++)
                if (vpt[j][k]) {
                    early_nested_list_decls(ctx, vpt[j][k], 0);
                    early_filehandle_decls(ctx, vpt[j][k], 0);
                }
        }
        for (int j = 0; vpt && j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            for (int k = 0; vpt[j] && k < ev->payload_count; k++) {
                Iron_Type *ft = vpt[j][k];
                if (!ft || ft->kind != IRON_TYPE_ARRAY || ft->array.size >= 0 ||
                    ft->array.is_bounded || !ft->array.elem) continue;
                Iron_Type *el = ft->array.elem;
                if (el->kind != IRON_TYPE_ENUM || !el->enu.decl || !el->enu.decl->has_payloads)
                    continue;
                const char *em = el->enu.mangled_name ? el->enu.mangled_name
                                                      : emit_mangle_name(el->enu.decl->name, ctx->arena);
                if (strcmp(em, mangled) == 0) self_list = true;
                if (shgeti(ctx->emitted_mono_list_types, em) >= 0) continue;
                size_t kl = strlen(em) + 7;
                char *key = (char *)iron_arena_alloc(ctx->arena, kl, 1);
                if (!key) iron_oom_abort("emit_structs.c:emit_enum_decl early list key");
                snprintf(key, kl, "early:%s", em);
                if (shgeti(ctx->emitted_mono_list_types, key) >= 0) continue;
                shput(ctx->emitted_mono_list_types, key, true);
                /* (The struct is with the forward declarations.) */
                iron_strbuf_appendf(&ctx->struct_bodies,
                    "IRON_LIST_DECL(%s, %s)\n", em, em);
            }
        }
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            if (ev->payload_count <= 0) continue;
            const char *variant_c = emit_c_user_identifier(ev->name, ctx->arena);
            /* Spelling a payload type may emit its definition (a Map's
             * table, a cell's glue) into struct_bodies: do it before the
             * struct is opened, or it lands inside `typedef struct { `. */
            for (int k = 0; vpt && vpt[j] && k < ev->payload_count; k++)
                if (vpt[j][k]) (void)emit_type_to_c(vpt[j][k], ctx);
            iron_strbuf_appendf(&ctx->struct_bodies,
                                 "typedef struct { ");
            /* Phase 81: Void payload support.
             * Skip any field whose resolved type is IRON_TYPE_VOID so
             * generic ADT instantiations like Result[Void, E] lower to
             * a zero-field payload. If the ENTIRE variant is all-void
             * (e.g., Result.Ok(T) with T=Void), emit a single
             * `char _dummy;` placeholder so the struct body remains a
             * valid C type (zero-field structs are a GNU extension
             * clang flags under -pedantic). */
            int emitted_fields = 0;
            for (int k = 0; k < ev->payload_count; k++) {
                const char *pt = "void*";
                Iron_Type *field_ty = NULL;
                if (vpt && vpt[j] && vpt[j][k]) {
                    field_ty = vpt[j][k];
                    pt = emit_type_to_c(field_ty, ctx);
                }
                if (field_ty && field_ty->kind == IRON_TYPE_VOID) {
                    continue; /* skip Void payload field entirely */
                }
                bool is_boxed = false;
                if (td->type->enu.payload_is_boxed &&
                    td->type->enu.payload_is_boxed[j] &&
                    td->type->enu.payload_is_boxed[j][k]) {
                    is_boxed = true;
                }
                if (emitted_fields > 0) iron_strbuf_appendf(&ctx->struct_bodies, " ");
                if (is_boxed) {
                    iron_strbuf_appendf(&ctx->struct_bodies, "%s *_%d;", pt, k);
                } else {
                    iron_strbuf_appendf(&ctx->struct_bodies, "%s _%d;", pt, k);
                }
                emitted_fields++;
            }
            if (emitted_fields == 0) {
                iron_strbuf_appendf(&ctx->struct_bodies, "char _dummy;");
            }
            iron_strbuf_appendf(&ctx->struct_bodies,
                                 " } %s_%s_data;\n", mangled, variant_c);
        }
        iron_strbuf_appendf(&ctx->struct_bodies, "\n");

        /* Union of payloads */
        iron_strbuf_appendf(&ctx->struct_bodies, "typedef union {\n");
        /* An enum such as `Tree { Empty, Node(Tree, Tree) }` has no tag
         * (emit_enum_is_tagless). Its payload is then the first member of
         * the union, so that `{0}` clears all of it. */
        bool tagless = emit_enum_is_tagless(td->type, NULL, NULL);
        if (!tagless) iron_strbuf_appendf(&ctx->struct_bodies, "    char _dummy;\n");
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            if (ev->payload_count <= 0) continue;
            const char *variant_c = emit_c_user_identifier(ev->name, ctx->arena);
            iron_strbuf_appendf(&ctx->struct_bodies,
                                 "    %s_%s_data %s;\n",
                                 mangled, variant_c, variant_c);
        }
        iron_strbuf_appendf(&ctx->struct_bodies,
                             "} %s_data_t;\n\n", mangled);

        /* The ADT struct */
        iron_strbuf_appendf(&ctx->struct_bodies,
                             "struct %s {\n", mangled);
        if (!tagless)
            iron_strbuf_appendf(&ctx->struct_bodies,
                                 "    %s_Tag tag;\n", mangled);
        iron_strbuf_appendf(&ctx->struct_bodies,
                             "    %s_data_t data;\n", mangled);
        /* A debugger shows the empty variant by its name, and dsymutil
         * keeps only the types that something in the program refers to. The
         * member has no elements and takes no room. */
        if (tagless && iron_lir_emit_debug_build())
            iron_strbuf_appendf(&ctx->struct_bodies, "    %s_Tag tags[0];\n", mangled);
        iron_strbuf_appendf(&ctx->struct_bodies, "};\n\n");
        emit_flush_pending_bodies(ctx, false, mangled);

        /* `==` on the enum: equal tags, then equal payload fields of the
         * active variant. Emitted when every payload type has an equality
         * (numbers, Bool, String, enums); the checker rejects `==` on the
         * others. A boxed payload is the same enum behind a pointer. The
         * comparison that calls itself takes addresses: by value LLVM's loop
         * of it wrote each cell over the caller's operands (#3453). */
        {
            if (iron_type_enum_has_equality(td->type)) {
                Iron_StrBuf eq = iron_strbuf_create(256);
                iron_strbuf_appendf(&eq, "static inline bool %s_eq_at(const %s *a, const %s *b);\n",
                                    mangled, mangled, mangled);
                iron_strbuf_appendf(&eq,
                    "static inline bool %s_eq(%s a, %s b) { return %s_eq_at(&a, &b); }\n"
                    "static inline bool %s_eq_at(const %s *a, const %s *b) {\n"
                    "    if (%s != %s) return false;\n"
                    "    switch (%s) {\n",
                    mangled, mangled, mangled, mangled, mangled, mangled, mangled,
                    emit_enum_tag(ctx, td->type, "(*a)"), emit_enum_tag(ctx, td->type, "(*b)"),
                    emit_enum_tag(ctx, td->type, "(*a)"));
                for (int j = 0; j < ed->variant_count; j++) {
                    Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
                    if (ev->payload_count <= 0) continue;
                    const char *variant_c = emit_c_user_identifier(ev->name, ctx->arena);
                    iron_strbuf_appendf(&eq, "    case %s_TAG_%s:\n        return true",
                                        mangled, variant_c);
                    for (int k = 0; k < ev->payload_count; k++) {
                        Iron_Type *pt = (vpt && vpt[j]) ? vpt[j][k] : NULL;
                        if (!pt || pt->kind == IRON_TYPE_VOID) continue;
                        bool boxed = td->type->enu.payload_is_boxed &&
                                     td->type->enu.payload_is_boxed[j] &&
                                     td->type->enu.payload_is_boxed[j][k];
                        const char *pc = emit_type_to_c(pt, ctx);
                        const char *star = boxed ? "*" : "", *addr = boxed ? "" : "&";
                        if (pt->kind == IRON_TYPE_STRING) {
                            iron_strbuf_appendf(&eq,
                                " && iron_string_equals(&a->data.%s._%d, &b->data.%s._%d)",
                                variant_c, k, variant_c, k);
                        } else if (pt->kind == IRON_TYPE_ENUM && pt->enu.decl &&
                                   pt->enu.decl->has_payloads) {
                            iron_strbuf_appendf(&eq, " && %s_eq_at(%sa->data.%s._%d, %sb->data.%s._%d)",
                                                pc, addr, variant_c, k, addr, variant_c, k);
                        } else {
                            iron_strbuf_appendf(&eq, " && %sa->data.%s._%d == %sb->data.%s._%d",
                                                star, variant_c, k, star, variant_c, k);
                        }
                    }
                    iron_strbuf_appendf(&eq, ";\n");
                }
                iron_strbuf_appendf(&eq, "    default:\n        return true;\n    }\n}\n\n");
                iron_strbuf_appendf(&ctx->struct_bodies, "%s", iron_strbuf_get(&eq));
                iron_strbuf_free(&eq);
            }
        }

        /* Phase 38 + #258: `<Enum>_free` destroys what a value owns:
         * boxed payloads (freed with their own free) and payload fields
         * whose type has drop glue. `<Enum>_drop` is its name for the
         * glue callers (lists, optionals, object fields), and
         * `<Enum>_copied` fixes up a fresh copy's payload fields. */
        bool has_any_boxed = false;
        if (td->type->enu.payload_is_boxed) {
            for (int j2 = 0; j2 < ed->variant_count && !has_any_boxed; j2++) {
                if (!td->type->enu.payload_is_boxed[j2]) continue;
                Iron_EnumVariant *ev2 = (Iron_EnumVariant *)ed->variants[j2];
                for (int k2 = 0; k2 < ev2->payload_count; k2++) {
                    if (td->type->enu.payload_is_boxed[j2][k2]) {
                        has_any_boxed = true;
                        break;
                    }
                }
            }
        }
        if (has_any_boxed) {
            /* `<Enum>_cell(v)`: the cell a payload of the enum itself is kept
             * in. A variant without payload has one cell for the program, in
             * the runtime's table (iron_unit_cells): an empty child of a
             * tree allocates nothing. */
            Iron_StrBuf units = iron_strbuf_create(64);
            for (int j = 0; j < ed->variant_count; j++) {
                Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
                if (ev->payload_count > 0) continue;
                iron_strbuf_appendf(&units, "    case %s_TAG_%s:\n", mangled,
                                    emit_c_user_identifier(ev->name, ctx->arena));
            }
            iron_strbuf_appendf(&ctx->struct_bodies,
                "static inline %s *%s_cell(%s v) {\n", mangled, mangled, mangled);
            /* (The cell of a tagless enum's empty variant is all zero, which
             * is the table's first whatever number the variant has.) */
            if (tagless)
                iron_strbuf_appendf(&ctx->struct_bodies,
                    "    if (%s == %s_TAG_%s && IRON_ZERO_CELL_FITS(%s)) return (%s *)iron_unit_cell(0);\n",
                    emit_enum_tag(ctx, td->type, "v"), mangled,
                    emit_c_user_identifier(((Iron_EnumVariant *)ed->variants[
                        ((Iron_EnumVariant *)ed->variants[0])->payload_count > 0 ? 1 : 0])->name, ctx->arena),
                    mangled, mangled);
            else if (units.len > 0)
                iron_strbuf_appendf(&ctx->struct_bodies,
                    "    switch (v.tag) {\n%s"
                    "        if (IRON_UNIT_CELL_FITS(%s, v.tag)) return (%s *)iron_unit_cell((unsigned)v.tag);\n"
                    "        break;\n"
                    "    default: break;\n    }\n",
                    iron_strbuf_get(&units), mangled, mangled);
            iron_strbuf_appendf(&ctx->struct_bodies,
                "    %s *cell = (%s *)iron_small_alloc(sizeof(%s));\n"
                "    if (!cell) iron_oom_abort(\"enum payload\");\n"
                "    *cell = v;\n    return cell;\n}\n\n",
                mangled, mangled, mangled);
            iron_strbuf_free(&units);
        }
        for (int pass = 0; pass < 2; pass++) {
            bool drop = pass == 0;
            if (drop ? !(has_any_boxed || enum_needs_glue(ctx, td->type, false))
                     : !enum_needs_glue(ctx, td->type, true))
                continue;
            /* Field statements first: ensuring a payload type's glue
             * lands it in lifted_funcs, which renders after this, so
             * each callee gets a prototype here. */
            Iron_StrBuf body = iron_strbuf_create(256);
            Iron_StrBuf protos = iron_strbuf_create(64);
            /* `<Enum>_cell_free(v)`: the drop of a value that is in a cell,
             * and the free of the cell. When no code of the program runs on
             * the way, nothing reads the cell once a child has ended, so
             * the children's pointers are not cleared. */
            bool cell_quiet = !iron_lir_drop_runs_code(ctx->module, td->type) &&
                              !emit_type_drop_part(ctx, td->type);
            Iron_StrBuf cell_body = iron_strbuf_create(256);
            for (int j2 = 0; j2 < ed->variant_count; j2++) {
                Iron_EnumVariant *ev2 = (Iron_EnumVariant *)ed->variants[j2];
                const char *variant_c = emit_c_user_identifier(ev2->name, ctx->arena);
                Iron_StrBuf arm = iron_strbuf_create(64);
                Iron_StrBuf cell_arm = iron_strbuf_create(64);
                size_t cell_from = 0;
                for (int k2 = 0; k2 < ev2->payload_count; k2++) {
                    bool boxed = td->type->enu.payload_is_boxed &&
                                 td->type->enu.payload_is_boxed[j2] &&
                                 td->type->enu.payload_is_boxed[j2][k2];
                    if (boxed) {
                        if (drop) {
                            iron_strbuf_appendf(&cell_arm, "%s", iron_strbuf_get(&arm) + cell_from);
                            iron_strbuf_appendf(&cell_arm,
                                "        if (!iron_is_unit_cell(v->data.%s._%d)) %s_cell_free(v->data.%s._%d);\n",
                                variant_c, k2, mangled, variant_c, k2);
                            iron_strbuf_appendf(&arm,
                                "        if (!iron_is_unit_cell(v->data.%s._%d)) %s_cell_free(v->data.%s._%d);\n"
                                "        v->data.%s._%d = NULL;\n",
                                variant_c, k2, mangled, variant_c, k2, variant_c, k2);
                            cell_from = arm.len;
                        } else {
                            /* A copy owns its own boxes: the copy of a
                             * recursive value shared them with the original
                             * and both freed them. */
                            iron_strbuf_appendf(&arm,
                                "        if (!iron_is_unit_cell(v->data.%s._%d)) {\n"
                                "          %s *nb = %s_cell(*v->data.%s._%d);\n"
                                "          %s_copied(nb); v->data.%s._%d = nb; }\n",
                                variant_c, k2, mangled, mangled, variant_c, k2, mangled,
                                variant_c, k2);
                        }
                        continue;
                    }
                    Iron_Type *pt = (vpt && vpt[j2]) ? vpt[j2][k2] : NULL;
                    if (!pt || pt->kind == IRON_TYPE_VOID) continue;
                    char lv[200];
                    snprintf(lv, sizeof(lv), "v->data.%s._%d", variant_c, k2);
                    size_t before = arm.len;
                    emit_elem_lifecycle_stmt(ctx, &arm, pt, lv, drop);
                    /* (what ended is not read by the code a later payload
                     * runs, #2805) */
                    bool later = false;
                    for (int k3 = k2 + 1; drop && k3 < ev2->payload_count && !later; k3++)
                        later = vpt && vpt[j2] && vpt[j2][k3] &&
                                iron_lir_drop_runs_code(ctx->module, vpt[j2][k3]);
                    if (later && arm.len > before)
                        emit_part_left(ctx, &arm, pt, lv);
                    bool box_payload = pt->kind == IRON_TYPE_OBJECT && pt->object.decl &&
                                       pt->object.decl->name && pt->object.elem &&
                                       strcmp(pt->object.decl->name, "Box") == 0;
                    if (arm.len > before && box_payload) {
                        /* A Box payload is released by its own _free, which
                         * emit_ensure_box defines after the enum (#1313). */
                        const char *pc = emit_type_to_c(pt, ctx);
                        if (drop)
                            iron_strbuf_appendf(&protos, "static void %s_free(%s *box);\n", pc, pc);
                    } else if (arm.len > before && !iron_type_is_shared_handle(pt) &&
                        /* (a lock's helpers are declared with its type) */
                        (pt->kind == IRON_TYPE_OBJECT || pt->kind == IRON_TYPE_INTERFACE ||
                         pt->kind == IRON_TYPE_TUPLE ||
                         pt->kind == IRON_TYPE_NULLABLE ||
                         (pt->kind == IRON_TYPE_ARRAY && pt->array.is_bounded))) {
                        const char *pc = emit_type_to_c(pt, ctx);
                        iron_strbuf_appendf(&protos, "static void %s_%s(%s *self);\n",
                                            pc, drop ? "drop" : "copied", pc);
                    } else if (arm.len > before && pt->kind == IRON_TYPE_ARRAY &&
                               pt->array.size < 0 && !pt->array.is_bounded) {
                        /* A list payload whose element type is declared
                         * after this enum (an object that holds the enum,
                         * `enum J { Obj([Member]) }` with `Member { v: J }`)
                         * has its IRON_LIST_DECL emitted later: declare the
                         * one lifecycle function the glue calls. */
                        const char *lc = emit_type_to_c(pt, ctx);
                        if (drop) {
                            iron_strbuf_appendf(&protos, "void %s_free(%s *self);\n", lc, lc);
                        } else {
                            iron_strbuf_appendf(&protos, "%s %s_clone(const %s *src);\n",
                                                lc, lc, lc);
                        }
                    }
                }
                iron_strbuf_appendf(&cell_arm, "%s", iron_strbuf_get(&arm) + cell_from);
                if (arm.len > 0) {
                    iron_strbuf_appendf(&body, "    case %s_TAG_%s:\n%s        break;\n",
                                        mangled, variant_c, iron_strbuf_get(&arm));
                    iron_strbuf_appendf(&cell_body, "    case %s_TAG_%s:\n%s        break;\n",
                                        mangled, variant_c, iron_strbuf_get(&cell_arm));
                }
                iron_strbuf_free(&arm);
                iron_strbuf_free(&cell_arm);
            }
            iron_strbuf_appendf(&ctx->struct_bodies, "%s", iron_strbuf_get(&protos));
            if (drop && has_any_boxed) {
                iron_strbuf_appendf(&ctx->struct_bodies,
                    "static void %s_free(%s *v);\nstatic void %s_cell_free(%s *v) {\n",
                    mangled, mangled, mangled, mangled);
                if (cell_quiet)
                    iron_strbuf_appendf(&ctx->struct_bodies,
                        "    if (!v) return;\n"
                        "    if (!iron_match_park_as(v, sizeof(*v), _Alignof(__typeof__(*v)), \"%s\")) {\n"
                        "    switch (%s) {\n%s    default: break;\n    }\n    }\n", mangled,
                        emit_enum_tag(ctx, td->type, "(*v)"), iron_strbuf_get(&cell_body));
                else
                    iron_strbuf_appendf(&ctx->struct_bodies, "    %s_free(v);\n", mangled);
                iron_strbuf_appendf(&ctx->struct_bodies, "    iron_small_free(v, sizeof(*v));\n}\n");
            }
            if (drop) {
                bool noted = iron_lir_drop_runs_code(ctx->module, td->type);
                iron_strbuf_appendf(&ctx->struct_bodies,
                    "static void %s_free(%s *v) {\n"
                    "    if (!v) return;\n"
                    /* With an object that has a `drop` block in it, inside
                     * the element a round of a `for` loop guards: not
                     * parked for an arm or an operation, whose end would
                     * run the block under the round (#2382). */
                    "%s"
                    "    if (iron_match_park_as(v, sizeof(*v), _Alignof(__typeof__(*v)), \"%s\")) return;\n"
                    "%s%s%s"
                    "    switch (%s) {\n%s    default: break;\n    }\n%s}\n"
                    "static void %s_drop(%s *v) { %s_free(v); }\n\n",
                    mangled, mangled,
                    emit_type_drop_part(ctx, td->type) ? "    IRON_LENT_ROUND_CHECK(v, sizeof(*v));\n" : "",
                    mangled,
                    noted ? "    IRON_ENDING_ENTER(v, \"" : "", noted ? mangled : "", noted ? "\");\n" : "",
                    emit_enum_tag(ctx, td->type, "(*v)"), iron_strbuf_get(&body),
                    noted ? "    IRON_ENDING_LEAVE();\n" : "",
                    mangled, mangled, mangled);
            } else {
                iron_strbuf_appendf(&ctx->struct_bodies,
                    "static void %s_copied(%s *v) {\n"
                    "    switch (%s) {\n%s    default: break;\n    }\n}\n\n",
                    mangled, mangled, emit_enum_tag(ctx, td->type, "(*v)"), iron_strbuf_get(&body));
            }
            iron_strbuf_free(&body);
            iron_strbuf_free(&cell_body);
            iron_strbuf_free(&protos);
        }
        emit_struct_written(ctx, mangled);
        /* The enum is complete and its glue emitted: the list of itself
         * can be implemented now (also when no list literal asks for it). */
        if (self_list) emit_ensure_enum_list(ctx, td->type);
    } else {
        /* Plain enum: emit unchanged typedef enum */
        iron_strbuf_appendf(&ctx->enum_defs, "typedef enum %s {\n", mangled);
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            const char *variant_c = emit_c_user_identifier(ev->name, ctx->arena);
            if (ev->has_explicit_value) {
                iron_strbuf_appendf(&ctx->enum_defs, "    %s_%s = %d",
                                     mangled, variant_c, ev->explicit_value);
            } else {
                iron_strbuf_appendf(&ctx->enum_defs, "    %s_%s",
                                     mangled, variant_c);
            }
            if (j < ed->variant_count - 1) {
                iron_strbuf_appendf(&ctx->enum_defs, ",");
            }
            iron_strbuf_appendf(&ctx->enum_defs, "\n");
        }
        iron_strbuf_appendf(&ctx->enum_defs, "} %s;\n\n", mangled);
    }

    /* `{e}` prints an enum value as its variant name. The name function
     * goes with the definition; interpolation calls it through
     * <Enum>_name(v) for plain enums and <Enum>_name(v.tag) for ADTs. */
    {
        Iron_StrBuf *nsb = ed->has_payloads ? &ctx->struct_bodies : &ctx->enum_defs;
        iron_strbuf_appendf(nsb, "static const char *%s_name(%s%s v) {\n    switch ((int)v) {\n",
                            mangled, mangled, ed->has_payloads ? "_Tag" : "");
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            const char *variant_c = emit_c_user_identifier(ev->name, ctx->arena);
            iron_strbuf_appendf(nsb, "    case %s_%s%s: return \"%s\";\n",
                                mangled, ed->has_payloads ? "TAG_" : "", variant_c, ev->name);
        }
        iron_strbuf_appendf(nsb, "    default: return \"?\";\n    }\n}\n\n");
    }
}

/* Whether a value of resolved type t, stored inline, holds an interface
 * union: directly, through an optional, a fixed array or a tuple, or as an
 * object or ADT enum already known to (needs_iface). */
static bool resolved_embeds_iface(IronLIR_Module *module, const bool *needs_iface,
                                  const Iron_Type *t, int depth) {
    if (!t || depth > 12) return false;
    if (t->kind == IRON_TYPE_INTERFACE) return true;
    if (t->kind == IRON_TYPE_NULLABLE)
        return resolved_embeds_iface(module, needs_iface, t->nullable.inner, depth + 1);
    if (t->kind == IRON_TYPE_ARRAY)
        return t->array.size >= 0 &&
               resolved_embeds_iface(module, needs_iface, t->array.elem, depth + 1);
    if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (resolved_embeds_iface(module, needs_iface, t->tuple.elem_types[i], depth + 1))
                return true;
        return false;
    }
    if (t->kind != IRON_TYPE_OBJECT && t->kind != IRON_TYPE_ENUM) return false;
    const char *name = t->kind == IRON_TYPE_OBJECT
        ? (t->object.decl ? t->object.decl->name : NULL)
        : (t->enu.mangled_name ? t->enu.mangled_name
                               : (t->enu.decl ? t->enu.decl->name : NULL));
    int idx = name ? find_ir_type_decl_idx(module, name) : -1;
    return idx >= 0 && needs_iface[idx];
}

/* Which implementors the union of an interface keeps behind a pointer: when
 * the largest is over 64 bytes and over twice the smallest, each one of that
 * size, so that the small ones do not carry its padding. Decided for every
 * interface before the first type is written: the drop and copy glue of an
 * interface value, its wrapping and its reads all ask, and a field of an
 * earlier type can need the glue ahead of the union (#2773). */
static void record_indirect_variants(EmitCtx *ctx, Iron_IfaceEntry *entry) {
    int smallest_size = 999999, largest_size = 0;
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl = &entry->impls[j];
        if (!impl->is_alive || !impl->decl) continue;
        int sz = emit_estimate_type_size(impl->decl);
        if (sz < smallest_size) smallest_size = sz;
        if (sz > largest_size)  largest_size = sz;
    }
    if (largest_size <= 2 * smallest_size || largest_size <= 64) return;
    const char *iface_mangled = emit_mangle_name(entry->iface_name, ctx->arena);
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl = &entry->impls[j];
        if (!impl->is_alive || !impl->decl) continue;
        int sz = emit_estimate_type_size(impl->decl);
        if (sz <= 2 * smallest_size || sz <= 64) continue;
        char ikey_buf[512];
        snprintf(ikey_buf, sizeof(ikey_buf), "%s:%s", iface_mangled, impl->type_name);
        const char *ikey_str = iron_arena_strdup(ctx->arena, ikey_buf, strlen(ikey_buf));
        if (!ikey_str) iron_oom_abort("emit_structs.c:record_indirect_variants key");
        shput(ctx->indirect_variants, ikey_str, true);
    }
}

/* What is asked before the value of type `t` that `p` points at is written
 * over by a function of the interface (`<I>_store_ref`), as emit_instr asks
 * it where an assignment is written out: whether a view reads bytes that lie
 * in the value (#3081) and, where it holds an interface value, whether a
 * call uses that (#2849). The pointers into that one end (#2105). */
static void emit_replaced_before(Iron_StrBuf *sb, EmitCtx *ctx, const Iron_Type *t,
                                 const char *p, bool holds_iface) {
    char lv[64];
    snprintf(lv, sizeof(lv), "(*%s)", p);
    if (emit_may_run_under_view_pin(ctx)) emit_view_rows_check(sb, 1, ctx, p, "1", t, lv, 0, 0);
    if (holds_iface)
        iron_strbuf_appendf(sb, "  IRON_RECV_PIN_CHECK_IN(%s, sizeof(*%s)); IRON_PAYLOAD_REPLACED(%s);\n", p, p, p);
}

/* And once it is written: the pointers to elements a bounded vector in it
 * no longer has, or to the value of an optional that is null now, end
 * (#2848, #2995), and no view may read more elements than such a vector
 * has (#3167). */
static void emit_replaced_after(Iron_StrBuf *sb, EmitCtx *ctx, const Iron_Type *t,
                                const char *p, bool emptied) {
    char lv[64];
    snprintf(lv, sizeof(lv), "(*%s)", p);
    if (emptied) iron_strbuf_appendf(sb, "  IRON_PLACE_WRITTEN(%s, sizeof(*%s));\n", p, p);
    if (!emit_may_run_under_view_pin(ctx) || !emit_view_left_check(NULL, 0, ctx, t, lv, 0)) return;
    iron_strbuf_appendf(sb, "  if (atomic_load_explicit(&iron_view_pin_count, memory_order_relaxed)) {\n");
    emit_view_left_check(sb, 2, ctx, t, lv, 0);
    iron_strbuf_appendf(sb, "  }\n");
}

/* An interface's tagged union with its constructors and reference
 * helpers, its split collection and its reduced-storage constructors.
 * Each live implementor's struct is complete by now: the dependency walk
 * puts them first (ir_topo_visit_iface). */
static void emit_iface_union(EmitCtx *ctx, Iron_IfaceEntry *entry) {
    /* An interface with no (live) implementor still needs its type
     * and dispatch functions: it can be a parameter type, and code
     * using it must compile even though no value of it can exist. */

    const char *iface_mangled = emit_mangle_name(entry->iface_name, ctx->arena);
    Iron_StrBuf *sb = &ctx->struct_bodies;

    /* Forward declaration */
    iron_strbuf_appendf(&ctx->forward_decls,
                         "typedef struct %s %s;\n", iface_mangled, iface_mangled);

    /* Tag enum — canonical alphabetical order */
    iron_strbuf_appendf(sb, "typedef enum %s_Tag {\n", iface_mangled);
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl = &entry->impls[j];
        if (!impl->is_alive) continue;
        const char *impl_c = emit_c_user_identifier(impl->type_name, ctx->arena);
        iron_strbuf_appendf(sb, "    %s_TAG_%s = %d,\n",
                             iface_mangled, impl_c, impl->tag);
    }
    if (entry->alive_count == 0)
        iron_strbuf_appendf(sb, "    %s_TAG__NONE = 0,\n", iface_mangled);
    iron_strbuf_appendf(sb, "} %s_Tag;\n\n", iface_mangled);

    /* Union of concrete types */
    iron_strbuf_appendf(sb, "typedef union {\n");
    iron_strbuf_appendf(sb, "    char _dummy;\n");
    iron_strbuf_appendf(sb, "    void *_iron_source;\n");
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl = &entry->impls[j];
        if (!impl->is_alive) continue;
        const char *impl_mangled = emit_mangle_name(impl->type_name, ctx->arena);
        const char *impl_c = emit_c_user_identifier(impl->type_name, ctx->arena);
        char ikey[512];
        snprintf(ikey, sizeof(ikey), "%s:%s", iface_mangled, impl->type_name);
        bool is_indirect = (shgeti(ctx->indirect_variants, ikey) >= 0);
        if (is_indirect) {
            iron_strbuf_appendf(sb, "    %s *%s;\n", impl_mangled, impl_c);
        } else {
            iron_strbuf_appendf(sb, "    %s %s;\n", impl_mangled, impl_c);
        }
    }
    iron_strbuf_appendf(sb, "} %s_data_t;\n\n", iface_mangled);

    /* The tagged union struct */
    iron_strbuf_appendf(sb, "struct %s {\n", iface_mangled);
    iron_strbuf_appendf(sb, "    %s_Tag tag;\n", iface_mangled);
    iron_strbuf_appendf(sb, "    %s_data_t data;\n", iface_mangled);
    iron_strbuf_appendf(sb, "};\n\n");
    /* The optionals and tuples holding the union, declared ahead of it for
     * an implementor that holds [I?] or Map[K, (I, Int)] (#1309). */
    emit_flush_pending_bodies(ctx, false, iface_mangled);

    /* Wrapping constructors: ConcreteType -> Interface tagged union */
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *impl = &entry->impls[j];
        if (!impl->is_alive) continue;
        const char *impl_mangled = emit_mangle_name(impl->type_name, ctx->arena);
        const char *impl_c = emit_c_user_identifier(impl->type_name, ctx->arena);

        /* Check if this variant uses pointer indirection */
        char ikey[512];
        snprintf(ikey, sizeof(ikey), "%s:%s", iface_mangled, impl->type_name);
        bool is_indirect = (shgeti(ctx->indirect_variants, ikey) >= 0);

        if (is_indirect) {
            /* Large variant: heap-allocate and store pointer */
            iron_strbuf_appendf(sb,
                "static inline %s %s_from_%s(%s val) {\n"
                "    %s result;\n"
                "    result.tag = %s_TAG_%s;\n"
                "    result.data.%s = (%s *)iron_mem_alloc(sizeof(%s));\n"
                "    *result.data.%s = val;\n"
                "    return result;\n"
                "}\n\n",
                iface_mangled, iface_mangled, impl_c, impl_mangled,
                iface_mangled,
                iface_mangled, impl_c,
                impl_c, impl_mangled, impl_mangled,
                impl_c);
        } else {
            /* Small variant: inline storage (original behavior) */
            iron_strbuf_appendf(sb,
                "static inline %s %s_from_%s(%s val) {\n"
                "    %s result;\n"
                "    result.tag = %s_TAG_%s;\n"
                "    result.data.%s = val;\n"
                "    return result;\n"
                "}\n\n",
                iface_mangled, iface_mangled, impl_c, impl_mangled,
                iface_mangled,
                iface_mangled, impl_c,
                impl_c);
        }

    }

    bool lent_rows = shgeti(ctx->iface_elem_lent, iface_mangled) >= 0;
    if (lent_rows) {
        iron_strbuf_appendf(sb, "static inline %s %s_project_row(IronIfaceRow *row);\n"
            "static inline void %s_assign_row(IronIfaceRow *row, %s value);\n",
            iface_mangled, iface_mangled, iface_mangled, iface_mangled);
    }
    /* A var-interface argument can refer directly to a concrete
     * object. Only the call's temporary descriptor has the ref tag.
     * Reading the interface as a value produces an ordinary union. */
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *im = &entry->impls[j];
        if (!im->is_alive) continue;
        const char *type = emit_mangle_name(im->type_name, ctx->arena);
        const char *member = emit_c_user_identifier(im->type_name, ctx->arena);
        char key[512];
        snprintf(key, sizeof(key), "%s:%s", iface_mangled, im->type_name);
        bool boxed = shgeti(ctx->indirect_variants, key) >= 0;
        /* An implementor some list keeps in columns may be given as a
         * row of such a list (#2924): the address `_ref_` yields is then
         * the name of the row, and the value is read, assigned and
         * released in the columns (declared here, defined with the list). */
        const char *cols = emit_object_in_columns(ctx, im->type_name);
        if (cols)
            iron_strbuf_appendf(sb, "static inline %s Iron_List_%s_read_ref(%s *p);\n"
                "static inline void Iron_List_%s_replace_ref(%s *p, %s value, int what);\n"
                "static inline %s *Iron_List_%s_fresh_ref(%s *p);\n"
                "static inline bool Iron_List_%s_lent_replaced(const %s *p);\n",
                cols, cols, cols, cols, cols, cols, cols, cols, cols, cols, cols);
        /* An element lent by its position is read where its list keeps
         * it: the descriptor holds the list and the position, no payload. */
        iron_strbuf_appendf(sb, "static inline %s *%s_ref_%s(%s *p) {", type, iface_mangled, member, iface_mangled);
        if (lent_rows)
            iron_strbuf_appendf(sb, " if (p->tag == IRON_IFACE_ROW) return (%s *)%s_project_row("
                "p->data._iron_source).data._iron_source;", type, iface_mangled);
        iron_strbuf_appendf(sb,
            " return p->tag & IRON_IFACE_REF ? (%s *)p->data._iron_source : %sp->data.%s; }\n",
            type, boxed ? "" : "&", member);
    }
    /* The value behind a place that may be a descriptor (a row of its
     * list, the object of a concrete type a `var` parameter was bound to,
     * an element a method is running on, #2473), for a reader that owns
     * nothing of it, as the load of a variable does: whoever keeps the
     * value copies it. An implementor kept by pointer is pointed at where
     * it lies: a block made for it here was freed by nobody (#2051). */
    iron_strbuf_appendf(sb, "static inline %s %s_read_ref(%s *p) { ",
                        iface_mangled, iface_mangled, iface_mangled);
    if (lent_rows) iron_strbuf_appendf(sb, "%s resolved; if (p->tag == IRON_IFACE_ROW) { "
        "resolved = %s_project_row(p->data._iron_source); p = &resolved; } ", iface_mangled, iface_mangled);
    iron_strbuf_appendf(sb, "switch ((unsigned)p->tag) {\n");
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *im = &entry->impls[j];
        if (!im->is_alive) continue;
        const char *member = emit_c_user_identifier(im->type_name, ctx->arena);
        char key[512];
        snprintf(key, sizeof(key), "%s:%s", iface_mangled, im->type_name);
        const char *cols = emit_object_in_columns(ctx, im->type_name);
        char at[700];
        if (cols) snprintf(at, sizeof(at), "Iron_List_%s_fresh_ref(%s_ref_%s(p))", cols, iface_mangled, member);
        else snprintf(at, sizeof(at), "%s_ref_%s(p)", iface_mangled, member);
        if (shgeti(ctx->indirect_variants, key) >= 0)
            iron_strbuf_appendf(sb, "case IRON_IFACE_REF | %s_TAG_%s: return (%s){ .tag = %s_TAG_%s, .data.%s = %s };\n",
                                iface_mangled, member, iface_mangled, iface_mangled, member, member, at);
        else
            iron_strbuf_appendf(sb, "case IRON_IFACE_REF | %s_TAG_%s: return %s_from_%s(*%s);\n",
                                iface_mangled, member, iface_mangled, member, at);
    }
    iron_strbuf_appendf(sb, "default: return *p; } }\n");
    iron_strbuf_appendf(sb, "static inline void %s_store_ref(%s *p, %s value) { IRON_RECV_PIN_CHECK(p); ",
                        iface_mangled, iface_mangled, iface_mangled);
    if (lent_rows) iron_strbuf_appendf(sb, "if (p->tag == IRON_IFACE_ROW) { "
        "%s_assign_row(p->data._iron_source, value); return; } ", iface_mangled);
    iron_strbuf_appendf(sb, "switch ((unsigned)p->tag) {\n");
    for (int j = 0; j < entry->impl_count; j++) {
        Iron_IfaceImpl *im = &entry->impls[j];
        if (!im->is_alive) continue;
        const char *member = emit_c_user_identifier(im->type_name, ctx->arena);
        const char *cols = emit_object_in_columns(ctx, im->type_name);
        iron_strbuf_appendf(sb, "case IRON_IFACE_REF | %s_TAG_%s: "
            "if (value.tag != %s_TAG_%s) iron_panic_iface_rebound(IRON_SITE, \"%s\", \"%s\"); ",
            iface_mangled, member, iface_mangled, member, entry->iface_name, im->type_name);
        /* The object of a concrete type the parameter was bound to is
         * replaced where it lies: a running call may read a copy of it,
         * or of an object declared `nocopy` in it, as for an assignment
         * of the place by its name (`$lent_changed_whole`, #2938). */
        if (emit_impl_lent_single(ctx, im)) {
            /* (one that left its array by value was asked for by the
             * assignment, `$lent_changed_ends`, #3234) */
            if (cols)
                iron_strbuf_appendf(sb, "if (IRON_LENT_GUARDS() && "
                                        "Iron_List_%s_lent_replaced(%s_ref_%s(p))) iron_lent_changed_panic(); ",
                                    cols, iface_mangled, member);
            else
                iron_strbuf_appendf(sb, "IRON_LENT_REPLACE_CHECK(%s_ref_%s(p), sizeof(*%s_ref_%s(p))); ",
                                    iface_mangled, member, iface_mangled, member);
        }
        /* It is written over as an assignment of the place by its name
         * writes over it, and the same is asked: of a call that uses an
         * interface value in it, of the pointers into it and of the views
         * of it, before the write and after it (#3823). */
        Iron_Type own = { .kind = IRON_TYPE_OBJECT };
        own.object.decl = im->decl;
        const Iron_Type *obj = im->decl ? &own : NULL;
        bool holds_iface = iron_type_stores_interface(obj), emptied = iron_type_stores_emptied(obj);
        if (cols) {
            iron_strbuf_appendf(sb, "Iron_List_%s_replace_ref(%s_ref_%s(p), *%s_ref_%s(&value), %d); ",
                                cols, iface_mangled, member, iface_mangled, member,
                                (holds_iface ? 1 : 0) | (emptied ? 2 : 0));
        } else {
            iron_strbuf_appendf(sb, "{ %s *_o = %s_ref_%s(p);\n",
                                emit_mangle_name(im->type_name, ctx->arena), iface_mangled, member);
            emit_replaced_before(sb, ctx, obj, "_o", holds_iface);
            iron_strbuf_appendf(sb, "  *_o = *%s_ref_%s(&value);\n", iface_mangled, member);
            emit_replaced_after(sb, ctx, obj, "_o", emptied);
            iron_strbuf_appendf(sb, "} ");
        }
        /* The object moved out of the cell of the new value, which the
         * place has no use for (#2478). */
        char key[512];
        snprintf(key, sizeof(key), "%s:%s", iface_mangled, im->type_name);
        if (shgeti(ctx->indirect_variants, key) >= 0)
            iron_strbuf_appendf(sb, "iron_mem_free(value.data.%s); ", member);
        iron_strbuf_appendf(sb, "return;\n");
    }
    /* The value itself is replaced: the pointers made into its payload
     * end (#2105). A value that refers to a concrete object keeps its
     * implementor, and an element lent by position is replaced by its
     * list's set. */
    Iron_Type whole = { .kind = IRON_TYPE_INTERFACE };
    whole.interface.decl = entry->iface_decl;
    iron_strbuf_appendf(sb, "default:\n");
    emit_replaced_before(sb, ctx, &whole, "p", false);
    iron_strbuf_appendf(sb, "  IRON_PAYLOAD_REPLACED(p); *p = value;\n");
    emit_replaced_after(sb, ctx, &whole, "p", true);
    iron_strbuf_appendf(sb, "} }\n");

    /* Phase 52-03: Split collection emission (delegated to emit_split) */
    emit_split_collection_for_iface(ctx, iface_mangled, entry, false);

    /* Phase 57: Reduced-storage sibling constructors.
     *
     * These MUST be emitted after emit_split_collection_for_iface()
     * because that helper populates BOTH ctx->reduced_storage_types
     * AND ctx->soa_types, AND emits the Iron_<Type>_Stor typedef that
     * these siblings reference. All three must exist before this loop
     * runs.
     *
     * The sibling is needed whenever the split collection's per-type
     * sub-array stores the reduced Iron_<Type>_Stor variant rather than
     * the full Iron_<Type>. That happens in TWO independent cases:
     *
     *   (a) Phase 48 picked SoA layout for this (iface, impl) pair --
     *       per-field arrays plus a stor view; soa_types is set.
     *
     *   (b) Phase 48 dead-field elimination removed at least one field
     *       even on the AoS path -- emit_split.c emits
     *       <Type>_Stor *items instead of <Type> *items, and
     *       reduced_storage_types is set. SoA need not be active for
     *       this case to trigger.
     *
     * Both cases share the same problem: the fused per-type loop in
     * emit_fusion.c indexes the sub-array and wraps the element into
     * an Iron_<Iface>, but the existing _from_<Type> constructor takes
     * the full Iron_<Type>. So we emit a sibling _from_<Type>_Stor:
     *
     *   - copies every alive (non-dead-eliminated) field from stor
     *     into the matching slot of the full Iron_<Type> inside
     *     u.data.<type>
     *   - widens any Phase 50 VRC-narrowed alive field via an
     *     explicit (int64_t) cast on the copy
     *   - zero-initializes every dead field (safe per Phase 48
     *     dead-field elimination -- those fields are unread through
     *     the interface and never observed by user code)
     *
     * The sibling is skipped for pointer-indirect variants because
     * the indirect path stores full structs through malloc; no
     * Iron_<Type>_Stor exists for them.
     *
     * Note: the plan (57-01) framed the trigger as ctx->soa_types,
     * but the actual storage selection in emit_split.c lines 343-353
     * uses ctx->reduced_storage_types -- which is a SUPERSET of SoA
     * (it's also set on AoS+dead-fields). The bug therefore manifests
     * for AoS+dead-fields fused chains too (e.g. when a fused .map.sum
     * is the only thing accessing the collection so layout_select sees
     * no for_pre loop and falls through to AoS, but dead-field elim
     * still triggers reduced storage). Triggering on
     * reduced_storage_types fixes both the documented SoA case and
     * the previously-undocumented AoS+dead-fields case.
     */
    {
        for (int j57 = 0; j57 < entry->impl_count; j57++) {
            Iron_IfaceImpl *impl57 = &entry->impls[j57];
            if (!impl57->is_alive) continue;
            if (!impl57->decl) continue;

            const char *impl_mangled57 = emit_mangle_name(
                impl57->type_name, ctx->arena);
            const char *impl_c57 = emit_c_user_identifier(impl57->type_name,
                                                          ctx->arena);

            /* Skip pointer-indirect variants: no reduced storage exists. */
            char ikey57[512];
            snprintf(ikey57, sizeof(ikey57), "%s:%s",
                     iface_mangled, impl57->type_name);
            bool is_indirect57 =
                (shgeti(ctx->indirect_variants, ikey57) >= 0);
            if (is_indirect57) continue;

            /* Emit sibling for any (iface, impl) pair whose per-type
             * sub-array stores Iron_<Type>_Stor. That includes both
             * SoA-selected pairs (soa_types set) and AoS pairs whose
             * dead-field elimination triggered reduced storage
             * (reduced_storage_types set). reduced_storage_types is
             * a SUPERSET of the soa_types case. */
            bool is_reduced57 = emit_split_impl_is_reduced(
                ctx, iface_mangled, impl57->type_name);
            if (!is_reduced57) continue;

            Iron_ObjectDecl *od57 = impl57->decl;
            iron_strbuf_appendf(sb,
                "static inline %s %s_from_%s_Stor(%s_Stor val) {\n"
                "    %s u;\n"
                "    u.tag = %s_TAG_%s;\n",
                iface_mangled, iface_mangled, impl_c57,
                impl_mangled57,
                iface_mangled,
                iface_mangled, impl_c57);

            for (int fi = 0; fi < od57->field_count; fi++) {
                /* PROT-03 unenumerated bonus (AUDIT-01 M-severity sibling
                 * of rows 27/29/30): loop-bound + non-NULL assert before
                 * the Iron_Field cast in the Phase 57 split-collection
                 * from-Stor constructor emitter. */
                assert(fi >= 0 && fi < od57->field_count);
                assert(od57->fields[fi] != NULL);
                Iron_Field *f57 = (Iron_Field *)od57->fields[fi];

                /* Alive = the list stores this field (the answer the
                 * reduced struct was declared with) */
                bool any_used57 = iron_layout_is_field_used(&ctx->layout,
                        impl57->type_name, f57->name);

                if (any_used57) {
                    /* Phase 50: widen VRC-compressed fields on copy */
                    const char *narrowed57 = iron_vr_get_narrowed_type(
                        &ctx->value_range, impl57->type_name, f57->name);
                    if (narrowed57) {
                        iron_strbuf_appendf(sb,
                            "    u.data.%s.%s = (int64_t)val.%s;\n",
                            emit_c_user_identifier(impl57->type_name, ctx->arena),
                            emit_c_user_identifier(f57->name, ctx->arena),
                            emit_c_user_identifier(f57->name, ctx->arena));
                    } else {
                        iron_strbuf_appendf(sb,
                            "    u.data.%s.%s = val.%s;\n",
                            emit_c_user_identifier(impl57->type_name, ctx->arena),
                            emit_c_user_identifier(f57->name, ctx->arena),
                            emit_c_user_identifier(f57->name, ctx->arena));
                    }
                } else {
                    /* Dead field: zero-init (safe per Phase 48 elimination) */
                    iron_strbuf_appendf(sb,
                        "    u.data.%s.%s = 0;\n",
                        emit_c_user_identifier(impl57->type_name, ctx->arena),
                        emit_c_user_identifier(f57->name, ctx->arena));
                }
            }

            iron_strbuf_appendf(sb,
                "    return u;\n"
                "}\n\n");
        }

    }

    /* The table functions an implementor's Map[K, I] field waited for. */
    char *done = iron_arena_strdup(ctx->arena, iface_mangled, strlen(iface_mangled));
    if (!done) iron_oom_abort("emit_structs.c:emit_iface_union emitted_unions");
    shput(ctx->emitted_unions, done, true);
    emit_flush_pending_tables(ctx, false);
}

/* Holds that yield the value an operation is given (#2088): once the
 * variants kept behind a pointer are known, a hold whose interface has no
 * such cell in reach goes back to handing over the value read from the
 * place, and the C of its call is what it was. Run after emit_type_decls,
 * before anything looks at the functions. */
/* The name of the glue a call names, NULL for any other instruction. */
static const char *settle_glue_name(const IronLIR_Func *fn, const IronLIR_Instr *in) {
    if (!in || in->kind != IRON_LIR_CALL || in->call.func_decl) return NULL;
    IronLIR_ValueId f = in->call.func_ptr;
    if (f == IRON_LIR_VALUE_INVALID || f >= (IronLIR_ValueId)arrlen(fn->value_table) ||
        !fn->value_table[f] || fn->value_table[f]->kind != IRON_LIR_FUNC_REF)
        return NULL;
    return fn->value_table[f]->func_ref.func_name;
}

/* The guards on the bytes a lent value lies in (`$lent_guard(place, key)`,
 * #2390) that have nothing to guard: hir_to_lir lowers one for a value
 * that holds an interface value, whose implementors are known here. Such
 * a guard is taken out with its ends, so the C of the operation is what
 * it was. */
static void settle_lent_guards(EmitCtx *ctx, IronLIR_Func *fn) {
    struct { IronLIR_ValueId key; bool value; } *idle = NULL;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            const char *n = settle_glue_name(fn, in);
            if (!n || strcmp(n, "$lent_guard") != 0 || in->call.arg_count < 2) continue;
            Iron_Type *gt = emit_get_value_type(fn, in->call.args[0]);
            if (gt && gt->kind == IRON_TYPE_VIEW) continue;     /* (a record alone, #3688) */
            /* (the object behind a handle or a pointer the place names) */
            if (gt && gt->kind == IRON_TYPE_RC && gt->rc.inner) gt = gt->rc.inner;
            else if (gt && gt->kind == IRON_TYPE_PTR && gt->ptr.pointee) gt = gt->ptr.pointee;
            /* (The guard of an object converted to an interface at the
             * call records a copy, whatever is released: #2572.) */
            bool converted = gt && in->call.converted &&
                             (emit_type_lent_single(ctx, gt) || emit_type_lent_listed(ctx, gt));
            if (gt && !emit_type_lent_unkept(ctx, gt) && !converted)
                hmput(idle, in->call.args[1], true);
        }
    }
    if (hmlen(idle) == 0) return;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        int kept = 0;
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            const char *n = settle_glue_name(fn, in);
            bool gone = n && ((strcmp(n, "$lent_guard") == 0 && in->call.arg_count >= 2 &&
                               hmgeti(idle, in->call.args[1]) >= 0) ||
                              (strcmp(n, "$lent_unguard") == 0 && in->call.arg_count == 1 &&
                               hmgeti(idle, in->call.args[0]) >= 0));
            if (!gone) blk->instrs[kept++] = in;
        }
        if (kept != blk->instr_count) {
            arrsetlen(blk->instrs, kept);
            blk->instr_count = kept;
        }
    }
    hmfree(idle);
}

/* Whether a guard keyed by the slot `key` is left in `fn`. */
static bool settle_key_guarded(IronLIR_Func *fn, IronLIR_ValueId key) {
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            const char *n = settle_glue_name(fn, in);
            if (n && strcmp(n, "$lent_guard") == 0 && in->call.arg_count >= 2 &&
                in->call.args[1] == key)
                return true;
        }
    }
    return false;
}

void emit_settle_lent_holds(EmitCtx *ctx) {
    if (!ctx || !ctx->module) return;
    for (int fi = 0; fi < ctx->module->func_count; fi++) {
        IronLIR_Func *fn = ctx->module->funcs[fi];
        if (!fn || fn->is_extern) continue;
        settle_lent_guards(ctx, fn);
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (!iron_lir_hold_yields(fn, in)) continue;
                if (in->call.lent_copies) continue;    /* (#3098: the slot holds the copy) */
                IronLIR_ValueId ka = iron_lir_hold_yield_key(fn, in);
                IronLIR_Instr *kin = ka != IRON_LIR_VALUE_INVALID &&
                                     ka < (IronLIR_ValueId)arrlen(fn->value_table)
                                     ? fn->value_table[ka] : NULL;
                Iron_Type *kt = kin && kin->kind == IRON_LIR_ALLOCA ? kin->alloca.alloc_type : NULL;
                if (in->call.arg_count == 2) {
                    /* The keep of a value that is lent as a guarded copy
                     * (#2420) yields the bytes only under its guard: one
                     * that was taken out above (a place in a list kept in
                     * columns has no address to guard) leaves a part the
                     * keep does not keep, and the value is lent where it
                     * lies, as it was before. */
                    if (kt && iron_lir_lent_by_guarded_copy(ctx->module, kt) &&
                        emit_type_lent_unkept(ctx, kt) && !settle_key_guarded(fn, ka)) {
                        iron_lir_hold_yield_place(fn, in);
                        continue;
                    }
                    /* The keep of a value that holds an interface value. */
                    if (kt && emit_lent_value_takes(ctx, kt)) continue;
                } else {
                    const Iron_Type *kit = kt && kt->kind == IRON_TYPE_NULLABLE ? kt->nullable.inner : kt;
                    if (kit && kit->kind == IRON_TYPE_INTERFACE && kit->interface.decl &&
                        iface_needs_glue(ctx, kit, false) && emit_iface_lent_takes(ctx, kit))
                        continue;
                    /* A place that may be a descriptor (#2585): the
                     * operation is given the key, which holds the value
                     * behind the descriptor with what it owns kept. */
                    if (kit && kit == kt && kit->kind == IRON_TYPE_INTERFACE && kit->interface.decl &&
                        iface_needs_glue(ctx, kit, false) &&
                        emit_place_may_be_iface_ref(fn, in->call.args[0]))
                        continue;
                }
                /* (what the operation is given: the key may take it, #2517) */
                if (in->call.arg_count == 3) in->call.round_given = in->call.args[2];
                iron_lir_hold_yield_place(fn, in);
            }
        }
    }
}

void emit_type_decls(EmitCtx *ctx) {
    IronLIR_Module *module = ctx->module;

    for (int k = 0; ctx->iface_reg && k < (int)shlen(ctx->iface_reg->map); k++)
        record_indirect_variants(ctx, &ctx->iface_reg->map[k].value);

    /* A `T?` field of a builtin T (String?, Int?): its Iron_Optional_T
     * typedef must precede the object structs (#189). Optionals of user
     * types are declared with the type they wrap. */
    for (int i = 0; i < module->type_decl_count; i++) {
        IronLIR_TypeDecl *td = module->type_decls[i];
        if (td->kind != IRON_LIR_TYPE_OBJECT || !td->type ||
            td->type->kind != IRON_TYPE_OBJECT || !td->type->object.decl) continue;
        Iron_ObjectDecl *od = td->type->object.decl;
        for (int fi = 0; fi < od->field_count; fi++) {
            Iron_Field *f = (Iron_Field *)od->fields[fi];
            Iron_Type *ft = f ? f->resolved_type : NULL;
            if (!ft || ft->kind != IRON_TYPE_NULLABLE || !ft->nullable.inner) continue;
            Iron_TypeKind ik = ft->nullable.inner->kind;
            if (ik == IRON_TYPE_OBJECT || ik == IRON_TYPE_INTERFACE ||
                ik == IRON_TYPE_ENUM || ik == IRON_TYPE_TUPLE) continue;
            /* (also a vector of user types, `[D; 2]?`: it holds them
             * inline, so it follows their structs) */
            const Iron_Type *ve = ft->nullable.inner;
            while (ve && ve->kind == IRON_TYPE_ARRAY && ve->array.size >= 0) ve = ve->array.elem;
            if (ve != ft->nullable.inner && ve &&
                (ve->kind == IRON_TYPE_OBJECT || ve->kind == IRON_TYPE_INTERFACE ||
                 ve->kind == IRON_TYPE_ENUM || ve->kind == IRON_TYPE_TUPLE ||
                 ve->kind == IRON_TYPE_NULLABLE)) continue;
            /* (a list of interface values is the interface's split list,
             * held inline: the optional follows that struct, #1563) */
            if (ve && ve->kind == IRON_TYPE_ARRAY && ve->array.elem &&
                ve->array.elem->kind == IRON_TYPE_INTERFACE) continue;
            /* (a list whose elements are declared with it and hold a user
             * type inline: `[D?]?`, `[[D?]]?`, `[(D, Int)]?`, `[[D; 2]]?`,
             * `[Map[String, D]]?`, `[[I]]?`. The list's own declaration names the
             * element's typedef, which needs D's struct: the optional
             * follows the struct that holds the field, as for `[D?]`.) */
            const Iron_Type *le = ft->nullable.inner;
            while (le && le->kind == IRON_TYPE_ARRAY && le->array.size < 0 &&
                   !le->array.is_bounded)
                le = le->array.elem;
            if (le != ft->nullable.inner && le &&
                (le->kind == IRON_TYPE_NULLABLE || le->kind == IRON_TYPE_TUPLE ||
                 le->kind == IRON_TYPE_ARRAY || le->kind == IRON_TYPE_INTERFACE ||
                 (le->kind == IRON_TYPE_OBJECT && le->object.elem))) continue;
            emit_ensure_optional(ctx, ft->nullable.inner);
        }
    }

    /* Forward declarations for all object and interface types */
    for (int i = 0; i < module->type_decl_count; i++) {
        IronLIR_TypeDecl *td = module->type_decls[i];
        /* Phase 33: runtime-provided surface types (Arena/ArenaSave/Box) are
         * already typedef'd by the runtime headers the generated C includes;
         * emitting a forward typedef here causes a redefinition error. */
        if (td->kind == IRON_LIR_TYPE_OBJECT &&
            ir_is_runtime_provided_type(td->name)) {
            continue;
        }
        if (td->kind == IRON_LIR_TYPE_OBJECT ||
            td->kind == IRON_LIR_TYPE_INTERFACE) {
            const char *type_name = (td->kind == IRON_LIR_TYPE_OBJECT)
                ? emit_object_type_name(td->name, ctx)
                : emit_mangle_name(td->name, ctx->arena);
            iron_strbuf_appendf(&ctx->forward_decls,
                                 "typedef struct %s %s;\n", type_name, type_name);
            /* The list of an object type holds only a pointer to its
             * elements, so it can be defined here, before any struct body:
             * an object may then have a [T] field of another object type
             * (the list used to be declared after the structs using it). */
            if (td->kind == IRON_LIR_TYPE_OBJECT)
                iron_strbuf_appendf(&ctx->forward_decls,
                    "typedef struct Iron_List_%s {\n"
                    "    %s *items;\n"
                    "    int64_t count;\n"
                    "    int64_t capacity;\n    uint16_t storage_align;\n"
                    "%s"
                    "} Iron_List_%s;\n",
                    type_name, type_name,
                    shgeti(ctx->soa_object_types, type_name) >= 0 ? "    bool soa;\n" : "",
                    type_name);
        }
    }
    if (ctx->forward_decls.len > 0) {
        iron_strbuf_appendf(&ctx->forward_decls, "\n");
    }

    /* Objects whose layout embeds an interface tagged union — directly
     * (`var game: Game`) or through a field of such an object — must be
     * emitted AFTER the union structs, which in turn follow their
     * implementors. Compute that set as a fixpoint over field types and
     * defer those objects to a second topo pass below the unions (same
     * color array, so already-emitted dependencies are not repeated). */
    bool *needs_iface = (bool *)iron_arena_alloc(
        ctx->arena, sizeof(bool) * (size_t)(module->type_decl_count + 1),
        _Alignof(bool));
    if (!needs_iface) iron_oom_abort("emit_structs.c:emit_type_decls needs_iface");
    memset(needs_iface, 0, sizeof(bool) * (size_t)(module->type_decl_count + 1));
    {
        bool changed = true;
        while (changed) {
            changed = false;
            for (int i = 0; i < module->type_decl_count; i++) {
                IronLIR_TypeDecl *td = module->type_decls[i];
                if (needs_iface[i]) continue;
                if (ir_type_decl_is_adt(td)) {
                    /* An ADT enum holding an interface value (or a type that
                     * does) waits for the unions too. */
                    Iron_EnumDecl *ed = td->type->enu.decl;
                    for (int j = 0; j < ed->variant_count && !needs_iface[i]; j++) {
                        Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
                        for (int k = 0; k < ev->payload_count && !needs_iface[i]; k++) {
                            /* The resolved payload type: an instance of a
                             * generic enum (`Mb[Shape]`, payload `T`) has no
                             * annotation naming the interface. */
                            const Iron_Type *pt = td->type->enu.variant_payload_types &&
                                                  td->type->enu.variant_payload_types[j]
                                                  ? td->type->enu.variant_payload_types[j][k] : NULL;
                            bool boxed = td->type->enu.payload_is_boxed &&
                                         td->type->enu.payload_is_boxed[j] &&
                                         td->type->enu.payload_is_boxed[j][k];
                            if (!boxed && resolved_embeds_iface(module, needs_iface, pt, 0)) {
                                needs_iface[i] = true;
                                changed = true;
                                break;
                            }
                            Iron_Node *ann = ev->payload_type_anns ? ev->payload_type_anns[k] : NULL;
                            if (!ann || ann->kind != IRON_NODE_TYPE_ANNOTATION) continue;
                            Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)ann;
                            if (!ta->name || ta->is_rc || ta->is_weak_rc || ta->is_pointer) continue;
                            for (int jj = 0; jj < module->type_decl_count; jj++) {
                                IronLIR_TypeDecl *dep = module->type_decls[jj];
                                if (!dep->name || strcmp(dep->name, ta->name) != 0) continue;
                                if (dep->kind == IRON_LIR_TYPE_INTERFACE ||
                                    ((dep->kind == IRON_LIR_TYPE_OBJECT || ir_type_decl_is_adt(dep)) &&
                                     needs_iface[jj])) {
                                    needs_iface[i] = true;
                                    changed = true;
                                }
                                break;
                            }
                        }
                    }
                    continue;
                }
                if (td->kind != IRON_LIR_TYPE_OBJECT || !td->type ||
                    td->type->kind != IRON_TYPE_OBJECT || !td->type->object.decl)
                    continue;
                Iron_ObjectDecl *od = td->type->object.decl;
                for (int f = 0; f < od->field_count && !needs_iface[i]; f++) {
                    Iron_Field *fld = (Iron_Field *)od->fields[f];
                    if (!fld || !fld->type_ann ||
                        fld->type_ann->kind != IRON_NODE_TYPE_ANNOTATION) continue;
                    Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)fld->type_ann;
                    /* (A `T?` field holds T by value, like a plain one.) */
                    if (!ta->name || ta->is_rc || ta->is_weak_rc || ta->is_pointer) continue;
                    for (int j = 0; j < module->type_decl_count; j++) {
                        IronLIR_TypeDecl *dep = module->type_decls[j];
                        if (!dep->name || strcmp(dep->name, ta->name) != 0) continue;
                        if (dep->kind == IRON_LIR_TYPE_INTERFACE ||
                            ((dep->kind == IRON_LIR_TYPE_OBJECT || ir_type_decl_is_adt(dep)) &&
                             needs_iface[j])) {
                            needs_iface[i] = true;
                            changed = true;
                        }
                        break;
                    }
                }
            }
        }
    }

    /* One dependency walk orders the structs and the interface unions: a
     * union follows its implementors, and a type holding an interface value
     * or list follows the union (#1239: an implementor of I1 holding an I2
     * was emitted after I1's union). The walk runs twice, first from the
     * types that hold no interface, then from the unions and the rest, so
     * that a program whose implementors hold no interface keeps the order
     * of its declarations: the structs, then the unions, then the types
     * holding them. */
    int *topo_colors = (int *)iron_arena_alloc(
        ctx->arena, sizeof(int) * (size_t)(module->type_decl_count + 1), _Alignof(int));
    if (!topo_colors) iron_oom_abort("emit_structs.c:emit_type_decls topo_colors");
    memset(topo_colors, 0, sizeof(int) * (size_t)(module->type_decl_count + 1));
    int iface_n = ctx->iface_reg ? (int)shlen(ctx->iface_reg->map) : 0;
    int *iface_colors = (int *)iron_arena_alloc(
        ctx->arena, sizeof(int) * (size_t)(iface_n + 1), _Alignof(int));
    if (!iface_colors) iron_oom_abort("emit_structs.c:emit_type_decls iface_colors");
    memset(iface_colors, 0, sizeof(int) * (size_t)(iface_n + 1));
    int *split_colors = (int *)iron_arena_alloc(
        ctx->arena, sizeof(int) * (size_t)(iface_n + 1), _Alignof(int));
    if (!split_colors) iron_oom_abort("emit_structs.c:emit_type_decls split_colors");
    memset(split_colors, 0, sizeof(int) * (size_t)(iface_n + 1));
    bool split_helpers = false;

    for (int pass = 0; pass < 2; pass++) {
        IrTopoState topo;
        topo.sorted       = NULL;
        topo.module       = module;
        topo.colors       = topo_colors;
        topo.iface_reg    = ctx->iface_reg;
        topo.iface_colors = iface_colors;
        topo.split_colors = split_colors;
        topo.ctx          = ctx;
        topo.has_cycle    = false;
        if (pass == 1) {
            /* Phase 52-03: arena-tracked allocation helpers (delegated to
             * emit_split), before the first union unless one came earlier. */
            if (ctx->iface_reg && !split_helpers) {
                emit_split_arena_helpers(ctx);
                split_helpers = true;
            }
            /* An interface with no (live) implementor still needs its type
             * and dispatch functions: it can be a parameter type, and code
             * using it must compile even though no value of it can exist. */
            for (int k = 0; k < iface_n; k++)
                ir_topo_visit_iface(&topo, ctx->iface_reg->map[k].key);
        }
        for (int i = 0; i < module->type_decl_count; i++) {
            if ((module->type_decls[i]->kind == IRON_LIR_TYPE_OBJECT ||
                 ir_type_decl_is_adt(module->type_decls[i])) &&
                needs_iface[i] == (pass == 1) &&
                topo_colors[i] == IR_TOPO_WHITE) {
                ir_topo_visit(&topo, i);
            }
        }
        int structs = 0;
        for (int i = 0; i < (int)arrlen(topo.sorted); i++) {
            IrTopoItem *it = &topo.sorted[i];
            if (it->td) structs++;
            if (it->iface && !split_helpers) {
                emit_split_arena_helpers(ctx);
                split_helpers = true;
            }
            if (it->split_only) {
                emit_split_collection_for_iface(
                    ctx, emit_mangle_name(it->iface->iface_name, ctx->arena), it->iface, true);
            } else if (it->iface) {
                emit_iface_union(ctx, it->iface);
            } else if (ir_type_decl_is_adt(it->td)) {
                emit_enum_decl(ctx, it->td);
            } else {
                /* (a type of the runtime has no body here, and takes no tag) */
                if (!ir_is_runtime_provided_type(it->td->name))
                    emit_object_struct_body(ctx, it->td, ctx->next_type_tag++);
            }
        }
        if (structs > 0) iron_strbuf_appendf(&ctx->struct_bodies, "\n");
        arrfree(topo.sorted);
    }


    /* Every struct and union is out: nothing waits any longer. */
    ctx->types_complete = true;
    emit_flush_pending_bodies(ctx, true, NULL);
    emit_flush_pending_tables(ctx, true);

    /* Enum definitions not reached by the dependency walk (plain enums,
     * ADT enums outside the object order). */
    for (int i = 0; i < module->type_decl_count; i++) {
        emit_enum_decl(ctx, module->type_decls[i]);
    }

    /* ── Phase 56: Mono-collapsed list type decls ──────────────────────────
     * After all object structs, interface tagged unions, split collection
     * structs, and enums are emitted, declare Iron_List_Iron_<Type> plus
     * IRON_LIST_DECL/IRON_LIST_IMPL macro expansions for every concrete
     * type that Phase 49 mono collapse touched.  Fixes the "use of
     * undeclared identifier 'Iron_List_Iron_Circle'" codegen error. */
    emit_mono_list_decls(ctx);
}

/* ── Extern function prototype emission ──────────────────────────────────────
 *
 * Auto-generates C forward declarations for `extern func` bindings whose
 * parameter types are resolved (not void-placeholders). Covers raylib and
 * other C library bindings declared via `extern func` in Iron source.
 *
 * Called by both iron_lir_emit_c (native) and emit_web_module (web) so the
 * generated C declares InitWindow, ClearBackground, and friends regardless of
 * which target the user picked.
 */
/* Arena stub glue: src/stdlib/arena.iron declares Arena.new (the target of
 * the `Arena(bytes)` construct) / synchronized / save / restore / reset / used / capacity
 * as EMPTY-BODY stubs, so their calls mangle to Iron_arena_* symbols that no
 * C file implements — the real API is the iron_arena_rt_* runtime substrate
 * (src/runtime/iron_arena_rt.h, included by every generated TU). Emitting a
 * bare prototype (the generic emit_foreign_method_prototypes path below)
 * would leave the symbols undefined at link time. Instead, synthesize a
 * per-program static bridge definition into ctx->lifted_funcs (which lands
 * after the prototypes and before the function bodies — mirroring the
 * emit_ensure_mutex glue shape). `static inline` so the always-prepended
 * arena.iron stubs don't trip -Wunused-function in arena-free programs.
 *
 * Signature is derived from the LIR stub itself (emit_type_to_c on the
 * stub's param/return types) so it tracks the Arena -> Iron_Arena_RT *
 * mapping in emit_helpers.c. Param 0 is always the implicit `self`
 * receiver (hir_lower stub-method convention) — garbage for the
 * associated-style constructors, which ignore it. Returns true when glue
 * was emitted (caller skips the bare prototype); false falls through to
 * the generic path for unknown names/arities. */
static bool ir_emit_arena_stub_glue(EmitCtx *ctx, IronLIR_Func *fn,
                                    const char *mangled) {
    if (strncmp(mangled, "Iron_arena_", 11) != 0) return false;
    const char *m    = mangled + 11;
    const char *arg1 = NULL;   /* canonical name of the non-self param */
    const char *body = NULL;
    if (strcmp(m, "new") == 0 && fn->param_count == 2) {
        arg1 = "size";
        body = "    (void)self;\n"
               "    return iron_arena_rt_new((uint64_t)size, false, \"arena\");\n";
    } else if (strcmp(m, "synchronized") == 0 && fn->param_count == 2) {
        arg1 = "size";
        body = "    (void)self;\n"
               "    return iron_arena_rt_new((uint64_t)size, true, \"arena\");\n";
    } else if (strcmp(m, "save") == 0 && fn->param_count == 1) {
        body = "    return iron_arena_rt_save(self);\n";
    } else if (strcmp(m, "restore") == 0 && fn->param_count == 2) {
        arg1 = "point";
        body = "    iron_arena_rt_restore(self, point);\n";
    } else if (strcmp(m, "reset") == 0 && fn->param_count == 1) {
        body = "    iron_arena_rt_reset(self);\n";
    } else if (strcmp(m, "used") == 0 && fn->param_count == 1) {
        body = "    return (int64_t)iron_arena_rt_used(self);\n";
    } else if (strcmp(m, "capacity") == 0 && fn->param_count == 1) {
        body = "    return (int64_t)iron_arena_rt_capacity(self);\n";
    }
    if (!body) return false;

    const char *ret_c  = fn->return_type
        ? emit_type_to_c(fn->return_type, ctx)
        : "void";
    const char *self_c = emit_type_to_c(fn->params[0].type, ctx);
    iron_strbuf_appendf(&ctx->lifted_funcs,
                        "static inline %s %s(%s self",
                        ret_c, mangled, self_c);
    if (arg1) {
        const char *a1_c = emit_type_to_c(fn->params[1].type, ctx);
        iron_strbuf_appendf(&ctx->lifted_funcs, ", %s %s", a1_c, arg1);
    }
    iron_strbuf_appendf(&ctx->lifted_funcs, ") {\n%s}\n\n", body);
    return true;
}

/* Whether the C symbol `mangled` of a foreign-method stub gets a prototype
 * here: it has none in a header the generated C includes. */
bool emit_foreign_method_has_prototype(const char *mangled) {
    static const char *k_header_declared_prefixes[] = {
        "Iron_string_",
        "Iron_list_",
        "Iron_array_",
        "Iron_math_",
        "Iron_io_",
        "Iron_time_",
        /* Iron_timer_* is fully declared in iron_time.h. Auto-gen must
         * skip the whole prefix because update/reset take pointer
         * receivers there while the LIR stubs are value-typed — emitting
         * a conflicting prototype is a hard clang error. Iron_timer_done
         * is value-typed in both places so it's just redundant, not
         * conflicting, but skipping is cleaner.
         *
         * Note: src/runtime/iron_runtime.h also declares ~40 Iron_<lower>_*
         * symbols (Iron_pool_, Iron_channel_, Iron_mutex_, …). None of
         * those are reachable as foreign-method stubs today because no
         * stdlib .iron file declares Pool / Channel / Mutex objects. If
         * any future stdlib adds such stubs, add the matching prefix here
         * or accept duplicate-prototype emission (safe when types match,
         * a hard error when they don't). */
        "Iron_timer_",
        "Iron_log_",
        "Iron_hint_",
        /* Phase 78 FMT: Int/Int32/Float numeric → String runtime shims
         * declared in iron_runtime.h (Iron_int_to_string, Iron_int32_to_string,
         * Iron_float_to_string). The Iron-level stubs in stdlib/int.iron and
         * stdlib/float.iron have zero explicit params (self is implicit for
         * stub methods per hir_lower.c:1627), so emitting a `(void)` prototype
         * here would conflict with the header's real one-arg signature. */
        "Iron_int_",
        "Iron_int32_",
        "Iron_float_",
        /* Every function of os.iron is declared in iron_runtime.h, and
         * Iron_os_exit is a macro there that adds the site of the call
         * (#1876): a second prototype written here would be expanded by
         * that macro into one that does not parse. */
        "Iron_os_",
        NULL
    };
    if (strncmp(mangled, "Iron_", 5) != 0) return false;
    for (int pi = 0; k_header_declared_prefixes[pi]; pi++)
        if (strncmp(mangled, k_header_declared_prefixes[pi], strlen(k_header_declared_prefixes[pi])) == 0)
            return false;
    return true;
}

/* See header: auto-generates prototypes for foreign-method stubs whose C
 * symbols are not declared by an included stdlib header. Extracted from
 * emit_c.c so emit_web.c can share the same logic — otherwise the web
 * emitter would miss declarations for Iron_window_* / Iron_draw_* etc. and
 * emcc would fail with implicit-function-declaration errors. */
void emit_foreign_method_prototypes(EmitCtx *ctx) {
    IronLIR_Module *module = ctx->module;
    struct { const char *key; int value; } *emitted_fms = NULL;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (!fn || !fn->is_extern || fn->extern_c_name) continue;
        if (fn->is_library_decl) {
            /* The library's build declared it with this same function. */
            emit_func_signature(&ctx->prototypes, fn, ctx, true);
            continue;
        }
        const char *mangled = emit_mangle_func_name(fn->name, ctx->arena);
        if (!mangled) continue;
        if (!emit_foreign_method_has_prototype(mangled)) continue;
        if (shgeti(emitted_fms, mangled) >= 0) continue;
        shput(emitted_fms, mangled, 1);

        /* Arena stubs get a real bridge DEFINITION (over iron_arena_rt_*)
         * instead of a bare prototype — see ir_emit_arena_stub_glue. */
        if (ir_emit_arena_stub_glue(ctx, fn, mangled)) continue;

        const char *ret_c = fn->return_type
            ? emit_type_to_c(fn->return_type, ctx)
            : "void";
        iron_strbuf_appendf(&ctx->prototypes, "%s %s(", ret_c, mangled);
        if (fn->param_count == 0) {
            iron_strbuf_appendf(&ctx->prototypes, "void");
        } else {
            for (int p = 0; p < fn->param_count; p++) {
                if (p > 0) iron_strbuf_appendf(&ctx->prototypes, ", ");
                const char *pt_c = emit_type_to_c(fn->params[p].type, ctx);
                const char *pname = fn->params[p].name
                    ? emit_c_user_identifier(fn->params[p].name, ctx->arena)
                    : "";
                const char *ref = (fn->param_is_lent && fn->param_is_lent[p]) ||
                                  (fn->param_lends_source && fn->param_lends_source[p]) ? "const *" :
                                  fn->param_is_var && fn->param_is_var[p] ? "*" : "";
                iron_strbuf_appendf(&ctx->prototypes, "%s %s%s", pt_c, ref, pname);
            }
        }
        iron_strbuf_appendf(&ctx->prototypes, ");\n");
    }
    shfree(emitted_fms);
}

bool emit_optional_void_ptr(const Iron_Type *type) {
    return type && type->kind == IRON_TYPE_NULLABLE && iron_type_is_void_pointer(type->nullable.inner);
}

bool emit_extern_string_result(const Iron_Type *type) {
    if (type && type->kind == IRON_TYPE_NULLABLE) type = type->nullable.inner;
    return type && type->kind == IRON_TYPE_STRING;
}

const char *emit_extern_result_c(EmitCtx *ctx, Iron_Type *t) {
    if (!t) return "void";
    if (emit_optional_void_ptr(t)) return "void *";
    if (emit_extern_string_result(t)) return "const char *";
    if (t->kind == IRON_TYPE_BOOL) return "bool";
    if (t->kind == IRON_TYPE_FLOAT32) return "float";
    return emit_type_to_c(t, ctx);
}

const char *emit_extern_param_c(EmitCtx *ctx, Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_STRING) return "const char *";
    if (t && t->kind == IRON_TYPE_FLOAT32) return "float";
    if (t && t->kind == IRON_TYPE_BOOL) return "bool";
    return emit_optional_void_ptr(t) ? "void *" : emit_type_to_c(t, ctx);
}

void emit_extern_prototypes(EmitCtx *ctx) {
    IronLIR_Module *module = ctx->module;
    for (int i = 0; i < module->type_decl_count; i++) {
        if (strcmp(module->type_decls[i]->name, "IronTaskHandle") == 0) {
            const char *handle = emit_object_type_name("IronTaskHandle", ctx);
            iron_strbuf_appendf(&ctx->prototypes,
                "static inline %s iron_task_wrap(Iron_Handle *h) {\n"
                "    return (%s){ .ticket = iron_task_ticket_create(h) };\n"
                "}\n"
                "static inline %s iron_task_wrap_detached(Iron_Handle *h) {\n"
                "    iron_handle_detach(h);\n"
                "    return (%s){ .ticket = iron_task_ticket_create(NULL) };\n"
                "}\n"
                "static inline %s iron_task_take(%s h) {\n"
                "    return (%s){ .ticket = iron_task_ticket_move(h.ticket) };\n"
                "}\n", handle, handle, handle, handle, handle, handle, handle);
            break;
        }
    }
    if (module->extern_decl_count > 0) {
        /* An extern that names a libc function (`extern func strlen`) is
         * declared with its Iron signature, which clang compares with the
         * builtin's; the call site converts the arguments. */
        iron_strbuf_appendf(&ctx->prototypes,
            "#if defined(__clang__)\n#pragma clang diagnostic push\n"
            "#pragma clang diagnostic ignored \"-Wincompatible-library-redeclaration\"\n#endif\n");
    }
    for (int ei = 0; ei < module->extern_decl_count; ei++) {
        IronLIR_ExternDecl *ed = module->extern_decls[ei];
        bool has_real_types = false;
        for (int pi = 0; pi < ed->param_count; pi++) {
            if (ed->param_types[pi] && ed->param_types[pi]->kind != IRON_TYPE_VOID) {
                has_real_types = true;
                break;
            }
        }
        if (!has_real_types && ed->param_count > 0) continue;
        /* Lowercase names used to be left to the platform headers; the
         * generated unit includes none now (#235), so every extern gets
         * the prototype its Iron signature implies. */

        /* Each Iron scalar has one C type in an extern prototype (#877):
         * `Int` and `Int64` are int64_t, `Int32` is int32_t, and so on for
         * the other widths, as emit_type_to_c spells them. A C function
         * that takes or returns `int` is declared with `Int32`. */
        const char *ret_c = emit_extern_result_c(ctx, ed->return_type);
        iron_strbuf_appendf(&ctx->prototypes, "%s %s(", ret_c, ed->c_name);
        if (ed->param_count == 0) {
            iron_strbuf_appendf(&ctx->prototypes, "void");
        }
        for (int pi = 0; pi < ed->param_count; pi++) {
            if (pi > 0) iron_strbuf_appendf(&ctx->prototypes, ", ");
            Iron_Type *pt = ed->param_types[pi];
            iron_strbuf_appendf(&ctx->prototypes, "%s%s_p%d", emit_extern_param_c(ctx, pt),
                                pt && pt->kind == IRON_TYPE_STRING ? "" : " ", pi);
        }
        iron_strbuf_appendf(&ctx->prototypes, ");\n");
    }
    if (module->extern_decl_count > 0)
        iron_strbuf_appendf(&ctx->prototypes, "#if defined(__clang__)\n#pragma clang diagnostic pop\n#endif\n");
}
