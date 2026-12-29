/* emit_native_rows.c -- lists kept in columns that are given to C (#3601).
 *
 * For a native `R f(A a, B *b)` whose parameters hold lists that may be
 * kept in columns, the module gets
 *
 *   static inline R iron_rows_f(A a, B *b) {
 *       IronRows *_rows = NULL;
 *       A_to_rows(&a, &_rows);
 *       B_to_rows(b, &_rows);
 *       R _r = f(a, b);
 *       iron_rows_end(_rows);
 *       return _r;
 *   }
 *
 * and every use of `f`, called or made a function value, names it instead.
 *
 * <T>_to_rows walks what lies in the value itself (a list and its elements,
 * the fields of an object, an optional, a tuple, a fixed or bounded vector,
 * an enum payload). Each list in columns gets a block of rows for the call,
 * and its header in the value names that block; the elements are moved as
 * bits, so nothing is retained, copied or dropped. The end of the call puts
 * the header back and carries over what the C wrote: the members that
 * differ, so a list that is only read is not written to. A list the C was
 * given as `var` may have grown, shrunk or been replaced: its columns take
 * the elements it holds then. One that lies deeper in a `var` parameter is
 * moved to rows and stays there (rows_stay).
 *
 * What C reaches in another way cannot be given another header for the
 * length of a call: behind an address in the value (a pointer, a handle, a
 * Box, a boxed payload, a map, an interface value) it is shared, and what a
 * function value given to C takes and returns has no such function. No list
 * of those elements is kept in columns then (emit_find_rows_only, #3650).
 * The same holds where the program takes the address of an element with
 * `Ptr.of`: what is behind it is read as the elements that follow. */

#include "lir/emit_native_rows.h"
#include "lir/emit_structs.h"
#include "lir/lir_optimize.h"

#include <stdio.h>
#include <string.h>

#include "vendor/stb_ds.h"

static bool is_vector(const Iron_Type *t) {
    return t->kind == IRON_TYPE_ARRAY && (t->array.size >= 0 || t->array.is_bounded);
}

/* An object whose C struct has the fields its declaration lists. */
static bool is_plain_object(const Iron_Type *t) {
    return iron_type_has_columns(t);
}

static const Iron_Type *field_type(const Iron_ObjectDecl *od, int i) {
    const Iron_Field *f = (const Iron_Field *)od->fields[i];
    if (!f || !f->name) return NULL;
    return f->resolved_type ? f->resolved_type : f->field_type_cached;
}

/* The type of a payload that lies in the enum value itself. */
static const Iron_Type *payload_type(const Iron_Type *t, int variant, int k) {
    if (!t->enu.variant_payload_types || !t->enu.variant_payload_types[variant]) return NULL;
    if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[variant] &&
        t->enu.payload_is_boxed[variant][k])
        return NULL;
    return t->enu.variant_payload_types[variant][k];
}

/* Whether a list that may be kept in columns lies in a value of type `t`. */
static bool holds_columns_rec(EmitCtx *ctx, const Iron_Type *t, Iron_TypeSeen *seen) {
    if (!t) return false;
    switch ((int)t->kind) {
    case IRON_TYPE_ARRAY:
        if (!t->array.elem || t->array.elem->kind == IRON_TYPE_INTERFACE) return false;
        return emit_list_has_columns(ctx, t) || holds_columns_rec(ctx, t->array.elem, seen);
    case IRON_TYPE_NULLABLE:
        return holds_columns_rec(ctx, t->nullable.inner, seen);
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (holds_columns_rec(ctx, t->tuple.elem_types[i], seen)) return true;
        return false;
    case IRON_TYPE_OBJECT:
        if (!is_plain_object(t) || !iron_type_enter(seen, t)) return false;
        for (int i = 0; i < t->object.decl->field_count; i++)
            if (holds_columns_rec(ctx, field_type(t->object.decl, i), seen)) return true;
        return false;
    case IRON_TYPE_ENUM:
        if (!t->enu.decl || !t->enu.decl->has_payloads || !iron_type_enter(seen, t)) return false;
        for (int j = 0; j < t->enu.decl->variant_count; j++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[j];
            for (int k = 0; k < ev->payload_count; k++)
                if (holds_columns_rec(ctx, payload_type(t, j, k), seen)) return true;
        }
        return false;
    default:
        return false;
    }
}

static bool holds_columns(EmitCtx *ctx, const Iron_Type *t) {
    Iron_TypeSeen seen;
    iron_seen_init(&seen);
    bool holds = holds_columns_rec(ctx, t, &seen);
    iron_seen_free(&seen);
    return holds;
}

/* The walk of emit_find_rows_only over a type C is given or gives back.
 * `behind`: C reaches the value in a way no call converts. */
typedef struct {
    EmitCtx     *ctx;
    Iron_TypeSeen seen[2];      /* by value, behind */
} Reach;

static void reach(Reach *r, const Iron_Type *t, bool behind);

static void reach_fields(Reach *r, const Iron_ObjectDecl *od, bool behind) {
    for (int i = 0; od && i < od->field_count; i++) reach(r, field_type(od, i), behind);
}

static void reach(Reach *r, const Iron_Type *t, bool behind) {
    if (!t) return;
    EmitCtx *ctx = r->ctx;
    switch ((int)t->kind) {
    case IRON_TYPE_ARRAY:
        if (behind && !is_vector(t) && iron_type_has_columns(t->array.elem))
            shput(ctx->rows_only, emit_mangle_name(t->array.elem->object.decl->name, ctx->arena), true);
        reach(r, t->array.elem, behind);
        return;
    case IRON_TYPE_NULLABLE:
        reach(r, t->nullable.inner, behind);
        return;
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++) reach(r, t->tuple.elem_types[i], behind);
        return;
    case IRON_TYPE_PTR:
        reach(r, t->ptr.pointee, true);
        return;
    case IRON_TYPE_RC:
        reach(r, t->rc.inner, true);
        return;
    case IRON_TYPE_WEAK_RC:
        reach(r, t->weak_rc.inner, true);
        return;
    case IRON_TYPE_VIEW:
        reach(r, t->view.elem, true);
        return;
    case IRON_TYPE_FUNC:
        for (int i = 0; i < t->func.param_count; i++) reach(r, t->func.param_types[i], true);
        reach(r, t->func.return_type, true);
        return;
    case IRON_TYPE_INTERFACE: {
        if (!ctx->iface_reg || !t->interface.decl || !iron_type_enter(&r->seen[1], t)) return;
        ptrdiff_t at = shgeti(ctx->iface_reg->map, t->interface.decl->name);
        const Iron_IfaceEntry *e = at >= 0 ? &ctx->iface_reg->map[at].value : NULL;
        for (int i = 0; e && i < e->impl_count; i++)
            if (e->impls[i].decl && iron_seen_enter(&r->seen[1], e->impls[i].decl))
                reach_fields(r, e->impls[i].decl, true);
        return;
    }
    case IRON_TYPE_OBJECT:
        if (!is_plain_object(t) || t->object.elem || t->object.elem2) {
            /* A map, a set, a Box, a lock or a channel, by what it holds. */
            reach(r, t->object.elem, true);
            reach(r, t->object.elem2, true);
            return;
        }
        if (iron_type_enter(&r->seen[behind], t)) reach_fields(r, t->object.decl, behind);
        return;
    case IRON_TYPE_ENUM:
        if (!t->enu.decl || !t->enu.decl->has_payloads || !t->enu.variant_payload_types ||
            !iron_type_enter(&r->seen[behind], t))
            return;
        for (int j = 0; j < t->enu.decl->variant_count; j++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[j];
            for (int k = 0; t->enu.variant_payload_types[j] && k < ev->payload_count; k++)
                reach(r, t->enu.variant_payload_types[j][k], behind || !payload_type(t, j, k));
        }
        return;
    default:
        return;
    }
}

/* A native of the standard library that is called with types its Iron
 * declaration gives (emit_native_rows writes the function for it). */
static const char *library_native(EmitCtx *ctx, const IronLIR_Func *fn) {
    if (!fn || !fn->is_extern || fn->extern_c_name || fn->is_library_decl) return NULL;
    const char *c_name = emit_mangle_func_name(fn->name, ctx->arena);
    return c_name && emit_foreign_method_has_prototype(c_name) ? c_name : NULL;
}

static const Iron_Type *pointee(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && t->kind == IRON_TYPE_PTR ? t->ptr.pointee : NULL;
}

/* No list of `t` is kept in columns, when it is an object. */
static void stays_in_rows(EmitCtx *ctx, const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (t && t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
    if (iron_type_has_columns(t)) shput(ctx->rows_only, emit_mangle_name(t->object.decl->name, ctx->arena), true);
}

/* `Ptr.of(place)`. The address of an element, or of a part of one, is where
 * a run of them begins: C is given it with a count, and `Ptr.offset` steps
 * from it to the next one. The place says which list that is, except where
 * it begins at a value that may be an element itself (`self` and any other
 * parameter, the variable of a loop, what a pointer is to). A slot does not
 * say that it is not one, so the type the place begins at always counts. */
static void reach_address(EmitCtx *ctx, IronLIR_Func *fn, IronLIR_ValueId v) {
    for (;;) {
        IronLIR_Instr *in = v != IRON_LIR_VALUE_INVALID && v < (IronLIR_ValueId)arrlen(fn->value_table)
                                ? fn->value_table[v] : NULL;
        if (in && in->kind == IRON_LIR_GET_FIELD) {
            stays_in_rows(ctx, pointee(emit_get_value_type(fn, in->field.object)));
            v = in->field.object;
        } else if (in && in->kind == IRON_LIR_GET_INDEX) {
            const Iron_Type *list = emit_get_value_type(fn, in->index.array);
            if (list && list->kind == IRON_TYPE_ARRAY && !is_vector(list)) stays_in_rows(ctx, list->array.elem);
            v = in->index.array;
        } else if (in && in->kind == IRON_LIR_CAST) {
            v = in->cast.value;
        } else if (in && in->kind == IRON_LIR_LOAD) {
            stays_in_rows(ctx, pointee(in->type));
            v = in->load.ptr;
        } else {
            stays_in_rows(ctx, emit_get_value_type(fn, v));
            return;
        }
    }
}

/* The place whose address `Ptr.of` takes with this instruction. */
static IronLIR_ValueId address_taken(const IronLIR_Func *fn, const IronLIR_Instr *in) {
    if (in->kind != IRON_LIR_CALL || in->call.arg_count != 1 || in->call.func_ptr == IRON_LIR_VALUE_INVALID ||
        in->call.func_ptr >= (IronLIR_ValueId)arrlen(fn->value_table))
        return IRON_LIR_VALUE_INVALID;
    const IronLIR_Instr *f = fn->value_table[in->call.func_ptr];
    return f && f->kind == IRON_LIR_FUNC_REF && f->func_ref.func_name &&
                   strcmp(f->func_ref.func_name, "iron_ptr_of") == 0
               ? in->call.args[0] : IRON_LIR_VALUE_INVALID;
}

bool emit_shares_lists(const EmitCtx *ctx) {
    return iron_lir_archive_abi() || ctx->module->library_init_count > 0;
}

void emit_find_rows_only(EmitCtx *ctx) {
    Reach r = { .ctx = ctx };
    iron_seen_init(&r.seen[0]);
    iron_seen_init(&r.seen[1]);
    const IronLIR_Module *module = ctx->module;
    for (int i = 0; i < module->extern_decl_count; i++) {
        const IronLIR_ExternDecl *ed = module->extern_decls[i];
        if (!ed) continue;
        reach(&r, ed->return_type, false);
        for (int p = 0; p < ed->param_count; p++) reach(&r, ed->param_types[p], false);
    }
    bool to_c = module->extern_decl_count > 0 || emit_shares_lists(ctx);
    for (int i = 0; i < module->func_count; i++) {
        const IronLIR_Func *fn = module->funcs[i];
        if (library_native(ctx, fn)) {
            reach(&r, fn->return_type, false);
            for (int p = 0; p < fn->param_count; p++) reach(&r, fn->params[p].type, false);
        }
        /* `Ptr.cast` hides from the declarations what C is given: both
         * what the pointer was to and what it is said to be to. */
        for (int b = 0; fn && b < fn->block_count; b++)
            for (int k = 0; k < fn->blocks[b]->instr_count; k++) {
                const IronLIR_Instr *in = fn->blocks[b]->instrs[k];
                IronLIR_ValueId place = address_taken(fn, in);
                if (place != IRON_LIR_VALUE_INVALID) reach_address(ctx, (IronLIR_Func *)fn, place);
                if (!to_c || in->kind != IRON_LIR_CAST) continue;
                const Iron_Type *to = pointee(in->type);
                const Iron_Type *from = to ? pointee(emit_get_value_type((IronLIR_Func *)fn, in->cast.value))
                                           : NULL;
                if (!to || !from || iron_type_equals(to, from)) continue;
                reach(&r, from, true);
                reach(&r, to, true);
            }
    }
    iron_seen_free(&r.seen[0]);
    iron_seen_free(&r.seen[1]);
}

void emit_tell_rows_only(EmitCtx *ctx) {
    if (!emit_shares_lists(ctx)) return;
    for (int i = 0; i < (int)shlen(ctx->rows_only); i++)
        iron_strbuf_appendf(&ctx->global_consts, "IRON_ROWS_ONLY(%s)\n", ctx->rows_only[i].key);
}

/* What a walk over a value does with each list it finds. */
typedef enum {
    WALK_ASK,   /* `return true` when one is in columns */
    WALK_ROWS,  /* give each one in columns a block of rows */
    WALK_STAY,  /* move each one in columns to rows, where it stays */
    WALK_MADE,  /* say that each one is in rows: C made it */
} Walk;

static const char *const walk_name[] = { "in_columns", "to_rows", "stay_rows", "made_by_c" };

static void ensure_walk(EmitCtx *ctx, const Iron_Type *t, Walk w);

static void walk_part(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *place, Walk w,
                      const char *indent) {
    if (!holds_columns(ctx, t)) return;
    ensure_walk(ctx, t, w);
    const char *tc = emit_type_to_c((Iron_Type *)t, ctx);
    if (w == WALK_ASK)
        iron_strbuf_appendf(sb, "%sif (%s_in_columns(&%s)) return true;\n", indent, tc, place);
    else
        iron_strbuf_appendf(sb, "%s%s_%s(&%s%s);\n", indent, tc, walk_name[w], place,
                            w == WALK_ROWS ? ", rows" : "");
}

static void ensure_same(EmitCtx *ctx, const Iron_Type *t);

static bool has_parts(const Iron_Type *t) {
    if (!t) return false;
    if (t->kind == IRON_TYPE_ARRAY) return t->array.elem && t->array.elem->kind != IRON_TYPE_INTERFACE;
    if (t->kind == IRON_TYPE_ENUM) return t->enu.decl && t->enu.decl->has_payloads;
    if (t->kind == IRON_TYPE_NULLABLE)
        return t->nullable.inner && t->nullable.inner->kind != IRON_TYPE_VOID;
    return t->kind == IRON_TYPE_TUPLE || is_plain_object(t);
}

/* `if (<a and b differ>) return false;` for a part of two values. Parts
 * are compared as bits, and padding is not compared: it has no value. */
static void same_part(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *part, const char *indent) {
    if (!has_parts(t)) {
        iron_strbuf_appendf(sb, "%sif (__builtin_memcmp(&a->%s, &b->%s, sizeof a->%s)) return false;\n",
                            indent, part, part, part);
        return;
    }
    ensure_same(ctx, t);
    iron_strbuf_appendf(sb, "%sif (!%s_same_bits(&a->%s, &b->%s)) return false;\n", indent,
                        emit_type_to_c((Iron_Type *)t, ctx), part, part);
}

/* `<T>_same_bits(const T *, const T *)`, written once. */
static void ensure_same(EmitCtx *ctx, const Iron_Type *t) {
    const char *tc = emit_type_to_c((Iron_Type *)t, ctx);
    Iron_StrBuf name = iron_strbuf_create(96);
    iron_strbuf_appendf(&name, "%s_same_bits", tc);
    bool written = shgeti(ctx->mono_registry, iron_strbuf_get(&name)) >= 0;
    char *key = written ? NULL : iron_arena_strdup(ctx->arena, iron_strbuf_get(&name), name.len);
    iron_strbuf_free(&name);
    if (written) return;
    if (!key) iron_oom_abort("emit_native_rows.c:ensure_same");
    shput(ctx->mono_registry, key, true);
    iron_strbuf_appendf(&ctx->prototypes, "static bool %s(const %s *a, const %s *b);\n", key, tc, tc);

    Iron_StrBuf body = iron_strbuf_create(256);
    if (t->kind == IRON_TYPE_ARRAY && !is_vector(t)) {
        iron_strbuf_appendf(&body,
            "    if (a->items != b->items || a->count != b->count || a->capacity != b->capacity) return false;\n");
        if (emit_list_has_columns(ctx, t))
            iron_strbuf_appendf(&body, "    if (a->soa != b->soa) return false;\n");
    } else if (t->kind == IRON_TYPE_ARRAY) {
        iron_strbuf_appendf(&body, "    if (a->len != b->len) return false;\n"
                                   "    for (int64_t _i = 0; _i < (int64_t)a->len; _i++) {\n");
        same_part(ctx, &body, t->array.elem, "data[_i]", "        ");
        iron_strbuf_appendf(&body, "    }\n");
    } else if (t->kind == IRON_TYPE_NULLABLE) {
        iron_strbuf_appendf(&body, "    if (a->has_value != b->has_value) return false;\n"
                                   "    if (!a->has_value) return true;\n");
        same_part(ctx, &body, t->nullable.inner, "value", "    ");
    } else if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++) {
            char part[32];
            snprintf(part, sizeof(part), "v%d", i);
            same_part(ctx, &body, t->tuple.elem_types[i], part, "    ");
        }
    } else if (t->kind == IRON_TYPE_OBJECT) {
        const char **names = NULL;
        const Iron_Type **types = NULL;
        int n = emit_list_columns(ctx, t->object.decl, &names, &types);
        for (int i = 0; i < n; i++) same_part(ctx, &body, types[i], names[i], "    ");
        arrfree(names);
        arrfree(types);
    } else {
        iron_strbuf_appendf(&body, "    if (a->tag != b->tag) return false;\n    switch (a->tag) {\n");
        for (int j = 0; j < t->enu.decl->variant_count; j++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[j];
            const char *vc = emit_c_user_identifier(ev->name, ctx->arena);
            if (ev->payload_count == 0) continue;
            iron_strbuf_appendf(&body, "    case %s_TAG_%s:\n", tc, vc);
            for (int k = 0; k < ev->payload_count; k++) {
                Iron_StrBuf part = iron_strbuf_create(48);
                iron_strbuf_appendf(&part, "data.%s._%d", vc, k);
                same_part(ctx, &body, payload_type(t, j, k), iron_strbuf_get(&part), "        ");
                iron_strbuf_free(&part);
            }
            iron_strbuf_appendf(&body, "        break;\n");
        }
        iron_strbuf_appendf(&body, "    default: break;\n    }\n");
    }
    iron_strbuf_appendf(&ctx->lifted_funcs, "static bool %s(const %s *a, const %s *b) {\n%s    return true;\n}\n",
                        key, tc, tc, iron_strbuf_get(&body));
    iron_strbuf_free(&body);
}

/* `_give_rows` gathers every element of a list in columns into `rows`,
 * `_take_rows` puts back the first `count` of them, of which the first
 * `known` were in the list before. Both move bytes, one column at a time,
 * and a member that did not change is not written: a list the C only reads
 * is only read here, so several threads may lend it at once. */
static void ensure_rows_copy(EmitCtx *ctx, const Iron_Type *list, const char *lc) {
    Iron_StrBuf name = iron_strbuf_create(96);
    iron_strbuf_appendf(&name, "%s_give_rows", lc);
    bool written = shgeti(ctx->mono_registry, iron_strbuf_get(&name)) >= 0;
    char *key = written ? NULL : iron_arena_strdup(ctx->arena, iron_strbuf_get(&name), name.len);
    iron_strbuf_free(&name);
    if (written) return;
    if (!key) iron_oom_abort("emit_native_rows.c:ensure_rows_copy");
    shput(ctx->mono_registry, key, true);
    const char *ec = emit_type_to_c(list->array.elem, ctx);
    const char **names = NULL;
    const Iron_Type **types = NULL;
    int n = emit_list_columns(ctx, list->array.elem->object.decl, &names, &types);
    Iron_StrBuf give = iron_strbuf_create(256), take = iron_strbuf_create(256);
    for (int f = 0; f < n; f++) {
        iron_strbuf_appendf(&give,
            "    for (int64_t i = 0; i < self->count; i++)\n"
            "        __builtin_memcpy(&rows[i].%s, &%s_col%d(self)[i], %s_S%d);\n", names[f], lc, f, lc, f);
        iron_strbuf_appendf(&take, "    for (int64_t i = 0; i < count; i++)\n        if (i >= known || ");
        if (has_parts(types[f])) {
            ensure_same(ctx, types[f]);
            iron_strbuf_appendf(&take, "!%s_same_bits((const void *)&%s_col%d(self)[i], (const void *)&rows[i].%s)",
                                emit_type_to_c((Iron_Type *)types[f], ctx), lc, f, names[f]);
        } else {
            iron_strbuf_appendf(&take, "__builtin_memcmp(&%s_col%d(self)[i], &rows[i].%s, %s_S%d)",
                                lc, f, names[f], lc, f);
        }
        iron_strbuf_appendf(&take, ")\n            __builtin_memcpy(&%s_col%d(self)[i], &rows[i].%s, %s_S%d);\n",
                            lc, f, names[f], lc, f);
    }
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static void %s_give_rows(const %s *self, %s *rows) {\n%s}\n"
        "static void %s_take_rows(%s *self, const %s *rows, int64_t known, int64_t count) {\n%s}\n",
        lc, lc, ec, iron_strbuf_get(&give), lc, lc, ec, iron_strbuf_get(&take));
    iron_strbuf_free(&give);
    iron_strbuf_free(&take);
    arrfree(names);
    arrfree(types);
}

/* The block of rows of one list and the end of the call for it. A list in
 * columns has one, and a list whose elements hold such a list, since the
 * elements are given with other headers in them. */
static void ensure_list_rows(EmitCtx *ctx, const Iron_Type *t, const char *lc) {
    Iron_StrBuf *sb = &ctx->lifted_funcs;
    const char *ec = emit_type_to_c(t->array.elem, ctx);
    bool columns = emit_list_has_columns(ctx, t);
    if (columns) ensure_rows_copy(ctx, t, lc);
    if (has_parts(t->array.elem)) ensure_same(ctx, t->array.elem);
    iron_strbuf_appendf(sb,
        "typedef struct { IronRows end; %s *place, was; void *items; } %s_Rows;\n"
        "static void %s_rows_end(IronRows *_end) {\n"
        "    %s_Rows *_n = (%s_Rows *)(void *)_end;\n"
        "    %s _was = _n->was, _now = *_n->place;\n",
        lc, lc, lc, lc, lc, lc);
    if (columns) {
        iron_strbuf_appendf(sb,
            "    if (_was.soa) {\n"
            "        if ((void *)_now.items != _n->items || _now.count != _was.count) {\n"
            "            IRON_LIST_COLUMNS_CHECK(_was.items);\n"
            "            for (int64_t _i = _now.count; _i < _was.count; _i++) %s_left(&_was, _i);\n"
            "            %s_reserve_impl(&_was, _now.count);\n"
            "        }\n"
            "        %s_take_rows(&_was, _now.items, _was.count, _now.count);\n"
            "        _was.count = _now.count;\n"
            "        IRON_LIST_FREE(%s, _now.storage_align, _now.items);\n"
            "        *_n->place = _was;\n"
            "        return;\n"
            "    }\n", lc, lc, lc, ec);
    }
    Iron_StrBuf same = iron_strbuf_create(96);
    if (has_parts(t->array.elem))
        iron_strbuf_appendf(&same, "%s_same_bits(&_was.items[_i], &_now.items[_i])", ec);
    else
        iron_strbuf_appendf(&same, "!__builtin_memcmp(&_was.items[_i], &_now.items[_i], sizeof(%s))", ec);
    iron_strbuf_appendf(sb,
        "    for (int64_t _i = 0; _i < _now.count; _i++)\n"
        "        if (!%s) iron_mem_copy(&_was.items[_i], &_now.items[_i], sizeof(%s));\n"
        "    IRON_LIST_FREE(%s, _now.storage_align, _now.items);\n"
        "    *_n->place = _was;\n"
        "}\n", iron_strbuf_get(&same), ec, ec);
    iron_strbuf_free(&same);
}

static void walk_list(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lc, Walk w) {
    const Iron_Type *elem = t->array.elem;
    const char *ec = emit_type_to_c((Iron_Type *)elem, ctx);
    bool columns = emit_list_has_columns(ctx, t);
    Iron_StrBuf inner = iron_strbuf_create(96);
    walk_part(ctx, &inner, elem, "v->items[_i]", w, "        ");
    switch (w) {
    case WALK_ASK:
        if (columns) iron_strbuf_appendf(sb, "    if (v->soa) return true;\n");
        break;
    case WALK_MADE:
        if (columns) iron_strbuf_appendf(sb, "    v->soa = false;\n");
        break;
    case WALK_STAY:
        if (!columns) break;
        ensure_rows_copy(ctx, t, lc);
        iron_strbuf_appendf(sb,
            "    if (v->soa) {\n"
            "        IRON_LIST_COLUMNS_CHECK(v->items);\n"
            "        %s _rows = %s_create();\n"
            "        _rows.storage_align = v->storage_align;\n"
            "        %s_reserve_impl(&_rows, v->count);\n"
            "        if (v->count) %s_give_rows(v, _rows.items);\n"
            "        _rows.count = v->count;\n"
            "        IRON_LIST_FREE(%s, v->storage_align, v->items);\n"
            "        *v = _rows;\n"
            "    }\n", lc, lc, lc, lc, ec);
        break;
    case WALK_ROWS:
        ensure_list_rows(ctx, t, lc);
        iron_strbuf_appendf(sb,
            "    if (!%s_in_columns(v)) return;\n"
            "    size_t _bytes = (size_t)v->count * sizeof(%s);\n"
            "    %s *_items = NULL;\n"
            "    if (_bytes) {\n"
            "        _items = (%s *)IRON_LIST_ALLOC(%s, v->storage_align, _bytes);\n"
            "        if (!_items) iron_oom_abort(\"rows of a list given to C\");\n",
            lc, ec, ec, ec, ec);
        if (columns)
            iron_strbuf_appendf(sb,
                "        if (v->soa) { iron_mem_set(_items, 0, _bytes); %s_give_rows(v, _items); }\n"
                "        else iron_mem_copy(_items, v->items, _bytes);\n", lc);
        else
            iron_strbuf_appendf(sb, "        iron_mem_copy(_items, v->items, _bytes);\n");
        iron_strbuf_appendf(sb,
            "    }\n"
            "    %s_Rows *_n = (%s_Rows *)iron_mem_alloc(sizeof *_n);\n"
            "    if (!_n) iron_oom_abort(\"rows of a list given to C\");\n"
            "    *_n = (%s_Rows){ .end = { *rows, %s_rows_end }, .place = v, .was = *v, .items = _items };\n"
            "    *rows = &_n->end;\n"
            "    v->items = _items;\n"
            "    v->capacity = v->count;\n", lc, lc, lc, lc);
        if (columns) iron_strbuf_appendf(sb, "    v->soa = false;\n");
        break;
    }
    if (inner.len > 0) {
        /* (The elements of a list in columns are not asked: it is one.) */
        iron_strbuf_appendf(sb, "    for (int64_t _i = 0; _i < v->count; _i++) {\n%s    }\n",
                            iron_strbuf_get(&inner));
    }
    iron_strbuf_free(&inner);
}

/* `<T>_in_columns(const T *)`, `<T>_to_rows(T *, IronRows **)` or
 * `<T>_made_by_c(T *)`, written once. A type that holds itself through a
 * list calls the function that is being written. */
static void ensure_walk(EmitCtx *ctx, const Iron_Type *t, Walk w) {
    const char *tc = emit_type_to_c((Iron_Type *)t, ctx);
    if (w == WALK_ROWS && t->kind == IRON_TYPE_ARRAY && !is_vector(t)) ensure_walk(ctx, t, WALK_ASK);
    Iron_StrBuf name = iron_strbuf_create(96);
    iron_strbuf_appendf(&name, "%s_%s", tc, walk_name[w]);
    if (shgeti(ctx->mono_registry, iron_strbuf_get(&name)) >= 0) {
        iron_strbuf_free(&name);
        return;
    }
    char *key = iron_arena_strdup(ctx->arena, iron_strbuf_get(&name), name.len);
    iron_strbuf_free(&name);
    if (!key) iron_oom_abort("emit_native_rows.c:ensure_walk");
    shput(ctx->mono_registry, key, true);

    Iron_StrBuf sig = iron_strbuf_create(96);
    iron_strbuf_appendf(&sig, "static %s %s(%s%s *v%s)", w == WALK_ASK ? "bool" : "void", key,
                        w == WALK_ASK ? "const " : "", tc, w == WALK_ROWS ? ", IronRows **rows" : "");
    iron_strbuf_appendf(&ctx->prototypes, "%s;\n", iron_strbuf_get(&sig));

    Iron_StrBuf body = iron_strbuf_create(256);
    if (t->kind == IRON_TYPE_ARRAY && !is_vector(t)) {
        walk_list(ctx, &body, t, tc, w);
    } else if (t->kind == IRON_TYPE_ARRAY) {
        iron_strbuf_appendf(&body, "    for (int64_t _i = 0; _i < (int64_t)v->len; _i++) {\n");
        walk_part(ctx, &body, t->array.elem, "v->data[_i]", w, "        ");
        iron_strbuf_appendf(&body, "    }\n");
    } else if (t->kind == IRON_TYPE_NULLABLE) {
        iron_strbuf_appendf(&body, "    if (v->has_value) {\n");
        walk_part(ctx, &body, t->nullable.inner, "v->value", w, "        ");
        iron_strbuf_appendf(&body, "    }\n");
    } else if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++) {
            char place[32];
            snprintf(place, sizeof(place), "v->v%d", i);
            walk_part(ctx, &body, t->tuple.elem_types[i], place, w, "    ");
        }
    } else if (t->kind == IRON_TYPE_OBJECT) {
        const Iron_ObjectDecl *od = t->object.decl;
        for (int i = 0; i < od->field_count; i++) {
            const Iron_Type *ft = field_type(od, i);
            if (!ft) continue;
            Iron_StrBuf place = iron_strbuf_create(48);
            iron_strbuf_appendf(&place, "v->%s",
                emit_c_user_identifier(((const Iron_Field *)od->fields[i])->name, ctx->arena));
            walk_part(ctx, &body, ft, iron_strbuf_get(&place), w, "    ");
            iron_strbuf_free(&place);
        }
    } else if (t->kind == IRON_TYPE_ENUM) {
        iron_strbuf_appendf(&body, "    switch (v->tag) {\n");
        for (int j = 0; j < t->enu.decl->variant_count; j++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[j];
            const char *vc = emit_c_user_identifier(ev->name, ctx->arena);
            Iron_StrBuf arm = iron_strbuf_create(64);
            for (int k = 0; k < ev->payload_count; k++) {
                Iron_StrBuf place = iron_strbuf_create(48);
                iron_strbuf_appendf(&place, "v->data.%s._%d", vc, k);
                walk_part(ctx, &arm, payload_type(t, j, k), iron_strbuf_get(&place), w, "        ");
                iron_strbuf_free(&place);
            }
            if (arm.len > 0)
                iron_strbuf_appendf(&body, "    case %s_TAG_%s:\n%s        break;\n", tc, vc,
                                    iron_strbuf_get(&arm));
            iron_strbuf_free(&arm);
        }
        iron_strbuf_appendf(&body, "    default: break;\n    }\n");
    }
    iron_strbuf_appendf(&ctx->lifted_funcs, "%s {\n%s%s}\n", iron_strbuf_get(&sig),
                        iron_strbuf_get(&body), w == WALK_ASK ? "    return false;\n" : "");
    iron_strbuf_free(&body);
    iron_strbuf_free(&sig);
}

/* How a parameter is passed: the value, or the address of the caller's. */
typedef enum { PASS_VALUE, PASS_LENT, PASS_VAR } Pass;

typedef struct {
    const char *c_name;
    int         count;
    Iron_Type  *ret;
    bool        is_extern;       /* an `extern func`: C spellings of String and Bool */
} Native;

static Pass native_pass(const IronLIR_Func *fn, int i) {
    if (!fn) return PASS_VALUE;
    if ((fn->param_is_lent && fn->param_is_lent[i]) ||
        (fn->param_lends_source && fn->param_lends_source[i])) return PASS_LENT;
    return fn->param_is_var && fn->param_is_var[i] ? PASS_VAR : PASS_VALUE;
}

/* Whether the C may move what holds a list of a `var` parameter, and with
 * it the header the end of the call puts back: every list in the value then
 * stays in rows. A plain `[T]` stands in the caller's variable. */
static bool rows_stay(EmitCtx *ctx, const Iron_Type *t) {
    return t->kind != IRON_TYPE_ARRAY || is_vector(t) || holds_columns(ctx, t->array.elem);
}

/* An object given by its address may be a row lent out of a list in
 * columns (iron_row_lend): the bytes behind the address only name it. */
static const char *row_object(EmitCtx *ctx, const Iron_Type *t, Pass pass) {
    if (pass == PASS_VALUE || !t || t->kind != IRON_TYPE_OBJECT || !t->object.decl) return NULL;
    return emit_object_in_columns(ctx, t->object.decl->name);
}

static void emit_native(EmitCtx *ctx, const Native *n, const IronLIR_Func *fn, Iron_Type **types) {
    if (shgeti(ctx->native_rows, n->c_name) >= 0) return;
    bool needed = holds_columns(ctx, n->ret);
    for (int i = 0; i < n->count && !needed; i++)
        needed = holds_columns(ctx, types[i]) || row_object(ctx, types[i], native_pass(fn, i));
    if (!needed) return;

    bool gives = n->ret && n->ret->kind != IRON_TYPE_VOID;
    const char *ret_c = !gives ? "void" : n->is_extern ? emit_extern_result_c(ctx, n->ret)
                                                       : emit_type_to_c(n->ret, ctx);
    Iron_StrBuf sig = iron_strbuf_create(160), before = iron_strbuf_create(160),
                call = iron_strbuf_create(96), after = iron_strbuf_create(96);
    iron_strbuf_appendf(&sig, "static inline %s iron_rows_%s(", ret_c, n->c_name);
    for (int i = 0; i < n->count; i++) {
        Iron_Type *t = types[i];
        Pass pass = native_pass(fn, i);
        const char *tc = n->is_extern ? emit_extern_param_c(ctx, t) : emit_type_to_c(t, ctx);
        const char *row = row_object(ctx, t, pass);
        bool holds = holds_columns(ctx, t);
        iron_strbuf_appendf(&sig, "%s%s %s_p%d", i ? ", " : "", tc,
                            pass == PASS_LENT ? "const *" : pass == PASS_VAR ? "*" : "", i);
        iron_strbuf_appendf(&call, "%s_p%d", i ? ", " : "", i);
        if (!holds && !row) continue;
        bool stay = holds && pass == PASS_VAR && rows_stay(ctx, t);
        if (holds) ensure_walk(ctx, t, stay ? WALK_STAY : WALK_ROWS);
        if (pass == PASS_VALUE) {
            iron_strbuf_appendf(&before, "    %s_to_rows(&_p%d, &_rows);\n", tc, i);
        } else if (pass == PASS_LENT) {
            /* (The value itself is not the native's to change.) */
            iron_strbuf_appendf(&before, "    %s _c%d = ", tc, i);
            if (row) iron_strbuf_appendf(&before, "Iron_List_%s_read_ref((%s *)(uintptr_t)_p%d);\n", row, tc, i);
            else     iron_strbuf_appendf(&before, "*_p%d;\n", i);
            if (holds) iron_strbuf_appendf(&before, "    %s_to_rows(&_c%d, &_rows);\n", tc, i);
            iron_strbuf_appendf(&before, "    _p%d = &_c%d;\n", i, i);
        } else {
            if (row) {
                iron_strbuf_appendf(&before, "    Iron_List_%s_fresh_ref(_p%d);\n", row, i);
                iron_strbuf_appendf(&after, "    Iron_List_%s_store_ref(_p%d, *_p%d);\n", row, i, i);
            }
            if (holds) {
                ensure_walk(ctx, t, WALK_MADE);
                iron_strbuf_appendf(&before, stay ? "    %s_stay_rows(_p%d);\n"
                                                  : "    %s_to_rows(_p%d, &_rows);\n", tc, i);
            }
        }
    }
    iron_strbuf_appendf(&sig, "%s)", n->count ? "" : "void");

    Iron_StrBuf made = iron_strbuf_create(96);
    for (int i = 0; i < n->count; i++)
        if (native_pass(fn, i) == PASS_VAR && holds_columns(ctx, types[i]))
            iron_strbuf_appendf(&made, "    %s_made_by_c(_p%d);\n", emit_type_to_c(types[i], ctx), i);

    iron_strbuf_appendf(&ctx->prototypes, "%s;\n", iron_strbuf_get(&sig));
    if (holds_columns(ctx, n->ret)) {
        ensure_walk(ctx, n->ret, WALK_MADE);
        iron_strbuf_appendf(&made, "    %s_made_by_c(&_r);\n", ret_c);
    }
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "/* What %s is given and gives back is in rows (#3601). */\n"
        "%s {\n    IronRows *_rows = NULL;\n%s    ", n->c_name, iron_strbuf_get(&sig),
        iron_strbuf_get(&before));
    if (gives) iron_strbuf_appendf(&ctx->lifted_funcs, "%s _r = ", ret_c);
    iron_strbuf_appendf(&ctx->lifted_funcs, "%s(%s);\n%s    iron_rows_end(_rows);\n%s%s}\n\n",
                        n->c_name, iron_strbuf_get(&call), iron_strbuf_get(&made),
                        iron_strbuf_get(&after), gives ? "    return _r;\n" : "");
    iron_strbuf_free(&made);
    iron_strbuf_free(&sig);
    iron_strbuf_free(&before);
    iron_strbuf_free(&call);
    iron_strbuf_free(&after);

    Iron_StrBuf name = iron_strbuf_create(64);
    iron_strbuf_appendf(&name, "iron_rows_%s", n->c_name);
    const char *copy = iron_arena_strdup(ctx->arena, iron_strbuf_get(&name), name.len);
    iron_strbuf_free(&name);
    if (!copy) iron_oom_abort("emit_native_rows.c:emit_native");
    shput(ctx->native_rows, n->c_name, copy);
}

void emit_native_rows(EmitCtx *ctx) {
    if (!ctx->soa_object_types || shlen(ctx->soa_object_types) == 0) return;
    for (int i = 0; i < ctx->module->extern_decl_count; i++) {
        IronLIR_ExternDecl *ed = ctx->module->extern_decls[i];
        if (!ed || !ed->c_name) continue;
        Native n = { ed->c_name, ed->param_count, ed->return_type, true };
        emit_native(ctx, &n, NULL, ed->param_types);
    }
    for (int i = 0; i < ctx->module->func_count; i++) {
        IronLIR_Func *fn = ctx->module->funcs[i];
        const char *c_name = library_native(ctx, fn);
        if (!c_name) continue;
        Iron_Type **types = NULL;
        for (int p = 0; p < fn->param_count; p++) arrput(types, fn->params[p].type);
        Native n = { c_name, fn->param_count, fn->return_type, false };
        emit_native(ctx, &n, fn, types);
        arrfree(types);
    }
}

const char *emit_native_in_rows(EmitCtx *ctx, const char *c_name) {
    ptrdiff_t at = ctx->native_rows && c_name ? shgeti(ctx->native_rows, c_name) : -1;
    return at >= 0 ? ctx->native_rows[at].value : NULL;
}

const char *emit_native_c_name(EmitCtx *ctx, const char *c_name) {
    const char *in_rows = emit_native_in_rows(ctx, c_name);
    return in_rows ? in_rows : c_name;
}
