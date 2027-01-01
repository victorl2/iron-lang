/* c_names.c -- the C name of an Iron type (see c_names.h). */

#include "lir/c_names.h"
#include "lir/emit_c.h"
#include "lir/emit_helpers.h"
#include "util/strbuf.h"

#include <stdio.h>
#include <string.h>

static const char *dup_buf(Iron_Arena *arena, Iron_StrBuf *sb, const char *what) {
    const char *r = iron_arena_strdup(arena, iron_strbuf_get(sb), sb->len);
    iron_strbuf_free(sb);
    if (!r) iron_oom_abort(what);
    return r;
}

/* `s` with each character of `bad` turned into '_'. */
static void append_escaped(Iron_StrBuf *sb, const char *s, const char *bad) {
    for (const char *p = s; *p; p++) {
        char ch[2] = { strchr(bad, *p) ? '_' : *p, '\0' };
        iron_strbuf_appendf(sb, "%s", ch);
    }
}

static bool is_c_identifier(const char *s) {
    if (!s || !*s) return false;
    for (const char *c = s; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
              (*c >= '0' && *c <= '9') || *c == '_')) return false;
    return true;
}

static const char *object_c_name(const Iron_Type *t, const IronLIR_Module *mod,
                                 Iron_Arena *arena) {
    const char *on = t->object.decl ? t->object.decl->name : NULL;
    const Iron_Type *e = t->object.elem;
    if (on) {
        if (strcmp(on, "Box") == 0 && e) return iron_c_box_name(e, mod, arena);
        if (strcmp(on, "Arena") == 0) return "Iron_Arena_RT *";
        bool is_map = strcmp(on, "Map") == 0;
        if ((is_map || strcmp(on, "Set") == 0) && e && (!is_map || t->object.elem2))
            return iron_c_table_name(e, is_map ? t->object.elem2 : NULL, mod, arena);
        if (strcmp(on, "Mutex") == 0) {
            /* --debug: a typedef named after the value's C type, so the
             * debugger formatters can show the value the lock holds. */
            const char *ec = e && iron_lir_emit_debug_build()
                             ? iron_c_type_name(e, mod, arena) : NULL;
            if (is_c_identifier(ec)) {
                Iron_StrBuf sb = iron_strbuf_create(64);
                iron_strbuf_appendf(&sb, "Iron_Mutex__%s *", ec);
                return dup_buf(arena, &sb, "c_names.c:Mutex");
            }
            return "Iron_Mutex *";
        }
        if (strcmp(on, "Channel") == 0) return "Iron_Channel *";
        if (strcmp(on, "MutexGuard") == 0 && e) {
            Iron_StrBuf sb = iron_strbuf_create(64);
            iron_strbuf_appendf(&sb, "Iron_MutexGuard_%s", iron_c_type_escaped(e, mod, arena));
            return dup_buf(arena, &sb, "c_names.c:MutexGuard");
        }
        if (strcmp(on, "FileHandle") == 0) return "Iron_FileHandle";
        if (strcmp(on, "RWLock") == 0) {
            Iron_StrBuf sb = iron_strbuf_create(64);
            iron_strbuf_appendf(&sb, "Iron_RWLock_%s *",
                                e ? iron_c_type_escaped(e, mod, arena) : "");
            return dup_buf(arena, &sb, "c_names.c:RWLock");
        }
        if ((strcmp(on, "RWReadGuard") == 0 || strcmp(on, "RWWriteGuard") == 0) && e) {
            Iron_StrBuf sb = iron_strbuf_create(64);
            iron_strbuf_appendf(&sb, "Iron_%s_%s", on, iron_c_type_escaped(e, mod, arena));
            return dup_buf(arena, &sb, "c_names.c:RWGuard");
        }
    }
    return iron_c_object_name(on, mod, arena);
}

const char *iron_c_object_name(const char *name, const IronLIR_Module *mod,
                               Iron_Arena *arena) {
    /* One name for an object wherever it is written. An object that an
     * `extern func` takes or returns used to keep its Iron name here (the
     * generated unit once included the C header that declared it), while
     * a field, a list or an optional of it was spelled Iron_<name>, a
     * type that did not exist (#2448). The unit defines the struct
     * itself, and a C function is called with it by layout, not by name. */
    (void)mod;
    return emit_mangle_name(name, arena);
}

const char *iron_c_bvec_name(const Iron_Type *elem, int n, const IronLIR_Module *mod,
                             Iron_Arena *arena) {
    Iron_StrBuf sb = iron_strbuf_create(64);
    iron_strbuf_appendf(&sb, "Iron_BVec_%s_%d", iron_c_type_escaped(elem, mod, arena), n);
    return dup_buf(arena, &sb, "c_names.c:BVec");
}

const char *iron_c_list_name(const Iron_Type *e, const IronLIR_Module *mod,
                             Iron_Arena *arena) {
    Iron_StrBuf sb = iron_strbuf_create(64);
    if (e && (e->kind == IRON_TYPE_RC || e->kind == IRON_TYPE_WEAK_RC)) {
        /* `[shared T]` / `[weak T]`: Iron_List_rc_<T> / Iron_List_weakrc_<T>. */
        const Iron_Type *in = e->kind == IRON_TYPE_RC ? e->rc.inner : e->weak_rc.inner;
        iron_strbuf_appendf(&sb, "Iron_List_%s_", e->kind == IRON_TYPE_WEAK_RC ? "weakrc" : "rc");
        iron_strbuf_appendf(&sb, "%s", iron_c_type_escaped(in, mod, arena));
        return dup_buf(arena, &sb, "c_names.c:rc list");
    }
    /* A list of an interface keeps its elements per implementor: a split
     * list (Iron_SplitList_<Iface>). */
    bool split = e && e->kind == IRON_TYPE_INTERFACE && e->interface.decl;
    /* (the handles of a list are told apart above, by rc_ and weakrc_: a list
     * of objects keeps the name its helpers are declared under) */
    const char *of = iron_c_type_escaped(e, mod, arena);
    if (strncmp(of, "named_", 6) == 0) of += 6;
    iron_strbuf_appendf(&sb, "%s%s", split ? "Iron_SplitList_" : "Iron_List_", of);
    return dup_buf(arena, &sb, "c_names.c:list");
}

const char *iron_c_optional_name(const Iron_Type *inner, const IronLIR_Module *mod,
                                 Iron_Arena *arena) {
    Iron_StrBuf sb = iron_strbuf_create(64);
    iron_strbuf_appendf(&sb, "Iron_Optional_%s", iron_c_type_escaped(inner, mod, arena));
    return dup_buf(arena, &sb, "c_names.c:optional");
}

const char *iron_c_box_name(const Iron_Type *elem, const IronLIR_Module *mod,
                            Iron_Arena *arena) {
    Iron_StrBuf sb = iron_strbuf_create(64);
    iron_strbuf_appendf(&sb, "Iron_Box_%s", iron_c_type_escaped(elem, mod, arena));
    return dup_buf(arena, &sb, "c_names.c:Box");
}

const char *iron_c_view_name(const Iron_Type *elem, const IronLIR_Module *mod,
                             Iron_Arena *arena) {
    Iron_StrBuf sb = iron_strbuf_create(64);
    iron_strbuf_appendf(&sb, "Iron_View_%s", iron_c_type_escaped(elem, mod, arena));
    return dup_buf(arena, &sb, "c_names.c:view");
}

const char *iron_c_table_name(const Iron_Type *key, const Iron_Type *value,
                              const IronLIR_Module *mod, Iron_Arena *arena) {
    Iron_StrBuf sb = iron_strbuf_create(64);
    if (value)
        iron_strbuf_appendf(&sb, "Iron_Map_%s_%s", iron_c_type_escaped(key, mod, arena),
                            iron_c_type_escaped(value, mod, arena));
    else
        iron_strbuf_appendf(&sb, "Iron_Set_%s", iron_c_type_escaped(key, mod, arena));
    return dup_buf(arena, &sb, "c_names.c:table");
}

const char *iron_c_type_name(const Iron_Type *t, const IronLIR_Module *mod,
                             Iron_Arena *arena) {
    if (!t) return "void";
    switch (t->kind) {
        case IRON_TYPE_INT:     return "int64_t";
        case IRON_TYPE_INT8:    return "int8_t";
        case IRON_TYPE_INT16:   return "int16_t";
        case IRON_TYPE_INT32:   return "int32_t";
        case IRON_TYPE_INT64:   return "int64_t";
        case IRON_TYPE_UINT:    return "uint64_t";
        case IRON_TYPE_UINT8:   return "uint8_t";
        case IRON_TYPE_UINT16:  return "uint16_t";
        case IRON_TYPE_UINT32:  return "uint32_t";
        case IRON_TYPE_UINT64:  return "uint64_t";
        case IRON_TYPE_FLOAT:   return "double";
        case IRON_TYPE_FLOAT32: return "float";
        case IRON_TYPE_FLOAT64: return "double";
        case IRON_TYPE_BOOL:    return "bool";
        case IRON_TYPE_STRING:  return "Iron_String";
        case IRON_TYPE_VOID:    return "void";
        case IRON_TYPE_NULL:    return "void*";
        case IRON_TYPE_ERROR:   return "int";
        case IRON_TYPE_FUNC:    return "Iron_Closure";
        case IRON_TYPE_GENERIC_PARAM: return "void*";

        case IRON_TYPE_OBJECT:
            return object_c_name(t, mod, arena);

        case IRON_TYPE_ENUM:
            /* A generic enum instance carries its name ("Iron_Opt_Int"). */
            if (t->enu.mangled_name) return t->enu.mangled_name;
            return emit_mangle_name(t->enu.decl->name, arena);

        case IRON_TYPE_INTERFACE:
            /* The tagged union of the implementors. */
            return emit_mangle_name(t->interface.decl->name, arena);

        case IRON_TYPE_NULLABLE:
            return iron_c_optional_name(t->nullable.inner, mod, arena);

        /* `weak T` has the C type of `shared T`, a pointer to the payload;
         * the runtime calls tell the two apart. */
        case IRON_TYPE_RC:
        case IRON_TYPE_WEAK_RC: {
            const Iron_Type *in = t->kind == IRON_TYPE_RC ? t->rc.inner : t->weak_rc.inner;
            Iron_StrBuf sb = iron_strbuf_create(64);
            iron_strbuf_appendf(&sb, "%s*", iron_c_type_name(in, mod, arena));
            return dup_buf(arena, &sb, "c_names.c:rc");
        }

        /* A checked pointer is the 16-byte Iron_FatPtr; an unchecked one a
         * bare `T *`. */
        case IRON_TYPE_PTR: {
            if (!t->ptr.is_unchecked) return "Iron_FatPtr";
            if (iron_type_is_void_pointer(t)) return "void *";
            Iron_StrBuf sb = iron_strbuf_create(64);
            iron_strbuf_appendf(&sb, "%s *", iron_c_type_name(t->ptr.pointee, mod, arena));
            return dup_buf(arena, &sb, "c_names.c:ptr");
        }

        case IRON_TYPE_SIMD: {
            Iron_StrBuf sb = iron_strbuf_create(64);
            iron_strbuf_appendf(&sb, "Iron_%s_%sx%u", t->simd.mask ? "Mask" : "Simd",
                                iron_c_type_name(t->simd.elem, mod, arena), t->simd.lanes);
            return dup_buf(arena, &sb, "c_names.c:simd");
        }

        case IRON_TYPE_VIEW:
            return iron_c_view_name(t->view.elem, mod, arena);

        /* A bounded vector (and a fixed-size array) stores its elements
         * inline; any other list is a header over a buffer. */
        case IRON_TYPE_ARRAY:
            if (t->array.is_bounded && t->array.size >= 0)
                return iron_c_bvec_name(t->array.elem, t->array.size, mod, arena);
            return iron_c_list_name(t->array.elem, mod, arena);

        case IRON_TYPE_TUPLE:
            return t->tuple.mangled_name ? t->tuple.mangled_name : "void";
    }
    return "int";
}

const char *iron_c_type_escaped(const Iron_Type *t, const IronLIR_Module *mod,
                                Iron_Arena *arena) {
    Iron_StrBuf sb = iron_strbuf_create(64);
    if (t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC)) {
        bool weak = t->kind == IRON_TYPE_WEAK_RC;
        iron_strbuf_appendf(&sb, "%s%s_", weak ? "weak_" : "",
                            iron_c_type_escaped(weak ? t->weak_rc.inner : t->rc.inner, mod, arena));
        return dup_buf(arena, &sb, "c_names.c:escaped handle");
    }
    /* A lock or a channel is a handle whose C type does not name the value
     * (`Iron_Mutex *` for every Mutex[T]), and what holds one destroys it
     * through the glue of that value: `[Mutex[Int]]` and `[Mutex[String]]`
     * are two types (#1873), and so are arrays, optionals, boxes and tables
     * of them (#4151). */
    if (t && t->kind == IRON_TYPE_OBJECT && t->object.elem && t->object.decl &&
        t->object.decl->name && (strcmp(t->object.decl->name, "Mutex") == 0 ||
                                 strcmp(t->object.decl->name, "RWLock") == 0 ||
                                 strcmp(t->object.decl->name, "Channel") == 0)) {
        iron_strbuf_appendf(&sb, "handle_%s_%s", t->object.decl->name,
                            iron_c_type_escaped(t->object.elem, mod, arena));
        return dup_buf(arena, &sb, "c_names.c:escaped lock");
    }
    const char *name = iron_c_type_name(t, mod, arena);
    /* `object N_` would read as `shared N`, whose `*` becomes a `_`. */
    size_t len = strlen(name);
    if (t && (t->kind == IRON_TYPE_OBJECT || t->kind == IRON_TYPE_ENUM ||
              t->kind == IRON_TYPE_INTERFACE) && len > 0 && name[len - 1] == '_')
        iron_strbuf_appendf(&sb, "named_");
    append_escaped(&sb, name, " *");
    return dup_buf(arena, &sb, "c_names.c:escaped");
}

const char *iron_c_list_suffix(const Iron_Type *elem, const IronLIR_Module *mod,
                               Iron_Arena *arena) {
    const char *name = iron_c_list_name(elem, mod, arena);
    if (strncmp(name, "Iron_List_", 10) == 0) return name + 10;
    if (strncmp(name, "Iron_SplitList_", 15) == 0) return name + 15;
    return name;
}
