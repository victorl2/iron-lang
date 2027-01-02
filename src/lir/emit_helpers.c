/* emit_helpers.c -- Shared helper implementations for the Iron C emitter.
 *
 * Contains name mangling, type mapping, emit utilities, value helpers,
 * and the consolidated emit_ctx_cleanup() function.
 *
 * These were extracted from emit_c.c to form the foundation layer that
 * all emitter sub-modules depend on.
 */

#include "lir/emit_native_rows.h"
#include "lir/emit_helpers.h"
#include "lir/func_summary.h"
#include "lir/c_names.h"
#include "lir/emit_c.h"
#include "lir/fusion_safety.h"
#include "lir/shared_change.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <assert.h>

/* Phase 33 STDLIB-07/08 (Plan 33-05): forward decl — defined below near the
 * emit_ensure_mutex/channel synthesis. Used by emit_type_to_c's resource arms. */
const char *emit_elem_c_escaped(EmitCtx *ctx, const Iron_Type *elem);

/* ── Name mangling helpers ────────────────────────────────────────────────── */

/* C23 keywords (including the underscore compatibility spellings), the
 * alternative operator spellings from <iso646.h>, and unprefixed macros and
 * declarations commonly visible through libc and platform headers. Runtime
 * and emitted-prelude macros were audited from src/runtime/iron_runtime.h and
 * the include block in emit_c.c: all of their spellings are covered by the
 * Iron_, iron_, or IRON_ prefix checks below. */
static bool emit_c_name_is_reserved(const char *name) {
    static const char *const exact[] = {
        "_Alignas", "_Alignof", "_Atomic", "_BitInt", "_Bool", "_Complex",
        "_Decimal128", "_Decimal32", "_Decimal64", "_Generic", "_Imaginary",
        "_Noreturn", "_Pragma", "_Static_assert", "_Thread_local",
        "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand",
        "bitor", "bool", "break", "case", "char", "compl", "const",
        "constexpr", "continue", "default", "do", "double", "else", "enum",
        "extern", "false", "float", "for", "goto", "if", "inline", "int",
        "long", "not", "not_eq", "nullptr", "or", "or_eq", "register",
        "restrict", "return", "short", "signed", "sizeof", "static",
        "static_assert", "struct", "switch", "thread_local", "true", "typedef",
        "typeof", "typeof_unqual", "union", "unsigned", "void", "volatile",
        "while", "xor", "xor_eq",
        "CHAR_BIT", "EOF", "EXIT_FAILURE", "EXIT_SUCCESS", "FP_INFINITE",
        "FP_NAN", "FP_NORMAL", "FP_SUBNORMAL", "FP_ZERO", "HUGE_VAL",
        "HUGE_VALF", "HUGE_VALL", "INFINITY", "MATH_ERRNO", "MATH_ERREXCEPT",
        "NAN", "NULL", "RAND_MAX", "SEEK_CUR", "SEEK_END", "SEEK_SET",
        "SIG_ATOMIC_MAX", "SIG_ATOMIC_MIN", "SIG_DFL", "SIG_ERR", "SIG_IGN",
        "WCHAR_MAX", "WCHAR_MIN", "errno", "environ", "stderr", "stdin",
        "stdout", "assert", "offsetof", "va_arg", "va_copy",
        "va_end", "va_start", "complex", "imaginary", "I", "isfinite",
        "isinf", "isnan", "isnormal", "signbit", "fpclassify",
        "APIENTRY", "CALLBACK", "DELETE", "ERROR", "IN", "OUT", "OPTIONAL",
        "RGB", "STRICT", "TRUE", "FALSE", "interface", "small", "near",
        "far", "min", "max",
        /* What clang predefines as gnu17 without an underscore, for every
         * target alike so that the names do not depend on it (#2523). */
        "linux", "unix", "i386", "WIN32", "WIN64", "WINNT",
        /* Object macros of <stdint.h> and <stdatomic.h>, which every
         * generated unit includes. */
        "INT8_MIN", "INT8_MAX", "INT16_MIN", "INT16_MAX", "INT32_MIN",
        "INT32_MAX", "INT64_MIN", "INT64_MAX", "UINT8_MAX", "UINT16_MAX",
        "UINT32_MAX", "UINT64_MAX", "INTMAX_MIN", "INTMAX_MAX", "UINTMAX_MAX",
        "INTPTR_MIN", "INTPTR_MAX", "UINTPTR_MAX", "PTRDIFF_MIN",
        "PTRDIFF_MAX", "SIZE_MAX", "WINT_MIN", "WINT_MAX", "atomic_init",
        "atomic_load_explicit", "atomic_store_explicit",
        "atomic_exchange_explicit", "atomic_compare_exchange_strong_explicit",
        "atomic_compare_exchange_weak_explicit", "atomic_fetch_add_explicit",
        "atomic_fetch_and_explicit", "atomic_fetch_or_explicit",
        "atomic_fetch_sub_explicit", "atomic_fetch_xor_explicit", NULL
    };
    static const char *const prefixes[] = {
        "Iron_", "iron_", "IRON_", "__", "_v", "_ref_", "_sb", "_Hof",
        "_Sp", "_iron_", "lambda_", "spawn_", "parallel_",
        "TARGET_OS_", "ATOMIC_", "INT_FAST", "INT_LEAST", "UINT_FAST",
        "UINT_LEAST", NULL
    };
    if (!name || !*name) return true;
    /* C reserves every identifier beginning with an underscore followed by
     * either another underscore or an uppercase letter. This also covers
     * platform macros consumed by the runtime, such as _WIN32. */
    if (name[0] == '_' && (name[1] == '_' ||
                           (name[1] >= 'A' && name[1] <= 'Z')))
        return true;
    for (int i = 0; prefixes[i]; i++) {
        size_t n = strlen(prefixes[i]);
        if (strncmp(name, prefixes[i], n) == 0) return true;
    }
    for (int i = 0; exact[i]; i++)
        if (strcmp(name, exact[i]) == 0) return true;
    return false;
}

const char *emit_c_user_identifier(const char *name, Iron_Arena *arena) {
    static const char hex[] = "0123456789abcdef";
    if (!name) return "NULL";
    if (!emit_c_name_is_reserved(name)) return name;
    size_t len = strlen(name);
    size_t prefix_len = strlen("Iron__id_");
    char *buf = (char *)iron_arena_alloc(arena, prefix_len + len * 2 + 1, 1);
    if (!buf) iron_oom_abort("emit_helpers.c:emit_c_user_identifier");
    memcpy(buf, "Iron__id_", prefix_len);
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        buf[prefix_len + i * 2] = hex[c >> 4];
        buf[prefix_len + i * 2 + 1] = hex[c & 15];
    }
    buf[prefix_len + len * 2] = '\0';
    return buf;
}

const char *emit_c_lower_user_identifier(const char *name, Iron_Arena *arena) {
    const char *encoded = emit_c_user_identifier(name, arena);
    size_t len = strlen(encoded);
    bool needs_copy = false;
    for (size_t i = 0; i < len; i++) {
        if (encoded[i] >= 'A' && encoded[i] <= 'Z') {
            needs_copy = true;
            break;
        }
    }
    if (!needs_copy) return encoded;
    char *lower = (char *)iron_arena_alloc(arena, len + 1, 1);
    if (!lower) iron_oom_abort("emit_helpers.c:emit_c_lower_user_identifier");
    for (size_t i = 0; i < len; i++) {
        char c = encoded[i];
        lower[i] = (char)((c >= 'A' && c <= 'Z') ? c + 32 : c);
    }
    lower[len] = '\0';
    return lower;
}

const char *iron_lir_emit_c_user_identifier(const char *name,
                                             Iron_Arena *arena) {
    return emit_c_user_identifier(name, arena);
}

const char *emit_c_user_member_path(const char *path, Iron_Arena *arena) {
    if (!path || !strchr(path, '.')) return emit_c_user_identifier(path, arena);
    Iron_StrBuf out = iron_strbuf_create(strlen(path) + 16);
    const char *part = path;
    for (;;) {
        const char *dot = strchr(part, '.');
        size_t len = dot ? (size_t)(dot - part) : strlen(part);
        const char *piece = iron_arena_strdup(arena, part, len);
        if (!piece) iron_oom_abort("emit_helpers.c:emit_c_user_member_path piece");
        if (out.len) iron_strbuf_appendf(&out, ".");
        iron_strbuf_appendf(&out, "%s", emit_c_user_identifier(piece, arena));
        if (!dot) break;
        part = dot + 1;
    }
    const char *result = iron_arena_strdup(arena, iron_strbuf_get(&out), out.len);
    if (!result) iron_oom_abort("emit_helpers.c:emit_c_user_member_path result");
    iron_strbuf_free(&out);
    return result;
}

const char *emit_mangle_name(const char *name, Iron_Arena *arena) {
    /* Keep the Pool value distinct from the runtime worker pool. */
    if (name && strcmp(name, "Pool") == 0) return "iron__Pool";
    /* __RcList is a compiler-synthesized generic wrapper, not a spelling
     * selected by an Iron program. Keep its established generated-C ABI;
     * source identifiers with reserved prefixes still go through the
     * central encoder at their raw-name emission sites. */
    const char *c_name = name && strncmp(name, "__RcList", 8) == 0
                         ? name : emit_c_user_identifier(name, arena);
    size_t len   = strlen(c_name);
    size_t total = 5 + len + 1;
    char  *buf   = (char *)iron_arena_alloc(arena, total, 1);
    if (!buf) iron_oom_abort("emit_helpers.c:emit_mangle_name");
    memcpy(buf, "Iron_", 5);
    memcpy(buf + 5, c_name, len + 1);
    return buf;
}

const char *emit_object_type_name(const char *name, EmitCtx *ctx) {
    return iron_c_object_name(name, ctx->module, ctx->arena);
}

/* Map an Iron function name to the C symbol name.
 * - Lifted functions (lambda_, spawn_, parallel_) are kept as-is.
 * - Built-in function names (println, print, len, etc.) map to Iron_XXX.
 * - All other user-defined functions map to Iron_XXX.
 * The returned string is arena-allocated or a static literal. */
/* C symbols the runtime and standard library headers declare (Iron_log_info,
 * Iron_time_now, ...), set by the build before emission, and the C names
 * of the program's functions and methods that would collide with one (#524):
 * those get an Iron_u_ prefix instead of Iron_. */
static struct { char *key; bool value; } *g_reserved_c_names = NULL;
static struct { char *key; char *value; } *g_func_renames = NULL;

void iron_lir_emit_add_reserved_c_name(const char *name) {
    if (!name || shgeti(g_reserved_c_names, name) >= 0) return;
    char *k = strdup(name);
    if (k) shput(g_reserved_c_names, k, true);
}

const char *emit_c_static_member_identifier(const char *type_c,
                                             const char *member,
                                             Iron_Arena *arena) {
    Iron_StrBuf full = iron_strbuf_create(strlen(type_c) + strlen(member) + 2);
    iron_strbuf_appendf(&full, "%s_%s", type_c, member);
    bool runtime_owned = g_reserved_c_names &&
                         shgeti(g_reserved_c_names, iron_strbuf_get(&full)) >= 0;
    iron_strbuf_free(&full);
    return runtime_owned ? member : emit_c_user_identifier(member, arena);
}

void emit_plan_func_renames(IronLIR_Module *module) {
    for (ptrdiff_t i = 0; i < shlen(g_func_renames); i++) free(g_func_renames[i].value);
    shfree(g_func_renames);
    g_func_renames = NULL;
    if (!module || shlen(g_reserved_c_names) == 0) return;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *f = module->funcs[fi];
        if (!f || !f->name || (!f->is_user_func && !f->is_user_method) || f->is_extern) continue;
        if (strcmp(f->name, "main") == 0) continue;
        char cname[512];
        snprintf(cname, sizeof(cname), "Iron_%s", f->name);
        if (shgeti(g_reserved_c_names, cname) < 0) continue;
        char *rn = (char *)malloc(strlen(f->name) + 8);
        if (!rn) continue;
        snprintf(rn, strlen(f->name) + 8, "Iron_u_%s", f->name);
        shput(g_func_renames, (char *)f->name, rn);
    }
}

const char *emit_mangle_func_name(const char *name, Iron_Arena *arena) {
    if (!name) return "NULL";
    /* Archive functions have a namespace separate from every source
     * name and method (archive_func_name in hir_lower.c). */
    if (strncmp(name, "@lib", 4) == 0) {
        size_t cap = strlen(name) + sizeof("Iron__iron_");
        char *buf = iron_arena_alloc(arena, cap, 1);
        if (!buf) iron_oom_abort("emit_helpers.c:emit_mangle_func_name archive");
        snprintf(buf, cap, "Iron__iron_%s", name + 1);
        return buf;
    }
    /* The dispatcher of an interface method. A name of the program that
     * starts with `_iron_` is encoded, and the length tells where the
     * interface's name ends, so nothing else has this C name. */
    size_t iface_len = iron_lir_dispatcher_iface_len(name);
    if (iface_len > 0) {
        size_t cap = strlen(name) + 48;
        char *buf = (char *)iron_arena_alloc(arena, cap, 1);
        if (!buf) iron_oom_abort("emit_helpers.c:emit_mangle_func_name dispatcher");
        snprintf(buf, cap, "Iron__iron_dispatch%zu_%.*s_%s", iface_len, (int)iface_len, name,
                 name + iface_len + 1);
        return buf;
    }
    /* The generated process entry point calls this exact C symbol. */
    if (strcmp(name, "main") == 0) return "Iron_main";
    /* Builtins already have an Iron_ namespace and cannot be redeclared by
     * user code. Keep their established ABI even when the unprefixed word is
     * also a platform macro. */
    if (strcmp(name, "assert") == 0) return "Iron_assert";
    if (strcmp(name, "min") == 0) return "Iron_min";
    if (strcmp(name, "max") == 0) return "Iron_max";
    /* A `copy` block: `Iron__iron_copy_block_<type>`. A name of the program
     * that starts with `_iron_` is encoded, so nothing else has this one. */
    size_t len = strlen(name), block = sizeof(IRON_COPY_BLOCK_SUFFIX) - 1;
    if (len > block && strcmp(name + len - block, IRON_COPY_BLOCK_SUFFIX) == 0) {
        char *buf = (char *)iron_arena_alloc(arena, len + 24, 1);
        if (!buf) iron_oom_abort("emit_helpers.c:emit_mangle_func_name copy block");
        snprintf(buf, len + 24, "Iron__iron_copy_block_%.*s", (int)(len - block), name);
        return buf;
    }
    if (g_func_renames) {
        ptrdiff_t ri = shgeti(g_func_renames, name);
        if (ri >= 0) return g_func_renames[ri].value;
    }

    /* Lifted functions are already internal C identifiers -- keep as-is.
     * Lifted names start with __ (e.g. __pfor_0, __spawn_task1_0, __lambda_0)
     * or with the prefix directly (lambda_, spawn_, parallel_) for legacy names. */
    if (strncmp(name, "__", 2) == 0) return name;  /* internal lifted names */
    if (strncmp(name, "lambda_", 7)   == 0 ||
        strncmp(name, "spawn_",   6)  == 0 ||
        strncmp(name, "parallel_", 9) == 0) {
        return name;
    }

    /* Already mangled (shouldn't normally happen, but guard anyway) */
    if (strncmp(name, "Iron_", 5) == 0) return name;

    /* Phase 96 STR-01: lowercase iron_* names are runtime symbols
     * (iron_string_concat, iron_string_equals via FUNC_REF, etc.) — pass
     * through verbatim so the call site emits the correct C identifier
     * instead of double-prefixing to Iron_iron_string_concat. The compiler
     * generates these names internally from hir_lower.c, never the user. */
    if (strncmp(name, "iron_", 5) == 0) return name;

    /* All other names: apply Iron_ prefix */
    return emit_mangle_name(name, arena);
}

/* Resolve a function IR name to its C symbol, honoring extern_c_name.
 * Looks up the function in the module; if found and is_extern, uses extern_c_name.
 * Otherwise falls back to emit_mangle_func_name(). */
const char *emit_resolve_func_c_name(EmitCtx *ctx, const char *ir_name) {
    if (!ir_name) return "NULL";
    for (int fi = iron_lir_module_first_func(ctx->module, ir_name); fi >= 0;
         fi = iron_lir_module_next_func(ctx->module, fi)) {
        IronLIR_Func *f = ctx->module->funcs[fi];
        if (!f->is_extern) continue;
        if (f->extern_c_name) return emit_native_c_name(ctx, f->extern_c_name);
        /* No explicit extern_c_name -- fall through to emit_mangle_func_name
         * (handles empty-body stubs that are marked extern internally) */
        break;
    }
    return emit_native_c_name(ctx, emit_mangle_func_name(ir_name, ctx->arena));
}

/* Sanitize a block label for use as a C identifier: replace dots with underscores. */
const char *emit_sanitize_label(const char *label, Iron_Arena *arena) {
    if (!label) return "unknown_block";
    /* Check if any dot exists; if not, return label unchanged */
    const char *p = label;
    while (*p) {
        if (*p == '.') break;
        p++;
    }
    if (!*p) return label; /* no dots, fast path */

    size_t len = strlen(label);
    char *buf = (char *)iron_arena_alloc(arena, len + 1, 1);
    if (!buf) iron_oom_abort("emit_helpers.c:emit_sanitize_label");
    for (size_t i = 0; i <= len; i++) {
        buf[i] = (label[i] == '.') ? '_' : label[i];
    }
    return buf;
}

/* ── Type-to-C mapping ───────────────────────────────────────────────────── */

const char *emit_optional_struct_name(const Iron_Type *inner,
                                       EmitCtx *ctx) {
    (void)emit_type_to_c(inner, ctx);
    return iron_c_optional_name(inner, ctx->module, ctx->arena);
}

/* `[rc T]` / `[weak rc T]`: a list of reference-counted pointers named
 * Iron_List_rc_<T> / Iron_List_weakrc_<T>. The list owns one reference per
 * element: _clone retains every element, _free / _clear release them. The
 * element is a pointer, so the typedef needs only T's forward declaration.
 * Returns the list's C type name. */
/* The list type of a list whose elements are themselves dynamic lists
 * (#176): Iron_List_<inner list C type>. The outer list owns its inner
 * lists: _free frees each one (dropping their elements), _clone clones each
 * one, _clear frees them. The inner type is emitted first by the recursive
 * emit_type_to_c. Returns the list's C type name. */
const char *emit_ensure_nested_list(EmitCtx *ctx, const Iron_Type *elem) {
    const char *elem_c = emit_type_to_c((Iron_Type *)elem, ctx);
    const char *result = iron_c_list_name(elem, ctx->module, ctx->arena);
    for (int i = 0; i < (int)arrlen(ctx->emitted_rc_lists); i++)
        if (strcmp(ctx->emitted_rc_lists[i], result) == 0) return result;
    arrput(ctx->emitted_rc_lists, (char *)result);

    bool split = elem->array.elem && elem->array.elem->kind == IRON_TYPE_INTERFACE;
    bool copy_runs = iron_lir_copy_runs_code(ctx->module, elem);
    Iron_StrBuf *sb = &ctx->struct_bodies;
    /* The inner list's clone / free may be defined later in the file
     * (object-element lists): declare them. Split lists define theirs as
     * static inline with the interface, before any function body. */
    if (!split)
        iron_strbuf_appendf(sb,
            "%s %s_clone(const %s *src);\n"
            "void %s_free(%s *self);\n",
            elem_c, elem_c, elem_c, elem_c, elem_c);
    const char *suffix = result + strlen("Iron_List_");
    iron_strbuf_appendf(sb,
        "typedef struct %s {\n"
        "    %s *items;\n"
        "    int64_t count;\n"
        "    int64_t capacity;\n    uint16_t storage_align;\n"
        "} %s;\n"
        "IRON_LIST_DECL(%s, %s)\n"
        "IRON_LIST_IMPL_CORE(%s, %s)\n",
        result, elem_c, result, elem_c, suffix, elem_c, suffix);
    iron_strbuf_appendf(sb,
        "%s %s_clone(const %s *src) {\n"
        "    %s dst;\n"
        "    dst.count = src->count;\n"
        "    dst.storage_align = iron_list_copy_alignment(src->storage_align); dst.capacity = src->count;\n"
        "    dst.items = NULL;\n"
        "    if (src->count > 0) {\n"
        "        dst.items = (%s *)IRON_LIST_ALLOC(__typeof__(*dst.items), dst.storage_align, (size_t)src->count * sizeof(%s));\n"
        "        if (!dst.items) iron_oom_abort(\"%s_clone\");\n"
        "        const __typeof__(*dst.items) *_from = src->items;\n"
        "%s"
        "        for (int64_t _i = 0; _i < dst.count; _i++)\n"
        "            dst.items[_i] = %s_clone(&_from[_i]);\n"
        "%s"
        "    }\n"
        "    return dst;\n"
        "}\n"
        "void %s_free(%s *self) {\n"
        "    IRON_LIST_PIN_CHECK(self->items);\n"
        "    IRON_LIST_WALK_BEGIN(self);\n"
        "    for (int64_t _i = 0; _i < _walk.count; _i++) %s_free(&_walk.items[_i]);\n"
        "    IRON_LIST_FREE(__typeof__(*_walk.items), _walk.storage_align, _walk.items);\n"
        "    IRON_LIST_WALK_END(self);\n"
        "}\n"
        "void %s_clear(%s *self) {\n"
        "    IRON_LIST_PIN_CHECK(self->items);\n"
        "    IRON_LIST_CANCEL_SPARE(self);\n"
        "    IRON_LIST_WALK_BEGIN(self);\n"
        "    for (int64_t _i = 0; _i < _walk.count; _i++) %s_free(&_walk.items[_i]);\n"
        "    IRON_LIST_WALK_END(self);\n"
        "    self->items = _walk.items; self->capacity = _walk.capacity;\n"
        "    IRON_SLOT_LEFT(self->items, (size_t)_walk.count * sizeof(*self->items));\n"
        "}\n\n",
        result, result, result,
        result,
        elem_c, elem_c,
        result,
        copy_runs ? IRON_EMIT_COPY_PIN : "",
        elem_c,
        copy_runs ? IRON_EMIT_COPY_UNPIN : "",
        result, result, elem_c,
        result, result, elem_c);
    return result;
}

const char *emit_ensure_rc_list(EmitCtx *ctx, const Iron_Type *elem) {
    bool weak = elem->kind == IRON_TYPE_WEAK_RC;
    const Iron_Type *inner = weak ? elem->weak_rc.inner : elem->rc.inner;
    (void)emit_type_to_c((Iron_Type *)inner, ctx);
    const char *elem_c = emit_type_to_c((Iron_Type *)elem, ctx);
    const char *result = iron_c_list_name(elem, ctx->module, ctx->arena);
    const char *suffix = iron_c_list_suffix(elem, ctx->module, ctx->arena);
    for (int i = 0; i < (int)arrlen(ctx->emitted_rc_lists); i++)
        if (strcmp(ctx->emitted_rc_lists[i], result) == 0) return result;
    arrput(ctx->emitted_rc_lists, (char *)result);

    const char *retain  = weak ? "iron_weak_rc_retain"  : "iron_rc_retain";
    const char *release = weak ? "iron_weak_rc_release" : "iron_rc_release";
    Iron_StrBuf *sb = &ctx->struct_bodies;
    iron_strbuf_appendf(sb,
        "typedef struct %s {\n"
        "    %s *items;\n"
        "    int64_t count;\n"
        "    int64_t capacity;\n    uint16_t storage_align;\n"
        "} %s;\n"
        "IRON_LIST_DECL(%s, %s)\n"
        "IRON_LIST_IMPL_CORE(%s, %s)\n",
        result, elem_c, result, elem_c, suffix, elem_c, suffix);
    iron_strbuf_appendf(sb,
        "%s %s_clone(const %s *src) {\n"
        "    %s dst;\n"
        "    dst.count = src->count;\n"
        "    dst.storage_align = iron_list_copy_alignment(src->storage_align); dst.capacity = src->count;\n"
        "    dst.items = NULL;\n"
        "    if (src->count > 0) {\n"
        "        dst.items = (%s *)IRON_LIST_ALLOC(__typeof__(*dst.items), dst.storage_align, (size_t)src->count * sizeof(%s));\n"
        "        if (!dst.items) iron_oom_abort(\"%s_clone\");\n"
        "        for (int64_t _i = 0; _i < src->count; _i++) {\n"
        "            dst.items[_i] = src->items[_i];\n"
        "            %s((void *)dst.items[_i]);\n"
        "        }\n"
        "    }\n"
        "    return dst;\n"
        "}\n"
        "void %s_free(%s *self) {\n"
        "    IRON_LIST_PIN_CHECK(self->items);\n"
        "    IRON_LIST_WALK_BEGIN(self);\n"
        "    for (int64_t _i = 0; _i < _walk.count; _i++) %s((void *)_walk.items[_i]);\n"
        "    IRON_LIST_FREE(__typeof__(*_walk.items), _walk.storage_align, _walk.items);\n"
        "    IRON_LIST_WALK_END(self);\n"
        "}\n"
        "void %s_clear(%s *self) {\n"
        "    IRON_LIST_PIN_CHECK(self->items);\n"
        "    IRON_LIST_CANCEL_SPARE(self);\n"
        "    IRON_LIST_WALK_BEGIN(self);\n"
        "    for (int64_t _i = 0; _i < _walk.count; _i++) %s((void *)_walk.items[_i]);\n"
        "    IRON_LIST_WALK_END(self);\n"
        "    self->items = _walk.items; self->capacity = _walk.capacity;\n"
        "    IRON_SLOT_LEFT(self->items, (size_t)_walk.count * sizeof(*self->items));\n"
        "}\n\n",
        result, result, result,
        result,
        elem_c, elem_c,
        result,
        retain,
        result, result, release,
        result, result, release);
    return result;
}

/* The struct of object or enum type `t` when the program defines it and it
 * is not written yet, or NULL: a type the runtime owns, a builtin generic
 * (a table, a lock or a Box is a type of its own) and an enum without
 * payloads are never waited for. */
static const char *unwritten_struct(EmitCtx *ctx, const Iron_Type *t) {
    if (ctx->types_complete || !ctx->module) return NULL;
    const char *name = NULL;
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl && !t->object.elem) {
        name = t->object.decl->name;
        if (name && iron_type_name_is_runtime_provided(name)) return NULL;
    } else if (t->kind == IRON_TYPE_ENUM && t->enu.decl && t->enu.decl->has_payloads) {
        name = t->enu.mangled_name ? t->enu.mangled_name : t->enu.decl->name;
    }
    if (!name) return NULL;
    IronLIR_TypeDeclKind kind = t->kind == IRON_TYPE_OBJECT ? IRON_LIR_TYPE_OBJECT
                                                            : IRON_LIR_TYPE_ENUM;
    for (int i = 0; i < ctx->module->type_decl_count; i++) {
        IronLIR_TypeDecl *td = ctx->module->type_decls[i];
        if (!td || td->kind != kind || !td->name || strcmp(td->name, name) != 0) continue;
        const char *c = t->kind == IRON_TYPE_OBJECT ? emit_object_type_name(name, ctx)
                      : t->enu.mangled_name ? t->enu.mangled_name
                                            : emit_mangle_name(name, ctx->arena);
        return shgeti(ctx->emitted_structs, c) < 0 ? c : NULL;
    }
    return NULL;
}

/* What `t` holds inline (directly, or through an optional, a tuple or a
 * fixed-size array) that is not written yet: the union of an interface, the
 * struct of an object or an enum. A type holding one is declared by its tag
 * ahead of it, and defined after it (#1309, #1668). */
static void byvalue_waiting_ifaces(EmitCtx *ctx, const Iron_Type *t, const char ***out,
                                   int depth) {
    if (!t || depth > 12) return;
    if (t->kind == IRON_TYPE_NULLABLE) {
        byvalue_waiting_ifaces(ctx, t->nullable.inner, out, depth + 1);
    } else if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            byvalue_waiting_ifaces(ctx, t->tuple.elem_types[i], out, depth + 1);
    } else if (t->kind == IRON_TYPE_ARRAY && t->array.is_bounded && t->array.size >= 0) {
        byvalue_waiting_ifaces(ctx, t->array.elem, out, depth + 1);
    } else if (t->kind == IRON_TYPE_INTERFACE && t->interface.decl && t->interface.decl->name &&
               ctx->iface_reg && iron_iface_lookup(ctx->iface_reg, t->interface.decl->name)) {
        const char *m = emit_mangle_name(t->interface.decl->name, ctx->arena);
        if (shgeti(ctx->emitted_unions, m) < 0) arrput(*out, m);
    } else {
        const char *m = unwritten_struct(ctx, t);
        if (m) arrput(*out, m);
    }
}

/* Whether the union or struct named `c` is written (see EmitCtx). */
static bool type_is_written(EmitCtx *ctx, const char *c) {
    return shgeti(ctx->emitted_unions, c) >= 0 || shgeti(ctx->emitted_structs, c) >= 0;
}

/* Appends `text` to the struct bodies now, or once the unions in `waiting`
 * are out (it takes the array). */
static void emit_body_after_unions(EmitCtx *ctx, const char *text, const char **waiting) {
    if (arrlen(waiting) == 0) {
        iron_strbuf_appendf(&ctx->struct_bodies, "%s", text);
        arrfree(waiting);
        return;
    }
    char *copy = iron_arena_strdup(ctx->arena, text, strlen(text));
    if (!copy) iron_oom_abort("emit_helpers.c:emit_body_after_unions");
    struct EmitPendingBody pb = { copy, waiting };
    arrput(ctx->pending_bodies, pb);
}

bool emit_type_waits_for_union(EmitCtx *ctx, const Iron_Type *t) {
    const char **waiting = NULL;
    byvalue_waiting_ifaces(ctx, t, &waiting, 0);
    bool w = arrlen(waiting) > 0;
    arrfree(waiting);
    return w;
}

void emit_text_after_unions_of(EmitCtx *ctx, const char *text, const Iron_Type *t) {
    const char **waiting = NULL;
    byvalue_waiting_ifaces(ctx, t, &waiting, 0);
    emit_body_after_unions(ctx, text, waiting);
}

void emit_struct_written(EmitCtx *ctx, const char *c_name) {
    char *done = iron_arena_strdup(ctx->arena, c_name, strlen(c_name));
    if (!done) iron_oom_abort("emit_helpers.c:emit_struct_written");
    shput(ctx->emitted_structs, done, true);
    emit_flush_pending_bodies(ctx, false, NULL);
    emit_flush_pending_tables(ctx, false);
}

void emit_flush_pending_bodies(EmitCtx *ctx, bool force, const char *ready) {
    for (int i = 0; i < (int)arrlen(ctx->pending_bodies); i++) {
        struct EmitPendingBody pb = ctx->pending_bodies[i];
        bool go = true;
        for (int j = 0; j < (int)arrlen(pb.ifaces) && go && !force; j++)
            if (!type_is_written(ctx, pb.ifaces[j]) &&
                !(ready && strcmp(ready, pb.ifaces[j]) == 0))
                go = false;
        if (!go) continue;
        arrfree(pb.ifaces);
        arrdel(ctx->pending_bodies, i);
        i--;
        iron_strbuf_appendf(&ctx->struct_bodies, "%s", pb.text);
    }
}

/* `[T?]`: a list of Iron_Optional_<T> values named Iron_List_<optional>.
 * The typedef, prototypes and lifecycle-agnostic core go with the other
 * types; _clone / _free / _clear go with the lifted functions, after the
 * glue of the element they call (an object's drop, String retain / release
 * on .value when has_value). Returns the list's C type name. */
const char *emit_ensure_nullable_list(EmitCtx *ctx, const Iron_Type *elem) {
    const char *elem_c = emit_type_to_c((Iron_Type *)elem, ctx);
    const char *result = iron_c_list_name(elem, ctx->module, ctx->arena);
    for (int i = 0; i < (int)arrlen(ctx->emitted_rc_lists); i++)
        if (strcmp(ctx->emitted_rc_lists[i], result) == 0) return result;
    arrput(ctx->emitted_rc_lists, (char *)result);

    /* The struct only points to its elements: with an optional that holds
     * an interface whose union is not out yet (#1309), the functions that
     * take the elements by size follow the union. */
    iron_strbuf_appendf(&ctx->struct_bodies,
        "typedef struct %s {\n"
        "    %s *items;\n"
        "    int64_t count;\n"
        "    int64_t capacity;\n    uint16_t storage_align;\n"
        "} %s;\n"
        "IRON_LIST_DECL(%s, %s)\n",
        result, elem_c, result, elem_c, elem_c);
    {
        const char **waiting = NULL;
        byvalue_waiting_ifaces(ctx, elem, &waiting, 0);
        char core[512];
        snprintf(core, sizeof(core), "IRON_LIST_IMPL_CORE(%s, %s)\n", elem_c, elem_c);
        emit_body_after_unions(ctx, core, waiting);
    }

    bool copy_runs = iron_lir_copy_runs_code(ctx->module, elem);
    Iron_StrBuf drop_sb = iron_strbuf_create(64);
    Iron_StrBuf copy_sb = iron_strbuf_create(64);
    emit_elem_lifecycle_stmt(ctx, &drop_sb, elem, "_walk.items[_i]", true);
    emit_elem_lifecycle_stmt(ctx, &copy_sb, elem, "dst.items[_i]", false);
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "%s %s_clone(const %s *src) {\n"
        "    %s dst;\n"
        "    dst.count = src->count;\n"
        "    dst.storage_align = iron_list_copy_alignment(src->storage_align); dst.capacity = src->count;\n"
        "    dst.items = NULL;\n"
        "    if (src->count > 0) {\n"
        "        dst.items = (%s *)IRON_LIST_ALLOC(__typeof__(*dst.items), dst.storage_align, (size_t)src->count * sizeof(%s));\n"
        "        if (!dst.items) iron_oom_abort(\"%s_clone\");\n"
        "        const __typeof__(*dst.items) *_from = src->items;\n"
        "%s"
        "        for (int64_t _i = 0; _i < dst.count; _i++) {\n"
        "            dst.items[_i] = _from[_i];\n"
        "%s"
        "        }\n"
        "%s"
        "    }\n"
        "    return dst;\n"
        "}\n"
        "void %s_clear(%s *self) {\n"
        "    IRON_LIST_PIN_CHECK(self->items);\n"
        "    IRON_LIST_CANCEL_SPARE(self);\n"
        "    IRON_LIST_WALK_BEGIN(self);\n"
        "    for (int64_t _i = 0; _i < _walk.count; _i++) {\n"
        "%s"
        "    }\n"
        "    IRON_LIST_WALK_END(self);\n"
        "    self->items = _walk.items; self->capacity = _walk.capacity;\n"
        "    IRON_SLOT_LEFT(self->items, (size_t)_walk.count * sizeof(*self->items));\n"
        "}\n"
        "void %s_free(%s *self) {\n"
        "    %s_clear(self);\n"
        "    IRON_LIST_FREE(__typeof__(*self->items), self->storage_align, self->items);\n"
        "    self->items = NULL; self->count = 0; self->capacity = 0;\n"
        "}\n\n",
        result, result, result,
        result,
        elem_c, elem_c,
        result,
        copy_runs ? IRON_EMIT_COPY_PIN : "",
        iron_strbuf_get(&copy_sb),
        copy_runs ? IRON_EMIT_COPY_UNPIN : "",
        result, result,
        iron_strbuf_get(&drop_sb),
        result, result, result);
    iron_strbuf_free(&drop_sb);
    iron_strbuf_free(&copy_sb);
    return result;
}

/* Is `t` a stdlib container whose C value is a table or a runtime handle
 * (Map, Set, Channel, Mutex, RWLock, Arena) rather than an Iron_<Name> struct? A list of them
 * needs its own instantiation (#307). */
bool emit_type_is_container_elem(const Iron_Type *t) {
    if (iron_type_is_shared_handle(t)) return true;
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl ||
        !t->object.decl->name || !t->object.elem) return false;
    const char *on = t->object.decl->name;
    return strcmp(on, "Map") == 0 || strcmp(on, "Set") == 0;
}

/* `[Map[K, V]]`, `[Set[T]]`, `[Channel[T]]`, `[Mutex[T]]`, `[RWLock[T]]`: a
 * list of tables or of handles, named as emit_type_to_c names any list
 * (iron_c_list_name). A table element is cloned and freed through the
 * table's own _copied / _drop (emitted with it by emit_ensure_hash); a
 * channel or a lock is destroyed with the list (#1873), and an element of a
 * copy of the list takes a count of its own. Returns the list's C type name. */
const char *emit_ensure_container_list(EmitCtx *ctx, const Iron_Type *elem) {
    const char *elem_c = emit_type_to_c((Iron_Type *)elem, ctx);
    const char *result = iron_c_list_name(elem, ctx->module, ctx->arena);
    for (int i = 0; i < (int)arrlen(ctx->emitted_rc_lists); i++)
        if (strcmp(ctx->emitted_rc_lists[i], result) == 0) return result;
    arrput(ctx->emitted_rc_lists, (char *)result);
    const char *suffix = result + strlen("Iron_List_");

    iron_strbuf_appendf(&ctx->struct_bodies,
        "typedef struct %s {\n"
        "    %s *items;\n"
        "    int64_t count;\n"
        "    int64_t capacity;\n    uint16_t storage_align;\n"
        "} %s;\n"
        "IRON_LIST_DECL(%s, %s)\n"
        "IRON_LIST_IMPL_CORE(%s, %s)\n",
        result, elem_c, result, elem_c, suffix, elem_c, suffix);

    bool copy_runs = iron_lir_copy_runs_code(ctx->module, elem);
    Iron_StrBuf drop_sb = iron_strbuf_create(64);
    Iron_StrBuf copy_sb = iron_strbuf_create(64);
    emit_elem_lifecycle_stmt(ctx, &drop_sb, elem, "_walk.items[_i]", true);
    emit_elem_lifecycle_stmt(ctx, &copy_sb, elem, "dst.items[_i]", false);
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "%s %s_clone(const %s *src) {\n"
        "    %s dst;\n"
        "    dst.count = src->count;\n"
        "    dst.storage_align = iron_list_copy_alignment(src->storage_align); dst.capacity = src->count;\n"
        "    dst.items = NULL;\n"
        "    if (src->count > 0) {\n"
        "        dst.items = (%s *)IRON_LIST_ALLOC(__typeof__(*dst.items), dst.storage_align, (size_t)src->count * sizeof(%s));\n"
        "        if (!dst.items) iron_oom_abort(\"%s_clone\");\n"
        "        const __typeof__(*dst.items) *_from = src->items;\n"
        "%s"
        "        for (int64_t _i = 0; _i < dst.count; _i++) {\n"
        "            dst.items[_i] = _from[_i];\n"
        "%s"
        "        }\n"
        "%s"
        "    }\n"
        "    return dst;\n"
        "}\n"
        "void %s_clear(%s *self) {\n"
        "    IRON_LIST_PIN_CHECK(self->items);\n"
        "    IRON_LIST_CANCEL_SPARE(self);\n"
        "    IRON_LIST_WALK_BEGIN(self);\n"
        "    for (int64_t _i = 0; _i < _walk.count; _i++) {\n"
        "%s"
        "    }\n"
        "    IRON_LIST_WALK_END(self);\n"
        "    self->items = _walk.items; self->capacity = _walk.capacity;\n"
        "    IRON_SLOT_LEFT(self->items, (size_t)_walk.count * sizeof(*self->items));\n"
        "}\n"
        "void %s_free(%s *self) {\n"
        "    %s_clear(self);\n"
        "    IRON_LIST_FREE(__typeof__(*self->items), self->storage_align, self->items);\n"
        "    self->items = NULL; self->count = 0; self->capacity = 0;\n"
        "}\n\n",
        result, result, result,
        result,
        elem_c, elem_c,
        result,
        copy_runs ? IRON_EMIT_COPY_PIN : "",
        iron_strbuf_get(&copy_sb),
        copy_runs ? IRON_EMIT_COPY_UNPIN : "",
        result, result,
        iron_strbuf_get(&drop_sb),
        result, result, result);
    iron_strbuf_free(&drop_sb);
    iron_strbuf_free(&copy_sb);
    return result;
}

/* --debug: a pointer variable that keeps the C type `type_c` in the debug
 * info: a type only sizeof names is left out of it (dsymutil prunes it even
 * with -fno-eliminate-unused-debug-types). It has a section of its own at
 * the end of the C: an enum, an optional, a map or a tuple has no forward
 * declaration, and among those the C named a type it did not know (#2492). */
static void emit_debug_type_anchor(EmitCtx *ctx, const char *type_c, const char *name) {
    iron_strbuf_appendf(&ctx->debug_anchors,
                        "__attribute__((used)) static %s *const iron_dbg_type_%s = 0;\n",
                        type_c, name);
}

/* The C type of `t`, declaring first what the type needs (its typedef, the
 * glue of a list, a table, a box, an optional). The name itself is
 * iron_c_type_name's, the one spelling lowering uses as well. */
const char *emit_type_to_c(const Iron_Type *t, EmitCtx *ctx) {
    if (!t) return "void";

    switch ((int)t->kind) {
        case IRON_TYPE_OBJECT: {
            /* The builtin generic objects with no plain C struct: Box[T]
             * (Iron_Box_<T>), the hash tables, and the resource types
             * (runtime handles or per-T synthesized glue). */
            const char *on = t->object.decl ? t->object.decl->name : NULL;
            const Iron_Type *e = t->object.elem;
            if (!on) break;
            if (strcmp(on, "Box") == 0 && e) {
                emit_ensure_box(ctx, e);
                (void)emit_elem_c_escaped(ctx, e);
            } else if ((strcmp(on, "Map") == 0 || strcmp(on, "Set") == 0) && e) {
                emit_ensure_hash(ctx, t);
            } else if (strcmp(on, "Mutex") == 0) {
                if (e) emit_ensure_mutex(ctx, e);
                /* --debug: a typedef named after the value's C type
                 * (Iron_Mutex__int64_t), so the formatters can show the
                 * value the lock holds. */
                if (iron_lir_emit_debug_build() && e) {
                    const char *ec = emit_type_to_c(e, ctx);
                    bool ident = ec && *ec;
                    for (const char *c = ec; ident && *c; c++)
                        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
                              (*c >= '0' && *c <= '9') || *c == '_')) ident = false;
                    if (ident) {
                        char nm[300];
                        snprintf(nm, sizeof(nm), "Iron_Mutex__%s", ec);
                        const char *res = iron_arena_strdup(ctx->arena, nm, strlen(nm));
                        if (!res) iron_oom_abort("emit_helpers.c:emit_type_to_c Mutex");
                        if (shgeti(ctx->emitted_mono_list_types, res) < 0) {
                            shput(ctx->emitted_mono_list_types, res, true);
                            iron_strbuf_appendf(&ctx->forward_decls,
                                "typedef Iron_Mutex %s;\n", res);
                            emit_debug_type_anchor(ctx, ec, res);
                        }
                    }
                }
            } else if (strcmp(on, "Channel") == 0) {
                if (e) emit_ensure_channel(ctx, e);
            } else if (strcmp(on, "MutexGuard") == 0 && e) {
                emit_ensure_mutex(ctx, e);
                (void)emit_elem_c_escaped(ctx, e);
            } else if (strcmp(on, "FileHandle") == 0) {
                emit_ensure_filehandle(ctx);
            } else if (strcmp(on, "RWLock") == 0) {
                if (e) {
                    emit_ensure_rwlock(ctx, e);
                    (void)emit_elem_c_escaped(ctx, e);
                }
            } else if ((strcmp(on, "RWReadGuard") == 0 ||
                        strcmp(on, "RWWriteGuard") == 0) && e) {
                emit_ensure_rwlock(ctx, e);
                (void)emit_elem_c_escaped(ctx, e);
            }
            break;
        }

        case IRON_TYPE_NULLABLE:
            emit_ensure_optional(ctx, t->nullable.inner);
            break;

        case IRON_TYPE_RC:
            (void)emit_type_to_c(t->rc.inner, ctx);
            break;
        case IRON_TYPE_WEAK_RC:
            (void)emit_type_to_c(t->weak_rc.inner, ctx);
            break;

        /* An unchecked pointer `T *`: the Box of its pointee is synthesized
         * too, for the signatures that name it. */
        case IRON_TYPE_PTR:
            if (t->ptr.is_unchecked && !iron_type_is_void_pointer(t)) {
                (void)emit_type_to_c(t->ptr.pointee, ctx);
                emit_ensure_box(ctx, t->ptr.pointee);
            }
            break;

        case IRON_TYPE_SIMD: {
            unsigned bits = iron_simd_lane_bits(t->simd.elem->kind);
            const char *lane = emit_type_to_c(t->simd.elem, ctx);
            const char *saved = iron_c_type_name(t, ctx->module, ctx->arena);
            char signed_lane[16];
            if (t->simd.mask) {
                snprintf(signed_lane, sizeof(signed_lane), "int%u_t", bits);
                lane = signed_lane;
            }
            if (shgeti(ctx->emitted_mono_list_types, saved) < 0) {
                shput(ctx->emitted_mono_list_types, saved, true);
                iron_strbuf_appendf(&ctx->struct_bodies,
                    "#ifdef IRON_SIMD_SCALAR\n"
                    "typedef struct { %s data[%u]; } %s;\n"
                    "#else\ntypedef %s %s __attribute__((ext_vector_type(%u), aligned(1)));\n#endif\n",
                    lane, t->simd.lanes, saved, lane, saved, t->simd.lanes);
            }
            break;
        }

        case IRON_TYPE_VIEW:
            return emit_ensure_view(ctx, t->view.elem);

        case IRON_TYPE_ARRAY: {
            /* A bounded vector [T; <=N]: its typedef must be in struct_bodies
             * before any function body names it. */
            if (t->array.is_bounded && t->array.size >= 0) {
                emit_ensure_bvec(ctx, t);
                (void)emit_type_to_c(t->array.elem, ctx);
                break;
            }
            /* A list of shared or weak handles. */
            if (t->array.elem && (t->array.elem->kind == IRON_TYPE_RC ||
                                  t->array.elem->kind == IRON_TYPE_WEAK_RC))
                return emit_ensure_rc_list(ctx, t->array.elem);
            /* A list of pointers (`[*Int]`, #324) or of SIMD vectors: plain
             * values with no glue, so the trivial list implementation fits. */
            if (t->array.elem && (t->array.elem->kind == IRON_TYPE_PTR ||
                                  t->array.elem->kind == IRON_TYPE_SIMD)) {
                const char *pe = emit_type_to_c(t->array.elem, ctx);
                const char *res = iron_c_list_name(t->array.elem, ctx->module, ctx->arena);
                const char *suffix = iron_c_list_suffix(t->array.elem, ctx->module, ctx->arena);
                if (shgeti(ctx->emitted_mono_list_types, res) < 0) {
                    shput(ctx->emitted_mono_list_types, res, true);
                    const char *storage = pe;
                    char aligned[320];
                    if (t->array.elem->kind == IRON_TYPE_SIMD) {
                        /* Vector operations allow unaligned loads, but owned
                         * rows are allocated at their logical vector width. */
                        snprintf(aligned, sizeof(aligned), "%s_element", res);
                        iron_strbuf_appendf(&ctx->struct_bodies,
                            "typedef %s %s __attribute__((aligned(sizeof(%s))));\n", pe, aligned, pe);
                        storage = aligned;
                        iron_strbuf_appendf(&ctx->struct_bodies,
                            "#pragma clang diagnostic push\n"
                            "#pragma clang diagnostic ignored \"-Wpsabi\"\n"
                            "#pragma clang diagnostic ignored \"-Wunused-function\"\n"
                            "#pragma clang attribute push (__attribute__((internal_linkage)), apply_to = function)\n");
                    }
                    iron_strbuf_appendf(&ctx->struct_bodies,
                        "typedef struct %s {\n"
                        "    %s *items;\n"
                        "    int64_t count;\n"
                        "    int64_t capacity;\n    uint16_t storage_align;\n"
                        "} %s;\n"
                        "IRON_LIST_DECL(%s, %s)\n"
                        "IRON_LIST_IMPL(%s, %s)\n",
                        res, storage, res, storage, suffix, storage, suffix);
                    if (t->array.elem->kind == IRON_TYPE_SIMD) {
                        iron_strbuf_appendf(&ctx->struct_bodies,
                            "IRON_SIMD_LIST_ADAPTERS(%s, %s)\n"
                            "#pragma clang attribute pop\n#pragma clang diagnostic pop\n"
                            "#define %s_push(s, v) %s_push_from((s), (const %s[]){(v)})\n"
                            "#define %s_insert(s, i, v) %s_insert_from((s), (i), (const %s[]){(v)})\n"
                            "#define %s_set(s, i, v) %s_set_from((s), (i), (const %s[]){(v)})\n"
                            "#define %s_get(s, i) IRON_SIMD_LIST_READ(%s, %s_get_into, (s), (i))\n"
                            "#define %s_remove(s, i) IRON_SIMD_LIST_READ(%s, %s_remove_into, (s), (i))\n"
                            "#define %s_pop(s) IRON_SIMD_LIST_READ(%s, %s_pop_into, (s))\n",
                            pe, suffix, res, res, pe, res, res, pe, res, res, pe,
                            res, pe, res, res, pe, res, res, pe, res);
                    }
                }
                return res;
            }
            /* A list of maps, sets or channels (#307). */
            if (emit_type_is_container_elem(t->array.elem))
                return emit_ensure_container_list(ctx, t->array.elem);
            /* A list of T? values (#289). */
            if (t->array.elem && t->array.elem->kind == IRON_TYPE_NULLABLE &&
                t->array.elem->nullable.inner)
                return emit_ensure_nullable_list(ctx, t->array.elem);
            /* A list of lists owns its inner lists (#176). */
            if (t->array.elem && t->array.elem->kind == IRON_TYPE_ARRAY &&
                t->array.elem->array.size < 0 && !t->array.elem->array.is_bounded)
                return emit_ensure_nested_list(ctx, t->array.elem);
            /* A list of fixed or bounded vectors, or of Box cells: declared
             * wherever its type is named (a field, a parameter, a `shared`
             * list), not only by a literal. */
            if (t->array.elem && t->array.elem->kind == IRON_TYPE_ARRAY &&
                t->array.elem->array.is_bounded && t->array.elem->array.size >= 0) {
                emit_ensure_bvec_list(ctx, t->array.elem);
                break;
            }
            if (t->array.elem && t->array.elem->kind == IRON_TYPE_OBJECT &&
                t->array.elem->object.decl && t->array.elem->object.decl->name &&
                t->array.elem->object.elem &&
                strcmp(t->array.elem->object.decl->name, "Box") == 0) {
                emit_ensure_object_list(ctx, t->array.elem);
                break;
            }
            /* Any other list (Iron_List_<elem>, Iron_SplitList_<Iface>): its
             * functions are emitted with the element type. */
            (void)emit_type_to_c(t->array.elem, ctx);
            break;
        }

        case IRON_TYPE_TUPLE:
            /* The tuple's typedef, after those of its elements. */
            emit_ensure_tuple(ctx, t);
            break;

        default:
            break;
    }
    return iron_c_type_name(t, ctx->module, ctx->arena);
}

void emit_ensure_optional(EmitCtx *ctx, const Iron_Type *inner) {
    const char *struct_name = emit_optional_struct_name(inner, ctx);

    for (int i = 0; i < (int)arrlen(ctx->emitted_optionals); i++) {
        if (strcmp(ctx->emitted_optionals[i], struct_name) == 0) return;
    }

    char *struct_name_copy = iron_arena_strdup(ctx->arena, struct_name, strlen(struct_name));
    if (!struct_name_copy) iron_oom_abort("emit_helpers.c:emit_ensure_optional struct_name");
    arrput(ctx->emitted_optionals, struct_name_copy);

    const char *c_inner = emit_type_to_c(inner, ctx);
    /* An optional holding an interface whose union is not out yet is
     * declared by its tag and defined after the union (#1309). */
    const char **waiting = NULL;
    byvalue_waiting_ifaces(ctx, inner, &waiting, 0);
    if (arrlen(waiting) > 0) {
        iron_strbuf_appendf(&ctx->struct_bodies, "typedef struct %s %s;\n",
                            struct_name, struct_name);
        Iron_StrBuf body = iron_strbuf_create(128);
        iron_strbuf_appendf(&body, "struct %s { %s value; bool has_value; };\n",
                            struct_name, c_inner);
        emit_body_after_unions(ctx, iron_strbuf_get(&body), waiting);
        iron_strbuf_free(&body);
        return;
    }
    arrfree(waiting);
    iron_strbuf_appendf(&ctx->struct_bodies,
                         "typedef struct { %s value; bool has_value; } %s;\n",
                         c_inner, struct_name);
    if (iron_type_is_void_pointer(inner))
        iron_strbuf_appendf(&ctx->struct_bodies,
                            "static inline void *iron_optional_void_ptr_to_c(%s p) {"
                            " return p.has_value ? p.value : NULL; }\n", struct_name);
}

/* Phase 59 01d: synthesise a C typedef for a tuple on demand.
 *
 *   typedef struct { T0 v0; T1 v1; ... Tn vN; } Iron_Tuple_<mangled>;
 *
 * Dedupes via ctx->emitted_tuples so the same mangled name is only
 * emitted once across the whole translation unit. Recurses into
 * element types so nested tuples (e.g. (Int, (String, Bool))) get
 * their inner typedefs ensured first. No-op when the type isn't
 * a tuple. */
void emit_ensure_tuple(EmitCtx *ctx, const Iron_Type *tuple_ty) {
    if (!tuple_ty || tuple_ty->kind != IRON_TYPE_TUPLE) return;
    const char *struct_name = tuple_ty->tuple.mangled_name;
    if (!struct_name) return;

    /* Dedupe */
    for (int i = 0; i < (int)arrlen(ctx->emitted_tuples); i++) {
        if (strcmp(ctx->emitted_tuples[i], struct_name) == 0) return;
    }

    /* Register BEFORE recursing / appending so a recursive tuple that
     * somehow references itself (not currently possible in the type
     * system, but cheap defense) breaks via the dedupe check. */
    char *struct_name_copy = iron_arena_strdup(ctx->arena, struct_name, strlen(struct_name));
    if (!struct_name_copy) iron_oom_abort("emit_helpers.c:emit_ensure_tuple struct_name");
    arrput(ctx->emitted_tuples, struct_name_copy);

    /* Recurse into nested tuple element types so their typedefs land
     * in struct_bodies FIRST. Non-tuple element typedefs are ensured
     * lazily via the emit_type_to_c calls below (which may in turn
     * trigger emit_ensure_tuple for deeper nesting). */
    for (int i = 0; i < tuple_ty->tuple.elem_count; i++) {
        const Iron_Type *elem = tuple_ty->tuple.elem_types[i];
        if (elem && elem->kind == IRON_TYPE_TUPLE) {
            emit_ensure_tuple(ctx, elem);
        }
    }

    /* The element C names first: emit_type_to_c may append the typedef of
     * an element (an optional, a list) to struct_bodies, which landed in
     * the middle of this struct (a `T?` component). */
    Iron_StrBuf fields = iron_strbuf_create(128);
    for (int i = 0; i < tuple_ty->tuple.elem_count; i++) {
        const char *c_elem = emit_type_to_c(tuple_ty->tuple.elem_types[i], ctx);
        iron_strbuf_appendf(&fields, "%s v%d; ", c_elem, i);
    }
    /* (declared by its tag ahead of an interface's union it holds, and
     * defined after it, #1309) */
    const char **waiting = NULL;
    byvalue_waiting_ifaces(ctx, tuple_ty, &waiting, 0);
    if (arrlen(waiting) > 0) {
        iron_strbuf_appendf(&ctx->struct_bodies, "typedef struct %s %s;\n",
                            struct_name, struct_name);
        Iron_StrBuf body = iron_strbuf_create(128);
        iron_strbuf_appendf(&body, "struct %s { %s};\n", struct_name, iron_strbuf_get(&fields));
        emit_body_after_unions(ctx, iron_strbuf_get(&body), waiting);
        iron_strbuf_free(&body);
    } else {
        arrfree(waiting);
        iron_strbuf_appendf(&ctx->struct_bodies, "typedef struct { %s} %s;\n",
                            iron_strbuf_get(&fields), struct_name);
    }
    iron_strbuf_free(&fields);
}

/* Phase 23 VEC-01: synthesise a C typedef for a bounded vector on demand.
 *
 *   typedef struct { uint32_t len; T data[N]; } Iron_BVec_<elem_c>_<N>;
 *
 * Dedupes via ctx->emitted_bvecs (same arrput/strcmp shape as emitted_tuples).
 * Recurses for nested bvec elements so inner typedefs land first.
 * No-op when the type is not a bounded array. */
void emit_ensure_bvec(EmitCtx *ctx, const Iron_Type *bvec_ty) {
    if (!bvec_ty || bvec_ty->kind != IRON_TYPE_ARRAY) return;
    if (!bvec_ty->array.is_bounded || bvec_ty->array.size < 0) return;

    const char *elem_c = emit_type_to_c(bvec_ty->array.elem, ctx);
    int N = bvec_ty->array.size;

    const char *struct_name = iron_c_bvec_name(bvec_ty->array.elem, N, ctx->module, ctx->arena);

    /* Dedupe: register BEFORE recursing to guard against self-reference */
    for (int i = 0; i < (int)arrlen(ctx->emitted_bvecs); i++) {
        if (strcmp(ctx->emitted_bvecs[i], struct_name) == 0) return;
    }
    char *struct_name_copy = iron_arena_strdup(ctx->arena, struct_name, strlen(struct_name));
    if (!struct_name_copy) iron_oom_abort("emit_helpers.c:emit_ensure_bvec struct_name_copy");
    arrput(ctx->emitted_bvecs, struct_name_copy);

    /* Recurse for nested bvec elem so inner typedef lands first */
    if (bvec_ty->array.elem &&
        bvec_ty->array.elem->kind == IRON_TYPE_ARRAY &&
        bvec_ty->array.elem->array.is_bounded) {
        emit_ensure_bvec(ctx, bvec_ty->array.elem);
    }

    /* A vector holding an interface whose union is not out yet (a
     * parameter type named ahead of the types) is declared by its tag and
     * defined after the union, as an optional is. */
    const char **waiting = NULL;
    byvalue_waiting_ifaces(ctx, bvec_ty->array.elem, &waiting, 0);
    if (arrlen(waiting) > 0) {
        iron_strbuf_appendf(&ctx->struct_bodies, "typedef struct %s %s;\n",
                            struct_name, struct_name);
        Iron_StrBuf body = iron_strbuf_create(128);
        iron_strbuf_appendf(&body, "struct %s { uint32_t len; %s data[%d]; };\n",
                            struct_name, elem_c, N);
        emit_body_after_unions(ctx, iron_strbuf_get(&body), waiting);
        iron_strbuf_free(&body);
        return;
    }
    arrfree(waiting);

    /* Emit: typedef struct { uint32_t len; T data[N]; } Iron_BVec_T_N; */
    iron_strbuf_appendf(&ctx->struct_bodies,
        "/* Phase 23 VEC-01: bounded vector [%s; <=%d] */\n"
        "typedef struct { uint32_t len; %s data[%d]; } %s;\n",
        elem_c, N, elem_c, N, struct_name);
}

/* Phase 37 M5 (rc-balance handoff): container element drop-need probe.
 * A Box/Mutex/Channel/RWLock element type has drop-need when it is an rc T
 * (refcount release owed at container destroy) or an object type with
 * destructor need — a user drop body, droppable object fields
 * (od_has_rc_drop_need), or the FileHandle fd wrapper whose drop is
 * emit-synthesized rather than lowered. Trivially-destructible element
 * types return false so the historical glue stays byte-identical. */
static bool emit_container_elem_drop_need(EmitCtx *ctx, const Iron_Type *elem) {
    if (!elem) return false;
    if (elem->kind == IRON_TYPE_RC) return true;
    if (elem->kind == IRON_TYPE_OBJECT && elem->object.decl) {
        struct Iron_ObjectDecl *od = elem->object.decl;
        if (od->name && strcmp(od->name, "FileHandle") == 0) return true;
        return od_has_rc_drop_need(ctx, od);
    }
    return false;
}

/* Companion to emit_container_elem_drop_need: make sure the element's
 * underlying `<elemC>_drop` destructor definition lands in lifted_funcs
 * BEFORE any container glue that references it. rc elements need no
 * synthesized dtor (iron_rc_release is a runtime symbol). */
static void emit_container_elem_ensure_dtor(EmitCtx *ctx, const Iron_Type *elem,
                                            const char *elem_c) {
    if (!elem || !elem_c) return;
    if (elem->kind != IRON_TYPE_OBJECT || !elem->object.decl) return;
    if (elem->object.decl->name &&
        strcmp(elem->object.decl->name, "FileHandle") == 0) {
        emit_ensure_filehandle(ctx);
        return;
    }
    emit_ensure_drop(ctx, elem_c, elem->object.decl);
}

/* Phase 25 UNCK-01/02 (Plan 25-02): Per-T Box synthesis — mirrors emit_ensure_bvec (line 341).
 * Synthesizes typedef + Box_T_new/Box_T_unwrap/Box_T_free helpers for each
 * concrete instantiation Iron_Box_<T>. Idempotent via emitted_boxes dedup.
 *
 * Pitfall 3 (RESEARCH): helpers go in ctx->lifted_funcs, NOT struct_bodies —
 *   lifted_funcs renders after struct_bodies so forward-reference is safe.
 * Pitfall 5 (RESEARCH): Box_T_unwrap returns bare T* (8B), NOT Iron_FatPtr (16B).
 *
 * Phase 26 (Plan 26-02): rc Box[T] rejected via E0286 — see RC-LAYOUT.md §3.1.
 *   No new diagnostic code allocated; the existing Phase 24 DROP-08 nocopy-
 *   copy violation fires at the rc allocation site because rc requires copy
 *   semantics (refcount-bump on each copy) which Box[T] forbids (nocopy). */
static const char *res_elem_stmt(EmitCtx *ctx, const Iron_Type *et, const char *lv,
                                 bool drop);

void emit_ensure_box(EmitCtx *ctx, const Iron_Type *elem_type) {
    if (!elem_type) return;

    const char *elem_c = emit_type_to_c(elem_type, ctx);
    if (!elem_c) return;

    const char *struct_name = iron_c_box_name(elem_type, ctx->module, ctx->arena);

    /* Dedupe — Phase 23/24 emitted_* pattern */
    for (int i = 0; i < (int)arrlen(ctx->emitted_boxes); i++) {
        if (strcmp(ctx->emitted_boxes[i], struct_name) == 0) return;
    }
    char *name_copy = iron_arena_strdup(ctx->arena, struct_name, strlen(struct_name));
    if (!name_copy) iron_oom_abort("emit_helpers.c:emit_ensure_box name_copy");
    arrput(ctx->emitted_boxes, name_copy);

    /* Emit typedef into struct_bodies (Pitfall 3: struct_bodies for typedef;
     * lifted_funcs for helpers — forward-reference is safe). */
    iron_strbuf_appendf(&ctx->struct_bodies,
        "/* Phase 25 UNCK-01/02: Box[%s] per-T synthesis */\n"
        "typedef struct { Iron_FatPtr inner; } %s;\n"
        /* (called by the drop of a value that holds a box of its own type,
         * `Box[Node]` in Node, which comes first, #2868) */
        "static void %s_free(%s *box);\n",
        elem_c, struct_name, struct_name, struct_name);

    /* Phase 37 (4.3 Box completion): a Box[T] owning a droppable T must run
     * T's destructor before releasing the heap cell — on the explicit
     * .free() path AND the scope-exit Iron_Box_<T>_free path (they share
     * this helper). Ensure the element dtor definition precedes the Box
     * helpers in lifted_funcs. rc Box[T] is rejected upstream (E0286), but
     * the rc arm below stays defensive-correct should that ever loosen. */
    bool box_elem_drop = emit_container_elem_drop_need(ctx, elem_type);
    if (box_elem_drop) emit_container_elem_ensure_dtor(ctx, elem_type, elem_c);
    /* (the destructor being written may be what asked for this box) */
    if (box_elem_drop && elem_type->kind == IRON_TYPE_OBJECT &&
        strcmp(elem_type->object.decl->name, "FileHandle") != 0)
        iron_strbuf_appendf(&ctx->struct_bodies, "static void %s_drop(%s *self);\n",
                            elem_c, elem_c);

    /* Emit helpers into lifted_funcs (NOT struct_bodies — Pitfall 3). */
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static %s %s_new(%s value) {\n"
        "    Iron_FatPtr fp = iron_heap_alloc(__FILE__, __LINE__, sizeof(%s));\n"
        "    ((%s *)fp.addr)[0] = value;\n"
        "    %s box; box.inner = fp; return box;\n"
        "}\n"
        "%s %s *%s_unwrap(%s *box) {\n"
        "    /* Pitfall 5: returns bare T* (8B), NOT Iron_FatPtr (16B) */\n"
        "    if (!box || !box->inner.addr) {\n"
        "        iron_panic_null_box();\n"
        "    }\n"
        "    return (%s *)box->inner.addr;\n"
        "}\n"
        "static bool %s_is_null(const %s *box) {\n"
        "    return !box || !box->inner.addr;\n"
        "}\n"
        "static %s %s_null_val(void) {\n"
        "    %s box; box.inner.addr = NULL; box.inner.gen = 0; return box;\n"
        "}\n",
        /* _new */ struct_name, struct_name, elem_c,
        elem_c, elem_c, struct_name,
        /* _unwrap: inlined in --debug builds so a null unwrap stops the
         * debugger on the Iron line (IRON_CHECK_FN, #388) */
        iron_lir_emit_debug_build() ? "IRON_CHECK_FN" : "static",
        elem_c, struct_name, struct_name,
        elem_c,
        /* _is_null */ struct_name, struct_name,
        /* _null_val */ struct_name, struct_name,
        struct_name);
    /* A String, list, closure, optional or other value that owns memory
     * but has no object drop: released through its cell drop thunk before
     * the cell is freed (Box("..." + s) leaked the string). */
    const char *cell_drop = box_elem_drop ? "NULL"
        : emit_cell_drop_fn(ctx, (Iron_Type *)elem_type);
    /* The value in the cell may be one a running operation was lent
     * through the pointer `unwrap()` gave (#2938): freed here, a part of
     * it that nothing keeps would be released under the operation, and an
     * object declared `nocopy` that the operation reads a copy of would
     * end while the copy says it is as it was. Asked before anything is
     * released, as where an assignment replaces such a value (#2320,
     * #2420). */
    char lent_ask[512];
    lent_ask[0] = 0;
    if (elem_type->kind != IRON_TYPE_RC) {
        size_t at = 0;
        if (emit_type_lent_unkept(ctx, elem_type))
            at += (size_t)snprintf(lent_ask + at, sizeof(lent_ask) - at,
                "    if (box && box->inner.addr) %s(box->inner.addr, sizeof(%s));\n",
                !emit_type_drop_part(ctx, elem_type) ? "IRON_LENT_PART_CHECK"
                : emit_type_round_held(ctx, elem_type) ? "IRON_LENT_HELD_CHECK"
                : !emit_type_drop_part_unheld(ctx, elem_type) ? "IRON_LENT_HELD_PARTS_CHECK"
                : "IRON_LENT_GUARD_CHECK", elem_c);
        if (at < sizeof(lent_ask) && emit_type_lent_single(ctx, elem_type))
            snprintf(lent_ask + at, sizeof(lent_ask) - at,
                "    if (box && box->inner.addr) IRON_LENT_REPLACE_CHECK(box->inner.addr, sizeof(%s));\n",
                elem_c);
    }
    if (!box_elem_drop && strcmp(cell_drop, "NULL") != 0) {
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "static void %s_free(%s *box) {\n"
            /* The cell of a box an interface value lent to an operation
             * owns is pinned for the operation (#2032). */
            "    if (box) IRON_LIST_PIN_CHECK(box->inner.addr);\n%s"
            "    if (box && box->inner.addr) {\n"
            "        %s(box->inner.addr);\n"
            "        iron_heap_free(box->inner); box->inner.addr = NULL;\n"
            "    }\n"
            "}\n\n",
            struct_name, struct_name, lent_ask, cell_drop);
    } else if (!box_elem_drop) {
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "static void %s_free(%s *box) {\n"
            /* The cell of a box an interface value lent to an operation
             * owns is pinned for the operation (#2032). */
            "    if (box) IRON_LIST_PIN_CHECK(box->inner.addr);\n%s"
            "    /* Phase 26 (Plan 26-02): rc Box[T] rejected via E0286 -- "
            "see RC-LAYOUT.md section 3.1 */\n"
            "    if (box && box->inner.addr) { iron_heap_free(box->inner); "
            "box->inner.addr = NULL; }\n"
            "}\n\n",
            /* _free */ struct_name, struct_name, lent_ask);
    } else if (elem_type->kind == IRON_TYPE_RC) {
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "static void %s_free(%s *box) {\n"
            /* The cell of a box an interface value lent to an operation
             * owns is pinned for the operation (#2032). */
            "    if (box) IRON_LIST_PIN_CHECK(box->inner.addr);\n"
            "    /* Phase 37: rc element — release the refcount before the cell */\n"
            "    if (box && box->inner.addr) {\n"
            "        iron_rc_release(*(void **)box->inner.addr);\n"
            "        iron_heap_free(box->inner); box->inner.addr = NULL;\n"
            "    }\n"
            "}\n\n",
            /* _free */ struct_name, struct_name);
    } else {
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "static void %s_free(%s *box) {\n"
            /* The cell of a box an interface value lent to an operation
             * owns is pinned for the operation (#2032). */
            "    if (box) IRON_LIST_PIN_CHECK(box->inner.addr);\n%s"
            "    /* Phase 37: Box[T] owns a droppable T -- run the element\n"
            "     * destructor before releasing the heap cell (UNCK-04). */\n"
            "    if (box && box->inner.addr) {\n"
            "        %s_drop((%s *)box->inner.addr);\n"
            "        iron_heap_free(box->inner); box->inner.addr = NULL;\n"
            "    }\n"
            "}\n\n",
            /* _free */ struct_name, struct_name, lent_ask, elem_c, elem_c);
    }
}

/* Phase 33 STDLIB-07/08 (Plan 33-05): build the escaped element-C suffix shared
 * by the Mutex/Channel glue mangling (mirrors emit_ensure_box's name builder).
 * Returns an arena string like "int64_t" with space/`*` escaped to `_`. */
/* View[T] / ViewMut[T] lower to `Iron_View_<elem>`: { T *ptr; int64_t len; },
 * one struct per element type for both kinds (the checker keeps a View
 * read-only). The runtime header defines the views of the scalar types
 * (IRON_VIEW_TYPEDEF in iron_intrinsics.h); any other element type gets its
 * typedef here, once. */
const char *emit_ensure_view(EmitCtx *ctx, const Iron_Type *elem) {
    const char *elem_c = emit_type_to_c(elem, ctx);
    (void)emit_elem_c_escaped(ctx, elem);
    const char *name = iron_c_view_name(elem, ctx->module, ctx->arena);
    bool predefined = false;
    switch ((int)(elem ? elem->kind : IRON_TYPE_ERROR)) {
        case IRON_TYPE_INT:   case IRON_TYPE_INT8:   case IRON_TYPE_INT16:
        case IRON_TYPE_INT32: case IRON_TYPE_INT64:
        case IRON_TYPE_UINT:  case IRON_TYPE_UINT8:  case IRON_TYPE_UINT16:
        case IRON_TYPE_UINT32: case IRON_TYPE_UINT64:
        case IRON_TYPE_FLOAT: case IRON_TYPE_FLOAT32: case IRON_TYPE_FLOAT64:
        case IRON_TYPE_BOOL:  case IRON_TYPE_STRING:
            predefined = true;
            break;
        default:
            break;
    }
    if (!predefined && shgeti(ctx->emitted_mono_list_types, name) < 0) {
        shput(ctx->emitted_mono_list_types, name, true);
        iron_strbuf_appendf(&ctx->struct_bodies,
            "typedef struct %s { %s *ptr; int64_t len; } %s;\n",
            name, elem_c, name);
    }
    return name;
}

const char *emit_elem_c_escaped(EmitCtx *ctx, const Iron_Type *elem) {
    if (!emit_type_to_c(elem, ctx)) return NULL;
    return iron_c_type_escaped(elem, ctx->module, ctx->arena);
}

/* The statement that drops (drop) the element value at lvalue `lv` of a
 * Mutex, RWLock or Channel, or fixes up a fresh bitwise copy of it (!drop),
 * or "" when the element type owns nothing. A lock and a channel own their
 * values the way a list owns its elements (manual 6.8, 9.10): the value
 * handed to Mutex(v), set(v) or send(v) is owned from then on (hir_to_lir
 * copies one taken out of a place), get() hands out a copy the caller
 * owns, set drops the value it replaces, recv moves the item out, and
 * destroying the lock or channel drops what it still holds. */
static const char *res_elem_stmt(EmitCtx *ctx, const Iron_Type *et, const char *lv,
                                 bool drop) {
    Iron_StrBuf sb = iron_strbuf_create(64);
    if (et && et->kind == IRON_TYPE_OBJECT && et->object.decl && et->object.decl->name &&
        strcmp(et->object.decl->name, "FileHandle") == 0) {
        /* nocopy: only dropped (closes the fd) */
        emit_ensure_filehandle(ctx);
        if (drop) iron_strbuf_appendf(&sb, "        Iron_FileHandle_drop(&%s);\n", lv);
    } else {
        emit_elem_lifecycle_stmt(ctx, &sb, et, lv, drop);
    }
    const char *r = iron_arena_strdup(ctx->arena, iron_strbuf_get(&sb), sb.len);
    iron_strbuf_free(&sb);
    if (!r) iron_oom_abort("emit_helpers.c:res_elem_stmt");
    return r;
}

/* What `set` of a guard does to the value it replaces: the question whether
 * an object a running call reads a copy of ends with it (#3234), and the
 * release. */
static const char *guard_set_stmt(EmitCtx *ctx, const Iron_Type *elem_type, const char *lv) {
    const char *drop = res_elem_stmt(ctx, elem_type, lv, true);
    const char *ends = emit_lent_ends_fn(ctx, elem_type);
    if (!ends) return drop;
    size_t n = strlen(drop) + strlen(ends) + strlen(lv) + 64;
    char *both = (char *)iron_arena_alloc(ctx->arena, n, 1);
    if (!both) iron_oom_abort("emit_helpers.c:guard_set_stmt");
    snprintf(both, n, "    IRON_LENT_ENDS_CHECK(&%s, %s, false);\n%s", lv, ends, drop);
    return both;
}

void emit_ensure_mutex(EmitCtx *ctx, const Iron_Type *elem_type) {
    if (!elem_type) return;
    const char *elem_c = emit_type_to_c(elem_type, ctx);
    if (!elem_c) return;
    const char *esc = emit_elem_c_escaped(ctx, elem_type);
    if (!esc) return;

    /* Guard typedef name: Iron_MutexGuard_<esc> */
    Iron_StrBuf gsb = iron_strbuf_create(48);
    iron_strbuf_appendf(&gsb, "Iron_MutexGuard_%s", esc);
    const char *guard_name = iron_arena_strdup(ctx->arena, iron_strbuf_get(&gsb), gsb.len);
    iron_strbuf_free(&gsb);
    if (!guard_name) iron_oom_abort("emit_helpers.c:emit_ensure_mutex guard_name");

    /* Dedupe on the guard name (covers the whole Mutex_<T> family). */
    for (int i = 0; i < (int)arrlen(ctx->emitted_mutexes); i++) {
        if (strcmp(ctx->emitted_mutexes[i], guard_name) == 0) return;
    }
    char *name_copy = iron_arena_strdup(ctx->arena, guard_name, strlen(guard_name));
    if (!name_copy) iron_oom_abort("emit_helpers.c:emit_ensure_mutex name_copy");
    arrput(ctx->emitted_mutexes, name_copy);

    /* Guard typedef into struct_bodies (Pitfall 3: typedef before helpers). */
    iron_strbuf_appendf(&ctx->struct_bodies,
        "/* Phase 33 STDLIB-07: Mutex[%s] per-T glue */\n"
        "typedef struct { Iron_Mutex *owner; %s *valptr; } %s;\n"
        /* (called by the drop of a value that holds a mutex of its own
         * type, `Mutex[Node?]` in Node, which comes first) */
        "static void Iron_Mutex_%s_destroy(Iron_Mutex **m);\n",
        elem_c, elem_c, guard_name, esc);

    /* The element glue comes first: it may synthesize the element type's
     * drop / copy functions, which must precede their callers. */
    const char *drop_v = res_elem_stmt(ctx, elem_type, "(*v)", true);
    const char *drop_slot = guard_set_stmt(ctx, elem_type, "(*g->valptr)");
    const char *copy_out = res_elem_stmt(ctx, elem_type, "out", false);

    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static Iron_Mutex *Iron_Mutex_%s_new(%s value) {\n"
        "    return Iron_mutex_create(&value, sizeof(%s));\n"
        "}\n",
        esc, elem_c, elem_c);
    if (*drop_v) {
        /* A function value may capture the lock: what the destroy ends may
         * then be what the handle's place lies in, which is cleared first
         * (#2932). */
        bool fn = elem_type->kind == IRON_TYPE_FUNC;
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "static void Iron_Mutex_%s_elem_drop(void *p) {\n"
            "    %s *v = (%s *)p;\n"
            "%s"
            "}\n"
            "static void Iron_Mutex_%s_destroy(Iron_Mutex **m) {\n"
            "    if (m && *m) IRON_LENT_PART_CHECK(m, sizeof(*m));\n"
            "    if (m && *m) { %sIron_Mutex_%s_elem_drop);%s }\n"
            "}\n",
            esc, elem_c, elem_c, drop_v, esc,
            fn ? "Iron_Mutex *_x = *m; *m = NULL; Iron_mutex_destroy_closure(_x, " : "Iron_mutex_destroy_with(*m, ",
            esc, fn ? "" : " *m = NULL;");
    } else {
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "static void Iron_Mutex_%s_destroy(Iron_Mutex **m) {\n"
            "    if (m && *m) IRON_LENT_PART_CHECK(m, sizeof(*m));\n"
            "    if (m && *m) { Iron_mutex_destroy(*m); *m = NULL; }\n"
            "}\n",
            esc);
    }
    /* The ranks of the locks a thread holds (#3344). Released once the lock
     * is let go: the reference the guard holds keeps the object until then. */
    bool ranks = iron_lir_lock_ranks();
    const char *site = ranks ? ", const char *file, int line" : "";
    const char *taken = ranks ? "    Iron_mutex_rank_taken(*m, file, line);\n" : "";
    const char *released = ranks ? " Iron_mutex_rank_released(g->owner);" : "";
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static %s Iron_MutexGuard_%s_lock(Iron_Mutex *const *m%s) {\n"
        "    %s guard; guard.owner = *m; Iron_mutex_retain(*m);\n"
        "%s"
        "    guard.valptr = (%s *)Iron_mutex_lock(*m);\n"
        "    return guard;\n"
        "}\n"
        "static %s Iron_MutexGuard_%s_get(%s *g) {\n"
        "    %s out = *g->valptr;\n"
        "%s"
        "    return out;\n"
        "}\n"
        /* (for a lock and a handle that stay without a count, lend_locks in
         * shared_change.c) */
        "static %s Iron_MutexGuard_%s_lent_lock(Iron_Mutex *const *m%s) {\n"
        "    %s guard; guard.owner = *m;\n"
        "%s"
        "    guard.valptr = (%s *)Iron_mutex_lock(*m);\n"
        "    return guard;\n"
        "}\n"
        "static %s Iron_MutexGuard_%s_lent_get(%s *g) { return *g->valptr; }\n"
        "static void Iron_MutexGuard_%s_lent_unlock(%s *g) {\n"
        "    if (g && g->owner) { Iron_mutex_unlock(g->owner);%s g->owner = NULL; }\n"
        "}\n"
        "static void Iron_MutexGuard_%s_set(%s *g, %s value) {\n"
        "%s"
        "    *g->valptr = value;\n"
        "}\n"
        "static void Iron_MutexGuard_%s_unlock(%s *g) {\n"
        "    if (g && g->owner) { Iron_mutex_unlock(g->owner);%s Iron_Mutex_%s_destroy(&g->owner); }\n"
        "}\n\n",
        /* _lock */   guard_name, esc, site, guard_name, taken, elem_c,
        /* _get */    elem_c, esc, guard_name, elem_c, copy_out,
        /* lent */    guard_name, esc, site, guard_name, taken, elem_c, elem_c, esc, guard_name,
                      esc, guard_name, released,
        /* _set */    esc, guard_name, elem_c, drop_slot,
        /* _unlock */ esc, guard_name, released, esc);
    /* Mutex(value, rank): a build that checks no order drops the rank. */
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static Iron_Mutex *Iron_Mutex_%s_new_ranked(%s value, int64_t rank) {\n"
        "    Iron_Mutex *m = Iron_Mutex_%s_new(value);\n"
        "    %s\n"
        "    return m;\n"
        "}\n",
        esc, elem_c, esc, ranks ? "Iron_mutex_set_rank(m, rank);" : "(void)rank;");
    if (ranks)
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "#define Iron_MutexGuard_%s_lock(m) (Iron_MutexGuard_%s_lock)((m), IRON_SITE)\n"
            "#define Iron_MutexGuard_%s_lent_lock(m) (Iron_MutexGuard_%s_lent_lock)((m), IRON_SITE)\n",
            esc, esc, esc, esc);
    iron_strbuf_appendf(&ctx->lifted_funcs, "\n");
}

void emit_ensure_channel(EmitCtx *ctx, const Iron_Type *elem_type) {
    if (!elem_type) return;
    const char *elem_c = emit_type_to_c(elem_type, ctx);
    if (!elem_c) return;
    const char *esc = emit_elem_c_escaped(ctx, elem_type);
    if (!esc) return;

    /* Dedupe key: the escaped element suffix. */
    for (int i = 0; i < (int)arrlen(ctx->emitted_channels); i++) {
        if (strcmp(ctx->emitted_channels[i], esc) == 0) return;
    }
    char *esc_copy = iron_arena_strdup(ctx->arena, esc, strlen(esc));
    if (!esc_copy) iron_oom_abort("emit_helpers.c:emit_ensure_channel esc_copy");
    arrput(ctx->emitted_channels, esc_copy);

    /* send moves the value into a slot of the ring and recv moves it out.
     * `_new` is a macro, so that the runtime is told the Iron line of the
     * `Channel[T](capacity)` whose capacity it refuses, and so are the two
     * for the line of a call on a closed channel (#3611). */
    /* (declared for the drop of an item that holds a channel of its own
     * type, which comes first) */
    iron_strbuf_appendf(&ctx->struct_bodies,
        "static void Iron_Channel_%s_destroy(Iron_Channel **ch);\n", esc);
    /* Items still queued when the channel goes away are dropped. */
    const char *drop_v = res_elem_stmt(ctx, elem_type, "(*v)", true);
    if (*drop_v) {
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "/* Channel[%s] element drop trampoline */\n"
            "static void Iron_Channel_%s_elem_drop(void *p) {\n"
            "    %s *v = (%s *)p;\n"
            "%s"
            "}\n",
            elem_c, esc, elem_c, elem_c, drop_v);
    }

    iron_strbuf_appendf(&ctx->lifted_funcs,
        "/* Phase 33 STDLIB-08: Channel[%s] per-T glue */\n"
        "#define Iron_Channel_%s_new(capacity) Iron_channel_create_of((capacity), sizeof(%s))\n"
        "static void Iron_Channel_%s_send(Iron_Channel *const *ch, %s value, const char *sf, int sl) {\n"
        "    if (!Iron_channel_put(*ch, &value)) iron_panic_channel_closed(sf, sl, true);\n"
        "}\n"
        "#define Iron_Channel_%s_send(...) (Iron_Channel_%s_send)(__VA_ARGS__, IRON_SITE)\n"
        "static %s Iron_Channel_%s_recv(Iron_Channel *const *ch, const char *sf, int sl) {\n"
        "    %s out;\n"
        "    if (!Iron_channel_take(*ch, &out)) iron_panic_channel_closed(sf, sl, false);\n"
        "    return out;\n"
        "}\n"
        "#define Iron_Channel_%s_recv(ch) (Iron_Channel_%s_recv)((ch), IRON_SITE)\n"
        "#define Iron_Channel_%s_close(ch) Iron_channel_close(*(ch))\n",
        /* comment */ elem_c,
        /* _new */    esc, elem_c,
        /* _send */   esc, elem_c, esc, esc,
        /* _recv */   elem_c, esc, elem_c, esc, esc,
        /* _close */  esc);
    if (*drop_v) {
        /* A function value may capture the channel: what the destroy ends may
         * then be what the handle's place lies in, which is cleared first
         * (#2932). */
        bool fn = elem_type->kind == IRON_TYPE_FUNC;
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "static void Iron_Channel_%s_destroy(Iron_Channel **ch) {\n"
            "    if (ch && *ch) IRON_LENT_PART_CHECK(ch, sizeof(*ch));\n"
            "    if (ch && *ch) { %sIron_Channel_%s_elem_drop);%s }\n"
            "}\n\n",
            esc,
            fn ? "Iron_Channel *_x = *ch; *ch = NULL; Iron_channel_destroy_closures(_x, " : "Iron_channel_destroy_with(*ch, ",
            esc, fn ? "" : " *ch = NULL;");
    } else {
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "static void Iron_Channel_%s_destroy(Iron_Channel **ch) {\n"
            "    if (ch && *ch) IRON_LENT_PART_CHECK(ch, sizeof(*ch));\n"
            "    if (ch && *ch) { Iron_channel_destroy(*ch); *ch = NULL; }\n"
            "}\n\n",
            /* _destroy */ esc);
    }
}

/* `send_or_stop` and `recv_or_stop` of a Channel[T] (#3348), `next` (#3611)
 * and `recv_timeout` (#1401), written the first time a program calls one. The
 * optional's C type may exist nowhere else in it. An item that was not
 * sent is dropped here. */
static void emit_ensure_channel_call(EmitCtx *ctx, const Iron_Type *elem_type, const char *call) {
    bool send = strcmp(call, "send_or_stop") == 0;
    const char *elem_c = emit_type_to_c(elem_type, ctx);
    const char *esc = emit_elem_c_escaped(ctx, elem_type);
    if (!elem_c || !esc) return;
    char key[512];
    snprintf(key, sizeof(key), "%s %s", esc, call);
    for (int i = 0; i < (int)arrlen(ctx->emitted_channels); i++)
        if (strcmp(ctx->emitted_channels[i], key) == 0) return;
    char *kept = iron_arena_strdup(ctx->arena, key, strlen(key));
    if (!kept) iron_oom_abort("emit_helpers.c:emit_ensure_channel_call");
    arrput(ctx->emitted_channels, kept);

    if (send) {
        const char *drop_v = res_elem_stmt(ctx, elem_type, "value", true);
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "static bool Iron_Channel_%s_send_or_stop(Iron_Channel *const *ch, %s value) {\n"
            "    if (Iron_channel_send_or_stop(*ch, &value)) return true;\n"
            "%s"
            "    return false;\n"
            "}\n\n",
            esc, elem_c, drop_v);
        return;
    }
    emit_ensure_optional(ctx, elem_type);
    const char *opt_c = emit_optional_struct_name(elem_type, ctx);
    bool timed = strcmp(call, "recv_timeout") == 0;
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static %s Iron_Channel_%s_%s(Iron_Channel *const *ch%s) {\n"
        "    %s out;\n"
        "    iron_mem_set(&out, 0, sizeof out);\n"
        "    out.has_value = Iron_channel_%s(*ch, &out.value%s);\n"
        "    return out;\n"
        "}\n\n",
        opt_c, esc, call, timed ? ", int64_t ms" : "", opt_c, call, timed ? ", ms" : "");
}

void emit_ensure_rwlock(EmitCtx *ctx, const Iron_Type *elem_type) {
    if (!elem_type) return;
    const char *elem_c = emit_type_to_c(elem_type, ctx);
    if (!elem_c) return;
    const char *esc = emit_elem_c_escaped(ctx, elem_type);
    if (!esc) return;

    /* Lock typedef name: Iron_RWLock_<esc> */
    Iron_StrBuf lsb = iron_strbuf_create(48);
    iron_strbuf_appendf(&lsb, "Iron_RWLock_%s", esc);
    const char *lock_name = iron_arena_strdup(ctx->arena, iron_strbuf_get(&lsb), lsb.len);
    iron_strbuf_free(&lsb);
    if (!lock_name) iron_oom_abort("emit_helpers.c:emit_ensure_rwlock lock_name");

    for (int i = 0; i < (int)arrlen(ctx->emitted_rwlocks); i++) {
        if (strcmp(ctx->emitted_rwlocks[i], lock_name) == 0) return;
    }
    char *name_copy = iron_arena_strdup(ctx->arena, lock_name, strlen(lock_name));
    if (!name_copy) iron_oom_abort("emit_helpers.c:emit_ensure_rwlock name_copy");
    arrput(ctx->emitted_rwlocks, name_copy);

    /* Typedefs (lock + read/write guards) into struct_bodies. */
    /* The lock holds its value inline and is itself held by a pointer: its
     * struct waits for a value whose type is not written yet (#2401). */
    iron_strbuf_appendf(&ctx->struct_bodies,
        "/* Phase 33 STDLIB-07: RWLock[%s] per-T glue */\n"
        "typedef struct %s %s;\n"
        "typedef struct { %s *owner; } Iron_RWReadGuard_%s;\n"
        "typedef struct { %s *owner; } Iron_RWWriteGuard_%s;\n",
        elem_c, lock_name, lock_name,
        lock_name, esc,
        lock_name, esc);
    iron_strbuf_appendf(&ctx->struct_bodies,
        "static void Iron_RWLock_%s_retain(%s *l);\n", esc, lock_name);
    /* A function value may capture the lock it is stored in (#2932); its
     * env asks this one (iron_closure_left_alone). */
    if (elem_type->kind == IRON_TYPE_FUNC) {
        iron_strbuf_appendf(&ctx->struct_bodies,
            "static bool Iron_RWLock_%s_end_closure(%s *l, void *env);\n", esc, lock_name);
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "static bool Iron_RWLock_%s_end_closure(%s *l, void *env) {\n"
            "    return l && iron_rwlock_end_closure(&l->lk, &l->refs, &l->value, env);\n"
            "}\n", esc, lock_name);
    }
    Iron_StrBuf lock_body = iron_strbuf_create(128);
    iron_strbuf_appendf(&lock_body,
        "struct %s { iron_rwlock_t lk; iron_atomic_u64 refs; %s value; };\n",
        lock_name, elem_c);
    emit_text_after_unions_of(ctx, iron_strbuf_get(&lock_body), elem_type);
    iron_strbuf_free(&lock_body);

    /* The drop of a value that holds a lock of its own type calls the
     * destroy below before it is defined (`RWLock[Node?]` in Node). */
    iron_strbuf_appendf(&ctx->struct_bodies,
        "static void Iron_RWLock_%s_destroy(%s **l);\n", esc, lock_name);

    /* The value is embedded in the lock (no runtime destroy function), so
     * the glue itself drops it, and get / set copy and drop as Mutex does. */
    const char *drop_parked = res_elem_stmt(ctx, elem_type, "(*l)->value", true);
    const char *drop_slot = guard_set_stmt(ctx, elem_type, "g->owner->value");
    const char *copy_out = res_elem_stmt(ctx, elem_type, "out", false);

    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static %s *Iron_RWLock_%s_new(%s value) {\n"
        "    %s *l = (%s *)iron_mem_alloc(sizeof(%s));\n"
        "    if (!l) iron_oom_abort(\"RWLock new\");\n"
        "    IRON_RWLOCK_INIT(l->lk); IRON_ATOMIC_U64_INIT(l->refs, 1);\n"
        "    l->value = value; return l;\n"
        "}\n"
        /* a spawned task's reference (manual 7.1); destroy drops one */
        "static void Iron_RWLock_%s_retain(%s *l) {\n"
        "    if (l) (void)IRON_ATOMIC_U64_FETCH_ADD_RELAXED(l->refs, 1);\n"
        "}\n"
        "static void Iron_RWLock_%s_destroy(%s **l) {\n"
        "    if (l && *l) IRON_LENT_PART_CHECK(l, sizeof(*l));\n"
        "%s"
        "    if (l && *l && !iron_shared_release(&(*l)->refs)) { *l = NULL; return; }\n"
        "    if (l && *l) {\n"
        "%s"
        "        IRON_RWLOCK_DESTROY((*l)->lk); iron_mem_free(*l); *l = NULL;\n"
        "    }\n"
        "}\n",
        /* _new */      lock_name, esc, elem_c, lock_name, lock_name, lock_name,
        /* _retain */   esc, lock_name,
        /* _destroy */  esc, lock_name,
        /* a function value may capture the lock (#2932) */
        elem_type->kind != IRON_TYPE_FUNC ? "" :
        "    if (l && *l && iron_rwlock_try_wrlock(&(*l)->lk)) {\n"
        "        Iron_Closure _dead;\n"
        "        bool _done = iron_closure_left_alone(&(*l)->value, *l, &(*l)->refs, &_dead);\n"
        "        IRON_RWLOCK_WRUNLOCK((*l)->lk);\n"
        "        if (_done) { *l = NULL; iron_closure_release(_dead); return; }\n"
        "    }\n",
        drop_parked);
    /* As a Mutex (#3344). */
    bool ranks = iron_lir_lock_ranks();
    const char *site = ranks ? ", const char *file, int line" : "";
    const char *rd_taken = ranks ? "    iron_rwlock_rank_taken(&(*l)->lk, true, file, line);\n" : "";
    const char *wr_taken = ranks ? "    iron_rwlock_rank_taken(&(*l)->lk, false, file, line);\n" : "";
    const char *released = ranks ? " iron_rwlock_rank_released(&g->owner->lk);" : "";
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static Iron_RWReadGuard_%s Iron_RWReadGuard_%s_read(%s *const *l%s) {\n"
        "    if (!*l) iron_lock_gone(\"read() on an RWLock\");\n"
        "    Iron_RWReadGuard_%s g; g.owner = *l; Iron_RWLock_%s_retain(*l);\n"
        "%s"
        "    IRON_RWLOCK_RDLOCK((*l)->lk); return g;\n"
        "}\n"
        "static Iron_RWWriteGuard_%s Iron_RWWriteGuard_%s_write(%s *const *l%s) {\n"
        "    if (!*l) iron_lock_gone(\"write() on an RWLock\");\n"
        "    Iron_RWWriteGuard_%s g; g.owner = *l; Iron_RWLock_%s_retain(*l);\n"
        "%s"
        "    IRON_RWLOCK_WRLOCK((*l)->lk); return g;\n"
        "}\n"
        "static %s Iron_RWReadGuard_%s_get(Iron_RWReadGuard_%s *g) {\n"
        "    %s out = g->owner->value;\n"
        "%s"
        "    return out;\n"
        "}\n"
        "static %s Iron_RWWriteGuard_%s_get(Iron_RWWriteGuard_%s *g) {\n"
        "    %s out = g->owner->value;\n"
        "%s"
        "    return out;\n"
        "}\n"
        "static void Iron_RWWriteGuard_%s_set(Iron_RWWriteGuard_%s *g, %s value) {\n"
        "%s"
        "    g->owner->value = value;\n"
        "}\n"
        "static void Iron_RWReadGuard_%s_rdunlock(Iron_RWReadGuard_%s *g) {\n"
        "    if (g && g->owner) { IRON_RWLOCK_RDUNLOCK(g->owner->lk);%s Iron_RWLock_%s_destroy(&g->owner); }\n"
        "}\n"
        "static void Iron_RWWriteGuard_%s_wrunlock(Iron_RWWriteGuard_%s *g) {\n"
        "    if (g && g->owner) { IRON_RWLOCK_WRUNLOCK(g->owner->lk);%s Iron_RWLock_%s_destroy(&g->owner); }\n"
        "}\n\n",
        /* _read */     esc, esc, lock_name, site, esc, esc, rd_taken,
        /* _write */    esc, esc, lock_name, site, esc, esc, wr_taken,
        /* read_get */  elem_c, esc, esc, elem_c, copy_out,
        /* write_get */ elem_c, esc, esc, elem_c, copy_out,
        /* write_set */ esc, esc, elem_c, drop_slot,
        /* rdunlock */  esc, esc, released, esc,
        /* wrunlock */  esc, esc, released, esc);
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static %s *Iron_RWLock_%s_new_ranked(%s value, int64_t rank) {\n"
        "    %s *l = Iron_RWLock_%s_new(value);\n"
        "    %s\n"
        "    return l;\n"
        "}\n",
        lock_name, esc, elem_c, lock_name, esc,
        ranks ? "iron_rwlock_set_rank(&l->lk, rank);" : "(void)rank;");
    if (ranks)
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "#define Iron_RWReadGuard_%s_read(l) (Iron_RWReadGuard_%s_read)((l), IRON_SITE)\n"
            "#define Iron_RWWriteGuard_%s_write(l) (Iron_RWWriteGuard_%s_write)((l), IRON_SITE)\n",
            esc, esc, esc, esc);
    iron_strbuf_appendf(&ctx->lifted_funcs, "\n");
}

/* hir_to_lir names the Box / Mutex / RWLock / Channel glue it calls with a
 * format and the element type (func_ref.res_elem): only here are the C
 * names of every element type known (a list, a Map, a generic object). */
void emit_resolve_resource_calls(EmitCtx *ctx) {
    if (!ctx || !ctx->module) return;
    for (int fi = 0; fi < ctx->module->func_count; fi++) {
        IronLIR_Func *fn = ctx->module->funcs[fi];
        if (!fn) continue;
        for (int vi = 0; vi < (int)arrlen(fn->value_table); vi++) {
            IronLIR_Instr *ref = fn->value_table[vi];
            if (!ref || ref->kind != IRON_LIR_FUNC_REF || !ref->func_ref.res_elem ||
                !ref->func_ref.func_name)
                continue;
            const Iron_Type *et = ref->func_ref.res_elem;
            const char *fmt = ref->func_ref.func_name;
            if (strncmp(fmt, "Iron_Box_", 9) == 0) emit_ensure_box(ctx, et);
            else if (strncmp(fmt, "Iron_Mutex", 10) == 0) emit_ensure_mutex(ctx, et);
            else if (strncmp(fmt, "Iron_Channel", 12) == 0) {
                emit_ensure_channel(ctx, et);
                const char *call = fmt + strlen("Iron_Channel_%s_");
                if (strcmp(call, "next") == 0 || strcmp(call, "recv_timeout") == 0 || strstr(call, "_or_stop"))
                    emit_ensure_channel_call(ctx, et, call);
            }
            else emit_ensure_rwlock(ctx, et);
            const char *esc = emit_elem_c_escaped(ctx, et);
            if (!esc) continue;
            size_t n = strlen(fmt) + strlen(esc) + 1;
            char *out = (char *)iron_arena_alloc(ctx->arena, n, 1);
            if (!out) iron_oom_abort("emit_helpers.c:emit_resolve_resource_calls");
            snprintf(out, n, fmt, esc);
            ref->func_ref.func_name = out;
            ref->func_ref.res_elem = NULL;
        }
    }
}

void emit_ensure_filehandle(EmitCtx *ctx) {
    if (ctx->emitted_filehandle) return;
    ctx->emitted_filehandle = true;

    iron_strbuf_appendf(&ctx->struct_bodies,
        "/* Phase 33 STDLIB-09: FileHandle nocopy fd wrapper */\n"
        "typedef struct { int fd; int64_t stamp; } Iron_FileHandle;\n"
        /* Phase 33 STDLIB-02 (Plan 33-04): forward prototypes so a
         * Iron_List_Iron_FileHandle _free emitted into struct_bodies (which
         * renders before lifted_funcs) can call the per-element drop without
         * an implicit-declaration error. */
        "static Iron_FileHandle Iron_FileHandle_adopt(int64_t fd);\n"
        "static void Iron_FileHandle_close(Iron_FileHandle *fh);\n"
        "static void Iron_FileHandle_drop(Iron_FileHandle *fh);\n");

    /* adopt makes the handle of a descriptor iron_filehandle_open just
     * returned (its stamp is the one the runtime registered it under);
     * close closes it once. The record is never written after it is
     * made: a handle is reached through a `shared` reference that tasks
     * may hold (its fields are `val`, which is what the thread rule
     * reads), so whether the file is closed is the runtime's to know,
     * under its lock, and close used to race with every read of `fd`
     * in another task by setting it to -1 (#2209). */
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static Iron_FileHandle Iron_FileHandle_adopt(int64_t fd) {\n"
        "    Iron_FileHandle fh; fh.fd = (int)fd;\n"
        "    fh.stamp = iron_filehandle_stamp(fh.fd);\n"
        "    return fh;\n"
        "}\n"
        "static void Iron_FileHandle_close(Iron_FileHandle *fh) {\n"
        "    if (fh) iron_filehandle_close(fh->fd, fh->stamp);\n"
        "}\n"
        "static void Iron_FileHandle_drop(Iron_FileHandle *fh) {\n"
        "    if (fh) iron_filehandle_drop(fh->fd, fh->stamp);\n"
        "}\n\n");
}

/* Map a type annotation name to a C type string without needing Iron_Codegen */
const char *emit_annotation_to_c(const char *name, EmitCtx *ctx) {
    if (strcmp(name, "Int") == 0)     return "int64_t";
    if (strcmp(name, "Int8") == 0)    return "int8_t";
    if (strcmp(name, "Int16") == 0)   return "int16_t";
    if (strcmp(name, "Int32") == 0)   return "int32_t";
    if (strcmp(name, "Int64") == 0)   return "int64_t";
    if (strcmp(name, "UInt") == 0)    return "uint64_t";
    if (strcmp(name, "UInt8") == 0)   return "uint8_t";
    if (strcmp(name, "UInt16") == 0)  return "uint16_t";
    if (strcmp(name, "UInt32") == 0)  return "uint32_t";
    if (strcmp(name, "UInt64") == 0)  return "uint64_t";
    if (strcmp(name, "Float") == 0)   return "double";
    if (strcmp(name, "Float32") == 0) return "float";
    if (strcmp(name, "Float64") == 0) return "double";
    if (strcmp(name, "Bool") == 0)    return "bool";
    if (strcmp(name, "String") == 0)  return "Iron_String";
    if (strcmp(name, "Arena") == 0)   return "Iron_Arena_RT *";   /* (as emit_type_to_c, #1872) */
    return emit_mangle_name(name, ctx->arena);
}

/* ── Array parameter mode helpers ────────────────────────────────────────── */

/* Look up the ArrayParamMode for a given function + param index. */
ArrayParamMode emit_get_array_param_mode(EmitCtx *ctx, const char *func_name,
                                          int param_index) {
    IronLIR_Func *fn = emit_find_ir_func(ctx, func_name);
    if (fn && param_index >= 0 && param_index < fn->param_count &&
        emit_list_has_columns(ctx, fn->params[param_index].type)) return ARRAY_PARAM_LIST;
    return iron_lir_get_array_param_mode(ctx->opt_info, func_name, param_index,
                                         ctx->arena);
}

/* Find an IronLIR_Func in the module by IR name. */
IronLIR_Func *emit_find_ir_func(EmitCtx *ctx, const char *ir_name) {
    return iron_lir_module_find_func(ctx->module, ir_name);
}

/* ── Block label resolution ──────────────────────────────────────────────── */

/* Build a unique C label for a block: "<sanitized_label>_b<id>".
 * This avoids duplicate-label errors when nested control flow reuses
 * the same label string (e.g., multiple "if_merge" blocks in one function). */
const char *emit_make_block_label(IronLIR_BlockId id, const char *raw_label,
                                   Iron_Arena *arena) {
    /* Sanitize dots first */
    const char *san = emit_c_user_identifier(emit_sanitize_label(raw_label, arena), arena);
    /* Allocate "label_b<id>\0" */
    size_t san_len = strlen(san);
    /* Max digits for a 32-bit int = 10 + "b" prefix + "_" + NUL = 14 extra */
    char *buf = (char *)iron_arena_alloc(arena, san_len + 16, 1);
    if (!buf) iron_oom_abort("emit_helpers.c:emit_make_block_label");
    snprintf(buf, san_len + 16, "%s_b%d", san, (int)id);
    return buf;
}

const char *emit_resolve_label(IronLIR_Func *fn, IronLIR_BlockId id,
                                Iron_Arena *arena) {
    for (int i = 0; i < fn->block_count; i++) {
        if (fn->blocks[i]->id == id) {
            return emit_make_block_label(id, fn->blocks[i]->label, arena);
        }
    }
    return "unknown_block";
}

/* ── Instruction emission utilities ──────────────────────────────────────── */

void emit_indent(Iron_StrBuf *sb, int level) {
    for (int i = 0; i < level * 4; i++) {
        iron_strbuf_append(sb, " ", 1);
    }
}

static EmitValueName *g_value_names;  /* --debug: the current function's */

void emit_set_value_names(EmitValueName *names) {
    g_value_names = names;
}

static _Thread_local EmitValueName *g_place_names;

EmitValueName *emit_set_place_names(EmitValueName *names) {
    EmitValueName *before = g_place_names;
    g_place_names = names;
    return before;
}

const char *emit_vname(IronLIR_ValueId id) {
    if (g_place_names) {
        ptrdiff_t i = hmgeti(g_place_names, id);
        if (i >= 0) return g_place_names[i].value;
    }
    if (g_value_names) {
        ptrdiff_t i = hmgeti(g_value_names, id);
        if (i >= 0) return g_value_names[i].value;
    }
    static char bufs[8][24];
    static unsigned next;
    char *b = bufs[next++ & 7];
    snprintf(b, sizeof(bufs[0]), "_v%u", id);
    return b;
}

/* Emit the C name for a value: _v{id}, or its Iron name (--debug). */
/* The synthetic parameter id denotes the value at the incoming address.
 * Keeping it an lvalue also lets a nested call reborrow the same storage. */
static _Thread_local const IronLIR_Func *lent_params_func;
static _Thread_local EmitCtx *lent_params_ctx;
void emit_set_lent_parameters(const IronLIR_Func *fn, EmitCtx *ctx) {
    lent_params_func = fn;
    lent_params_ctx = ctx;
}

bool emit_enum_is_tagless(const Iron_Type *t, int *full, int *field) {
    if (!t || t->kind != IRON_TYPE_ENUM || !t->enu.decl || !t->enu.decl->has_payloads ||
        t->enu.decl->variant_count != 2 || !t->enu.payload_is_boxed) return false;
    const Iron_EnumVariant *a = (const Iron_EnumVariant *)t->enu.decl->variants[0];
    const Iron_EnumVariant *b = (const Iron_EnumVariant *)t->enu.decl->variants[1];
    int with = a->payload_count > 0 ? 0 : 1;
    const Iron_EnumVariant *v = with == 0 ? a : b;
    if ((with == 0 ? b : a)->payload_count > 0 || !t->enu.payload_is_boxed[with]) return false;
    for (int k = 0; k < v->payload_count; k++) {
        if (!t->enu.payload_is_boxed[with][k]) continue;
        if (full) *full = with;
        if (field) *field = k;
        return true;
    }
    return false;
}

const char *emit_enum_tag_open(const Iron_Type *t) {
    return emit_enum_is_tagless(t, NULL, NULL) ? "((" : "(";
}

const char *emit_enum_tag_close(EmitCtx *ctx, const Iron_Type *t) {
    int full = 0, field = 0;
    if (!emit_enum_is_tagless(t, &full, &field)) return ").tag";
    const char *tc = emit_type_to_c((Iron_Type *)t, ctx);
    const char *some = emit_c_user_identifier(((Iron_EnumVariant *)t->enu.decl->variants[full])->name, ctx->arena);
    const char *none = emit_c_user_identifier(((Iron_EnumVariant *)t->enu.decl->variants[1 - full])->name, ctx->arena);
    Iron_StrBuf sb = iron_strbuf_create(128);
    iron_strbuf_appendf(&sb, ").data.%s._%d ? %s_TAG_%s : %s_TAG_%s)", some, field, tc, some, tc, none);
    const char *out = iron_arena_strdup(ctx->arena, iron_strbuf_get(&sb), sb.len);
    iron_strbuf_free(&sb);
    if (!out) iron_oom_abort("emit_helpers.c:emit_enum_tag_close");
    return out;
}

const char *emit_enum_tag(EmitCtx *ctx, const Iron_Type *t, const char *lv) {
    bool tagless = emit_enum_is_tagless(t, NULL, NULL);
    Iron_StrBuf sb = iron_strbuf_create(128);
    if (tagless) iron_strbuf_appendf(&sb, "((%s%s", lv, emit_enum_tag_close(ctx, t));
    else iron_strbuf_appendf(&sb, "%s.tag", lv);
    const char *out = iron_arena_strdup(ctx->arena, iron_strbuf_get(&sb), sb.len);
    iron_strbuf_free(&sb);
    if (!out) iron_oom_abort("emit_helpers.c:emit_enum_tag");
    return out;
}

void emit_val(Iron_StrBuf *sb, IronLIR_ValueId id) {
    if (lent_params_func && id > 0 && id <= (IronLIR_ValueId)lent_params_func->param_count &&
        lent_params_func->param_is_lent && lent_params_func->param_is_lent[id - 1]) {
        const Iron_Type *pt = lent_params_func->params[id - 1].type;
        bool optional = iron_type_lends_plain(pt);
        const Iron_Type *ot = optional ? pt->nullable.inner : pt;
        const char *row = lent_params_ctx && ot && ot->kind == IRON_TYPE_OBJECT && ot->object.decl
            ? emit_object_in_columns(lent_params_ctx, ot->object.decl->name) : NULL;
        /* The place may be a row lent out of a list in columns: what lies
         * behind the address was gathered for the call and only names it,
         * so the value is gathered again where it is read (#3240). */
        if (row && optional)
            iron_strbuf_appendf(sb, "(IRON_LENT_IS_PLAIN(%s) ? (%s){ .value = Iron_List_%s_read_ref("
                                "(%s *)&IRON_LENT_PLACE(%s)->value), .has_value = true } : *%s)",
                                emit_vname(id), emit_type_to_c(pt, lent_params_ctx), row, row,
                                emit_vname(id), emit_vname(id));
        else if (row)
            iron_strbuf_appendf(sb, "(*Iron_List_%s_seen_ref((%s *)%s, &(%s){0}))", row, row, emit_vname(id), row);
        else if (lent_params_ctx && optional)
            iron_strbuf_appendf(sb, "IRON_LENT_READ(%s, %s)",
                                emit_type_to_c(pt, lent_params_ctx), emit_vname(id));
        else
            iron_strbuf_appendf(sb, "(*%s)", emit_vname(id));
        return;
    }
    iron_strbuf_appendf(sb, "%s", emit_vname(id));
}

/* ── Value helpers ───────────────────────────────────────────────────────── */

/* Determine whether the target object type should use -> (pointer) or . */
bool emit_type_is_pointer(const Iron_Type *t) {
    if (!t) return false;
    if (t->kind == IRON_TYPE_RC) return true;
    if (t->kind == IRON_TYPE_NULLABLE) {
        /* nullable pointers */
        return false;
    }
    return false;
}

/* Determine if a LIR value represents a heap/rc pointer -- used for GET_FIELD / SET_FIELD
 * to decide whether to emit `->` or `.`.
 *
 * Returns true when:
 *   - The producing instruction is HEAP_ALLOC or RC_ALLOC (direct heap pointer), OR
 *   - The producing instruction is LOAD, and the alloca it reads holds a pointer (its
 *     alloc_type is IRON_TYPE_RC, which hir_to_lir.c sets when the init is heap/rc).
 */
bool emit_val_is_heap_ptr(IronLIR_Func *fn, IronLIR_ValueId vid) {
    if (vid == IRON_LIR_VALUE_INVALID) return false;
    /* Phase 80 MUT-07: the mut-receiver param (vid==1) is emitted by
     * emit_func_signature as `T *_v1` (pointer), so field access through it
     * must use `->` not `.`. Parameter values have NULL entries in
     * value_table, so this check has to come BEFORE the instr-NULL guard. */
    if (fn->is_mut_receiver_method && vid == 1) return true;
    /* Any value typed `rc T` (an rc parameter, field read, call result) is
     * a T* in C. */
    {
        Iron_Type *vt = emit_get_value_type(fn, vid);
        if (vt && vt->kind == IRON_TYPE_RC) return true;
    }
    if (vid >= (IronLIR_ValueId)arrlen(fn->value_table)) return false;
    IronLIR_Instr *instr = fn->value_table[vid];
    if (!instr) return false;
    if (instr->kind == IRON_LIR_HEAP_ALLOC || instr->kind == IRON_LIR_RC_ALLOC)
        return true;
    /* The payload of a null-checked `rc T?` (a CAST to rc T) is the rc
     * pointer itself. */
    if (instr->kind == IRON_LIR_CAST && instr->cast.target_type &&
        instr->cast.target_type->kind == IRON_TYPE_RC)
        return true;
    /* LOAD from an RC-typed alloca: the alloca was declared as T* (via RC wrapper).
     * hir_to_lir.c sets the alloca type to IRON_TYPE_RC when the init is heap/rc. */
    if (instr->kind == IRON_LIR_LOAD) {
        IronLIR_ValueId ptr = instr->load.ptr;
        if (ptr != IRON_LIR_VALUE_INVALID &&
            ptr < (IronLIR_ValueId)arrlen(fn->value_table) &&
            fn->value_table[ptr] &&
            fn->value_table[ptr]->kind == IRON_LIR_ALLOCA &&
            fn->value_table[ptr]->alloca.alloc_type &&
            fn->value_table[ptr]->alloca.alloc_type->kind == IRON_TYPE_RC) {
            return true;
        }
    }
    return false;
}

/* Phase 21: Returns true when the LIR value was produced by IRON_LIR_HEAP_ALLOC
 * (Iron_FatPtr local — post-migration type).  Distinct from emit_val_is_heap_ptr
 * which also returns true for IRON_LIR_RC_ALLOC (T * local — still a pointer).
 * Used at field-access / field-store / addr-of sites to select the
 * `((T *)_vN.addr)->field` form vs `_vN->field` for RC pointers. */
/* A heap / arena binding's slot: an alloca typed as a checked pointer `*T`
 * whose loads are typed T (the binding's surface type). hir_to_lir types
 * those slots this way so they hold the Iron_FatPtr handle; a genuine
 * `*T` pointer variable's loads are typed `*T` instead. */
bool emit_slot_is_heap_handle(IronLIR_Func *fn, IronLIR_ValueId slot,
                              Iron_Type *load_type) {
    if (slot == IRON_LIR_VALUE_INVALID ||
        slot >= (IronLIR_ValueId)arrlen(fn->value_table)) return false;
    IronLIR_Instr *a = fn->value_table[slot];
    if (!a || a->kind != IRON_LIR_ALLOCA || !a->alloca.alloc_type) return false;
    Iron_Type *at = a->alloca.alloc_type;
    return at->kind == IRON_TYPE_PTR && !at->ptr.is_unchecked &&
           load_type && load_type->kind != IRON_TYPE_PTR &&
           at->ptr.pointee && iron_type_equals(at->ptr.pointee, load_type);
}

/* A LOAD of a heap / arena binding slot (see emit_slot_is_heap_handle). */
static bool emit_is_heap_handle_load(IronLIR_Instr *instr, IronLIR_Func *fn) {
    return instr && instr->kind == IRON_LIR_LOAD &&
           emit_slot_is_heap_handle(fn, instr->load.ptr, instr->type);
}

bool emit_val_is_heap_fat_ptr(IronLIR_Func *fn, IronLIR_ValueId vid) {
    if (vid == IRON_LIR_VALUE_INVALID) return false;
    if (vid >= (IronLIR_ValueId)arrlen(fn->value_table)) return false;
    IronLIR_Instr *instr = fn->value_table[vid];
    if (!instr) return false;
    /* Phase 28 ARENA-03 (Plan 28-04): IRON_LIR_ARENA_ALLOC also produces an
     * Iron_FatPtr local whose .addr points at the arena-allocated object, so
     * ADDR_OF / field-access through it uses the same ((T *)_vN.addr) form. */
    return instr->kind == IRON_LIR_HEAP_ALLOC ||
           instr->kind == IRON_LIR_ARENA_ALLOC ||
           emit_is_heap_handle_load(instr, fn);
}

/* Phase 21: Returns true when a value is ANY Iron_FatPtr at runtime:
 * IRON_LIR_HEAP_ALLOC (heap binding) OR IRON_LIR_ADDR_OF (pointer-to-heap/stack).
 * Both produce C locals of type Iron_FatPtr, so field-access and deref sites
 * must use the ((T *)_vN.addr)->field form rather than _vN.field. */
bool emit_val_is_any_fat_ptr(IronLIR_Func *fn, IronLIR_ValueId vid) {
    if (vid == IRON_LIR_VALUE_INVALID) return false;
    if (vid >= (IronLIR_ValueId)arrlen(fn->value_table)) return false;
    IronLIR_Instr *instr = fn->value_table[vid];
    if (!instr) return false;
    /* Phase 28 ARENA-03 (Plan 28-04): IRON_LIR_ARENA_ALLOC joins HEAP_ALLOC /
     * ADDR_OF as an Iron_FatPtr-producing opcode. */
    return instr->kind == IRON_LIR_HEAP_ALLOC ||
           instr->kind == IRON_LIR_ARENA_ALLOC ||
           instr->kind == IRON_LIR_ADDR_OF ||
           emit_is_heap_handle_load(instr, fn);
}

/* --debug: the C type of a checked pointer or heap handle to `pointee_c`,
 * a typedef of Iron_FatPtr named after the pointee
 * (Iron_FatPtr__Iron_Worker), so the debugger formatters (src/debug) can
 * show the value it points at. Plain Iron_FatPtr in other builds, and for a
 * pointee that is not a C identifier. */
const char *emit_debug_fatptr(EmitCtx *ctx, const char *pointee_c) {
    if (!iron_lir_emit_debug_build() || !pointee_c || !*pointee_c) return "Iron_FatPtr";
    for (const char *c = pointee_c; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
              (*c >= '0' && *c <= '9') || *c == '_')) return "Iron_FatPtr";
    char name[300];
    snprintf(name, sizeof(name), "Iron_FatPtr__%s", pointee_c);
    const char *res = iron_arena_strdup(ctx->arena, name, strlen(name));
    if (!res) iron_oom_abort("emit_helpers.c:emit_debug_fatptr");
    if (shgeti(ctx->emitted_mono_list_types, res) < 0) {
        shput(ctx->emitted_mono_list_types, res, true);
        iron_strbuf_appendf(&ctx->forward_decls, "typedef Iron_FatPtr %s;\n", res);
        emit_debug_type_anchor(ctx, pointee_c, pointee_c);
    }
    return res;
}

/* Phase 21: Return the C pointee-type string for any Iron_FatPtr value.
 * - HEAP_ALLOC: the heap-allocated object type (instr->type).
 * - ADDR_OF targeting HEAP_ALLOC: the target's object type.
 * - ADDR_OF targeting other: the target's type.
 * Returns NULL if not a fat ptr. */
const char *emit_fat_ptr_pointee_type_c(IronLIR_Func *fn, IronLIR_ValueId vid, EmitCtx *ctx) {
    if (vid == IRON_LIR_VALUE_INVALID) return NULL;
    if (vid >= (IronLIR_ValueId)arrlen(fn->value_table)) return NULL;
    IronLIR_Instr *instr = fn->value_table[vid];
    if (!instr) return NULL;
    /* Phase 28 ARENA-03 (Plan 28-04): arena alloc pointee type is instr->type,
     * exactly like a heap alloc. */
    if (instr->kind == IRON_LIR_HEAP_ALLOC ||
        instr->kind == IRON_LIR_ARENA_ALLOC ||
        emit_is_heap_handle_load(instr, fn)) {
        return emit_type_to_c(instr->type, ctx);
    }
    if (instr->kind == IRON_LIR_ADDR_OF) {
        IronLIR_ValueId tgt = instr->addr_of.target;
        if (tgt == IRON_LIR_VALUE_INVALID) return NULL;
        if (tgt >= (IronLIR_ValueId)arrlen(fn->value_table)) return NULL;
        IronLIR_Instr *tgt_instr = fn->value_table[tgt];
        if (!tgt_instr) return NULL;
        return emit_type_to_c(tgt_instr->type, ctx);
    }
    return NULL;
}

/* Determine if a LIR value is a FUNC_REF used as a type-name namespace
 * (e.g. "Math" in Math.PI, "Log" in Log.DEBUG).  When a field is accessed
 * on such a value the object is not a runtime struct instance but a type
 * name -- emitting "Iron_Math.PI" produces invalid C.  Instead we emit the
 * constant macro name "Iron_Math_PI" so that the corresponding #define in
 * the module header resolves to the correct value. */
bool emit_val_is_type_ref(IronLIR_Func *fn, IronLIR_ValueId vid) {
    if (vid == IRON_LIR_VALUE_INVALID) return false;
    if (vid >= (IronLIR_ValueId)arrlen(fn->value_table)) return false;
    IronLIR_Instr *instr = fn->value_table[vid];
    if (!instr) return false;
    return instr->kind == IRON_LIR_FUNC_REF;
}

/* Return the Iron_Type* for a value ID, including for parameter values (which
 * have NULL entries in value_table).  Parameter value IDs are 1..param_count;
 * fn->params[vid-1].type holds their type.  Returns NULL if unknown. */
Iron_Type *emit_get_value_type(IronLIR_Func *fn, IronLIR_ValueId vid) {
    if (vid == IRON_LIR_VALUE_INVALID) return NULL;
    if (vid < (IronLIR_ValueId)arrlen(fn->value_table) && fn->value_table[vid])
        return fn->value_table[vid]->type;
    /* Parameter value: IDs 1..param_count map to fn->params[vid-1] */
    if (vid >= 1 && vid <= (IronLIR_ValueId)fn->param_count)
        return fn->params[vid - 1].type;
    return NULL;
}

/* ── Phase 24 DROP-01/06: emit_ensure_drop + emit_ensure_copy ────────────── */

/* Build the hir_lower.c mangled drop name for a given object type name.
 * Pattern: lowercase chars before first '_', append "_drop".
 * Writes into buf (size >= strlen(type_name) + 6); returns false if buf too small. */
static bool build_drop_lir_name(const char *type_name, char *buf, size_t buf_size) {
    if (!type_name) return false;
    size_t tlen = strlen(type_name);
    if (tlen + 6 >= buf_size) return false;
    memcpy(buf, type_name, tlen);
    buf[tlen]   = '_';
    buf[tlen+1] = 'd';
    buf[tlen+2] = 'r';
    buf[tlen+3] = 'o';
    buf[tlen+4] = 'p';
    buf[tlen+5] = '\0';
    for (int ci = 0; buf[ci] && buf[ci] != '_'; ci++) {
        if (buf[ci] >= 'A' && buf[ci] <= 'Z')
            buf[ci] = (char)(buf[ci] + ('a' - 'A'));
    }
    return true;
}

/* Returns true if the object type od has a compiled drop method in the LIR module.
 * Uses build_drop_lir_name + emit_find_ir_func (Plan 86 layout: methods are LIR
 * top-level functions, NOT stored on Iron_ObjectDecl).
 * Non-static: declared in emit_helpers.h for use by emit_c.c. */
bool od_has_drop_lir(EmitCtx *ctx, struct Iron_ObjectDecl *od) {
    if (!ctx || !od || !od->name) return false;
    char lir_name[256];
    if (!build_drop_lir_name(od->name, lir_name, sizeof(lir_name))) return false;
    return emit_find_ir_func(ctx, lir_name) != NULL;
}

/* The type a field is stored as (resolved by the type checker). */
Iron_Type *emit_field_type(Iron_Field *f) {
    if (!f) return NULL;
    return f->resolved_type ? f->resolved_type : f->field_type_cached;
}

static bool emit_type_is_rc_like(const Iron_Type *t) {
    if (!t) return false;
    if (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC) return true;
    return t->kind == IRON_TYPE_NULLABLE && t->nullable.inner &&
           t->nullable.inner->kind == IRON_TYPE_RC;
}

/* True when the object has a `copy` block (`copy`) or a `drop` block. Gives
 * the name of its function in `out`. */
static bool od_has_block(EmitCtx *ctx, struct Iron_ObjectDecl *od,
                         bool copy, char *out, size_t out_size) {
    if (!ctx || !od || !od->name) return false;
    char lir_name[256];
    if (!build_drop_lir_name(od->name, lir_name, sizeof(lir_name))) return false;
    if (copy) {
        size_t base = strlen(lir_name) - strlen("_drop");
        if (base + sizeof(IRON_COPY_BLOCK_SUFFIX) > sizeof(lir_name)) return false;
        strcpy(lir_name + base, IRON_COPY_BLOCK_SUFFIX);
    }
    if (!emit_find_ir_func(ctx, lir_name)) return false;
    if (out) snprintf(out, out_size, "%s", lir_name);
    return true;
}

/* Does destroying (want_copy=false) or copying (want_copy=true) a value of
 * this object type have work to do? Drop: a lowered user drop body, an
 * rc / weak rc field to release, or a by-value object field needing drop.
 * Copy: a lowered user copy body, rc fields to retain, or an object field
 * needing the same. Mirrors hir_to_lir.c type_needs_drop. */
/* ── Interface value glue (#180) ───────────────────────────────────────────
 * An interface value holds one live implementor: inline in the union, or
 * behind a heap pointer for a large variant (emit_structs indirect_variants),
 * which the value owns. Its drop glue drops the payload and frees an
 * indirect cell; its copy glue deep-copies an indirect cell and fixes up the
 * payload. Either is a no-op when no implementor needs anything. */
static Iron_IfaceEntry *iface_entry_of(EmitCtx *ctx, const Iron_Type *it) {
    if (!ctx || !ctx->iface_reg || !it || it->kind != IRON_TYPE_INTERFACE ||
        !it->interface.decl || !it->interface.decl->name) return NULL;
    return iron_iface_lookup(ctx->iface_reg, it->interface.decl->name);
}

static bool iface_variant_indirect(EmitCtx *ctx, const char *iface_c,
                                   const char *type_name) {
    char key[512];
    snprintf(key, sizeof(key), "%s:%s", iface_c, type_name);
    return ctx->indirect_variants && shgeti(ctx->indirect_variants, key) >= 0;
}

bool iface_needs_glue(EmitCtx *ctx, const Iron_Type *it, bool want_copy) {
    return iface_entry_needs_glue(ctx, iface_entry_of(ctx, it), want_copy);
}

bool iface_entry_needs_glue(EmitCtx *ctx, Iron_IfaceEntry *e, bool want_copy) {
    if (!e) return false;
    /* A value some arm of a type match views is parked for the arm where
     * it is released (#2019): by its drop glue, which every way of
     * releasing it runs (a store to the binding, to the field or the
     * element that holds it, the drop of the object it lies in). A
     * library and the program that links it are two builds and neither
     * sees the arms of the other, so an interface both know has the glue
     * in both. */
    if (!want_copy && (e->viewed || e->library_abi)) return true;
    const char *ic = emit_mangle_name(e->iface_name, ctx->arena);
    for (int j = 0; j < e->impl_count; j++) {
        Iron_IfaceImpl *im = &e->impls[j];
        if (!im->is_alive || !im->decl) continue;
        if (iface_variant_indirect(ctx, ic, im->type_name)) return true;
        if (want_copy ? od_needs_copy_fixup(ctx, im->decl) : od_needs_drop(ctx, im->decl))
            return true;
    }
    return false;
}

void emit_ensure_iface_glue(EmitCtx *ctx, const Iron_Type *it, bool drop) {
    Iron_IfaceEntry *e = iface_entry_of(ctx, it);
    if (!e || !iface_needs_glue(ctx, it, !drop)) return;
    const char *ic = emit_mangle_name(e->iface_name, ctx->arena);
    char **done = drop ? ctx->emitted_drops : ctx->emitted_copy_fixups;
    for (int i = 0; i < (int)arrlen(done); i++)
        if (strcmp(done[i], ic) == 0) return;
    char *name_copy = iron_arena_strdup(ctx->arena, ic, strlen(ic));
    if (!name_copy) iron_oom_abort("emit_helpers.c:emit_ensure_iface_glue");
    if (drop) arrput(ctx->emitted_drops, name_copy);
    else      arrput(ctx->emitted_copy_fixups, name_copy);

    /* The implementors' glue lands first (lifted_funcs order). */
    for (int j = 0; j < e->impl_count; j++) {
        Iron_IfaceImpl *im = &e->impls[j];
        if (!im->is_alive || !im->decl) continue;
        const char *tc = emit_mangle_name(im->type_name, ctx->arena);
        if (drop && od_needs_drop(ctx, im->decl)) emit_ensure_drop(ctx, tc, im->decl);
        if (!drop && od_needs_copy_fixup(ctx, im->decl))
            emit_ensure_copy_fixup(ctx, tc, im->decl);
    }
    Iron_StrBuf *sb = &ctx->lifted_funcs;
    iron_strbuf_appendf(sb, "static void %s_%s(%s *self) {\n", ic, drop ? "drop" : "copied", ic);
    /* With an object that has a `drop` block in an implementor, inside the
     * element a round of a `for` loop guards: not parked below, for the
     * end of the arm or the operation would run the block under the round
     * (#2382). */
    if (drop && emit_type_drop_part(ctx, it))
        iron_strbuf_appendf(sb, "    IRON_LENT_ROUND_CHECK(self, sizeof(*self));\n");
    if (drop) iron_strbuf_appendf(sb, "    IRON_RECV_PIN_CHECK(self);\n"
        /* An arm of a type match that views the value at this address
         * goes on reading it: it is parked for the arm (#2019). So does an
         * operation that was lent the value: it is parked until the
         * operation ends (#2023). */
        "    if (iron_match_park_as(self, sizeof(*self), _Alignof(__typeof__(*self)), \"%s\")) return;\n", ic);
    bool noted = drop && iron_lir_drop_runs_code(ctx->module, it);
    if (noted) iron_strbuf_appendf(sb, "    IRON_ENDING_ENTER(self, \"%s\");\n", ic);
    iron_strbuf_appendf(sb, "    switch (self->tag) {\n");
    for (int j = 0; j < e->impl_count; j++) {
        Iron_IfaceImpl *im = &e->impls[j];
        if (!im->is_alive || !im->decl) continue;
        const char *tc = emit_mangle_name(im->type_name, ctx->arena);
        const char *impl_c = emit_c_user_identifier(im->type_name, ctx->arena);
        bool ind = iface_variant_indirect(ctx, ic, im->type_name);
        bool need = drop ? od_needs_drop(ctx, im->decl) : od_needs_copy_fixup(ctx, im->decl);
        if (!ind && !need) continue;
        iron_strbuf_appendf(sb, "    case %s_TAG_%s:\n", ic, impl_c);
        if (drop) {
            if (ind) {
                iron_strbuf_appendf(sb, "        if (self->data.%s) {\n", impl_c);
                if (need) iron_strbuf_appendf(sb, "            %s_drop(self->data.%s);\n",
                                              tc, impl_c);
                iron_strbuf_appendf(sb, "            iron_mem_free(self->data.%s);\n"
                                        "            self->data.%s = NULL;\n        }\n",
                                    impl_c, impl_c);
            } else {
                iron_strbuf_appendf(sb, "        %s_drop(&self->data.%s);\n", tc, impl_c);
            }
        } else {
            if (ind) {
                iron_strbuf_appendf(sb,
                    "        if (self->data.%s) {\n"
                    "            %s *cell = (%s *)iron_mem_alloc(sizeof(%s));\n"
                    "            if (!cell) iron_oom_abort(\"%s copy\");\n"
                    "            *cell = *self->data.%s;\n",
                    impl_c, tc, tc, tc, ic, impl_c);
                if (need) iron_strbuf_appendf(sb, "            %s_copied(cell);\n", tc);
                iron_strbuf_appendf(sb, "            self->data.%s = cell;\n        }\n",
                                    impl_c);
            } else {
                iron_strbuf_appendf(sb, "        %s_copied(&self->data.%s);\n", tc, impl_c);
            }
        }
        iron_strbuf_appendf(sb, "        break;\n");
    }
    iron_strbuf_appendf(sb, "    default:\n        break;\n    }\n%s}\n\n",
                        noted ? "    IRON_ENDING_LEAVE();\n" : "");
}

/* A dynamic list field owns its buffer (#174): the object frees it when
 * dropped and clones it when copied (interface lists too, #180). */
static bool emit_field_is_owned_list(const Iron_Type *ft) {
    return ft && ft->kind == IRON_TYPE_ARRAY && ft->array.size < 0 &&
           !ft->array.is_bounded;
}

/* A Box[T] field owns its heap cell: freed (with the element's drop) when
 * the holder is dropped. Holders are nocopy, so there is no copy case. */
static bool emit_field_is_box(const Iron_Type *ft) {
    return ft && ft->kind == IRON_TYPE_OBJECT && ft->object.decl && ft->object.decl->name &&
           strcmp(ft->object.decl->name, "Box") == 0 && ft->object.elem;
}

static bool emit_type_is_string_like(const Iron_Type *t);

/* A bounded vector [T; <=N] (a fixed-size array [T; N] shares the
 * representation) stores its elements inline: when the elements own
 * something, dropping the vector drops data[0 .. len) and a fresh copy of
 * it fixes each element up, through `<BVec>_drop` / `<BVec>_copied`. */
static bool emit_type_is_bvec(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_ARRAY && t->array.is_bounded && t->array.size >= 0;
}
/* "Mutex", "RWLock" or "Channel" when `ft` is one of those resources (with
 * its element type), or "Arena": an object field of that type is destroyed
 * with the object (its lock, queue or arena allocation would leak
 * otherwise). */
static const char *emit_resource_field_kind(const Iron_Type *ft) {
    if (!ft || ft->kind != IRON_TYPE_OBJECT || !ft->object.decl ||
        !ft->object.decl->name)
        return NULL;
    const char *n = ft->object.decl->name;
    if (strcmp(n, "Arena") == 0) return "Arena";   /* (it has no element type) */
    if (!ft->object.elem) return NULL;
    if (strcmp(n, "Mutex") == 0 || strcmp(n, "RWLock") == 0 || strcmp(n, "Channel") == 0)
        return n;
    return NULL;
}

/* The statement that takes one more count of the lock, channel or arena at
 * `lv`, or gives one back (`drop`): the last one destroys it. A handle that
 * a value holds directly (an optional, an array of fixed size, a bounded
 * vector, a tuple, an enum payload, a map value) is given back with that
 * value, and a copy of the value takes a count of its own (#1871). */
void emit_resource_stmt(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv,
                        bool drop) {
    const char *kind = emit_resource_field_kind(t);
    if (!kind) return;
    if (strcmp(kind, "Arena") == 0) {
        iron_strbuf_appendf(sb, "        iron_arena_rt_%s(%s);\n", drop ? "destroy" : "retain", lv);
        return;
    }
    (void)emit_type_to_c((Iron_Type *)t, ctx);   /* seats the helpers */
    const char *esc = emit_elem_c_escaped(ctx, t->object.elem);
    if (!esc) return;
    if (drop)
        iron_strbuf_appendf(sb, "        Iron_%s_%s_destroy(&%s);\n", kind, esc, lv);
    else if (strcmp(kind, "RWLock") == 0)
        iron_strbuf_appendf(sb, "        Iron_RWLock_%s_retain(%s);\n", esc, lv);
    else
        iron_strbuf_appendf(sb, "        Iron_%s_retain(%s);\n",
                            strcmp(kind, "Mutex") == 0 ? "mutex" : "channel", lv);
}

/* One walk over what a value holds in its own bytes: does dropping it (or,
 * with `want_copy`, making a copy its own) have work to do? It goes as deep
 * as the value does (#3034), and type_lifecycle_rec in hir_to_lir.c gives
 * the same answer. */
static bool tuple_glue_rec(EmitCtx *ctx, const Iron_Type *t, bool want_copy, Iron_TypeSeen *seen);
static bool bvec_glue_rec(EmitCtx *ctx, const Iron_Type *t, bool want_copy, Iron_TypeSeen *seen);
static bool optional_glue_rec(EmitCtx *ctx, const Iron_Type *t, bool want_copy, Iron_TypeSeen *seen);
static bool enum_glue_rec(EmitCtx *ctx, const Iron_Type *t, bool want_copy, Iron_TypeSeen *seen);

static bool od_lifecycle_rec(EmitCtx *ctx, struct Iron_ObjectDecl *od,
                             bool want_copy, Iron_TypeSeen *seen) {
    if (!od || !iron_seen_enter(seen, od)) return false;
    /* A Map or Set owns its table: freed on drop, cloned on copy (#193). */
    if (od->name && (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0))
        return true;
    if (od_has_block(ctx, od, want_copy, NULL, 0))
        return true;
    /* A FileHandle closes its descriptor when its holder is dropped (an
     * enum payload such as the `Ok` of FileHandle.open's Result, an object
     * field, a tuple element, an optional). Its drop is the emitted
     * Iron_FileHandle_drop (emit_ensure_filehandle), not a lowered method. */
    if (!want_copy && od->name && strcmp(od->name, "FileHandle") == 0) return true;
    for (int i = 0; i < od->field_count; i++) {
        Iron_Type *ft = emit_field_type((Iron_Field *)od->fields[i]);
        if (!ft) continue;
        if (emit_type_is_rc_like(ft) || emit_field_is_owned_list(ft)) return true;
        if (emit_type_is_string_like(ft)) return true;
        if (!want_copy && emit_field_is_box(ft)) return true;
        if (!want_copy && emit_resource_field_kind(ft)) return true;
        if (ft->kind == IRON_TYPE_FUNC) return true;
        if (ft->kind == IRON_TYPE_INTERFACE && iface_needs_glue(ctx, ft, want_copy)) return true;
        if (emit_type_is_bvec(ft) && bvec_glue_rec(ctx, ft, want_copy, seen)) return true;
        if (ft->kind == IRON_TYPE_NULLABLE && optional_glue_rec(ctx, ft, want_copy, seen)) return true;
        if (ft->kind == IRON_TYPE_ENUM && enum_glue_rec(ctx, ft, want_copy, seen)) return true;
        if (ft->kind == IRON_TYPE_TUPLE && tuple_glue_rec(ctx, ft, want_copy, seen)) return true;
        if (ft->kind == IRON_TYPE_OBJECT && ft->object.decl &&
            od_lifecycle_rec(ctx, ft->object.decl, want_copy, seen))
            return true;
    }
    return false;
}

/* A tuple whose elements own something (#450): drop and copy glue apply
 * each element's, as an object's apply its fields'. */
static bool tuple_glue_rec(EmitCtx *ctx, const Iron_Type *t, bool want_copy, Iron_TypeSeen *seen) {
    if (!t || t->kind != IRON_TYPE_TUPLE) return false;
    for (int i = 0; i < t->tuple.elem_count; i++) {
        const Iron_Type *et = t->tuple.elem_types ? t->tuple.elem_types[i] : NULL;
        if (!et) continue;
        if (emit_type_is_rc_like(et) || emit_field_is_owned_list(et)) return true;
        if (emit_type_is_string_like(et)) return true;
        if (!want_copy && emit_field_is_box(et)) return true;
        if (emit_resource_field_kind(et)) return true;
        if (et->kind == IRON_TYPE_FUNC) return true;
        if (et->kind == IRON_TYPE_INTERFACE && iface_needs_glue(ctx, et, want_copy)) return true;
        if (emit_type_is_bvec(et) && bvec_glue_rec(ctx, et, want_copy, seen)) return true;
        if (et->kind == IRON_TYPE_NULLABLE && optional_glue_rec(ctx, et, want_copy, seen)) return true;
        if (et->kind == IRON_TYPE_ENUM && enum_glue_rec(ctx, et, want_copy, seen)) return true;
        if (et->kind == IRON_TYPE_TUPLE && tuple_glue_rec(ctx, et, want_copy, seen)) return true;
        if (et->kind == IRON_TYPE_OBJECT && et->object.decl &&
            od_lifecycle_rec(ctx, et->object.decl, want_copy, seen))
            return true;
    }
    return false;
}

void emit_ensure_tuple_glue(EmitCtx *ctx, const Iron_Type *t, bool drop) {
    if (!ctx || !tuple_needs_glue(ctx, t, !drop)) return;
    const char *tc = emit_type_to_c((Iron_Type *)t, ctx);
    char **done = drop ? ctx->emitted_drops : ctx->emitted_copy_fixups;
    for (int i = 0; i < (int)arrlen(done); i++)
        if (strcmp(done[i], tc) == 0) return;
    char *name_copy = iron_arena_strdup(ctx->arena, tc, strlen(tc));
    if (!name_copy) iron_oom_abort("emit_helpers.c:emit_ensure_tuple_glue");
    if (drop) arrput(ctx->emitted_drops, name_copy);
    else      arrput(ctx->emitted_copy_fixups, name_copy);
    Iron_StrBuf body = iron_strbuf_create(128);
    for (int i = 0; i < t->tuple.elem_count; i++) {
        char lv[32];
        snprintf(lv, sizeof(lv), "self->v%d", i);
        size_t before = body.len;
        emit_elem_lifecycle_stmt(ctx, &body, t->tuple.elem_types[i], lv, drop);
        bool later = false;
        for (int j = i + 1; drop && j < t->tuple.elem_count && !later; j++)
            later = iron_lir_drop_runs_code(ctx->module, t->tuple.elem_types[j]);
        if (later && body.len > before)
            emit_part_left(ctx, &body, t->tuple.elem_types[i], lv);
    }
    bool noted = drop && iron_lir_drop_runs_code(ctx->module, t);
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static void %s_%s(%s *self) {\n",
        tc, drop ? "drop" : "copied", tc);
    if (noted) iron_strbuf_appendf(&ctx->lifted_funcs, "    IRON_ENDING_ENTER(self, \"%s\");\n", tc);
    iron_strbuf_appendf(&ctx->lifted_funcs, "%s%s}\n\n", iron_strbuf_get(&body),
                        noted ? "    IRON_ENDING_LEAVE();\n" : "");
    iron_strbuf_free(&body);
}

static bool bvec_glue_rec(EmitCtx *ctx, const Iron_Type *t, bool want_copy, Iron_TypeSeen *seen) {
    if (!emit_type_is_bvec(t)) return false;
    const Iron_Type *et = t->array.elem;
    if (!et) return false;
    if (emit_type_is_rc_like(et) || emit_field_is_owned_list(et)) return true;
    if (emit_type_is_string_like(et)) return true;
    if (!want_copy && emit_field_is_box(et)) return true;
    if (emit_resource_field_kind(et)) return true;
    if (et->kind == IRON_TYPE_FUNC) return true;
    if (et->kind == IRON_TYPE_INTERFACE) return iface_needs_glue(ctx, et, want_copy);
    if (emit_type_is_bvec(et)) return bvec_glue_rec(ctx, et, want_copy, seen);
    if (et->kind == IRON_TYPE_ENUM) return enum_glue_rec(ctx, et, want_copy, seen);
    /* (`[D?; 2]`: the optional's own glue) */
    if (et->kind == IRON_TYPE_NULLABLE) return optional_glue_rec(ctx, et, want_copy, seen);
    if (et->kind == IRON_TYPE_OBJECT && et->object.decl)
        return od_lifecycle_rec(ctx, et->object.decl, want_copy, seen);
    return false;
}

static bool type_is_strong_handle(const Iron_Type *t) {
    return t->kind == IRON_TYPE_RC || (t->kind == IRON_TYPE_NULLABLE && emit_type_is_rc_like(t));
}

/* Does a value of type `t` have a part in its own bytes that zero would make
 * wrong: a function value, the length of an array of fixed size, which
 * variant an enum is, which object an interface value holds, or a `shared`
 * handle, which goes on naming its object (#2831)? (Not in an optional of
 * another type: left as zero bytes, it is null.) */
static bool type_has_lasting_part(const Iron_Type *t, int depth) {
    if (!t || depth > 64) return false;
    if (t->kind == IRON_TYPE_FUNC || t->kind == IRON_TYPE_ENUM || t->kind == IRON_TYPE_INTERFACE ||
        type_is_strong_handle(t))
        return true;
    if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (type_has_lasting_part(t->tuple.elem_types[i], depth + 1)) return true;
        return false;
    }
    if (t->kind == IRON_TYPE_ARRAY)
        return t->array.was_fixed;
    if (t->kind != IRON_TYPE_OBJECT || !t->object.decl || emit_field_is_box(t)) return false;
    Iron_ObjectDecl *od = t->object.decl;
    for (int i = 0; i < od->field_count; i++)
        if (type_has_lasting_part(emit_field_type((Iron_Field *)od->fields[i]), depth + 1)) return true;
    return false;
}

/* The fields of the object `lv`, an object of `od`, for emit_value_left. */
static void emit_fields_left(EmitCtx *ctx, Iron_StrBuf *sb, Iron_ObjectDecl *od, const char *lv,
                             bool last) {
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        if (!f->name) continue;
        const char *fc = emit_c_user_identifier(f->name, ctx->arena);
        size_t cap = strlen(lv) + strlen(fc) + 2;
        char *part = (char *)malloc(cap);
        if (!part) iron_oom_abort("emit_helpers.c:emit_fields_left");
        snprintf(part, cap, "%s.%s", lv, fc);
        emit_value_left(ctx, sb, emit_field_type(f), part, last);
        free(part);
    }
}

/* The variant of an enum, or the object an interface value holds, stays the
 * one it was: the arm a `match` takes is the right one, and finds what the
 * value held empty. What lies in memory of its own (a recursive payload, a
 * large implementor) is gone. */
static void emit_tagged_left(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv,
                             bool last) {
    Iron_IfaceEntry *e = t->kind == IRON_TYPE_INTERFACE ? iface_entry_of(ctx, t) : NULL;
    const char *tc = e ? emit_mangle_name(e->iface_name, ctx->arena)
                       : emit_type_to_c((Iron_Type *)t, ctx);
    int count = e ? e->impl_count : t->kind == IRON_TYPE_ENUM ? t->enu.decl->variant_count : 0;
    iron_strbuf_appendf(sb, "switch (%s) {\n", emit_enum_tag(ctx, t, lv));
    for (int j = 0; j < count; j++) {
        Iron_IfaceImpl *im = e ? &e->impls[j] : NULL;
        Iron_EnumVariant *ev = e ? NULL : (Iron_EnumVariant *)t->enu.decl->variants[j];
        if (im ? !im->is_alive || !im->decl : ev->payload_count == 0) continue;
        const char *vc = emit_c_user_identifier(im ? im->type_name : ev->name, ctx->arena);
        size_t cap = strlen(lv) + strlen(vc) + 40;
        char *part = (char *)malloc(cap);
        if (!part) iron_oom_abort("emit_helpers.c:emit_tagged_left");
        iron_strbuf_appendf(sb, "        case %s_TAG_%s:\n", tc, vc);
        if (im) {
            snprintf(part, cap, "%s.data.%s", lv, vc);
            if (iface_variant_indirect(ctx, tc, im->type_name))
                iron_strbuf_appendf(sb, "        %s = NULL;\n", part);
            else
                emit_fields_left(ctx, sb, im->decl, part, last);
        }
        for (int k = 0; ev && k < ev->payload_count; k++) {
            Iron_Type *pt = t->enu.variant_payload_types && t->enu.variant_payload_types[j]
                ? t->enu.variant_payload_types[j][k] : NULL;
            if (!pt || pt->kind == IRON_TYPE_VOID) continue;
            bool boxed = t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] &&
                         t->enu.payload_is_boxed[j][k];
            snprintf(part, cap, "%s.data.%s._%d", lv, vc, k);
            if (boxed) iron_strbuf_appendf(sb, "        %s = NULL;\n", part);
            else       emit_value_left(ctx, sb, pt, part, last);
        }
        iron_strbuf_appendf(sb, "        break;\n");
        free(part);
    }
    iron_strbuf_appendf(sb, "        default: break;\n        }\n");
}

/* What ended in `lv` (a C lvalue of type `t`) while code that can still
 * name it may run is left as zero bytes, except its function values, each
 * left as one that can be called or that stops the program
 * (iron_closure_end), the length of an array of fixed size, the variant of
 * an enum, which object an interface value holds (#2805), and a `shared`
 * handle, whose object can still be read (#2831). It is written
 * in place: a global may be larger than the stack. `last`: `lv` is the whole
 * value; else a part, left before another part of it runs code. */
void emit_value_left(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv, bool last) {
    if (!type_has_lasting_part(t, 0)) {
        iron_strbuf_appendf(sb, "        IRON_SLOT_LEFT(&%s, sizeof(%s));\n", lv, lv);
        return;
    }
    if (t->kind == IRON_TYPE_FUNC) return;
    if (t->kind == IRON_TYPE_RC) {
        iron_strbuf_appendf(sb, "        IRON_HANDLE_LEFT(%s, %s);\n", lv, last ? "true" : "false");
        return;
    }
    if (t->kind == IRON_TYPE_NULLABLE) {
        /* (a null one can be assigned before the value around it has ended) */
        iron_strbuf_appendf(sb, "        if (!%s.has_value) %s.value = NULL;\n"
                                "        IRON_HANDLE_LEFT(%s.value, %s);\n        %s.has_value = %s.value != NULL;\n",
                            lv, lv, lv, last ? "true" : "false", lv, lv);
        return;
    }
    if (t->kind == IRON_TYPE_ENUM || t->kind == IRON_TYPE_INTERFACE) {
        bool plain = t->kind == IRON_TYPE_ENUM && !(t->enu.decl && t->enu.decl->has_payloads);
        if (!plain) emit_tagged_left(ctx, sb, t, lv, last);   /* (a plain enum is a number) */
        return;
    }
    if (t->kind == IRON_TYPE_OBJECT) {
        emit_fields_left(ctx, sb, t->object.decl, lv, last);
        return;
    }
    size_t cap = strlen(lv) + 48;
    char *part = (char *)malloc(cap);
    if (!part) iron_oom_abort("emit_helpers.c:emit_value_left");
    if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++) {
            snprintf(part, cap, "%s.v%d", lv, i);
            emit_value_left(ctx, sb, t->tuple.elem_types[i], part, last);
        }
    } else if (!type_has_lasting_part(t->array.elem, 0)) {
        iron_strbuf_appendf(sb, "        IRON_SLOT_LEFT(%s.data, sizeof(%s.data));\n", lv, lv);
    } else {
        int id = (int)strlen(lv);   /* (longer in each loop inside) */
        iron_strbuf_appendf(sb, "        for (size_t _l%d = 0; _l%d < sizeof(%s.data) / sizeof(%s.data[0]); _l%d++) {\n",
                            id, id, lv, lv, id);
        snprintf(part, cap, "%s.data[_l%d]", lv, id);
        emit_value_left(ctx, sb, t->array.elem, part, last);
        iron_strbuf_appendf(sb, "        }\n");
    }
    free(part);
}

/* The function a shared cell calls with its value (`t`, at `lv` in terms of
 * the parameter `self_void`) when its last handle is released: `body` releases what
 * the value owns. At the end of the program the memory may outlive it, and
 * `<name>_left` writes what it leaves there (#2831). */
void emit_shared_cell_drop(EmitCtx *ctx, const char *name, const char *body, const Iron_Type *t,
                           const char *lv) {
    Iron_StrBuf *out = &ctx->lifted_funcs;
    if (!ctx->module->ends_run_code) {
        iron_strbuf_appendf(out, "static void %s(void *self_void) {\n    if (!self_void) return;\n%s}\n\n", name, body);
        return;
    }
    bool coded = iron_lir_drop_runs_code(ctx->module, t);
    Iron_StrBuf left = iron_strbuf_create(128);
    emit_value_left(ctx, &left, t, lv, true);
    iron_strbuf_appendf(out,
        "static void %s_end(void *self_void) {\n%s}\n"
        "static IRON_COLD_FN void %s_left(void *self_void) {\n%s%s}\n"
        "static void %s(void *self_void) {\n    if (!self_void) return;\n"
        "    if (__builtin_expect(IRON_ENDING_ANY(), 0)) iron_ending_object(self_void, %s_end, %s_left, %s);\n"
        "    else %s_end(self_void);\n}\n\n",
        name, body, name, iron_strbuf_get(&left), coded ? "    iron_ending_object_coded(self_void);\n" : "",
        name, name, name, coded ? "true" : "false", name);
    iron_strbuf_free(&left);
}

/* The same for a part of a value whose glue is running and noted it
 * (IRON_ENDING_ENTER), where code that a later part runs can still name the
 * part. An assignment of it is asked whether it has ended when its release
 * runs code: that is noted here, since a list, a map or a handle does not
 * note itself, and the new value was lost where nothing releases it (#3213). */
void emit_part_left(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv) {
    emit_value_left(ctx, sb, t, lv, false);
    if (iron_lir_drop_runs_code(ctx->module, t))
        iron_strbuf_appendf(sb, "        IRON_ENDING_PART(%s);\n", lv);
}

/* The drop / copy statement for one element `lv` (a C lvalue of type `et`),
 * the per-kind cases the object glue applies to its fields. */
void emit_elem_lifecycle_stmt(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *et,
                              const char *lv, bool drop) {
    if (!et) return;
    if (et->kind == IRON_TYPE_RC) {
        iron_strbuf_appendf(sb, "        %s((void *)%s);\n",
                            drop ? "iron_rc_release" : "iron_rc_retain", lv);
    } else if (et->kind == IRON_TYPE_WEAK_RC) {
        iron_strbuf_appendf(sb, "        %s((void *)%s);\n",
                            drop ? "iron_weak_rc_release" : "iron_weak_rc_retain", lv);
    } else if (emit_type_is_rc_like(et)) {
        iron_strbuf_appendf(sb, "        if (%s.has_value) %s((void *)%s.value);\n",
                            lv, drop ? "iron_rc_release" : "iron_rc_retain", lv);
    } else if (et->kind == IRON_TYPE_STRING) {
        iron_strbuf_appendf(sb, "        %s(&%s);\n",
                            drop ? "iron_string_release" : "iron_string_retain", lv);
    } else if (emit_type_is_string_like(et)) {
        iron_strbuf_appendf(sb, "        if (%s.has_value) %s(&%s.value);\n",
                            lv, drop ? "iron_string_release" : "iron_string_retain", lv);
    } else if (et->kind == IRON_TYPE_FUNC) {
        iron_strbuf_appendf(sb, "        %s(%s%s);\n",
                            drop ? "iron_closure_end" : "iron_closure_retain", drop ? "&" : "", lv);
    } else if (emit_field_is_owned_list(et)) {
        const char *lc = emit_type_to_c((Iron_Type *)et, ctx);
        if (drop) iron_strbuf_appendf(sb, "        %s_free(&%s);\n", lc, lv);
        else      iron_strbuf_appendf(sb, "        %s = %s_clone(&%s);\n", lv, lc, lv);
    } else if (emit_field_is_box(et)) {
        if (!drop) return;
        emit_ensure_box(ctx, et->object.elem);
        iron_strbuf_appendf(sb, "        %s_free(&%s);\n", emit_type_to_c((Iron_Type *)et, ctx), lv);
    } else if (et->kind == IRON_TYPE_INTERFACE) {
        if (!iface_needs_glue(ctx, et, !drop)) return;
        emit_ensure_iface_glue(ctx, et, drop);
        iron_strbuf_appendf(sb, "        %s_%s(&%s);\n", emit_type_to_c((Iron_Type *)et, ctx),
                            drop ? "drop" : "copied", lv);
    } else if (emit_type_is_bvec(et)) {
        if (!bvec_needs_glue(ctx, et, !drop)) return;
        emit_ensure_bvec_glue(ctx, et, drop);
        iron_strbuf_appendf(sb, "        %s_%s(&%s);\n", emit_type_to_c((Iron_Type *)et, ctx),
                            drop ? "drop" : "copied", lv);
    } else if (et->kind == IRON_TYPE_NULLABLE) {
        if (!optional_needs_glue(ctx, et, !drop)) return;
        emit_ensure_optional_glue(ctx, et, drop);
        iron_strbuf_appendf(sb, "        %s_%s(&%s);\n", emit_type_to_c((Iron_Type *)et, ctx),
                            drop ? "drop" : "copied", lv);
    } else if (et->kind == IRON_TYPE_TUPLE) {
        if (!tuple_needs_glue(ctx, et, !drop)) return;
        emit_ensure_tuple_glue(ctx, et, drop);
        iron_strbuf_appendf(sb, "        %s_%s(&%s);\n", emit_type_to_c((Iron_Type *)et, ctx),
                            drop ? "drop" : "copied", lv);
    } else if (et->kind == IRON_TYPE_ENUM) {
        /* The enum's own glue (emitted with its struct). */
        if (!enum_needs_glue(ctx, et, !drop)) return;
        iron_strbuf_appendf(sb, "        %s_%s(&%s);\n", emit_type_to_c((Iron_Type *)et, ctx),
                            drop ? "drop" : "copied", lv);
    } else if (emit_resource_field_kind(et)) {
        emit_resource_stmt(ctx, sb, et, lv, drop);
    } else if (et->kind == IRON_TYPE_OBJECT && et->object.decl) {
        const char *oc = emit_type_to_c((Iron_Type *)et, ctx);
        if (drop) {
            if (!od_needs_drop(ctx, et->object.decl)) return;
            emit_ensure_drop(ctx, oc, et->object.decl);
        } else {
            if (!od_needs_copy_fixup(ctx, et->object.decl)) return;
            emit_ensure_copy_fixup(ctx, oc, et->object.decl);
        }
        iron_strbuf_appendf(sb, "        %s_%s(&%s);\n", oc, drop ? "drop" : "copied", lv);
    }
}

/* `T?` of a T whose values own something (an object with drop or copy
 * glue, an interface, a tuple, a vector, a closure, a list): the optional needs
 * the same glue, applied to .value when has_value. String? and rc T? keep
 * their own release / retain paths. */
static bool optional_glue_rec(EmitCtx *ctx, const Iron_Type *t, bool want_copy, Iron_TypeSeen *seen) {
    if (!t || t->kind != IRON_TYPE_NULLABLE || !t->nullable.inner) return false;
    const Iron_Type *in = t->nullable.inner;
    switch ((int)in->kind) {
    case IRON_TYPE_OBJECT:
        /* (a `Box[T]?` frees its cell with the optional, #1313) */
        if (!want_copy && emit_field_is_box(in)) return true;
        if (emit_resource_field_kind(in)) return true;
        return in->object.decl && od_lifecycle_rec(ctx, in->object.decl, want_copy, seen);
    case IRON_TYPE_INTERFACE: return iface_needs_glue(ctx, in, want_copy);
    case IRON_TYPE_ENUM:      return enum_glue_rec(ctx, in, want_copy, seen);
    case IRON_TYPE_FUNC:      return true;
    case IRON_TYPE_TUPLE:     return tuple_glue_rec(ctx, in, want_copy, seen);
    case IRON_TYPE_ARRAY:
        return emit_type_is_bvec(in) ? bvec_glue_rec(ctx, in, want_copy, seen)
                                     : emit_field_is_owned_list(in);
    default: return false;
    }
}

/* An enum with payloads needs glue when a payload is boxed (#231: the
 * box is freed with the value and a copy gets boxes of its own) or its
 * type owns something (#258). */
static bool enum_glue_rec(EmitCtx *ctx, const Iron_Type *t, bool want_copy, Iron_TypeSeen *seen) {
    if (!t || t->kind != IRON_TYPE_ENUM || !t->enu.decl || !iron_type_enter(seen, t)) return false;
    Iron_EnumDecl *ed = t->enu.decl;
    for (int j = 0; j < ed->variant_count; j++) {
        Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
        for (int k = 0; k < ev->payload_count; k++) {
            bool boxed = t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] &&
                         t->enu.payload_is_boxed[j][k];
            if (boxed) return true;
            Iron_Type *pt = (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                            ? t->enu.variant_payload_types[j][k] : NULL;
            if (!pt) continue;
            if (emit_type_is_rc_like(pt) || emit_type_is_string_like(pt) ||
                pt->kind == IRON_TYPE_FUNC || emit_field_is_owned_list(pt)) return true;
            if (!want_copy && emit_field_is_box(pt)) return true;
            if (emit_resource_field_kind(pt)) return true;
            if (pt->kind == IRON_TYPE_OBJECT && pt->object.decl &&
                od_lifecycle_rec(ctx, pt->object.decl, want_copy, seen)) return true;
            if (pt->kind == IRON_TYPE_INTERFACE && iface_needs_glue(ctx, pt, want_copy)) return true;
            if (emit_type_is_bvec(pt) && bvec_glue_rec(ctx, pt, want_copy, seen)) return true;
            if (pt->kind == IRON_TYPE_NULLABLE && optional_glue_rec(ctx, pt, want_copy, seen)) return true;
            /* A tuple payload owns its elements: the enum's glue applies
             * the tuple's (the list in `E.A((xs, 1))` leaked). */
            if (pt->kind == IRON_TYPE_TUPLE && tuple_glue_rec(ctx, pt, want_copy, seen)) return true;
            /* Another enum, or another instance of this generic enum
             * (`Opt[Opt[rc T]]`: the inner rc leaked); only the same
             * instance (a recursive payload) is skipped. */
            if (pt->kind == IRON_TYPE_ENUM &&
                !(pt->enu.decl == ed &&
                  (pt->enu.mangled_name == t->enu.mangled_name ||
                   (pt->enu.mangled_name && t->enu.mangled_name &&
                    strcmp(pt->enu.mangled_name, t->enu.mangled_name) == 0))) &&
                enum_glue_rec(ctx, pt, want_copy, seen)) return true;
        }
    }
    return false;
}

void emit_ensure_optional_glue(EmitCtx *ctx, const Iron_Type *t, bool drop) {
    if (!ctx || !optional_needs_glue(ctx, t, !drop)) return;
    const char *oc = emit_type_to_c((Iron_Type *)t, ctx);
    char **done = drop ? ctx->emitted_drops : ctx->emitted_copy_fixups;
    for (int i = 0; i < (int)arrlen(done); i++)
        if (strcmp(done[i], oc) == 0) return;
    char *name_copy = iron_arena_strdup(ctx->arena, oc, strlen(oc));
    if (!name_copy) iron_oom_abort("emit_helpers.c:emit_ensure_optional_glue");
    if (drop) arrput(ctx->emitted_drops, name_copy);
    else      arrput(ctx->emitted_copy_fixups, name_copy);
    Iron_StrBuf body = iron_strbuf_create(128);
    emit_elem_lifecycle_stmt(ctx, &body, t->nullable.inner, "self->value", drop);
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static void %s_%s(%s *self) {\n"
        "    if (!self->has_value) return;\n",
        oc, drop ? "drop" : "copied", oc);
    bool noted = drop && iron_lir_drop_runs_code(ctx->module, t);
    if (noted) iron_strbuf_appendf(&ctx->lifted_funcs, "    IRON_ENDING_ENTER(self, \"%s\");\n", oc);
    iron_strbuf_appendf(&ctx->lifted_funcs, "%s%s}\n\n", iron_strbuf_get(&body),
                        noted ? "    IRON_ENDING_LEAVE();\n" : "");
    iron_strbuf_free(&body);
}

void emit_ensure_bvec_glue(EmitCtx *ctx, const Iron_Type *t, bool drop) {
    if (!ctx || !bvec_needs_glue(ctx, t, !drop)) return;
    const char *bc = emit_type_to_c((Iron_Type *)t, ctx);
    char **done = drop ? ctx->emitted_drops : ctx->emitted_copy_fixups;
    for (int i = 0; i < (int)arrlen(done); i++)
        if (strcmp(done[i], bc) == 0) return;
    char *name_copy = iron_arena_strdup(ctx->arena, bc, strlen(bc));
    if (!name_copy) iron_oom_abort("emit_helpers.c:emit_ensure_bvec_glue");
    if (drop) arrput(ctx->emitted_drops, name_copy);
    else      arrput(ctx->emitted_copy_fixups, name_copy);

    /* The element's glue lands first (lifted_funcs order); the body is
     * built aside because ensuring it may emit into lifted_funcs. */
    Iron_StrBuf body = iron_strbuf_create(128);
    emit_elem_lifecycle_stmt(ctx, &body, t->array.elem, "self->data[_i]", drop);
    if (drop && iron_lir_drop_runs_code(ctx->module, t)) {
        /* The elements run code that can still name the vector where it
         * ends in its place, at the end of the program (#2805). A bounded
         * vector is emptied first, as a list is (#2009); an array of fixed
         * size keeps its length, and each element that ended is left as
         * zero bytes. */
        bool fixed = t->array.was_fixed;
        if (fixed) emit_part_left(ctx, &body, t->array.elem, "self->data[_i]");
        /* (A loop that guards the elements reads what is in them before
         * the array ends, and with it perhaps the memory it lies in.) */
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "static void %s_drop(%s *self) {\n%s"
            "    IRON_ENDING_ENTER(self, \"%s\");\n", bc, bc,
            emit_type_drop_part(ctx, t) ? "    IRON_LENT_ROUND_SETTLE(self, sizeof(*self));\n" : "", bc);
        if (!fixed)
            iron_strbuf_appendf(&ctx->lifted_funcs,
                "    %s _walk, *_place = self;\n"
                "    if (_ending) { IRON_REPLACED(self, &_walk, &_walk); iron_mem_set(self, 0, sizeof(*self)); self = &_walk; }\n",
                bc);
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "    for (int64_t _i = 0; _i < self->len; _i++) {\n"
            "%s"
            "    }\n"
            "%s"
            "    IRON_ENDING_LEAVE();\n"
            "}\n\n",
            iron_strbuf_get(&body),
            fixed ? "" : "    if (_ending) {\n        IRON_REPLACED_END(&_walk);\n        if (_place->len) iron_glue_changed_panic();\n    }\n");
        iron_strbuf_free(&body);
        return;
    }
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static void %s_%s(%s *self) {\n"
        "    for (int64_t _i = 0; _i < self->len; _i++) {\n"
        "%s"
        "    }\n"
        "}\n\n",
        bc, drop ? "drop" : "copied", bc, iron_strbuf_get(&body));
    iron_strbuf_free(&body);
}

/* A String or String? field: its characters are shared and counted
 * (#182), so a copy retains them and a drop releases them. */
static bool emit_type_is_string_like(const Iron_Type *t) {
    if (!t) return false;
    if (t->kind == IRON_TYPE_STRING) return true;
    return t->kind == IRON_TYPE_NULLABLE && t->nullable.inner &&
           t->nullable.inner->kind == IRON_TYPE_STRING;
}

static void emit_string_field_op(Iron_StrBuf *sb, const Iron_Type *ft,
                                 const char *name, bool drop) {
    const char *op = drop ? "iron_string_release" : "iron_string_retain";
    if (ft->kind == IRON_TYPE_STRING)
        iron_strbuf_appendf(sb, "    %s(&self->%s);\n", op, name);
    else
        iron_strbuf_appendf(sb, "    if (self->%s.has_value) %s(&self->%s.value);\n",
                            name, op, name);
}

static bool od_needs_glue(EmitCtx *ctx, struct Iron_ObjectDecl *od, bool want_copy) {
    Iron_TypeSeen seen;
    iron_seen_init(&seen);
    bool needs = od_lifecycle_rec(ctx, od, want_copy, &seen);
    iron_seen_free(&seen);
    return needs;
}

bool od_needs_drop(EmitCtx *ctx, struct Iron_ObjectDecl *od) {
    return od_needs_glue(ctx, od, false);
}

bool od_needs_copy_fixup(EmitCtx *ctx, struct Iron_ObjectDecl *od) {
    return od_needs_glue(ctx, od, true);
}

static bool type_needs_glue(EmitCtx *ctx, const Iron_Type *t, bool want_copy,
                            bool (*walk)(EmitCtx *, const Iron_Type *, bool, Iron_TypeSeen *)) {
    Iron_TypeSeen seen;
    iron_seen_init(&seen);
    bool needs = walk(ctx, t, want_copy, &seen);
    iron_seen_free(&seen);
    return needs;
}

bool tuple_needs_glue(EmitCtx *ctx, const Iron_Type *t, bool want_copy) {
    return type_needs_glue(ctx, t, want_copy, tuple_glue_rec);
}

bool bvec_needs_glue(EmitCtx *ctx, const Iron_Type *t, bool want_copy) {
    return type_needs_glue(ctx, t, want_copy, bvec_glue_rec);
}

bool optional_needs_glue(EmitCtx *ctx, const Iron_Type *t, bool want_copy) {
    return type_needs_glue(ctx, t, want_copy, optional_glue_rec);
}

bool enum_needs_glue(EmitCtx *ctx, const Iron_Type *t, bool want_copy) {
    return type_needs_glue(ctx, t, want_copy, enum_glue_rec);
}

/* Release (drop=true) or retain an rc-like field `self->name`. */
static void emit_rc_field_op(Iron_StrBuf *sb, const Iron_Type *ft,
                             const char *name, bool drop) {
    if (ft->kind == IRON_TYPE_RC) {
        iron_strbuf_appendf(sb, "    %s((void *)self->%s);\n",
                            drop ? "iron_rc_release" : "iron_rc_retain", name);
    } else if (ft->kind == IRON_TYPE_WEAK_RC) {
        iron_strbuf_appendf(sb, "    %s((void *)self->%s);\n",
                            drop ? "iron_weak_rc_release" : "iron_weak_rc_retain",
                            name);
    } else {
        iron_strbuf_appendf(sb,
            "    if (self->%s.has_value) %s((void *)self->%s.value);\n",
            name, drop ? "iron_rc_release" : "iron_rc_retain", name);
    }
}

/* Synthesize `static void <TypeName>_copied(<TypeName> *self)`: fix up a
 * fresh bitwise copy so it owns what it references. Field fixups first
 * (rc fields retained, object fields fixed up recursively), then the user
 * copy body runs on the new copy. */
void emit_ensure_copy_fixup(EmitCtx *ctx, const char *obj_c_name,
                            struct Iron_ObjectDecl *od) {
    if (!ctx || !obj_c_name || !od) return;
    if (od->name && (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0))
        return;   /* <Iron_Map_K_V>_copied comes with the table (emit_ensure_hash) */
    for (int i = 0; i < (int)arrlen(ctx->emitted_copy_fixups); i++) {
        if (strcmp(ctx->emitted_copy_fixups[i], obj_c_name) == 0) return;
    }
    char *name_copy = iron_arena_strdup(ctx->arena, obj_c_name, strlen(obj_c_name));
    if (!name_copy) iron_oom_abort("emit_helpers.c:emit_ensure_copy_fixup");
    arrput(ctx->emitted_copy_fixups, name_copy);

    for (int i = 0; i < od->field_count; i++) {
        Iron_Type *ft = emit_field_type((Iron_Field *)od->fields[i]);
        if (ft) (void)emit_type_to_c(ft, ctx);   /* as in emit_ensure_drop */
        if (ft && ft->kind == IRON_TYPE_INTERFACE) emit_ensure_iface_glue(ctx, ft, false);
        if (emit_type_is_bvec(ft)) emit_ensure_bvec_glue(ctx, ft, false);
        if (ft && ft->kind == IRON_TYPE_NULLABLE) emit_ensure_optional_glue(ctx, ft, false);
        if (ft && ft->kind == IRON_TYPE_TUPLE) emit_ensure_tuple_glue(ctx, ft, false);
        if (ft && ft->kind == IRON_TYPE_OBJECT && ft->object.decl &&
            od_needs_copy_fixup(ctx, ft->object.decl))
            emit_ensure_copy_fixup(ctx, emit_type_to_c(ft, ctx), ft->object.decl);
    }
    Iron_StrBuf *sb = &ctx->lifted_funcs;
    iron_strbuf_appendf(sb, "static void %s_copied(%s *self) {\n", obj_c_name, obj_c_name);
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        Iron_Type *ft = emit_field_type(f);
        if (!ft || !f->name) continue;
        const char *field_name_c = emit_c_user_identifier(f->name, ctx->arena);
        if (emit_type_is_rc_like(ft)) {
            emit_rc_field_op(sb, ft, field_name_c, false);
        } else if (emit_type_is_string_like(ft)) {
            emit_string_field_op(sb, ft, field_name_c, false);
        } else if (ft->kind == IRON_TYPE_FUNC) {
            iron_strbuf_appendf(sb, "    iron_closure_retain(self->%s);\n", field_name_c);
        } else if (ft->kind == IRON_TYPE_INTERFACE) {
            if (iface_needs_glue(ctx, ft, true))
                iron_strbuf_appendf(sb, "    %s_copied(&self->%s);\n",
                                    emit_type_to_c(ft, ctx), field_name_c);
        } else if (emit_type_is_bvec(ft)) {
            if (bvec_needs_glue(ctx, ft, true))
                iron_strbuf_appendf(sb, "    %s_copied(&self->%s);\n",
                                    emit_type_to_c(ft, ctx), field_name_c);
        } else if (ft->kind == IRON_TYPE_NULLABLE && !emit_type_is_string_like(ft) &&
                   !emit_type_is_rc_like(ft)) {
            if (optional_needs_glue(ctx, ft, true))
                iron_strbuf_appendf(sb, "    %s_copied(&self->%s);\n",
                                    emit_type_to_c(ft, ctx), field_name_c);
        } else if (ft->kind == IRON_TYPE_ENUM) {
            if (enum_needs_glue(ctx, ft, true))
                iron_strbuf_appendf(sb, "    %s_copied(&self->%s);\n",
                                    emit_type_to_c(ft, ctx), field_name_c);
        } else if (ft->kind == IRON_TYPE_TUPLE) {
            /* A tuple field owns its elements (#450). */
            if (tuple_needs_glue(ctx, ft, true))
                iron_strbuf_appendf(sb, "    %s_copied(&self->%s);\n",
                                    emit_type_to_c(ft, ctx), field_name_c);
        } else if (emit_field_is_owned_list(ft)) {
            const char *lt = emit_type_to_c(ft, ctx);
            iron_strbuf_appendf(sb, "    self->%s = %s_clone(&self->%s);\n",
                                field_name_c, lt, field_name_c);
        } else if (ft->kind == IRON_TYPE_OBJECT && ft->object.decl &&
                   od_needs_copy_fixup(ctx, ft->object.decl)) {
            iron_strbuf_appendf(sb, "    %s_copied(&self->%s);\n",
                                emit_type_to_c(ft, ctx), field_name_c);
        }
    }
    char lir_name[256];
    if (od_has_block(ctx, od, true, lir_name, sizeof(lir_name))) {
        iron_strbuf_appendf(sb, "    %s(self);\n",
                            emit_resolve_func_c_name(ctx, lir_name));
    }
    iron_strbuf_appendf(sb, "}\n\n");
}

/* Synthesize a static destructor function for an object type.
 * Emits `static void <TypeName>_drop(<TypeName> *self) { ... }` into
 * ctx->lifted_funcs (Pitfall 3 — NOT struct_bodies). Dedupes via
 * ctx->emitted_drops. Recurses for field types that have drop blocks.
 * The user drop body is called via the compiled LIR method (B4 fix);
 * field destructors run in REVERSE declaration order (Pitfall 6 + DROP-02). */
/* ── What a lent interface value owns (#2032) ────────────────────────────
 * An interface value given by value is lent as the bytes of the caller's
 * place, and the place is held for the operation (#2023), which parks a
 * value that is replaced there. A value that is changed where it is (a
 * method of the interface that changes its receiver, an assignment through
 * a view of a match) releases a part of it, not the value: the callee's
 * bytes go on naming the part. So the hold also keeps every part, from a
 * copy of the bytes taken when the hold starts (the key of the hold), and
 * lets the same parts go from the same copy when it ends:
 *   - a String, a handle, a function value: retained, released;
 *   - a list, a map, a set: pinned, as a lent list is (#1522). Growing it
 *     past its capacity, removing from it, clearing or replacing it stops
 *     the program with the pin's panic;
 *   - the heap cell of a boxed enum payload: pinned (iron_mem_free looks
 *     at the pins). What lies behind the cell is not walked;
 *   - the heap cell of a large variant: copied where the operation is
 *     given the key (#2088, `_lent_take` below), and pinned as before
 *     where it is given the place (`_lent_pin`).
 * The walk goes through objects, tuples, optionals, vectors, enums (by
 * tag) and interface values held by value: everything the drop glue would
 * release. A Mutex, an RWLock and a Channel are counted and the keep takes
 * a count (#2381); a FileHandle owns no memory and is passed over. The cell
 * of a Box is pinned and what lies behind it is not walked. */
static void emit_lent_fields(EmitCtx *ctx, Iron_StrBuf *sb, struct Iron_ObjectDecl *od,
                             const char *lv, bool pin, bool take, int depth);

/* ── What the elements of a recorded list own in blocks of their own
 * (#2876) ───────────────────────────────────────────────────────────────
 * The operation reads an inner list, or what a `Box` in an element
 * holds, through the header in the element, which it reads where the
 * owner keeps it: those bytes are shared too. A statement that names the
 * path is answered by the header (emit_lent_check_place); a `var`
 * parameter or a view that was given the inner place before the value was
 * lent names only the address. So the keep of an operation records the
 * blocks below each element as well: one walk of the elements, made only
 * for a type whose elements own such a block, and only by the keep of an
 * operation (iron_lent_walk_key). Nothing here is pinned: the header is
 * read where it is, so a block that moves is followed.
 * The walk goes through objects (one function for each type,
 * `<T>_lent_deep`), optionals, tuples, vectors, lists and the cell of a
 * `Box`, the payloads of an enum and the implementor of an interface
 * value (with the cell of one that lies behind a pointer); a list of
 * interface values records the arrays of its implementors
 * (<SplitList>_lent_ranges) and a list kept in columns the rows of each
 * column (Iron_List_<T>_lent_block). The values of a map are walked where
 * the map lends them (emit_lent_deep_table, #3029). */
static void emit_lent_deep(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv, int depth);
static bool emit_ensure_lent_deep_fn(EmitCtx *ctx, const Iron_Type *t, const char *tc);
static void emit_lent_deep_rows(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv,
                                int depth);

static void emit_lent_deep_fields(EmitCtx *ctx, Iron_StrBuf *sb, struct Iron_ObjectDecl *od,
                                  const char *lv, int depth) {
    if (!od) return;
    size_t cap = strlen(lv) + 256;
    char *flv = (char *)malloc(cap);
    if (!flv) iron_oom_abort("emit_helpers.c:emit_lent_deep_fields");
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        Iron_Type *ft = emit_field_type(f);
        if (!ft || !f->name) continue;
        snprintf(flv, cap, "%s.%s", lv, emit_c_user_identifier(f->name, ctx->arena));
        emit_lent_deep(ctx, sb, ft, flv, depth);
    }
    free(flv);
}

void emit_lent_deep_object(EmitCtx *ctx, Iron_StrBuf *sb, struct Iron_ObjectDecl *od, const char *lv) {
    emit_lent_deep_fields(ctx, sb, od, lv, 1);
}

/* The members of row `_r<depth>` of the list `lv`, which may be kept in
 * columns: each where it lies (`Iron_List_<T>_field_<member>` answers for
 * either layout). One function for each element type,
 * `Iron_List_<T>_row_lent_deep`, written the first time it is needed: an
 * element may hold a list of its own type (#3117). */
static void emit_lent_deep_rows(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv,
                                int depth) {
    struct Iron_ObjectDecl *od = t->array.elem->object.decl;
    const char *m = emit_mangle_name(od->name, ctx->arena);
    Iron_StrBuf key = iron_strbuf_create(96);
    iron_strbuf_appendf(&key, "Iron_List_%s_row_lent_deep", m);
    char *name = iron_arena_strdup(ctx->arena, iron_strbuf_get(&key), key.len);
    iron_strbuf_free(&key);
    if (!name) iron_oom_abort("emit_helpers.c:emit_lent_deep_rows");
    if (shgeti(ctx->mono_registry, name) < 0) {
        /* (True while it is written, as in emit_ensure_lent_deep_fn.) */
        shput(ctx->mono_registry, name, true);
        Iron_StrBuf body = iron_strbuf_create(128);
        size_t cap = strlen(m) + 320;
        char *flv = (char *)malloc(cap);
        if (!flv) iron_oom_abort("emit_helpers.c:emit_lent_deep_rows");
        for (int i = 0; i < od->field_count; i++) {
            Iron_Field *f = (Iron_Field *)od->fields[i];
            Iron_Type *ft = emit_field_type(f);
            if (!ft || !f->name) continue;
            snprintf(flv, cap, "(*Iron_List_%s_field_%s(_l, _r0))", m,
                     emit_c_user_identifier(f->name, ctx->arena));
            emit_lent_deep(ctx, &body, ft, flv, 1);
        }
        free(flv);
        if (body.len > 0) {
            iron_strbuf_appendf(&ctx->prototypes, "static void %s(Iron_List_%s _l, int64_t _r0);\n", name, m);
            iron_strbuf_appendf(&ctx->lifted_funcs, "static void %s(Iron_List_%s _l, int64_t _r0) {\n%s}\n",
                                name, m, iron_strbuf_get(&body));
        } else {
            shput(ctx->mono_registry, name, false);
        }
        iron_strbuf_free(&body);
    }
    if (shget(ctx->mono_registry, name))
        iron_strbuf_appendf(sb, "        %s(%s, _r%d);\n", name, lv, depth);
}

/* The values of the map `lv`, or the items of a set: what each owns in
 * blocks of its own (#3029). A map copies a value it is asked for in
 * depth, so what most values own is reached by nobody else; one that is
 * or holds a `Box`, an interface value or a `nocopy` part is lent instead
 * (iron_type_map_value_lends), and what `m.get(k)` or a loop hands out
 * names the blocks of the value in the table. Only those are walked. The
 * table itself is not recorded: nothing writes a slot but `put`,
 * `remove` and `clear`, which stop at its pin. A map without a table has
 * no slot. */
static void emit_lent_deep_table(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv,
                                 int depth) {
    bool is_map = strcmp(t->object.decl->name, "Map") == 0;
    Iron_StrBuf body = iron_strbuf_create(64);
    size_t cap = strlen(lv) + 96;
    char *elv = (char *)malloc(cap);
    if (!elv) iron_oom_abort("emit_helpers.c:emit_lent_deep_table");
    if (t->object.elem && iron_type_map_value_lends(t->object.elem)) {
        snprintf(elv, cap, "%s.%s[_r%d]", lv, is_map ? "keys" : "items", depth);
        emit_lent_deep(ctx, &body, t->object.elem, elv, depth + 1);
    }
    if (is_map && t->object.elem2 && iron_type_map_value_lends(t->object.elem2)) {
        snprintf(elv, cap, "%s.vals[_r%d]", lv, depth);
        emit_lent_deep(ctx, &body, t->object.elem2, elv, depth + 1);
    }
    free(elv);
    if (body.len > 0)
        iron_strbuf_appendf(sb, "        if (iron_lent_walk_key) for (int64_t _r%d = 0; _r%d < %s.cap; _r%d++) {\n"
                                "        if (%s.st[_r%d] != IRON_HSLOT_FULL) continue;\n%s        }\n",
                            depth, depth, lv, depth, lv, depth, iron_strbuf_get(&body));
    iron_strbuf_free(&body);
}

static void emit_lent_deep(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv, int depth) {
    if (!t) return;
    size_t cap = strlen(lv) + 96;
    if (emit_field_is_owned_list(t)) {
        bool split = t->array.elem && t->array.elem->kind == IRON_TYPE_INTERFACE &&
                     t->array.elem->interface.decl;
        if (split) {
            emit_split_ensure_lent_ranges(ctx, t);
            iron_strbuf_appendf(sb, "        %s_lent_ranges(&%s);\n", emit_type_to_c((Iron_Type *)t, ctx), lv);
            return;
        }
        Iron_StrBuf body = iron_strbuf_create(64);
        if (emit_list_has_columns(ctx, t)) {
            iron_strbuf_appendf(sb, "        Iron_List_%s_lent_block(%s);\n",
                                emit_mangle_name(t->array.elem->object.decl->name, ctx->arena), lv);
            emit_lent_deep_rows(ctx, &body, t, lv, depth);
        } else {
            iron_strbuf_appendf(sb, "        IRON_LENT_RANGE_PIN(%s.items, (size_t)%s.count * sizeof(*%s.items));\n",
                                lv, lv, lv);
            char *elv = (char *)malloc(cap);
            if (!elv) iron_oom_abort("emit_helpers.c:emit_lent_deep");
            snprintf(elv, cap, "%s.items[_r%d]", lv, depth);
            emit_lent_deep(ctx, &body, t->array.elem, elv, depth + 1);
            free(elv);
        }
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        for (int64_t _r%d = 0; _r%d < %s.count; _r%d++) {\n%s        }\n",
                                depth, depth, lv, depth, iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    } else if (emit_type_is_bvec(t)) {
        Iron_StrBuf body = iron_strbuf_create(64);
        char *elv = (char *)malloc(cap);
        if (!elv) iron_oom_abort("emit_helpers.c:emit_lent_deep");
        snprintf(elv, cap, "%s.data[_r%d]", lv, depth);
        emit_lent_deep(ctx, &body, t->array.elem, elv, depth + 1);
        free(elv);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        for (int64_t _r%d = 0; _r%d < %s.len; _r%d++) {\n%s        }\n",
                                depth, depth, lv, depth, iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    } else if (t->kind == IRON_TYPE_NULLABLE) {
        Iron_StrBuf body = iron_strbuf_create(64);
        char *vlv = (char *)malloc(cap);
        if (!vlv) iron_oom_abort("emit_helpers.c:emit_lent_deep");
        snprintf(vlv, cap, "%s.value", lv);
        emit_lent_deep(ctx, &body, t->nullable.inner, vlv, depth + 1);
        free(vlv);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        if (%s.has_value) {\n%s        }\n", lv, iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    } else if (t->kind == IRON_TYPE_TUPLE) {
        char *elv = (char *)malloc(cap);
        if (!elv) iron_oom_abort("emit_helpers.c:emit_lent_deep");
        for (int i = 0; i < t->tuple.elem_count; i++) {
            snprintf(elv, cap, "%s.v%d", lv, i);
            emit_lent_deep(ctx, sb, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL, elv, depth + 1);
        }
        free(elv);
    } else if (t->kind == IRON_TYPE_OBJECT && t->object.decl) {
        struct Iron_ObjectDecl *od = t->object.decl;
        if (emit_field_is_box(t)) {
            const char *cell_c = t->object.elem ? emit_type_to_c(t->object.elem, ctx) : NULL;
            if (!cell_c) return;
            iron_strbuf_appendf(sb, "        IRON_LENT_RANGE_PIN(%s.inner.addr, sizeof(%s));\n", lv, cell_c);
            Iron_StrBuf body = iron_strbuf_create(64);
            size_t ccap = cap + strlen(cell_c) + 32;
            char *clv = (char *)malloc(ccap);
            if (!clv) iron_oom_abort("emit_helpers.c:emit_lent_deep");
            snprintf(clv, ccap, "(*(%s *)%s.inner.addr)", cell_c, lv);
            emit_lent_deep(ctx, &body, t->object.elem, clv, depth + 1);
            free(clv);
            if (body.len > 0)
                iron_strbuf_appendf(sb, "        if (%s.inner.addr) {\n%s        }\n", lv, iron_strbuf_get(&body));
            iron_strbuf_free(&body);
            return;
        }
        if (!od->name) return;
        if (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0) {
            emit_lent_deep_table(ctx, sb, t, lv, depth);
            return;
        }
        if (emit_resource_field_kind(t) || strcmp(od->name, "FileHandle") == 0 ||
            strcmp(od->name, "StringBuilder") == 0)
            return;
        /* One function for each type of object: a type may hold a list
         * of itself, and the walk follows the value as far as it goes. */
        const char *tc = emit_type_to_c((Iron_Type *)t, ctx);
        if (tc && emit_ensure_lent_deep_fn(ctx, t, tc))
            iron_strbuf_appendf(sb, "        %s_lent_deep(&%s);\n", tc, lv);
    } else if ((t->kind == IRON_TYPE_INTERFACE && t->interface.decl) ||
               (t->kind == IRON_TYPE_ENUM && t->enu.decl && t->enu.decl->has_payloads)) {
        /* An interface value or an enum in an element: the cell of an
         * implementor or of a payload that lies behind a pointer, and
         * what the value owns in blocks of its own. */
        const char *tc = emit_type_to_c((Iron_Type *)t, ctx);
        if (tc && emit_ensure_lent_deep_fn(ctx, t, tc))
            iron_strbuf_appendf(sb, "        %s_lent_deep(&%s);\n", tc, lv);
    }
}

/* `<T>_lent_deep(const T *)`: records what a value of the object, the
 * interface or the enum type `tc` owns in blocks of its own. Written the
 * first time it is needed; false when the type owns no such block
 * (nothing is written then). A type that is reached again while its own
 * function is being written holds itself through a list, a `Box` or a
 * cell, so it has a body. */
static bool emit_ensure_lent_deep_fn(EmitCtx *ctx, const Iron_Type *t, const char *tc) {
    Iron_StrBuf key = iron_strbuf_create(96);
    iron_strbuf_appendf(&key, "%s_lent_deep", tc);
    ptrdiff_t at = shgeti(ctx->mono_registry, iron_strbuf_get(&key));
    if (at >= 0) {
        bool has = ctx->mono_registry[at].value;
        iron_strbuf_free(&key);
        return has;
    }
    char *name = iron_arena_strdup(ctx->arena, iron_strbuf_get(&key), key.len);
    iron_strbuf_free(&key);
    if (!name) iron_oom_abort("emit_helpers.c:emit_ensure_lent_deep_fn");
    shput(ctx->mono_registry, name, true);
    Iron_StrBuf body = iron_strbuf_create(128);
    if (t->kind == IRON_TYPE_OBJECT) {
        emit_lent_deep_fields(ctx, &body, t->object.decl, "(*_p)", 1);
    } else if (t->kind == IRON_TYPE_INTERFACE) {
        Iron_IfaceEntry *e = iface_entry_of(ctx, t);
        const char *ic = e ? emit_mangle_name(e->iface_name, ctx->arena) : NULL;
        Iron_StrBuf arms = iron_strbuf_create(128);
        for (int j = 0; e && j < e->impl_count; j++) {
            Iron_IfaceImpl *im = &e->impls[j];
            if (!im->is_alive || !im->decl) continue;
            const char *impl_c = emit_c_user_identifier(im->type_name, ctx->arena);
            Iron_StrBuf arm = iron_strbuf_create(64);
            char lv[300];
            if (iface_variant_indirect(ctx, ic, im->type_name)) {
                Iron_StrBuf parts = iron_strbuf_create(64);
                snprintf(lv, sizeof(lv), "(*_p->data.%s)", impl_c);
                emit_lent_deep_fields(ctx, &parts, im->decl, lv, 1);
                iron_strbuf_appendf(&arm, "        if (_p->data.%s) {\n"
                                          "        IRON_LENT_RANGE_PIN(_p->data.%s, sizeof(*_p->data.%s));\n%s        }\n",
                                    impl_c, impl_c, impl_c, iron_strbuf_get(&parts));
                iron_strbuf_free(&parts);
            } else {
                snprintf(lv, sizeof(lv), "_p->data.%s", impl_c);
                emit_lent_deep_fields(ctx, &arm, im->decl, lv, 1);
            }
            if (arm.len > 0)
                iron_strbuf_appendf(&arms, "    case %s_TAG_%s:\n%s        break;\n", ic, impl_c,
                                    iron_strbuf_get(&arm));
            iron_strbuf_free(&arm);
        }
        if (arms.len > 0)
            iron_strbuf_appendf(&body, "    switch (_p->tag) {\n%s    default:\n        break;\n    }\n",
                                iron_strbuf_get(&arms));
        iron_strbuf_free(&arms);
    } else if (t->kind == IRON_TYPE_ENUM) {
        Iron_EnumDecl *ed = t->enu.decl;
        Iron_StrBuf arms = iron_strbuf_create(128);
        char plv[400];
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            const char *variant_c = emit_c_user_identifier(ev->name, ctx->arena);
            Iron_StrBuf arm = iron_strbuf_create(64);
            for (int k = 0; k < ev->payload_count; k++) {
                Iron_Type *pt = (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                                ? t->enu.variant_payload_types[j][k] : NULL;
                if (!pt || pt->kind == IRON_TYPE_VOID) continue;
                bool boxed = t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] &&
                             t->enu.payload_is_boxed[j][k];
                if (boxed) {
                    const char *pc = emit_type_to_c(pt, ctx);
                    Iron_StrBuf parts = iron_strbuf_create(64);
                    snprintf(plv, sizeof(plv), "(*(const %s *)_p->data.%s._%d)", pc, variant_c, k);
                    emit_lent_deep(ctx, &parts, pt, plv, 2);
                    iron_strbuf_appendf(&arm, "        if (_p->data.%s._%d) {\n"
                                              "        IRON_LENT_RANGE_PIN(_p->data.%s._%d, sizeof(%s));\n%s        }\n",
                                        variant_c, k, variant_c, k, pc, iron_strbuf_get(&parts));
                    iron_strbuf_free(&parts);
                } else {
                    snprintf(plv, sizeof(plv), "_p->data.%s._%d", variant_c, k);
                    emit_lent_deep(ctx, &arm, pt, plv, 2);
                }
            }
            if (arm.len > 0)
                iron_strbuf_appendf(&arms, "    case %s_TAG_%s:\n%s        break;\n", tc, variant_c,
                                    iron_strbuf_get(&arm));
            iron_strbuf_free(&arm);
        }
        if (arms.len > 0)
            iron_strbuf_appendf(&body, "    switch (%s) {\n%s    default:\n        break;\n    }\n",
                                emit_enum_tag(ctx, t, "(*_p)"), iron_strbuf_get(&arms));
        iron_strbuf_free(&arms);
    }
    if (body.len == 0) {
        shput(ctx->mono_registry, name, false);
        iron_strbuf_free(&body);
        return false;
    }
    iron_strbuf_appendf(&ctx->prototypes, "static void %s(const %s *_p);\n", name, tc);
    iron_strbuf_appendf(&ctx->lifted_funcs, "static void %s(const %s *_p) {\n%s}\n", name, tc,
                        iron_strbuf_get(&body));
    iron_strbuf_free(&body);
    return true;
}

/* The blocks below the elements of the list `lv`, or below what the cell
 * of the `Box` `lv` holds, recorded by the keep of an operation. */
static void emit_lent_deep_below(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv,
                                 int depth) {
    Iron_StrBuf body = iron_strbuf_create(64);
    size_t cap = strlen(lv) + 160;
    char *elv = (char *)malloc(cap);
    if (!elv) iron_oom_abort("emit_helpers.c:emit_lent_deep_below");
    if (emit_field_is_box(t)) {
        const char *cell_c = t->object.elem ? emit_type_to_c(t->object.elem, ctx) : NULL;
        if (cell_c) {
            snprintf(elv, cap, "(*(%s *)%s.inner.addr)", cell_c, lv);
            emit_lent_deep(ctx, &body, t->object.elem, elv, depth + 1);
        }
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        if (iron_lent_walk_key && %s.inner.addr) {\n%s        }\n", lv,
                                iron_strbuf_get(&body));
    } else {
        if (emit_list_has_columns(ctx, t)) {
            emit_lent_deep_rows(ctx, &body, t, lv, depth);
        } else {
            snprintf(elv, cap, "%s.items[_r%d]", lv, depth);
            emit_lent_deep(ctx, &body, t->array.elem, elv, depth + 1);
        }
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        if (iron_lent_walk_key) for (int64_t _r%d = 0; _r%d < %s.count; _r%d++) {\n%s        }\n",
                                depth, depth, lv, depth, iron_strbuf_get(&body));
    }
    free(elv);
    iron_strbuf_free(&body);
}

static void emit_lent_stmt(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t,
                           const char *lv, bool pin, bool take, int depth);

/* ── The copy an operation is given of what a value owns (#3098) ──────────
 * Where a lock or an atomic may put a write of another task before what
 * the operation reads next (copy_lent_where_ordered, lir_optimize.c), the
 * operation shares nothing with the place the value was read from. The
 * walk starts from a slot that holds the bytes of the value and gives it
 * blocks of its own: the elements of a list, the table of a map or a set,
 * the cell of a `Box`, of a payload and of a large implementor, the buffer
 * of a `StringBuilder`, each followed by what the copied block owns in
 * turn. A String, a handle, a function value, a lock and a channel are
 * counted, as the keep of a lent value counts them: they are one thing
 * however often they are named. The end (`start` false) walks the same
 * bytes, lets the counts go and frees the blocks.
 *
 * It is the copy of bytes a call is given and no copy of the program's: no
 * `copy` block runs when it starts and no `drop` block when it ends.
 *
 * An object with a `drop` block, or one declared `nocopy`, may own what only
 * its own code knows, a buffer of a library for example, and a copy of its
 * bytes keeps nothing of that alive. A block that holds such objects (a list
 * of them, the cell of a `Box`) is therefore not copied: it stays shared,
 * pinned and recorded (emit_lent_stmt). One that lies in the bytes of the
 * value, or in the cell of a large implementor, is guarded against its
 * release (iron_lent_guard) as for a value that is shared. */
static bool lent_code_owned(EmitCtx *ctx, const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, lent_code_owned(ctx, t, &start));
    if (!t || emit_type_is_rc_like(t) || emit_type_is_string_like(t)) return false;
    if (!iron_type_enter(seen, t)) return false;
    switch ((int)t->kind) {
    case IRON_TYPE_ARRAY:
        return lent_code_owned(ctx, t->array.elem, seen);
    case IRON_TYPE_NULLABLE:
        return lent_code_owned(ctx, t->nullable.inner, seen);
    case IRON_TYPE_TUPLE:
        for (int i = 0; t->tuple.elem_types && i < t->tuple.elem_count; i++)
            if (lent_code_owned(ctx, t->tuple.elem_types[i], seen)) return true;
        return false;
    case IRON_TYPE_ENUM:
        if (!t->enu.decl || !t->enu.decl->has_payloads) return false;
        for (int j = 0; j < t->enu.decl->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)t->enu.decl->variants[j];
            for (int k = 0; k < ev->payload_count; k++)
                if (t->enu.variant_payload_types && t->enu.variant_payload_types[j] &&
                    lent_code_owned(ctx, t->enu.variant_payload_types[j][k], seen))
                    return true;
        }
        return false;
    case IRON_TYPE_INTERFACE: {
        Iron_IfaceEntry *e = iface_entry_of(ctx, t);
        for (int j = 0; e && j < e->impl_count; j++) {
            Iron_ObjectDecl *od = e->impls[j].decl;
            if (!e->impls[j].is_alive || !od) continue;
            if (od->is_nocopy || od_has_block(ctx, od, false, NULL, 0)) return true;
            for (int i = 0; i < od->field_count; i++)
                if (lent_code_owned(ctx, emit_field_type((Iron_Field *)od->fields[i]), seen)) return true;
        }
        return false;
    }
    case IRON_TYPE_OBJECT: {
        Iron_ObjectDecl *od = t->object.decl;
        if (!od) return false;
        if (t->object.elem && lent_code_owned(ctx, t->object.elem, seen)) return true;
        if (t->object.elem2 && lent_code_owned(ctx, t->object.elem2, seen)) return true;
        if (emit_field_is_box(t) || emit_resource_field_kind(t)) return false;
        if (od->name && (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0 ||
                         strcmp(od->name, "StringBuilder") == 0))
            return false;
        if (od->name && strcmp(od->name, "FileHandle") == 0) return true;
        if (od->is_nocopy || od_has_block(ctx, od, false, NULL, 0)) return true;
        for (int i = 0; i < od->field_count; i++)
            if (lent_code_owned(ctx, emit_field_type((Iron_Field *)od->fields[i]), seen)) return true;
        return false;
    }
    default:
        return false;
    }
}

/* Whether a block of values of type `t` stays shared. */
static bool lent_block_shared(EmitCtx *ctx, const Iron_Type *t) {
    return lent_code_owned(ctx, t, NULL);
}

bool emit_lent_copy_shares(EmitCtx *ctx, const Iron_Type *t) {
    return lent_block_shared(ctx, t);
}

static void emit_lent_copy(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv, bool start,
                           int depth);
static bool emit_ensure_lent_copy_fn(EmitCtx *ctx, const Iron_Type *t, const char *tc);

static void emit_lent_copy_fields(EmitCtx *ctx, Iron_StrBuf *sb, struct Iron_ObjectDecl *od,
                                  const char *lv, bool start, int depth) {
    if (!od) return;
    size_t cap = strlen(lv) + 256;
    char *flv = (char *)malloc(cap);
    if (!flv) iron_oom_abort("emit_helpers.c:emit_lent_copy_fields");
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        Iron_Type *ft = emit_field_type(f);
        if (!ft || !f->name) continue;
        snprintf(flv, cap, "%s.%s", lv, emit_c_user_identifier(f->name, ctx->arena));
        emit_lent_copy(ctx, sb, ft, flv, start, depth);
    }
    free(flv);
}

void emit_lent_copy_object(EmitCtx *ctx, Iron_StrBuf *sb, struct Iron_ObjectDecl *od, const char *lv,
                           bool start) {
    emit_lent_copy_fields(ctx, sb, od, lv, start, 1);
}

/* The blocks of the list `lv`, not one of interface values. */
static void emit_lent_copy_list(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv,
                                bool start, int depth) {
    size_t cap = strlen(lv) + 600;
    char *elv = (char *)malloc(cap);
    if (!elv) iron_oom_abort("emit_helpers.c:emit_lent_copy_list");
    Iron_StrBuf body = iron_strbuf_create(64);
    bool columns = emit_list_has_columns(ctx, t);
    const char *m = columns ? emit_mangle_name(t->array.elem->object.decl->name, ctx->arena) : NULL;
    const char *ec = emit_type_to_c(t->array.elem, ctx);
    if (columns) {
        struct Iron_ObjectDecl *od = t->array.elem->object.decl;
        for (int i = 0; i < od->field_count; i++) {
            Iron_Field *f = (Iron_Field *)od->fields[i];
            Iron_Type *ft = emit_field_type(f);
            if (!ft || !f->name) continue;
            snprintf(elv, cap, "(*Iron_List_%s_field_%s(%s, _r%d))", m,
                     emit_c_user_identifier(f->name, ctx->arena), lv, depth);
            emit_lent_copy(ctx, &body, ft, elv, start, depth + 1);
        }
    } else {
        snprintf(elv, cap, "%s.items[_r%d]", lv, depth);
        emit_lent_copy(ctx, &body, t->array.elem, elv, start, depth + 1);
    }
    free(elv);
    if (start) {
        /* The block keeps its layout: a list in columns finds them by its
         * capacity. (A capacity below zero is one whose spare part is lent
         * out, IRON_LIST_CANCEL_SPARE.) */
        iron_strbuf_appendf(sb, "        IRON_LIST_CANCEL_SPARE(&%s);\n", lv);
        if (columns)
            iron_strbuf_appendf(sb,
                "        IRON_LENT_COPY_LIST(%s, %s, %s.capacity, (%s.soa ? (size_t)Iron_List_%s_ROW : sizeof(%s)));\n",
                lv, ec, lv, lv, m, ec);
        else
            iron_strbuf_appendf(sb, "        %s.capacity = %s.count;\n"
                                    "        IRON_LENT_COPY_LIST(%s, %s, %s.count, sizeof(%s));\n",
                                lv, lv, lv, ec, lv, ec);
    }
    if (body.len > 0)
        iron_strbuf_appendf(sb, "        for (int64_t _r%d = 0; _r%d < %s.count; _r%d++) {\n%s        }\n",
                            depth, depth, lv, depth, iron_strbuf_get(&body));
    if (!start)
        iron_strbuf_appendf(sb, "        IRON_LIST_FREE(%s, %s.storage_align, %s.items);\n", ec, lv, lv);
    iron_strbuf_free(&body);
}

static void emit_lent_copy_table(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv,
                                 bool start, int depth) {
    bool is_map = strcmp(t->object.decl->name, "Map") == 0;
    const char *keys = is_map ? "keys" : "items";
    size_t cap = strlen(lv) + 96;
    char *elv = (char *)malloc(cap);
    if (!elv) iron_oom_abort("emit_helpers.c:emit_lent_copy_table");
    Iron_StrBuf body = iron_strbuf_create(64);
    (void)emit_type_to_c((Iron_Type *)t, ctx);      /* seats the helpers */
    snprintf(elv, cap, "%s.%s[_r%d]", lv, keys, depth);
    emit_lent_copy(ctx, &body, t->object.elem, elv, start, depth + 1);
    if (is_map) {
        snprintf(elv, cap, "%s.vals[_r%d]", lv, depth);
        emit_lent_copy(ctx, &body, t->object.elem2, elv, start, depth + 1);
    }
    free(elv);
    if (start) {
        iron_strbuf_appendf(sb, "        IRON_LENT_COPY_BLOCK(%s.%s, (size_t)%s.cap * sizeof(*%s.%s));\n",
                            lv, keys, lv, lv, keys);
        if (is_map)
            iron_strbuf_appendf(sb, "        IRON_LENT_COPY_BLOCK(%s.vals, (size_t)%s.cap * sizeof(*%s.vals));\n",
                                lv, lv, lv);
        iron_strbuf_appendf(sb, "        IRON_LENT_COPY_BLOCK(%s.st, (size_t)%s.cap);\n", lv, lv);
    }
    if (body.len > 0)
        iron_strbuf_appendf(sb, "        for (int64_t _r%d = 0; _r%d < %s.cap; _r%d++) {\n"
                                "        if (%s.st[_r%d] != IRON_HSLOT_FULL) continue;\n%s        }\n",
                            depth, depth, lv, depth, lv, depth, iron_strbuf_get(&body));
    if (!start) {
        iron_strbuf_appendf(sb, "        iron_mem_free(%s.%s);\n", lv, keys);
        if (is_map) iron_strbuf_appendf(sb, "        iron_mem_free(%s.vals);\n", lv);
        iron_strbuf_appendf(sb, "        iron_mem_free(%s.st);\n", lv);
    }
    iron_strbuf_free(&body);
}

static void emit_lent_copy(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv, bool start,
                           int depth) {
    if (!t) return;
    size_t cap = strlen(lv) + 96;
    const Iron_Type *held = emit_field_is_owned_list(t) ? t->array.elem
                          : t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.elem ? t : NULL;
    if (held && lent_block_shared(ctx, held)) {
        emit_lent_stmt(ctx, sb, t, lv, start, false, depth);
        return;
    }
    if (emit_field_is_owned_list(t)) {
        if (t->array.elem && t->array.elem->kind == IRON_TYPE_INTERFACE && t->array.elem->interface.decl) {
            emit_split_ensure_lent_copy(ctx, t);
            iron_strbuf_appendf(sb, "        %s_lent_%s(&%s);\n", emit_type_to_c((Iron_Type *)t, ctx),
                                start ? "copy" : "uncopy", lv);
            return;
        }
        emit_lent_copy_list(ctx, sb, t, lv, start, depth);
    } else if (emit_type_is_bvec(t)) {
        Iron_StrBuf body = iron_strbuf_create(64);
        char *elv = (char *)malloc(cap);
        if (!elv) iron_oom_abort("emit_helpers.c:emit_lent_copy");
        snprintf(elv, cap, "%s.data[_r%d]", lv, depth);
        emit_lent_copy(ctx, &body, t->array.elem, elv, start, depth + 1);
        free(elv);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        for (int64_t _r%d = 0; _r%d < %s.len; _r%d++) {\n%s        }\n",
                                depth, depth, lv, depth, iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    } else if (t->kind == IRON_TYPE_NULLABLE && !emit_type_is_rc_like(t) && !emit_type_is_string_like(t)) {
        Iron_StrBuf body = iron_strbuf_create(64);
        char *vlv = (char *)malloc(cap);
        if (!vlv) iron_oom_abort("emit_helpers.c:emit_lent_copy");
        snprintf(vlv, cap, "%s.value", lv);
        emit_lent_copy(ctx, &body, t->nullable.inner, vlv, start, depth + 1);
        free(vlv);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        if (%s.has_value) {\n%s        }\n", lv, iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    } else if (t->kind == IRON_TYPE_TUPLE) {
        char *elv = (char *)malloc(cap);
        if (!elv) iron_oom_abort("emit_helpers.c:emit_lent_copy");
        for (int i = 0; i < t->tuple.elem_count; i++) {
            snprintf(elv, cap, "%s.v%d", lv, i);
            emit_lent_copy(ctx, sb, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL, elv, start, depth + 1);
        }
        free(elv);
    } else if (t->kind == IRON_TYPE_OBJECT && t->object.decl) {
        struct Iron_ObjectDecl *od = t->object.decl;
        if (emit_field_is_box(t)) {
            const char *cell_c = t->object.elem ? emit_type_to_c(t->object.elem, ctx) : NULL;
            if (!cell_c) return;
            (void)emit_type_to_c((Iron_Type *)t, ctx);
            Iron_StrBuf body = iron_strbuf_create(64);
            size_t ccap = cap + strlen(cell_c) + 32;
            char *clv = (char *)malloc(ccap);
            if (!clv) iron_oom_abort("emit_helpers.c:emit_lent_copy");
            snprintf(clv, ccap, "(*(%s *)%s.inner.addr)", cell_c, lv);
            emit_lent_copy(ctx, &body, t->object.elem, clv, start, depth + 1);
            free(clv);
            iron_strbuf_appendf(sb, "        if (%s.inner.addr) {\n", lv);
            if (start)
                iron_strbuf_appendf(sb, "        { Iron_FatPtr _lc = iron_heap_alloc(__FILE__, __LINE__, sizeof(%s)); "
                                        "*(%s *)_lc.addr = *(const %s *)%s.inner.addr; %s.inner = _lc; }\n",
                                    cell_c, cell_c, cell_c, lv, lv);
            iron_strbuf_appendf(sb, "%s", iron_strbuf_get(&body));
            if (!start) iron_strbuf_appendf(sb, "        iron_heap_free(%s.inner);\n", lv);
            iron_strbuf_appendf(sb, "        }\n");
            iron_strbuf_free(&body);
            return;
        }
        if (!od->name) return;
        if (t->object.elem && (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0)) {
            emit_lent_copy_table(ctx, sb, t, lv, start, depth);
            return;
        }
        if (strcmp(od->name, "StringBuilder") == 0 && od->is_nocopy) {
            iron_strbuf_appendf(sb, start
                ? "        { uint8_t *_lc = (uint8_t *)(uintptr_t)%s.data; IRON_LENT_COPY_BLOCK(_lc, (size_t)%s.capacity); "
                  "%s.data = (int64_t)(uintptr_t)_lc; }\n"
                : "        iron_mem_free((void *)(uintptr_t)%s.data);\n", lv, lv, lv);
            return;
        }
        if (emit_resource_field_kind(t) || strcmp(od->name, "FileHandle") == 0) {
            emit_lent_stmt(ctx, sb, t, lv, start, false, 0);
            return;
        }
        const char *tc = emit_type_to_c((Iron_Type *)t, ctx);
        if (tc && emit_ensure_lent_copy_fn(ctx, t, tc))
            iron_strbuf_appendf(sb, "        %s_lent_%s(&%s);\n", tc, start ? "copy" : "uncopy", lv);
    } else if ((t->kind == IRON_TYPE_INTERFACE && t->interface.decl) ||
               (t->kind == IRON_TYPE_ENUM && t->enu.decl && t->enu.decl->has_payloads)) {
        const char *tc = emit_type_to_c((Iron_Type *)t, ctx);
        if (tc && emit_ensure_lent_copy_fn(ctx, t, tc))
            iron_strbuf_appendf(sb, "        %s_lent_%s(&%s);\n", tc, start ? "copy" : "uncopy", lv);
    } else {
        /* A String, a handle, a function value: a count. */
        emit_lent_stmt(ctx, sb, t, lv, start, false, 0);
    }
}

/* `<T>_lent_copy(T *)` and `<T>_lent_uncopy(T *)` for an object, an
 * interface or an enum type, written the first time one is needed; false
 * when a value of the type owns nothing. A type reached again while its
 * own functions are being written holds itself through a block. */
static bool emit_ensure_lent_copy_fn(EmitCtx *ctx, const Iron_Type *t, const char *tc) {
    Iron_StrBuf key = iron_strbuf_create(96);
    iron_strbuf_appendf(&key, "%s_lent_copy", tc);
    ptrdiff_t at = shgeti(ctx->mono_registry, iron_strbuf_get(&key));
    if (at >= 0) {
        bool has = ctx->mono_registry[at].value;
        iron_strbuf_free(&key);
        return has;
    }
    char *name = iron_arena_strdup(ctx->arena, iron_strbuf_get(&key), key.len);
    iron_strbuf_free(&key);
    if (!name) iron_oom_abort("emit_helpers.c:emit_ensure_lent_copy_fn");
    shput(ctx->mono_registry, name, true);
    Iron_StrBuf bodies[2] = { iron_strbuf_create(128), iron_strbuf_create(128) };
    for (int end = 0; end < 2; end++) {
        bool start = end == 0;
        Iron_StrBuf *body = &bodies[end];
        Iron_StrBuf arms = iron_strbuf_create(128);
        if (t->kind == IRON_TYPE_OBJECT) {
            emit_lent_copy_fields(ctx, body, t->object.decl, "(*_p)", start, 1);
        } else if (t->kind == IRON_TYPE_INTERFACE) {
            Iron_IfaceEntry *e = iface_entry_of(ctx, t);
            const char *ic = e ? emit_mangle_name(e->iface_name, ctx->arena) : NULL;
            for (int j = 0; e && j < e->impl_count; j++) {
                Iron_IfaceImpl *im = &e->impls[j];
                if (!im->is_alive || !im->decl) continue;
                const char *impl_c = emit_c_user_identifier(im->type_name, ctx->arena);
                bool indirect = iface_variant_indirect(ctx, ic, im->type_name);
                Iron_StrBuf parts = iron_strbuf_create(64);
                char lv[300];
                snprintf(lv, sizeof(lv), indirect ? "(*_p->data.%s)" : "_p->data.%s", impl_c);
                emit_lent_copy_fields(ctx, &parts, im->decl, lv, start, 1);
                if (indirect) {
                    iron_strbuf_appendf(&arms, "    case %s_TAG_%s:\n        if (_p->data.%s) {\n", ic, impl_c, impl_c);
                    /* (what only its code knows is not released in the
                     * cell the copy was made from) */
                    if (start && emit_impl_lent_code(ctx, im))
                        iron_strbuf_appendf(&arms, "        if (iron_lent_walk_key) iron_lent_guard_cell(iron_lent_walk_key, "
                                                   "_p->data.%s, sizeof(*_p->data.%s), IRON_LENT_CELL_SUBJECT, NULL);\n",
                                            impl_c, impl_c);
                    if (start)
                        iron_strbuf_appendf(&arms, "        IRON_LENT_COPY_BLOCK(_p->data.%s, sizeof(*_p->data.%s));\n",
                                            impl_c, impl_c);
                    iron_strbuf_appendf(&arms, "%s", iron_strbuf_get(&parts));
                    if (!start) iron_strbuf_appendf(&arms, "        iron_mem_free(_p->data.%s);\n", impl_c);
                    iron_strbuf_appendf(&arms, "        }\n        break;\n");
                } else if (parts.len > 0) {
                    iron_strbuf_appendf(&arms, "    case %s_TAG_%s:\n%s        break;\n", ic, impl_c,
                                        iron_strbuf_get(&parts));
                }
                iron_strbuf_free(&parts);
            }
        } else {
            Iron_EnumDecl *ed = t->enu.decl;
            char plv[500];
            for (int j = 0; j < ed->variant_count; j++) {
                Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
                const char *variant_c = emit_c_user_identifier(ev->name, ctx->arena);
                Iron_StrBuf arm = iron_strbuf_create(64);
                for (int k = 0; k < ev->payload_count; k++) {
                    Iron_Type *pt = (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                                    ? t->enu.variant_payload_types[j][k] : NULL;
                    if (!pt || pt->kind == IRON_TYPE_VOID) continue;
                    bool boxed = t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] &&
                                 t->enu.payload_is_boxed[j][k];
                    if (!boxed) {
                        snprintf(plv, sizeof(plv), "_p->data.%s._%d", variant_c, k);
                        emit_lent_copy(ctx, &arm, pt, plv, start, 2);
                        continue;
                    }
                    if (lent_block_shared(ctx, pt)) {
                        iron_strbuf_appendf(&arm, "        %s((const void *)_p->data.%s._%d);\n",
                                            start ? "iron_list_iter_pin" : "iron_list_iter_unpin", variant_c, k);
                        continue;
                    }
                    const char *pc = emit_type_to_c(pt, ctx);
                    iron_strbuf_appendf(&arm, "        if (_p->data.%s._%d) {\n", variant_c, k);
                    if (start)
                        iron_strbuf_appendf(&arm, "        IRON_LENT_COPY_BLOCK(_p->data.%s._%d, sizeof(%s));\n",
                                            variant_c, k, pc);
                    snprintf(plv, sizeof(plv), "(*(%s *)_p->data.%s._%d)", pc, variant_c, k);
                    emit_lent_copy(ctx, &arm, pt, plv, start, 2);
                    if (!start) iron_strbuf_appendf(&arm, "        iron_mem_free(_p->data.%s._%d);\n", variant_c, k);
                    iron_strbuf_appendf(&arm, "        }\n");
                }
                if (arm.len > 0)
                    iron_strbuf_appendf(&arms, "    case %s_TAG_%s:\n%s        break;\n", tc, variant_c,
                                        iron_strbuf_get(&arm));
                iron_strbuf_free(&arm);
            }
        }
        if (arms.len > 0)
            iron_strbuf_appendf(body, "    switch (%s) {\n%s    default:\n        break;\n    }\n",
                                emit_enum_tag(ctx, t, "(*_p)"), iron_strbuf_get(&arms));
        iron_strbuf_free(&arms);
    }
    bool has = bodies[0].len > 0;
    if (!has) shput(ctx->mono_registry, name, false);
    for (int end = 0; has && end < 2; end++) {
        const char *what = end ? "uncopy" : "copy";
        iron_strbuf_appendf(&ctx->prototypes, "static void %s_lent_%s(%s *_p);\n", tc, what, tc);
        iron_strbuf_appendf(&ctx->lifted_funcs, "static void %s_lent_%s(%s *_p) {\n%s}\n", tc, what, tc,
                            iron_strbuf_get(&bodies[end]));
    }
    iron_strbuf_free(&bodies[0]);
    iron_strbuf_free(&bodies[1]);
    return has;
}

void emit_lent_copy_value(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv, bool start) {
    emit_lent_copy(ctx, sb, t, lv, start, 0);
}

static void emit_lent_stmt(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t,
                           const char *lv, bool pin, bool take, int depth) {
    if (!t) return;
    const char *pinf = pin ? "iron_list_iter_pin" : "iron_list_iter_unpin";
    size_t cap = strlen(lv) + 96;
    if (t->kind == IRON_TYPE_RC) {
        iron_strbuf_appendf(sb, "        %s((void *)%s);\n",
                            pin ? "iron_rc_retain" : "iron_rc_release", lv);
    } else if (t->kind == IRON_TYPE_WEAK_RC) {
        iron_strbuf_appendf(sb, "        %s((void *)%s);\n",
                            pin ? "iron_weak_rc_retain" : "iron_weak_rc_release", lv);
    } else if (emit_type_is_rc_like(t)) {
        iron_strbuf_appendf(sb, "        if (%s.has_value) %s((void *)%s.value);\n",
                            lv, pin ? "iron_rc_retain" : "iron_rc_release", lv);
    } else if (t->kind == IRON_TYPE_STRING) {
        iron_strbuf_appendf(sb, "        %s(&%s);\n",
                            pin ? "iron_string_retain" : "iron_string_release", lv);
    } else if (emit_type_is_string_like(t)) {
        iron_strbuf_appendf(sb, "        if (%s.has_value) %s(&%s.value);\n",
                            lv, pin ? "iron_string_retain" : "iron_string_release", lv);
    } else if (t->kind == IRON_TYPE_FUNC) {
        iron_strbuf_appendf(sb, "        %s(%s);\n",
                            pin ? "iron_closure_retain" : "iron_closure_release", lv);
    } else if (emit_field_is_owned_list(t)) {
        /* A list of interface values has one buffer per implementor: the
         * pin is on the registry of them (#1562), as for `$hold_pin`. */
        bool split = t->array.elem && t->array.elem->kind == IRON_TYPE_INTERFACE &&
                     t->array.elem->interface.decl;
        iron_strbuf_appendf(sb, "        %s((const void *)%s.%s);\n", pinf, lv,
                            split ? "_tracked" : "items");
        /* The elements are read by the operation where the owner keeps
         * them (#2876): recorded while the keep of an operation walks
         * (iron_lent_walk_key), and taken back by its end.
         * The registry stands for a list of interface values; a list
         * that may be kept in columns is one block of its capacity. */
        if (pin && split) {
            emit_split_ensure_lent_ranges(ctx, t);
            iron_strbuf_appendf(sb, "        if (iron_lent_walk_key) %s_lent_ranges(&%s);\n",
                                emit_type_to_c((Iron_Type *)t, ctx), lv);
        }
        else if (pin && emit_list_has_columns(ctx, t)) {
            iron_strbuf_appendf(sb, "        if (iron_lent_walk_key) Iron_List_%s_lent_block(%s);\n",
                                emit_mangle_name(t->array.elem->object.decl->name, ctx->arena), lv);
            emit_lent_deep_below(ctx, sb, t, lv, depth);
        } else if (pin) {
            iron_strbuf_appendf(sb, "        IRON_LENT_RANGE_PIN(%s.items, (size_t)%s.count * sizeof(*%s.items));\n",
                                lv, lv, lv);
            emit_lent_deep_below(ctx, sb, t, lv, depth);
        }
    } else if (emit_type_is_bvec(t)) {
        Iron_StrBuf body = iron_strbuf_create(64);
        char *elv = (char *)malloc(cap);
        if (!elv) iron_oom_abort("emit_helpers.c:emit_lent_stmt");
        snprintf(elv, cap, "%s.data[_i%d]", lv, depth);
        emit_lent_stmt(ctx, &body, t->array.elem, elv, pin, take, depth + 1);
        free(elv);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        for (int64_t _i%d = 0; _i%d < %s.len; _i%d++) {\n%s        }\n",
                                depth, depth, lv, depth, iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    } else if (t->kind == IRON_TYPE_NULLABLE) {
        Iron_StrBuf body = iron_strbuf_create(64);
        char *vlv = (char *)malloc(cap);
        if (!vlv) iron_oom_abort("emit_helpers.c:emit_lent_stmt");
        snprintf(vlv, cap, "%s.value", lv);
        emit_lent_stmt(ctx, &body, t->nullable.inner, vlv, pin, take, depth + 1);
        free(vlv);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        if (%s.has_value) {\n%s        }\n", lv,
                                iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    } else if (t->kind == IRON_TYPE_TUPLE) {
        char *elv = (char *)malloc(cap);
        if (!elv) iron_oom_abort("emit_helpers.c:emit_lent_stmt");
        for (int i = 0; i < t->tuple.elem_count; i++) {
            snprintf(elv, cap, "%s.v%d", lv, i);
            emit_lent_stmt(ctx, sb, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL, elv,
                           pin, take, depth + 1);
        }
        free(elv);
    } else if (t->kind == IRON_TYPE_ENUM) {
        Iron_EnumDecl *ed = t->enu.decl;
        if (!ed || !ed->has_payloads) return;
        const char *mangled = emit_type_to_c((Iron_Type *)t, ctx);
        Iron_StrBuf arms = iron_strbuf_create(128);
        char *plv = (char *)malloc(cap + 256);
        if (!plv) iron_oom_abort("emit_helpers.c:emit_lent_stmt");
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            const char *variant_c = emit_c_user_identifier(ev->name, ctx->arena);
            Iron_StrBuf arm = iron_strbuf_create(64);
            for (int k = 0; k < ev->payload_count; k++) {
                bool boxed = t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] &&
                             t->enu.payload_is_boxed[j][k];
                snprintf(plv, cap + 256, "%s.data.%s._%d", lv, variant_c, k);
                if (boxed) {
                    iron_strbuf_appendf(&arm, "        %s((const void *)%s);\n", pinf, plv);
                    continue;
                }
                Iron_Type *pt = (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                                ? t->enu.variant_payload_types[j][k] : NULL;
                if (!pt || pt->kind == IRON_TYPE_VOID) continue;
                emit_lent_stmt(ctx, &arm, pt, plv, pin, take, depth + 1);
            }
            if (arm.len > 0)
                iron_strbuf_appendf(&arms, "        case %s_TAG_%s:\n%s            break;\n",
                                    mangled, variant_c, iron_strbuf_get(&arm));
            iron_strbuf_free(&arm);
        }
        free(plv);
        if (arms.len > 0)
            iron_strbuf_appendf(sb, "        switch (%s) {\n%s        default: break;\n        }\n",
                                emit_enum_tag(ctx, t, lv), iron_strbuf_get(&arms));
        iron_strbuf_free(&arms);
    } else if (t->kind == IRON_TYPE_INTERFACE) {
        if (!iface_needs_glue(ctx, t, false)) return;
        /* Where the value is given to the callee from the copy, an
         * interface value it holds that has a cell is given from a copy
         * of the cell as well (#2088). */
        bool nt = take && emit_iface_lent_takes(ctx, t);
        emit_ensure_iface_lent_glue(ctx, t, nt);
        /* (`how`: the guard the cell of a copy is given, ctx->lent_take_how) */
        iron_strbuf_appendf(sb, "        %s_lent_%s(&%s%s%s);\n", emit_type_to_c((Iron_Type *)t, ctx),
                            nt ? (pin ? "take" : "untake") : (pin ? "pin" : "unpin"), lv,
                            nt && pin ? ", " : "",
                            nt && pin ? (ctx->lent_take_how ? ctx->lent_take_how
                                                            : "IRON_LENT_CELL_OPERATION") : "");
    } else if (t->kind == IRON_TYPE_OBJECT && t->object.decl) {
        struct Iron_ObjectDecl *od = t->object.decl;
        if (od->name && (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0)) {
            /* The table of a map or a set: the pin of `__hash.pin`, which
             * stops every put, remove and clear: an operation is given
             * the bytes of a value, and a value lent out of the table
             * dies with its slot. The same pin for the round of a `for`
             * loop: its variable reads the table through its own copy of
             * the header, and a put, an add, a remove or a clear that
             * moves nothing still leaves that copy a length that no
             * longer says what the arrays hold (#3007). */
            if (t->object.elem)
                iron_strbuf_appendf(sb, "        %s((const void *)%s.st);\n", pinf, lv);
            /* What the map lends of its values is read where it is too. */
            if (pin) emit_lent_deep_table(ctx, sb, t, lv, depth);
            return;
        }
        if (emit_field_is_box(t)) {
            /* The cell of a box: its _free looks at the pins. */
            iron_strbuf_appendf(sb, "        %s((const void *)%s.inner.addr);\n", pinf, lv);
            /* What the cell holds is read where it is (#2876). */
            const char *cell_c = t->object.elem ? emit_type_to_c(t->object.elem, ctx) : NULL;
            if (pin && cell_c) {
                iron_strbuf_appendf(sb, "        IRON_LENT_RANGE_PIN(%s.inner.addr, sizeof(%s));\n", lv, cell_c);
                emit_lent_deep_below(ctx, sb, t, lv, depth);
            }
            return;
        }
        const char *resource = emit_resource_field_kind(t);
        if (resource && strcmp(resource, "Arena") == 0) {
            /* An arena is counted as a lock is (below). */
            iron_strbuf_appendf(sb, "        iron_arena_rt_%s(%s);\n", pin ? "retain" : "destroy", lv);
            return;
        }
        if (resource) {
            /* A lock or a channel is counted: the keep takes a count, as a
             * guard and a spawned task do, and gives it back from the same
             * bytes. The last count frees it, as the drop of its owner
             * would have (#2381). The bytes are not cleared: they may be
             * those of the place. */
            const char *esc = emit_elem_c_escaped(ctx, t->object.elem);
            const char *tc = emit_type_to_c((Iron_Type *)t, ctx);   /* seats the helpers */
            if (!esc || !tc) return;
            if (!pin)
                iron_strbuf_appendf(sb, "        { %s _lr = %s; Iron_%s_%s_destroy(&_lr); }\n",
                                    tc, lv, resource, esc);
            else if (strcmp(resource, "Mutex") == 0)
                iron_strbuf_appendf(sb, "        Iron_mutex_retain(%s);\n", lv);
            else if (strcmp(resource, "Channel") == 0)
                iron_strbuf_appendf(sb, "        Iron_channel_retain(%s);\n", lv);
            else
                iron_strbuf_appendf(sb, "        Iron_RWLock_%s_retain(%s);\n", esc, lv);
            return;
        }
        /* A file is a descriptor and a stamp and owns no memory: every
         * operation and the close go by the stamp, which a file that has
         * been closed no longer answers to (iron_filehandle_close). */
        if (od->name && strcmp(od->name, "FileHandle") == 0) return;
        /* A builder is the address of its buffer and two numbers, and it
         * is never copied: the bytes the keep was made from go on naming
         * the buffer the builder had. That buffer is pinned, and what
         * moves it or gives it away (adding past the capacity, finish(),
         * the release of a builder that is replaced or dropped) stops the
         * program (IRON_SB_PIN_CHECK, #2539). A builder that owns no
         * buffer yet has nothing to read. */
        if (od->name && strcmp(od->name, "StringBuilder") == 0 && od->is_nocopy) {
            iron_strbuf_appendf(sb, "        %s((const void *)(uintptr_t)%s.data);\n", pinf, lv);
            return;
        }
        emit_lent_fields(ctx, sb, od, lv, pin, take, depth + 1);
    }
}

static void emit_lent_fields(EmitCtx *ctx, Iron_StrBuf *sb, struct Iron_ObjectDecl *od,
                             const char *lv, bool pin, bool take, int depth) {
    if (!od) return;
    size_t cap = strlen(lv) + 256;
    char *flv = (char *)malloc(cap);
    if (!flv) iron_oom_abort("emit_helpers.c:emit_lent_fields");
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        Iron_Type *ft = emit_field_type(f);
        if (!ft || !f->name) continue;
        snprintf(flv, cap, "%s.%s", lv, emit_c_user_identifier(f->name, ctx->arena));
        emit_lent_stmt(ctx, sb, ft, flv, pin, take, depth);
    }
    free(flv);
}

/* ── The places a round of a `for` loop holds (#2326) ─────────────────────
 * The variable of a `for` loop that is kept by what it owns (emit_lent_stmt
 * with `$lent_pin_round`) may hold, in its own bytes, an interface value or
 * an enum whose copy makes another value. A call or a match in the round
 * holds such a part by its place, and what is released there is parked and
 * freed when that call or arm ends: inside the round, under the round's
 * pins on the buffers and cells of that same value. So the round holds the
 * place of every such part itself: the parked value is shared by every
 * hold of the place and is released by the last of them to end, which is
 * the round's.
 *
 * `at` is the element where it lies in its list and `key` the round's slot
 * with the bytes the element had when the round started. A list of objects
 * may be kept in columns (`layout: soa`): `columns` is then the element's
 * C name, and each member of the element is addressed in its column
 * (Iron_List_<T>_field_<member>, which answers for either layout) from the
 * list `_rlist` and the index `_rindex`. The slot says
 * which parts there are (the value of an optional, the length of a
 * vector), then and at the end, and the address of each part in it is the
 * key of its hold. The walk goes through objects, tuples, optionals and
 * vectors, and stops at what is not in the element's own bytes (a list, a
 * map, a set, a box) and at each part it holds: what lies in an interface
 * value or in an enum is released by the drop of that value, which is the
 * one that parks. hir_to_lir.c (round_parts_held_by_place) asks for the
 * holds by the same walk. */
static const char *emit_round_same_fn(EmitCtx *ctx, const Iron_Type *t);
static const char *emit_round_pins_fn(EmitCtx *ctx, const Iron_Type *t);
static void emit_parts_hold_stmt(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t,
                                 const char *at, const char *key, bool hold,
                                 const char *columns, int depth) {
    if (!t) return;
    size_t cap = strlen(at) + strlen(key) + 320;
    bool iface = t->kind == IRON_TYPE_INTERFACE && t->interface.decl;
    if (iface || t->kind == IRON_TYPE_ENUM) {
        if (iface && !iface_needs_glue(ctx, t, false)) {
            /* Nothing of the value is released, so nothing is held: an
             * interface value that can be or hold an object declared
             * `nocopy` is recorded all the same (below, #2891), under
             * the key of a hold that is not taken. */
            if (!emit_type_lent_single(ctx, t)) return;
            const char *tc = emit_type_to_c((Iron_Type *)t, ctx);
            if (hold) {
                iron_strbuf_appendf(sb, "        iron_lent_copy_guard_in((const void *)&%s, (const void *)&%s.data, "
                                        "sizeof(%s.data), &%s, %s);\n", key, at, at, at,
                                    emit_lent_parts_fn(ctx, t));
                if (emit_ensure_iface_lent_cells(ctx, t))
                    iron_strbuf_appendf(sb, "        %s_lent_cells((const void *)&%s, &%s, IRON_LENT_CELL_ROUND);\n",
                                        tc, key, at);
            } else {
                iron_strbuf_appendf(sb, "        IRON_LENT_UNGUARD(&%s);\n", key);
            }
            return;
        }
        if (iface) {
            emit_ensure_iface_glue(ctx, t, true);
        } else if (!t->enu.decl || !t->enu.decl->has_payloads || !enum_needs_glue(ctx, t, false) ||
                   iron_lir_copy_is_retain(ctx->module, t)) {
            return;
        }
        const char *tc = emit_type_to_c((Iron_Type *)t, ctx);
        if (hold && ctx->parts_hold_view)
            iron_strbuf_appendf(sb, "        iron_match_hold_round_view((const void *)&%s, (const void *)&%s, "
                                    "sizeof(%s), %s, \"%s\", %s);\n", at, key, tc,
                                emit_round_same_fn(ctx, t), tc, emit_round_pins_fn(ctx, t));
        else if (hold)
            iron_strbuf_appendf(sb, "        iron_match_hold_%s((const void *)&%s, (const void *)&%s, "
                                    "sizeof(%s));\n", ctx->parts_hold_stage ? "stage" : "round", at, key, tc);
        /* An interface value that can be or hold an object declared
         * `nocopy` (#2891): the variable reads the bytes of the element
         * (an implementor that lies in them) or a copy of the cell where
         * the element keeps it (one behind a pointer). The bytes and the
         * cell are recorded under the key of this
         * hold, as for an operation (#2391), so a method that changes the
         * implementor where the element keeps it stops the program in both
         * layouts; the record ends with the hold, and does not count once
         * the value of the place is parked (another value is there). */
        if (hold && iface && emit_type_lent_single(ctx, t)) {
            iron_strbuf_appendf(sb, "        iron_lent_copy_guard_in((const void *)&%s, (const void *)&%s.data, "
                                    "sizeof(%s.data), &%s, %s);\n", key, at, at, at,
                                    emit_lent_parts_fn(ctx, t));
            if (emit_ensure_iface_lent_cells(ctx, t))
                iron_strbuf_appendf(sb, "        %s_lent_cells((const void *)&%s, &%s, IRON_LENT_CELL_ROUND);\n",
                                    tc, key, at);
        }
        if (!hold)
            iron_strbuf_appendf(sb, "        { void *_mp = iron_match_unhold((const void *)&%s); "
                                    "if (_mp) { %s_%s((%s *)_mp); "
                                    "iron_match_parked_free(_mp, _Alignof(%s)); } }\n",
                                key, tc, iface ? "drop" : "free", tc, tc);
        return;
    }
    char *a = (char *)malloc(cap);
    char *k = (char *)malloc(cap);
    if (!a || !k) iron_oom_abort("emit_helpers.c:emit_parts_hold_stmt");
    if (emit_type_is_bvec(t)) {
        Iron_StrBuf body = iron_strbuf_create(64);
        snprintf(a, cap, "%s.data[_i%d]", at, depth);
        snprintf(k, cap, "%s.data[_i%d]", key, depth);
        emit_parts_hold_stmt(ctx, &body, t->array.elem, a, k, hold, NULL, depth + 1);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        for (int64_t _i%d = 0; _i%d < %s.len; _i%d++) {\n%s        }\n",
                                depth, depth, key, depth, iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    } else if (t->kind == IRON_TYPE_NULLABLE) {
        Iron_StrBuf body = iron_strbuf_create(64);
        snprintf(a, cap, "%s.value", at);
        snprintf(k, cap, "%s.value", key);
        emit_parts_hold_stmt(ctx, &body, t->nullable.inner, a, k, hold, NULL, depth + 1);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        if (%s.has_value) {\n%s        }\n", key,
                                iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    } else if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++) {
            snprintf(a, cap, "%s.v%d", at, i);
            snprintf(k, cap, "%s.v%d", key, i);
            emit_parts_hold_stmt(ctx, sb, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL, a, k,
                                 hold, NULL, depth + 1);
        }
    } else if (t->kind == IRON_TYPE_OBJECT && t->object.decl) {
        struct Iron_ObjectDecl *od = t->object.decl;
        bool table = od->name && t->object.elem &&
                     (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0);
        if (!table && !emit_field_is_box(t)) {
            for (int i = 0; i < od->field_count; i++) {
                Iron_Field *f = (Iron_Field *)od->fields[i];
                Iron_Type *ft = emit_field_type(f);
                if (!ft || !f->name) continue;
                const char *fc = emit_c_user_identifier(f->name, ctx->arena);
                /* The element of a list that may be kept in columns: each
                 * member is where its column has it. */
                if (columns)
                    snprintf(a, cap, "(*Iron_List_%s_field_%s(_rlist, _rindex))", columns, fc);
                else
                    snprintf(a, cap, "%s.%s", at, fc);
                snprintf(k, cap, "%s.%s", key, fc);
                emit_parts_hold_stmt(ctx, sb, ft, a, k, hold, NULL, depth + 1);
            }
        }
    }
    free(a);
    free(k);
}

/* ── Is the value released at a place the one a round read? (#2759) ──────
 * The round of a loop over a view holds the places of the interface values
 * and enums of its element by the address the view has them at
 * (emit_parts_hold_stmt, iron_match_hold_round_view). Nothing pins the
 * bytes under a view: they may move or be freed, and the address may come
 * to hold a value of another type. So such a hold parks a release only
 * when what is released names exactly what the round's copy names:
 * `<T>_round_same(place, key)` goes where the keep of the round goes
 * (emit_lent_stmt) and compares what tells the parts apart (the tag of an
 * enum or of an interface value, whether an optional has a value, the
 * length of a vector) and every part the value owns (the buffer of a
 * list, the table of a map or a set, a cell, a handle, the bytes of a
 * String kept on the heap). Numbers are not compared. A value that owns
 * nothing answers false as well (`owns`): nothing of it is released, so
 * there is nothing to park. The round has
 * retained or pinned each of those parts from its copy, so bytes that name
 * the same parts are released safely as the type of the hold. A part the
 * walk does not know answers false: nothing is parked, and the pins of the
 * round stop the program where something the variable may read is freed.
 * Everything is read as the type of the hold from bytes that may be
 * anything, so only the bytes themselves are read, never what they point
 * at. */
static void ensure_iface_same_glue(EmitCtx *ctx, const Iron_Type *it);

static void emit_same_fields(EmitCtx *ctx, Iron_StrBuf *sb, struct Iron_ObjectDecl *od,
                             const char *a, const char *b, int depth);

static void emit_same_stmt(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t,
                           const char *a, const char *b, int depth) {
    if (!t) return;
    size_t cap = strlen(a) + strlen(b) + 320;
    if (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC) {
        iron_strbuf_appendf(sb, "        if ((const void *)%s != (const void *)%s) return false;\n"
                                "        if (%s) *owns = true;\n", a, b, b);
    } else if (emit_type_is_rc_like(t)) {
        iron_strbuf_appendf(sb, "        if (%s.has_value != %s.has_value || (%s.has_value && "
                                "(const void *)%s.value != (const void *)%s.value)) return false;\n"
                                "        if (%s.has_value) *owns = true;\n",
                            a, b, a, a, b, b);
    } else if (t->kind == IRON_TYPE_STRING) {
        iron_strbuf_appendf(sb, "        if (!iron_string_same_owned(&%s, &%s)) return false;\n"
                                "        if (%s.heap.flags & 0x01) *owns = true;\n", a, b, b);
    } else if (emit_type_is_string_like(t)) {
        iron_strbuf_appendf(sb, "        if (%s.has_value != %s.has_value || (%s.has_value && "
                                "!iron_string_same_owned(&%s.value, &%s.value))) return false;\n"
                                "        if (%s.has_value && (%s.value.heap.flags & 0x01)) *owns = true;\n",
                            a, b, a, a, b, b, b);
    } else if (t->kind == IRON_TYPE_FUNC) {
        iron_strbuf_appendf(sb, "        if (%s.env != %s.env || %s.fn != %s.fn) return false;\n"
                                "        if (%s.env) *owns = true;\n", a, b, a, b, b);
    } else if (emit_field_is_owned_list(t)) {
        bool split = t->array.elem && t->array.elem->kind == IRON_TYPE_INTERFACE &&
                     t->array.elem->interface.decl;
        const char *f = split ? "_tracked" : "items";
        iron_strbuf_appendf(sb, "        if ((const void *)%s.%s != (const void *)%s.%s) return false;\n"
                                "        if (%s.%s) *owns = true;\n", a, f, b, f, b, f);
    } else if (emit_type_is_bvec(t)) {
        Iron_StrBuf body = iron_strbuf_create(64);
        char *ea = (char *)malloc(cap);
        char *eb = (char *)malloc(cap);
        if (!ea || !eb) iron_oom_abort("emit_helpers.c:emit_same_stmt");
        snprintf(ea, cap, "%s.data[_i%d]", a, depth);
        snprintf(eb, cap, "%s.data[_i%d]", b, depth);
        emit_same_stmt(ctx, &body, t->array.elem, ea, eb, depth + 1);
        free(ea);
        free(eb);
        /* The length is that of the round's copy, which is a vector. */
        iron_strbuf_appendf(sb, "        if (%s.len != %s.len) return false;\n", a, b);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        for (int64_t _i%d = 0; _i%d < %s.len; _i%d++) {\n%s        }\n",
                                depth, depth, b, depth, iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    } else if (t->kind == IRON_TYPE_ARRAY) {
        /* An array of fixed size in the bytes of the value: the keep of the
         * round does not walk it either. */
        iron_strbuf_appendf(sb, "        return false;\n");
    } else if (t->kind == IRON_TYPE_NULLABLE) {
        Iron_StrBuf body = iron_strbuf_create(64);
        char *va = (char *)malloc(cap);
        char *vb = (char *)malloc(cap);
        if (!va || !vb) iron_oom_abort("emit_helpers.c:emit_same_stmt");
        snprintf(va, cap, "%s.value", a);
        snprintf(vb, cap, "%s.value", b);
        emit_same_stmt(ctx, &body, t->nullable.inner, va, vb, depth + 1);
        free(va);
        free(vb);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        if (%s.has_value != %s.has_value) return false;\n"
                                    "        if (%s.has_value) {\n%s        }\n",
                                a, b, b, iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    } else if (t->kind == IRON_TYPE_TUPLE) {
        char *ea = (char *)malloc(cap);
        char *eb = (char *)malloc(cap);
        if (!ea || !eb) iron_oom_abort("emit_helpers.c:emit_same_stmt");
        for (int i = 0; i < t->tuple.elem_count; i++) {
            snprintf(ea, cap, "%s.v%d", a, i);
            snprintf(eb, cap, "%s.v%d", b, i);
            emit_same_stmt(ctx, sb, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL, ea, eb,
                           depth + 1);
        }
        free(ea);
        free(eb);
    } else if (t->kind == IRON_TYPE_ENUM) {
        Iron_EnumDecl *ed = t->enu.decl;
        if (!ed || !ed->has_payloads) return;
        const char *mangled = emit_type_to_c((Iron_Type *)t, ctx);
        Iron_StrBuf arms = iron_strbuf_create(128);
        char *pa = (char *)malloc(cap + 256);
        char *pb = (char *)malloc(cap + 256);
        if (!pa || !pb) iron_oom_abort("emit_helpers.c:emit_same_stmt");
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            const char *variant_c = emit_c_user_identifier(ev->name, ctx->arena);
            Iron_StrBuf arm = iron_strbuf_create(64);
            for (int k = 0; k < ev->payload_count; k++) {
                bool boxed = t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] &&
                             t->enu.payload_is_boxed[j][k];
                snprintf(pa, cap + 256, "%s.data.%s._%d", a, variant_c, k);
                snprintf(pb, cap + 256, "%s.data.%s._%d", b, variant_c, k);
                if (boxed) {
                    iron_strbuf_appendf(&arm, "        if ((const void *)%s != (const void *)%s) "
                                              "return false;\n        if (%s && !iron_is_unit_cell(%s)) *owns = true;\n", pa, pb, pb, pb);
                    continue;
                }
                Iron_Type *pt = (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                                ? t->enu.variant_payload_types[j][k] : NULL;
                if (!pt || pt->kind == IRON_TYPE_VOID) continue;
                emit_same_stmt(ctx, &arm, pt, pa, pb, depth + 1);
            }
            if (arm.len > 0)
                iron_strbuf_appendf(&arms, "        case %s_TAG_%s:\n%s            break;\n",
                                    mangled, variant_c, iron_strbuf_get(&arm));
            iron_strbuf_free(&arm);
        }
        free(pa);
        free(pb);
        iron_strbuf_appendf(sb, "        if (%s != %s) return false;\n", emit_enum_tag(ctx, t, a),
                            emit_enum_tag(ctx, t, b));
        if (arms.len > 0)
            iron_strbuf_appendf(sb, "        switch (%s) {\n%s        default: break;\n        }\n",
                                emit_enum_tag(ctx, t, b), iron_strbuf_get(&arms));
        iron_strbuf_free(&arms);
    } else if (t->kind == IRON_TYPE_INTERFACE) {
        if (!t->interface.decl || !iface_entry_of(ctx, t)) {
            iron_strbuf_appendf(sb, "        return false;\n");
            return;
        }
        ensure_iface_same_glue(ctx, t);
        iron_strbuf_appendf(sb, "        if (!%s_round_same(&%s, &%s, owns)) return false;\n",
                            emit_type_to_c((Iron_Type *)t, ctx), a, b);
    } else if (t->kind == IRON_TYPE_OBJECT && t->object.decl) {
        struct Iron_ObjectDecl *od = t->object.decl;
        if (od->name && (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0)) {
            if (t->object.elem) {
                /* The table and its first array: what the keep pins. */
                const char *f = strcmp(od->name, "Map") == 0 ? "keys" : "items";
                iron_strbuf_appendf(sb, "        if ((const void *)%s.st != (const void *)%s.st || "
                                        "(const void *)%s.%s != (const void *)%s.%s) return false;\n"
                                        "        if (%s.st || %s.%s) *owns = true;\n",
                                    a, b, a, f, b, f, b, b, f);
            }
            return;
        }
        if (emit_field_is_box(t)) {
            iron_strbuf_appendf(sb, "        if ((const void *)%s.inner.addr != (const void *)%s.inner.addr) "
                                    "return false;\n        if (%s.inner.addr) *owns = true;\n", a, b, b);
            return;
        }
        if (emit_resource_field_kind(t)) {
            iron_strbuf_appendf(sb, "        if ((const void *)%s != (const void *)%s) return false;\n"
                                    "        if (%s) *owns = true;\n", a, b, b);
            return;
        }
        /* A file is closed when its holder is dropped: not parked here. */
        if (od->name && strcmp(od->name, "FileHandle") == 0) {
            iron_strbuf_appendf(sb, "        return false;\n");
            return;
        }
        emit_same_fields(ctx, sb, od, a, b, depth + 1);
    }
}

static void emit_same_fields(EmitCtx *ctx, Iron_StrBuf *sb, struct Iron_ObjectDecl *od,
                             const char *a, const char *b, int depth) {
    if (!od) return;
    size_t cap = strlen(a) + strlen(b) + 320;
    char *fa = (char *)malloc(cap);
    char *fb = (char *)malloc(cap);
    if (!fa || !fb) iron_oom_abort("emit_helpers.c:emit_same_fields");
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        Iron_Type *ft = emit_field_type(f);
        if (!ft || !f->name) continue;
        const char *fc = emit_c_user_identifier(f->name, ctx->arena);
        snprintf(fa, cap, "%s.%s", a, fc);
        snprintf(fb, cap, "%s.%s", b, fc);
        emit_same_stmt(ctx, sb, ft, fa, fb, depth);
    }
    free(fa);
    free(fb);
}

static void ensure_iface_same_glue(EmitCtx *ctx, const Iron_Type *it) {
    Iron_IfaceEntry *e = iface_entry_of(ctx, it);
    if (!e) return;
    const char *ic = emit_mangle_name(e->iface_name, ctx->arena);
    char done[600];
    snprintf(done, sizeof(done), "%s#same", ic);
    for (int i = 0; i < (int)arrlen(ctx->emitted_lent); i++)
        if (strcmp(ctx->emitted_lent[i], done) == 0) return;
    char *name_copy = iron_arena_strdup(ctx->arena, done, strlen(done));
    if (!name_copy) iron_oom_abort("emit_helpers.c:ensure_iface_same_glue");
    arrput(ctx->emitted_lent, name_copy);
    /* A value in a cell may hold an interface value that holds this one. */
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static bool %s_round_same(const %s *a, const %s *b, bool *owns);\n", ic, ic, ic);
    Iron_StrBuf body = iron_strbuf_create(256);
    for (int j = 0; j < e->impl_count; j++) {
        Iron_IfaceImpl *im = &e->impls[j];
        if (!im->is_alive || !im->decl) continue;
        const char *impl_c = emit_c_user_identifier(im->type_name, ctx->arena);
        Iron_StrBuf arm = iron_strbuf_create(64);
        char la[300], lb[300];
        if (iface_variant_indirect(ctx, ic, im->type_name)) {
            /* A large implementor: its cell. */
            iron_strbuf_appendf(&arm, "        if ((const void *)a->data.%s != (const void *)b->data.%s) "
                                      "return false;\n        if (b->data.%s) *owns = true;\n",
                                impl_c, impl_c, impl_c);
        } else {
            snprintf(la, sizeof(la), "a->data.%s", impl_c);
            snprintf(lb, sizeof(lb), "b->data.%s", impl_c);
            emit_same_fields(ctx, &arm, im->decl, la, lb, 0);
        }
        iron_strbuf_appendf(&body, "    case %s_TAG_%s:\n%s        return true;\n", ic, impl_c,
                            iron_strbuf_get(&arm));
        iron_strbuf_free(&arm);
    }
    /* A tag that is no implementor's (a value lent by reference, a row of a
     * list, bytes of something else) is not the round's. */
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static bool %s_round_same(const %s *a, const %s *b, bool *owns) {\n"
        "    if (a->tag != b->tag) return false;\n"
        "    switch (b->tag) {\n%s    default:\n        return false;\n    }\n}\n\n",
        ic, ic, ic, iron_strbuf_get(&body));
    iron_strbuf_free(&body);
}

/* ── What a value owns that a round pins (#2774) ─────────────────────────
 * `<T>_round_pins(v, seen, arg)` asks `seen(part, arg)` of every part of
 * the value that the keep of a round pins and does not count (the buffer
 * of a list, the table of a map or a set, a cell), and answers true at the
 * first one that does. It reads what is behind the cell of a large
 * implementor, so it is asked only of a value known to be of the type. The runtime walks two values with it, the one that
 * is released and the round's copy, to ask whether they have such a part
 * in common (round_shares_pin). A part that is counted needs no question:
 * the round has a count of its own, and the release gives back another. */
static void ensure_iface_pins_glue(EmitCtx *ctx, const Iron_Type *it);

static void emit_pins_fields(EmitCtx *ctx, Iron_StrBuf *sb, struct Iron_ObjectDecl *od,
                             const char *a, int depth);

static void emit_pin_seen(Iron_StrBuf *sb, const char *a, const char *part) {
    iron_strbuf_appendf(sb, "        if (%s%s && seen((const void *)%s%s, arg)) return true;\n",
                        a, part, a, part);
}

static void emit_pins_stmt(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *a,
                           int depth) {
    if (!t) return;
    size_t cap = strlen(a) + 320;
    if (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC || emit_type_is_rc_like(t) ||
        t->kind == IRON_TYPE_STRING || emit_type_is_string_like(t) || t->kind == IRON_TYPE_FUNC)
        return;
    if (emit_field_is_owned_list(t)) {
        bool split = t->array.elem && t->array.elem->kind == IRON_TYPE_INTERFACE &&
                     t->array.elem->interface.decl;
        emit_pin_seen(sb, a, split ? "._tracked" : ".items");
    } else if (emit_type_is_bvec(t)) {
        Iron_StrBuf body = iron_strbuf_create(64);
        char *ea = (char *)malloc(cap);
        if (!ea) iron_oom_abort("emit_helpers.c:emit_pins_stmt");
        snprintf(ea, cap, "%s.data[_i%d]", a, depth);
        emit_pins_stmt(ctx, &body, t->array.elem, ea, depth + 1);
        free(ea);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        for (int64_t _i%d = 0; _i%d < %s.len; _i%d++) {\n%s        }\n",
                                depth, depth, a, depth, iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    } else if (t->kind == IRON_TYPE_NULLABLE) {
        Iron_StrBuf body = iron_strbuf_create(64);
        char *va = (char *)malloc(cap);
        if (!va) iron_oom_abort("emit_helpers.c:emit_pins_stmt");
        snprintf(va, cap, "%s.value", a);
        emit_pins_stmt(ctx, &body, t->nullable.inner, va, depth + 1);
        free(va);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        if (%s.has_value) {\n%s        }\n", a,
                                iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    } else if (t->kind == IRON_TYPE_TUPLE) {
        char *ea = (char *)malloc(cap);
        if (!ea) iron_oom_abort("emit_helpers.c:emit_pins_stmt");
        for (int i = 0; i < t->tuple.elem_count; i++) {
            snprintf(ea, cap, "%s.v%d", a, i);
            emit_pins_stmt(ctx, sb, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL, ea,
                           depth + 1);
        }
        free(ea);
    } else if (t->kind == IRON_TYPE_ENUM) {
        Iron_EnumDecl *ed = t->enu.decl;
        if (!ed || !ed->has_payloads) return;
        const char *mangled = emit_type_to_c((Iron_Type *)t, ctx);
        Iron_StrBuf arms = iron_strbuf_create(128);
        char *pa = (char *)malloc(cap + 256);
        if (!pa) iron_oom_abort("emit_helpers.c:emit_pins_stmt");
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            const char *variant_c = emit_c_user_identifier(ev->name, ctx->arena);
            Iron_StrBuf arm = iron_strbuf_create(64);
            for (int k = 0; k < ev->payload_count; k++) {
                snprintf(pa, cap + 256, "%s.data.%s._%d", a, variant_c, k);
                if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] &&
                    t->enu.payload_is_boxed[j][k]) {
                    iron_strbuf_appendf(&arm, "        if (%s && !iron_is_unit_cell(%s) && "
                                              "seen((const void *)%s, arg)) return true;\n", pa, pa, pa);
                    continue;
                }
                Iron_Type *pt = (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                                ? t->enu.variant_payload_types[j][k] : NULL;
                if (pt && pt->kind != IRON_TYPE_VOID) emit_pins_stmt(ctx, &arm, pt, pa, depth + 1);
            }
            if (arm.len > 0)
                iron_strbuf_appendf(&arms, "        case %s_TAG_%s:\n%s            break;\n",
                                    mangled, variant_c, iron_strbuf_get(&arm));
            iron_strbuf_free(&arm);
        }
        free(pa);
        if (arms.len > 0)
            iron_strbuf_appendf(sb, "        switch (%s) {\n%s        default: break;\n        }\n",
                                emit_enum_tag(ctx, t, a), iron_strbuf_get(&arms));
        iron_strbuf_free(&arms);
    } else if (t->kind == IRON_TYPE_INTERFACE) {
        if (!t->interface.decl || !iface_entry_of(ctx, t)) return;
        ensure_iface_pins_glue(ctx, t);
        iron_strbuf_appendf(sb, "        if (%s_round_pins(&%s, seen, arg)) return true;\n",
                            emit_type_to_c((Iron_Type *)t, ctx), a);
    } else if (t->kind == IRON_TYPE_OBJECT && t->object.decl) {
        struct Iron_ObjectDecl *od = t->object.decl;
        if (od->name && (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0)) {
            if (!t->object.elem) return;
            emit_pin_seen(sb, a, ".st");
            emit_pin_seen(sb, a, strcmp(od->name, "Map") == 0 ? ".keys" : ".items");
            return;
        }
        if (emit_field_is_box(t)) {
            emit_pin_seen(sb, a, ".inner.addr");
            return;
        }
        if (emit_resource_field_kind(t) || (od->name && strcmp(od->name, "FileHandle") == 0))
            return;
        emit_pins_fields(ctx, sb, od, a, depth + 1);
    }
}

static void emit_pins_fields(EmitCtx *ctx, Iron_StrBuf *sb, struct Iron_ObjectDecl *od,
                             const char *a, int depth) {
    if (!od) return;
    size_t cap = strlen(a) + 320;
    char *fa = (char *)malloc(cap);
    if (!fa) iron_oom_abort("emit_helpers.c:emit_pins_fields");
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        Iron_Type *ft = emit_field_type(f);
        if (!ft || !f->name) continue;
        snprintf(fa, cap, "%s.%s", a, emit_c_user_identifier(f->name, ctx->arena));
        emit_pins_stmt(ctx, sb, ft, fa, depth);
    }
    free(fa);
}

static void ensure_iface_pins_glue(EmitCtx *ctx, const Iron_Type *it) {
    Iron_IfaceEntry *e = iface_entry_of(ctx, it);
    if (!e) return;
    const char *ic = emit_mangle_name(e->iface_name, ctx->arena);
    char done[600];
    snprintf(done, sizeof(done), "%s#pins", ic);
    for (int i = 0; i < (int)arrlen(ctx->emitted_lent); i++)
        if (strcmp(ctx->emitted_lent[i], done) == 0) return;
    char *name_copy = iron_arena_strdup(ctx->arena, done, strlen(done));
    if (!name_copy) iron_oom_abort("emit_helpers.c:ensure_iface_pins_glue");
    arrput(ctx->emitted_lent, name_copy);
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static bool %s_round_pins(const %s *a, IronPartSeen seen, const void *arg);\n", ic, ic);
    Iron_StrBuf body = iron_strbuf_create(256);
    for (int j = 0; j < e->impl_count; j++) {
        Iron_IfaceImpl *im = &e->impls[j];
        if (!im->is_alive || !im->decl) continue;
        const char *impl_c = emit_c_user_identifier(im->type_name, ctx->arena);
        Iron_StrBuf arm = iron_strbuf_create(64);
        char la[300];
        /* A large implementor is read by the round out of a copy of its
         * cell (`<Iface>_lent_take`), so the cell is not pinned: what lies
         * in it is. */
        bool cell = iface_variant_indirect(ctx, ic, im->type_name);
        snprintf(la, sizeof(la), cell ? "(*a->data.%s)" : "a->data.%s", impl_c);
        emit_pins_fields(ctx, &arm, im->decl, la, 0);
        if (arm.len > 0 && cell)
            iron_strbuf_appendf(&body, "    case %s_TAG_%s:\n        if (a->data.%s) {\n%s        }\n        break;\n",
                                ic, impl_c, impl_c, iron_strbuf_get(&arm));
        else if (arm.len > 0)
            iron_strbuf_appendf(&body, "    case %s_TAG_%s:\n%s        break;\n", ic, impl_c,
                                iron_strbuf_get(&arm));
        iron_strbuf_free(&arm);
    }
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static bool %s_round_pins(const %s *a, IronPartSeen seen, const void *arg) {\n"
        "    (void)seen; (void)arg;\n"
        "    switch (a->tag) {\n%s    default: break;\n    }\n    return false;\n}\n\n",
        ic, ic, iron_strbuf_get(&body));
    iron_strbuf_free(&body);
}

/* ── An object declared `nocopy` known by its value (#3104) ───────────────
 * An element of an array a `for` loop goes over may leave the array by
 * value and be stored again anywhere (iron_heap_track.c, s_gone). The
 * runtime keeps the bytes each object declared `nocopy` in it had, and asks
 * `<T>_lent_same(kept, place, fixed)` whether the object at `place` is that
 * one: 0 when a part tells the two apart, IRON_LENT_SAME_OWNS when they own
 * the same memory, 1 when nothing tells them apart. A part that may change
 * without the object being asked about is not compared: an object declared
 * `nocopy` in it (which is asked about, and known, on its own), a map, a
 * set, a `Box`, a lock, a channel, a file and what lies in an interface
 * value. The padding of a value is not kept by a move, so the parts are
 * compared one by one. With `fixed` only the `val` fields of a plain type
 * are: the object was changed since. `place` is only ever read as bytes of
 * the size of the object, and nothing behind it is. */
static void emit_lent_same_stmt(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t,
                                const char *a, const char *b, bool lent, int depth);

/* What the tag of two enums, or of two interface values, says is in them,
 * when the tags are equal: the payloads and the implementor of `t` in the
 * bytes one by one, and one behind a pointer by its address (#4254). */
static void emit_lent_same_active(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *a,
                                  const char *b, int depth) {
    size_t cap = strlen(a) + strlen(b) + 700;
    char *pa = (char *)malloc(cap), *pb = (char *)malloc(cap);
    if (!pa || !pb) iron_oom_abort("emit_helpers.c:emit_lent_same_active");
    static const char *const by_address = "        if ((const void *)%s != (const void *)%s) return 0;\n";
    Iron_StrBuf arms = iron_strbuf_create(128);
    Iron_IfaceEntry *e = t->kind == IRON_TYPE_INTERFACE ? iface_entry_of(ctx, t) : NULL;
    Iron_EnumDecl *ed = t->kind == IRON_TYPE_ENUM ? t->enu.decl : NULL;
    for (int j = 0; j < (e ? e->impl_count : ed ? ed->variant_count : 0); j++) {
        Iron_StrBuf arm = iron_strbuf_create(64);
        const char *of, *name;
        if (e) {
            Iron_IfaceImpl *im = &e->impls[j];
            of = emit_mangle_name(e->iface_name, ctx->arena);
            name = emit_c_user_identifier(im->type_name, ctx->arena);
            if (im->is_alive && im->decl) {
                snprintf(pa, cap, "%s.data.%s", a, name);
                snprintf(pb, cap, "%s.data.%s", b, name);
                if (iface_variant_indirect(ctx, of, im->type_name))
                    iron_strbuf_appendf(&arm, by_address, pa, pb);
                else
                    emit_lent_same_stmt(ctx, &arm, iron_type_make_object(ctx->arena, im->decl), pa, pb, true,
                                        depth + 1);
            }
        } else {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            of = emit_type_to_c((Iron_Type *)t, ctx);
            name = emit_c_user_identifier(ev->name, ctx->arena);
            for (int k = 0; k < ev->payload_count; k++) {
                Iron_Type *pt = (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                                ? t->enu.variant_payload_types[j][k] : NULL;
                if (!pt || pt->kind == IRON_TYPE_VOID) continue;
                snprintf(pa, cap, "%s.data.%s._%d", a, name, k);
                snprintf(pb, cap, "%s.data.%s._%d", b, name, k);
                if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] && t->enu.payload_is_boxed[j][k])
                    iron_strbuf_appendf(&arm, by_address, pa, pb);
                else
                    emit_lent_same_stmt(ctx, &arm, pt, pa, pb, true, depth + 1);
            }
        }
        if (arm.len > 0)
            iron_strbuf_appendf(&arms, "        case %s_TAG_%s:\n%s            break;\n", of, name,
                                iron_strbuf_get(&arm));
        iron_strbuf_free(&arm);
    }
    if (arms.len > 0)
        iron_strbuf_appendf(sb, "        switch (%s) {\n%s        default: break;\n        }\n",
                            emit_enum_tag(ctx, t, a), iron_strbuf_get(&arms));
    iron_strbuf_free(&arms);
    free(pa);
    free(pb);
}

static void emit_lent_same_stmt(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t,
                                const char *a, const char *b, bool lent, int depth) {
    if (!t || depth > 24) return;
    size_t cap = strlen(a) + strlen(b) + 352;
    char *pa = (char *)malloc(cap), *pb = (char *)malloc(cap);
    if (!pa || !pb) iron_oom_abort("emit_helpers.c:emit_lent_same_stmt");
    if (t->kind == IRON_TYPE_STRING) {
        iron_strbuf_appendf(sb, "        if (!(_r = iron_lent_same_string(&%s, &%s))) return 0;\n"
                                "        if (_r > _same) _same = _r;\n", a, b);
    } else if (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC) {
        iron_strbuf_appendf(sb, "        if ((const void *)%s != (const void *)%s) return 0;\n", a, b);
    } else if (emit_field_is_owned_list(t)) {
        bool split = t->array.elem && t->array.elem->kind == IRON_TYPE_INTERFACE &&
                     t->array.elem->interface.decl;
        const char *f = split ? "_tracked" : "items";
        iron_strbuf_appendf(sb, "        if ((const void *)%s.%s != (const void *)%s.%s) return 0;\n"
                                "        if (%s.%s) _same = IRON_LENT_SAME_OWNS;\n", a, f, b, f, a, f);
    } else if (emit_type_is_bvec(t)) {
        Iron_StrBuf body = iron_strbuf_create(64);
        snprintf(pa, cap, "%s.data[_s%d]", a, depth);
        snprintf(pb, cap, "%s.data[_s%d]", b, depth);
        emit_lent_same_stmt(ctx, &body, t->array.elem, pa, pb, lent, depth + 1);
        iron_strbuf_appendf(sb, "        if (%s.len != %s.len) return 0;\n", a, b);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        for (int64_t _s%d = 0; _s%d < %s.len; _s%d++) {\n%s        }\n",
                                depth, depth, a, depth, iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    } else if (t->kind == IRON_TYPE_NULLABLE) {
        Iron_StrBuf body = iron_strbuf_create(64);
        snprintf(pa, cap, "%s.value", a);
        snprintf(pb, cap, "%s.value", b);
        emit_lent_same_stmt(ctx, &body, t->nullable.inner, pa, pb, lent, depth + 1);
        iron_strbuf_appendf(sb, "        if (iron_mem_cmp(&%s.has_value, &%s.has_value, sizeof(%s.has_value)) != 0) return 0;\n", a, b, a);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        if (%s.has_value) {\n%s        }\n", a, iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    } else if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++) {
            snprintf(pa, cap, "%s.v%d", a, i);
            snprintf(pb, cap, "%s.v%d", b, i);
            emit_lent_same_stmt(ctx, sb, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL, pa, pb,
                                lent, depth + 1);
        }
    } else if (t->kind == IRON_TYPE_INTERFACE ||
               (t->kind == IRON_TYPE_ENUM && t->enu.decl && t->enu.decl->has_payloads)) {
        iron_strbuf_appendf(sb, "        if (%s != %s) return 0;\n", emit_enum_tag(ctx, t, a),
                            emit_enum_tag(ctx, t, b));
        if (lent) emit_lent_same_active(ctx, sb, t, a, b, depth);
    } else if (t->kind == IRON_TYPE_ENUM || t->kind == IRON_TYPE_BOOL || iron_type_is_numeric(t)) {
        iron_strbuf_appendf(sb, "        if (iron_mem_cmp(&%s, &%s, sizeof(%s)) != 0) return 0;\n", a, b, a);
    } else if (t->kind == IRON_TYPE_OBJECT && t->object.decl && !t->object.elem && !t->object.elem2 &&
               (!t->object.decl->is_nocopy ||
                (lent && emit_type_declared_nocopy(t) && strcmp(t->object.decl->name, "StringBuilder") != 0))) {
        struct Iron_ObjectDecl *od = t->object.decl;
        for (int i = 0; i < od->field_count; i++) {
            Iron_Field *f = (Iron_Field *)od->fields[i];
            Iron_Type *ft = f ? emit_field_type(f) : NULL;
            if (!ft || !f->name) continue;
            const char *fc = emit_c_user_identifier(f->name, ctx->arena);
            snprintf(pa, cap, "%s.%s", a, fc);
            snprintf(pb, cap, "%s.%s", b, fc);
            emit_lent_same_stmt(ctx, sb, ft, pa, pb, lent, depth + 1);
        }
    }
    free(pa);
    free(pb);
}

/* `<T>_lent_same` for the object type `t`, declared `nocopy`, written on
 * first use. With `lent` `<T>_lent_like`, for an object in a value a running
 * call reads a copy of (#4254): the program stops at the first change of any
 * object in it, so those declared `nocopy` are compared as well, and
 * what lies in an enum and in an interface value. `t` may then
 * be a type that only holds one. */
static const char *emit_lent_same_fn(EmitCtx *ctx, const Iron_Type *t, bool lent) {
    const char *tc = emit_type_to_c((Iron_Type *)t, ctx);
    size_t n = strlen(tc) + 32;
    char *fn = (char *)iron_arena_alloc(ctx->arena, n, 1);
    if (!fn) iron_oom_abort("emit_helpers.c:emit_lent_same_fn");
    snprintf(fn, n, lent ? "%s_lent_like" : "%s_lent_same", tc);
    for (int i = 0; i < (int)arrlen(ctx->emitted_lent); i++)
        if (strcmp(ctx->emitted_lent[i], fn) == 0) return fn;
    arrput(ctx->emitted_lent, fn);
    struct Iron_ObjectDecl *od = t->object.decl;
    Iron_StrBuf all = iron_strbuf_create(256), fixed = iron_strbuf_create(128);
    if (od->name && strcmp(od->name, "StringBuilder") == 0) {
        /* (the address of its buffer) */
        iron_strbuf_appendf(&all, "        if (iron_mem_cmp(a, b, sizeof(*a)) != 0) return 0;\n"
                                  "        _same = IRON_LENT_SAME_OWNS;\n");
    } else {
        for (int i = 0; i < od->field_count; i++) {
            Iron_Field *f = (Iron_Field *)od->fields[i];
            Iron_Type *ft = f ? emit_field_type(f) : NULL;
            if (!ft || !f->name) continue;
            const char *fc = emit_c_user_identifier(f->name, ctx->arena);
            size_t cap = strlen(fc) + 8;
            char *fa = (char *)malloc(cap), *fb = (char *)malloc(cap);
            if (!fa || !fb) iron_oom_abort("emit_helpers.c:emit_lent_same_fn");
            snprintf(fa, cap, "a->%s", fc);
            snprintf(fb, cap, "b->%s", fc);
            emit_lent_same_stmt(ctx, &all, ft, fa, fb, lent, 0);
            if (!f->is_var && (ft->kind == IRON_TYPE_STRING || ft->kind == IRON_TYPE_BOOL ||
                               iron_type_is_numeric(ft) ||
                               (ft->kind == IRON_TYPE_ENUM && ft->enu.decl && !ft->enu.decl->has_payloads)))
                emit_lent_same_stmt(ctx, &fixed, ft, fa, fb, lent, 0);
            free(fa);
            free(fb);
        }
    }
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static int %s(const void *pa, const void *pb, bool fixed) {\n"
        "    const %s *a = (const %s *)pa; const %s *b = (const %s *)pb;\n"
        "    int _r = 0, _same = 1;\n"
        "    (void)a; (void)b; (void)_r;\n"
        "    if (fixed) {\n%s    } else {\n%s    }\n    return _same;\n}\n\n",
        fn, tc, tc, tc, tc, iron_strbuf_get(&fixed), iron_strbuf_get(&all));
    iron_strbuf_free(&all);
    iron_strbuf_free(&fixed);
    return fn;
}

/* The statements that name each object declared `nocopy` in the bytes of
 * `lv`, a value of type `t`: the walk of emit_copy_guard_stmt, which goes on
 * into such an object, since one that lies in it is changed on its own. With
 * `lent` (#4254) each object whose methods ask before they change it is named
 * (emit_type_lent_single), also the implementor an interface value keeps
 * inline. */
static void emit_lent_objects_stmt(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv,
                                   bool lent, int depth) {
    if (!t || depth > 24) return;
    size_t cap = strlen(lv) + 352;
    char *plv = (char *)malloc(cap);
    if (!plv) iron_oom_abort("emit_helpers.c:emit_lent_objects_stmt");
    Iron_StrBuf body = iron_strbuf_create(64);
    if (emit_type_is_bvec(t)) {
        snprintf(plv, cap, "%s.data[_g%d]", lv, depth);
        emit_lent_objects_stmt(ctx, &body, t->array.elem, plv, lent, depth + 1);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        for (int64_t _g%d = 0; _g%d < %s.len; _g%d++) {\n%s        }\n",
                                depth, depth, lv, depth, iron_strbuf_get(&body));
    } else if (t->kind == IRON_TYPE_NULLABLE) {
        snprintf(plv, cap, "%s.value", lv);
        emit_lent_objects_stmt(ctx, &body, t->nullable.inner, plv, lent, depth + 1);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        if (%s.has_value) {\n%s        }\n", lv, iron_strbuf_get(&body));
    } else if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++) {
            snprintf(plv, cap, "%s.v%d", lv, i);
            emit_lent_objects_stmt(ctx, sb, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL, plv, lent, depth + 1);
        }
    } else if (t->kind == IRON_TYPE_ENUM && t->enu.decl && t->enu.decl->has_payloads) {
        Iron_EnumDecl *ed = t->enu.decl;
        const char *mangled = emit_type_to_c((Iron_Type *)t, ctx);
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            const char *variant_c = emit_c_user_identifier(ev->name, ctx->arena);
            Iron_StrBuf arm = iron_strbuf_create(64);
            for (int k = 0; k < ev->payload_count; k++) {
                if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] && t->enu.payload_is_boxed[j][k])
                    continue;
                Iron_Type *pt = (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                                ? t->enu.variant_payload_types[j][k] : NULL;
                if (!pt || pt->kind == IRON_TYPE_VOID) continue;
                snprintf(plv, cap, "%s.data.%s._%d", lv, variant_c, k);
                emit_lent_objects_stmt(ctx, &arm, pt, plv, lent, depth + 1);
            }
            if (arm.len > 0)
                iron_strbuf_appendf(&body, "        case %s_TAG_%s:\n%s            break;\n",
                                    mangled, variant_c, iron_strbuf_get(&arm));
            iron_strbuf_free(&arm);
        }
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        switch (%s) {\n%s        default: break;\n        }\n",
                                emit_enum_tag(ctx, t, lv), iron_strbuf_get(&body));
    } else if (lent && t->kind == IRON_TYPE_INTERFACE && iface_entry_of(ctx, t)) {
        Iron_IfaceEntry *e = iface_entry_of(ctx, t);
        const char *ic = emit_mangle_name(e->iface_name, ctx->arena);
        for (int j = 0; j < e->impl_count; j++) {
            Iron_IfaceImpl *im = &e->impls[j];
            /* (an implementor in a cell stays where it is) */
            if (!im->is_alive || !im->decl || iface_variant_indirect(ctx, ic, im->type_name)) continue;
            const char *impl_c = emit_c_user_identifier(im->type_name, ctx->arena);
            Iron_StrBuf arm = iron_strbuf_create(64);
            snprintf(plv, cap, "%s.data.%s", lv, impl_c);
            emit_lent_objects_stmt(ctx, &arm, iron_type_make_object(ctx->arena, im->decl), plv, lent, depth + 1);
            if (arm.len > 0)
                iron_strbuf_appendf(&body, "        case %s_TAG_%s:\n%s            break;\n", ic, impl_c,
                                    iron_strbuf_get(&arm));
            iron_strbuf_free(&arm);
        }
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        switch (%s.tag) {\n%s        default: break;\n        }\n", lv,
                                iron_strbuf_get(&body));
    } else if (t->kind == IRON_TYPE_OBJECT && t->object.decl) {
        /* (The guard of a lock is declared `nocopy` too: its C struct is
         * not made of its fields, and what it stands for is the lock.) */
        bool single = emit_type_declared_nocopy(t) && !t->object.elem && !t->object.elem2;
        bool named = single || (lent && !t->object.decl->is_nocopy && !t->object.elem && !t->object.elem2 &&
                                emit_type_lent_single(ctx, t));
        struct Iron_ObjectDecl *od = t->object.decl;
        if (named)
            iron_strbuf_appendf(sb, "        _part(_to, (size_t)((const char *)&%s - (const char *)_e), sizeof(%s), "
                                    "_Alignof(%s), %s, \"%s\");\n",
                                lv, lv, emit_type_to_c((Iron_Type *)t, ctx), emit_lent_same_fn(ctx, t, lent),
                                emit_type_to_c((Iron_Type *)t, ctx));
        /* (a `Box`, a lock, a map: what is in it lies elsewhere) */
        for (int i = 0; (single || !od->is_nocopy) && !t->object.elem && !t->object.elem2 && i < od->field_count; i++) {
            Iron_Field *f = (Iron_Field *)od->fields[i];
            Iron_Type *ft = f ? emit_field_type(f) : NULL;
            if (!ft || !f->name || (od->name && strcmp(od->name, "StringBuilder") == 0)) continue;
            snprintf(plv, cap, "%s.%s", lv, emit_c_user_identifier(f->name, ctx->arena));
            emit_lent_objects_stmt(ctx, sb, ft, plv, lent, depth + 1);
        }
    }
    iron_strbuf_free(&body);
    free(plv);
}

static const char *lent_objects_fn(EmitCtx *ctx, const Iron_Type *t, bool lent) {
    const char *tc = emit_type_to_c((Iron_Type *)t, ctx);
    size_t n = strlen(tc) + 32;
    char *fn = (char *)iron_arena_alloc(ctx->arena, n, 1);
    if (!fn) iron_oom_abort("emit_helpers.c:emit_lent_objects_fn");
    snprintf(fn, n, lent ? "%s_lent_parts" : "%s_lent_objects", tc);
    for (int i = 0; i < (int)arrlen(ctx->emitted_lent); i++)
        if (strcmp(ctx->emitted_lent[i], fn) == 0) return fn;
    arrput(ctx->emitted_lent, fn);
    Iron_StrBuf body = iron_strbuf_create(256);
    emit_lent_objects_stmt(ctx, &body, t, "(*_e)", lent, 0);
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static void %s(const void *_p, IronLentPart _part, void *_to) {\n"
        "    const %s *_e = (const %s *)_p;\n    (void)_e; (void)_part; (void)_to;\n%s}\n\n",
        fn, tc, tc, iron_strbuf_get(&body));
    iron_strbuf_free(&body);
    return fn;
}

const char *emit_lent_objects_fn(EmitCtx *ctx, const Iron_Type *t) {
    return lent_objects_fn(ctx, t, false);
}

const char *emit_lent_parts_fn(EmitCtx *ctx, const Iron_Type *t) {
    return emit_type_lent_single(ctx, t) ? lent_objects_fn(ctx, t, true) : "NULL";
}

const char *emit_lent_impl_parts_fn(EmitCtx *ctx, const Iron_IfaceImpl *im) {
    return emit_impl_lent_single(ctx, im) ? lent_objects_fn(ctx, iron_type_make_object(ctx->arena, im->decl), true)
                                          : "NULL";
}

/* The types of the library that own values of another type: what they hold
 * ends with them. */
static bool lent_ends_owner(const Iron_Type *t) {
    static const char *const owners[] = { "Map", "Set", "Box", "Mutex", "RWLock", "Channel" };
    const char *n = t->object.decl ? t->object.decl->name : NULL;
    for (size_t i = 0; n && t->object.elem && i < sizeof(owners) / sizeof(owners[0]); i++)
        if (strcmp(n, owners[i]) == 0) return true;
    return false;
}

/* ── What ends with a value that is replaced (#3234) ─────────────────────
 * The walk above stays in the bytes of a value, which is where an element
 * of an array lies. A value that is replaced ends with everything it owns,
 * and an object declared `nocopy` that left its array may have been stored
 * in any of it: in an interface value, behind a list, a map, a `Box`, a
 * lock or a channel, in the cell of a payload, behind the last handle.
 * `<T>_lent_ends(value, to)` names all of them (iron_lent_gone_replaced).
 * Only what lies in the bytes is walked by a call; a block goes to
 * iron_lent_ends_behind, so neither a type that holds itself nor a long
 * chain of values needs the stack.
 * Not entered: a pointer, a view and a weak handle, which own nothing. The
 * block of a function value has a walk of its own, `<lambda>_env_ends`
 * (iron_lent_ends_closure). */
static bool lent_ends_rec(EmitCtx *ctx, const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, lent_ends_rec(ctx, t, &start));
    if (!t || !iron_type_enter(seen, t)) return false;
    switch ((int)t->kind) {
    case IRON_TYPE_FUNC:
        return ctx->module->closures_end_nocopy;
    case IRON_TYPE_RC:
        return lent_ends_rec(ctx, t->rc.inner, seen);
    case IRON_TYPE_NULLABLE:
        return lent_ends_rec(ctx, t->nullable.inner, seen);
    case IRON_TYPE_ARRAY:
        return lent_ends_rec(ctx, t->array.elem, seen);
    case IRON_TYPE_TUPLE:
        for (int i = 0; t->tuple.elem_types && i < t->tuple.elem_count; i++)
            if (lent_ends_rec(ctx, t->tuple.elem_types[i], seen)) return true;
        return false;
    case IRON_TYPE_ENUM: {
        const Iron_EnumDecl *ed = t->enu.decl;
        if (!ed || !ed->has_payloads || !t->enu.variant_payload_types) return false;
        for (int j = 0; j < ed->variant_count; j++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[j];
            for (int k = 0; t->enu.variant_payload_types[j] && k < ev->payload_count; k++)
                if (lent_ends_rec(ctx, t->enu.variant_payload_types[j][k], seen)) return true;
        }
        return false;
    }
    case IRON_TYPE_INTERFACE: {
        Iron_IfaceEntry *e = iface_entry_of(ctx, t);
        for (int j = 0; e && j < e->impl_count; j++) {
            if (!e->impls[j].is_alive || !e->impls[j].decl) continue;
            Iron_Type probe;
            memset(&probe, 0, sizeof(probe));
            probe.kind = IRON_TYPE_OBJECT;
            probe.object.decl = e->impls[j].decl;
            if (lent_ends_rec(ctx, &probe, seen)) return true;
        }
        return false;
    }
    case IRON_TYPE_OBJECT: {
        const Iron_ObjectDecl *od = t->object.decl;
        if (!od) return false;
        if (t->object.elem || t->object.elem2)
            return lent_ends_owner(t) && (lent_ends_rec(ctx, t->object.elem, seen) ||
                                          lent_ends_rec(ctx, t->object.elem2, seen));
        if (emit_type_declared_nocopy(t)) return true;
        for (int i = 0; !od->is_nocopy && i < od->field_count; i++)
            if (lent_ends_rec(ctx, od->fields[i] ? emit_field_type((Iron_Field *)od->fields[i]) : NULL, seen))
                return true;
        return false;
    }
    default:
        return false;
    }
}

bool emit_impl_lent_ends(EmitCtx *ctx, const Iron_IfaceImpl *im) {
    if (!im || !im->is_alive || !im->decl) return false;
    Iron_Type probe;
    memset(&probe, 0, sizeof(probe));
    probe.kind = IRON_TYPE_OBJECT;
    probe.object.decl = im->decl;
    return lent_ends_rec(ctx, &probe, NULL);
}

/* A call of the walk of type `t` for the value at the address `at`, or,
 * with `count`, the same for a block of that many values. */
static void emit_lent_ends_at(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *at,
                              const char *count) {
    const char *fn = emit_lent_ends_fn(ctx, t);
    if (!fn) return;
    if (count)
        iron_strbuf_appendf(sb, "        iron_lent_ends_behind(_to, (const void *)%s, %s, sizeof(%s), %s);\n",
                            at, count, emit_type_to_c((Iron_Type *)t, ctx), fn);
    else
        iron_strbuf_appendf(sb, "        %s((const void *)%s, _to);\n", fn, at);
}

/* The statements for the value `lv` of type `t`, which has no walk of its
 * own by name yet. */
void emit_lent_ends_stmt(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv, int depth) {
    if (!t || !lent_ends_rec(ctx, t, NULL)) return;
    const char *tc = emit_type_to_c((Iron_Type *)t, ctx);
    size_t cap = strlen(lv) + strlen(tc) + 400;
    char *at = (char *)malloc(cap), *n = (char *)malloc(cap);
    if (!at || !n) iron_oom_abort("emit_helpers.c:emit_lent_ends_stmt");
    Iron_StrBuf body = iron_strbuf_create(64);
    if (t->kind == IRON_TYPE_FUNC) {
        iron_strbuf_appendf(sb, "        iron_lent_ends_closure(_to, &%s);\n", lv);
    } else if (t->kind == IRON_TYPE_RC) {
        snprintf(at, cap, "%s", lv);
        emit_lent_ends_at(ctx, &body, t->rc.inner, at, "1");
        iron_strbuf_appendf(sb, "        if (%s && iron_lent_ends_last(_to, (const void *)%s, "
                                "IRON_ATOMIC_U64_LOAD_ACQUIRE(iron_rc_header_of((void *)%s)->refcount))) {\n%s        }\n",
                            lv, lv, lv, iron_strbuf_get(&body));
    } else if (emit_field_is_owned_list(t)) {
        if (t->array.elem->kind == IRON_TYPE_INTERFACE && t->array.elem->interface.decl) {
            emit_split_ensure_lent_ends(ctx, t);
            iron_strbuf_appendf(sb, "        %s_lent_ends(&%s, _to);\n", tc, lv);
        } else if (emit_list_has_columns(ctx, t)) {
            const char *row = emit_type_to_c(t->array.elem, ctx);
            snprintf(at, cap, "&_row%d", depth);
            emit_lent_ends_at(ctx, &body, t->array.elem, at, NULL);
            iron_strbuf_appendf(sb, "        for (int64_t _r%d = 0; _r%d < %s.count; _r%d++) {\n"
                                    "        %s _row%d = %s_read(%s, _r%d);\n%s        }\n",
                                depth, depth, lv, depth, row, depth, tc, lv, depth, iron_strbuf_get(&body));
        } else {
            snprintf(at, cap, "%s.items", lv);
            snprintf(n, cap, "%s.count", lv);
            emit_lent_ends_at(ctx, sb, t->array.elem, at, n);
        }
    } else if (t->kind == IRON_TYPE_ARRAY) {
        snprintf(at, cap, emit_type_is_bvec(t) ? "%s.data[_r%d]" : "%s[_r%d]", lv, depth);
        if (emit_type_is_bvec(t)) snprintf(n, cap, "%s.len", lv);
        else snprintf(n, cap, "%lld", (long long)t->array.size);
        emit_lent_ends_stmt(ctx, &body, t->array.elem, at, depth + 1);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        for (int64_t _r%d = 0; _r%d < %s; _r%d++) {\n%s        }\n",
                                depth, depth, n, depth, iron_strbuf_get(&body));
    } else if (t->kind == IRON_TYPE_NULLABLE) {
        snprintf(at, cap, "%s.value", lv);
        emit_lent_ends_stmt(ctx, &body, t->nullable.inner, at, depth + 1);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        if (%s.has_value) {\n%s        }\n", lv, iron_strbuf_get(&body));
    } else if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++) {
            snprintf(at, cap, "%s.v%d", lv, i);
            emit_lent_ends_stmt(ctx, sb, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL, at, depth + 1);
        }
    } else if (t->kind == IRON_TYPE_OBJECT && lent_ends_owner(t)) {
        const char *kind = t->object.decl->name;
        if (strcmp(kind, "Map") == 0 || strcmp(kind, "Set") == 0) {
            bool map = strcmp(kind, "Map") == 0;
            snprintf(at, cap, "%s.%s[_r%d]", lv, map ? "keys" : "items", depth);
            emit_lent_ends_stmt(ctx, &body, t->object.elem, at, depth + 1);
            snprintf(at, cap, "%s.vals[_r%d]", lv, depth);
            if (map) emit_lent_ends_stmt(ctx, &body, t->object.elem2, at, depth + 1);
            iron_strbuf_appendf(sb, "        for (int64_t _r%d = 0; _r%d < %s.cap; _r%d++) {\n"
                                    "        if (%s.st[_r%d] != IRON_HSLOT_FULL) continue;\n%s        }\n",
                                depth, depth, lv, depth, lv, depth, iron_strbuf_get(&body));
        } else if (strcmp(kind, "Box") == 0) {
            snprintf(at, cap, "%s.inner.addr", lv);
            emit_lent_ends_at(ctx, sb, t->object.elem, at, "1");
        } else if (strcmp(kind, "Channel") == 0) {
            iron_strbuf_appendf(sb, "        if (%s && iron_lent_ends_last(_to, (const void *)%s, Iron_channel_shares(%s))) "
                                    "Iron_channel_lent_ends(%s, _to, %s);\n",
                                lv, lv, lv, lv, emit_lent_ends_fn(ctx, t->object.elem));
        } else {
            snprintf(at, cap, strcmp(kind, "Mutex") == 0 ? "%s->value" : "&%s->value", lv);
            emit_lent_ends_at(ctx, &body, t->object.elem, at, "1");
            iron_strbuf_appendf(sb, "        if (%s && iron_lent_ends_last(_to, (const void *)%s, "
                                    "IRON_ATOMIC_U64_LOAD_ACQUIRE(%s->refs))) {\n%s        }\n",
                                lv, lv, lv, iron_strbuf_get(&body));
        }
    } else {
        /* an object, an enum, an interface value: by its name */
        snprintf(at, cap, "&%s", lv);
        emit_lent_ends_at(ctx, sb, t, at, NULL);
    }
    iron_strbuf_free(&body);
    free(at);
    free(n);
}

/* The body of the walk of an object, an enum with payloads or an interface
 * for the value `(*_v)`. */
static void emit_lent_ends_named(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *tc) {
    char lv[1024];
    if (t->kind == IRON_TYPE_OBJECT) {
        Iron_ObjectDecl *od = t->object.decl;
        if (emit_type_declared_nocopy(t))
            iron_strbuf_appendf(sb, "        iron_lent_ends_object(_to, _v, sizeof(*_v), %s, \"%s\");\n",
                                emit_lent_same_fn(ctx, t, false), tc);
        if (od->name && strcmp(od->name, "StringBuilder") == 0) return;
        for (int i = 0; i < od->field_count; i++) {
            Iron_Field *f = (Iron_Field *)od->fields[i];
            if (!f || !f->name) continue;
            snprintf(lv, sizeof(lv), "_v->%s", emit_c_user_identifier(f->name, ctx->arena));
            emit_lent_ends_stmt(ctx, sb, emit_field_type(f), lv, 1);
        }
    } else if (t->kind == IRON_TYPE_ENUM) {
        Iron_EnumDecl *ed = t->enu.decl;
        iron_strbuf_appendf(sb, "        switch (_v->tag) {\n");
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            const char *variant_c = emit_c_user_identifier(ev->name, ctx->arena);
            Iron_StrBuf arm = iron_strbuf_create(64);
            for (int k = 0; t->enu.variant_payload_types[j] && k < ev->payload_count; k++) {
                Iron_Type *pt = t->enu.variant_payload_types[j][k];
                if (!pt || pt->kind == IRON_TYPE_VOID) continue;
                snprintf(lv, sizeof(lv), "_v->data.%s._%d", variant_c, k);
                if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] && t->enu.payload_is_boxed[j][k])
                    emit_lent_ends_at(ctx, &arm, pt, lv, "1");
                else
                    emit_lent_ends_stmt(ctx, &arm, pt, lv, 1);
            }
            if (arm.len > 0)
                iron_strbuf_appendf(sb, "        case %s_TAG_%s:\n%s        break;\n", tc, variant_c,
                                    iron_strbuf_get(&arm));
            iron_strbuf_free(&arm);
        }
        iron_strbuf_appendf(sb, "        default: break;\n        }\n");
    } else {
        /* A `var` parameter of an interface type may stand for an object of
         * a concrete type, or for an element lent by its position: the
         * assignment replaces the object where it lies (`_store_ref`). */
        Iron_IfaceEntry *e = iface_entry_of(ctx, t);
        if (shgeti(ctx->iface_elem_lent, tc) >= 0)
            iron_strbuf_appendf(sb, "        %s _row;\n        if (_v->tag == IRON_IFACE_ROW) { "
                                    "_row = %s_project_row(_v->data._iron_source); _v = &_row; }\n", tc, tc);
        iron_strbuf_appendf(sb, "        switch ((unsigned)_v->tag & ~IRON_IFACE_REF) {\n");
        for (int j = 0; j < e->impl_count; j++) {
            Iron_IfaceImpl *im = &e->impls[j];
            if (!im->is_alive || !im->decl) continue;
            Iron_Type *ot = iron_type_make_object(ctx->arena, im->decl);
            const char *fn = emit_lent_ends_fn(ctx, ot);
            if (!fn) continue;
            const char *impl_c = emit_c_user_identifier(im->type_name, ctx->arena);
            const char *cols = emit_object_in_columns(ctx, im->type_name);
            iron_strbuf_appendf(sb, "        case %s_TAG_%s: {\n"
                                    "        const %s *_o = %s_ref_%s((%s *)_v);\n",
                                tc, impl_c, emit_type_to_c(ot, ctx), tc, impl_c, tc);
            if (cols)
                iron_strbuf_appendf(sb, "        if (_v->tag & IRON_IFACE_REF) { %s _c = Iron_List_%s_read_ref((%s *)_o); "
                                        "%s(&_c, _to); break; }\n", cols, cols, cols, fn);
            /* One in the bytes of the value is walked here: they may be a
             * row a caller gathered from its columns, which is gone when
             * the blocks are walked. */
            if (iface_variant_indirect(ctx, tc, im->type_name))
                iron_strbuf_appendf(sb, "        iron_lent_ends_behind(_to, _o, 1, 0, %s);\n", fn);
            else
                iron_strbuf_appendf(sb, "        %s(_o, _to);\n", fn);
            iron_strbuf_appendf(sb, "        break;\n        }\n");
        }
        iron_strbuf_appendf(sb, "        default: break;\n        }\n");
    }
}

const char *emit_lent_ends_fn(EmitCtx *ctx, const Iron_Type *t) {
    if (!t || !lent_ends_rec(ctx, t, NULL)) return NULL;
    const char *tc = emit_type_to_c((Iron_Type *)t, ctx);
    bool split = emit_field_is_owned_list(t) && t->array.elem->kind == IRON_TYPE_INTERFACE;
    if (split) emit_split_ensure_lent_ends(ctx, t);
    const char *esc = split ? tc : emit_elem_c_escaped(ctx, t);     /* (`T *`) */
    size_t n = strlen(esc) + 40;
    char *fn = (char *)iron_arena_alloc(ctx->arena, n, 1);
    if (!fn) iron_oom_abort("emit_helpers.c:emit_lent_ends_fn");
    snprintf(fn, n, "%s_lent_ends", esc);
    if (split) return fn;
    for (int i = 0; i < (int)arrlen(ctx->emitted_lent); i++)
        if (strcmp(ctx->emitted_lent[i], fn) == 0) return fn;
    arrput(ctx->emitted_lent, fn);
    Iron_StrBuf body = iron_strbuf_create(256);
    bool named = (t->kind == IRON_TYPE_OBJECT && !t->object.elem) || t->kind == IRON_TYPE_ENUM ||
                 t->kind == IRON_TYPE_INTERFACE;
    if (named) emit_lent_ends_named(ctx, &body, t, tc);
    else emit_lent_ends_stmt(ctx, &body, t, "(*_v)", 0);
    iron_strbuf_appendf(&ctx->prototypes, "static void %s(const void *_p, IronLentEnds *_to);\n", fn);
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static void %s(const void *_p, IronLentEnds *_to) {\n"
        "        const %s *_v = (const %s *)_p;\n        (void)_v; (void)_to;\n%s}\n\n",
        fn, tc, tc, iron_strbuf_get(&body));
    iron_strbuf_free(&body);
    return fn;
}

/* The name of `<T>_round_same` for a part a round holds by its place (an
 * interface value or an enum, emit_type_round_held), written on first use;
 * NULL for any other type. The function takes the two as untyped
 * addresses, which is how the hold keeps it. */
static const char *emit_round_same_fn(EmitCtx *ctx, const Iron_Type *t) {
    if (!t) return NULL;
    const char *tc = emit_type_to_c((Iron_Type *)t, ctx);
    if (!tc) return NULL;
    size_t n = strlen(tc) + 32;
    char *fn = (char *)iron_arena_alloc(ctx->arena, n, 1);
    if (!fn) iron_oom_abort("emit_helpers.c:emit_round_same_fn");
    snprintf(fn, n, "%s_round_same_at", tc);
    char done[600];
    snprintf(done, sizeof(done), "%s#same_at", tc);
    for (int i = 0; i < (int)arrlen(ctx->emitted_lent); i++)
        if (strcmp(ctx->emitted_lent[i], done) == 0) return fn;
    char *name_copy = iron_arena_strdup(ctx->arena, done, strlen(done));
    if (!name_copy) iron_oom_abort("emit_helpers.c:emit_round_same_fn");
    arrput(ctx->emitted_lent, name_copy);
    Iron_StrBuf body = iron_strbuf_create(256);
    if (t->kind == IRON_TYPE_INTERFACE || t->kind == IRON_TYPE_ENUM)
        emit_same_stmt(ctx, &body, t, "(*a)", "(*b)", 0);
    else
        iron_strbuf_appendf(&body, "        return false;\n");
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static bool %s(const void *pa, const void *pb) {\n"
        "    const %s *a = (const %s *)pa; const %s *b = (const %s *)pb;\n"
        "    bool _owns = false; bool *owns = &_owns;\n"
        "    (void)a; (void)b;\n%s    return _owns;\n}\n\n",
        fn, tc, tc, tc, tc, iron_strbuf_get(&body));
    iron_strbuf_free(&body);
    return fn;
}

/* The name of `<T>_round_pins` for such a part, over an untyped address,
 * written on first use; "NULL" for any other type. */
static const char *emit_round_pins_fn(EmitCtx *ctx, const Iron_Type *t) {
    const char *tc = t ? emit_type_to_c((Iron_Type *)t, ctx) : NULL;
    if (!tc || (t->kind != IRON_TYPE_INTERFACE && t->kind != IRON_TYPE_ENUM)) return "NULL";
    size_t n = strlen(tc) + 32;
    char *fn = (char *)iron_arena_alloc(ctx->arena, n, 1);
    if (!fn) iron_oom_abort("emit_helpers.c:emit_round_pins_fn");
    snprintf(fn, n, "%s_round_pins_at", tc);
    for (int i = 0; i < (int)arrlen(ctx->emitted_lent); i++)
        if (strcmp(ctx->emitted_lent[i], fn) == 0) return fn;
    arrput(ctx->emitted_lent, fn);
    Iron_StrBuf body = iron_strbuf_create(256);
    emit_pins_stmt(ctx, &body, t, "(*a)", 0);
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static bool %s(const void *pa, IronPartSeen seen, const void *arg) {\n"
        "    const %s *a = (const %s *)pa;\n"
        "    (void)a; (void)seen; (void)arg;\n%s    return false;\n}\n\n",
        fn, tc, tc, iron_strbuf_get(&body));
    iron_strbuf_free(&body);
    return fn;
}

void emit_parts_holds(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *at,
                      const char *key, bool hold, const char *columns) {
    emit_parts_hold_stmt(ctx, sb, t, at, key, hold, columns, 0);
}

/* ── The copy a lent interface value is given from (#2088) ────────────────
 * The callee of a held call is given the bytes of the key, not those of
 * the place. A variant kept behind a pointer would still be read where
 * the caller keeps it, and a change of the value where it is would be seen
 * for a large variant and not for a small one. So where the key holds such
 * a cell, `<Iface>_lent_take` copies the cell (bytes only, nothing of the
 * value runs), points the key at the copy and keeps the parts of the copy
 * as it keeps those of a small variant; `<Iface>_lent_untake` lets them go
 * and frees the copy. An interface with no cell in reach needs neither and
 * keeps `_lent_pin` / `_lent_unpin`, which leave the bytes as they are.
 *
 * lent_type_takes walks the kinds emit_lent_stmt walks, in the same order:
 * what it reaches is what the glue re-seats. */
static bool lent_fields_take(EmitCtx *ctx, struct Iron_ObjectDecl *od, Iron_TypeSeen *seen);

static bool lent_type_takes(EmitCtx *ctx, const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, lent_type_takes(ctx, t, &start));
    if (!t || !iron_type_enter(seen, t)) return false;
    if (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC || emit_type_is_rc_like(t) ||
        t->kind == IRON_TYPE_STRING || emit_type_is_string_like(t) || t->kind == IRON_TYPE_FUNC ||
        emit_field_is_owned_list(t))
        return false;
    if (emit_type_is_bvec(t)) return lent_type_takes(ctx, t->array.elem, seen);
    if (t->kind == IRON_TYPE_NULLABLE) return lent_type_takes(ctx, t->nullable.inner, seen);
    if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (lent_type_takes(ctx, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL, seen))
                return true;
        return false;
    }
    if (t->kind == IRON_TYPE_ENUM) {
        Iron_EnumDecl *ed = t->enu.decl;
        if (!ed || !ed->has_payloads) return false;
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            for (int k = 0; k < ev->payload_count; k++) {
                if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] &&
                    t->enu.payload_is_boxed[j][k])
                    continue;
                Iron_Type *pt = (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                                ? t->enu.variant_payload_types[j][k] : NULL;
                if (pt && pt->kind != IRON_TYPE_VOID && lent_type_takes(ctx, pt, seen))
                    return true;
            }
        }
        return false;
    }
    if (t->kind == IRON_TYPE_INTERFACE)
        return iface_needs_glue(ctx, t, false) && emit_iface_lent_takes(ctx, t);
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl) {
        struct Iron_ObjectDecl *od = t->object.decl;
        if (od->name && (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0)) return false;
        if (emit_field_is_box(t)) return false;
        if (emit_resource_field_kind(t) || (od->name && strcmp(od->name, "FileHandle") == 0))
            return false;
        return lent_fields_take(ctx, od, seen);
    }
    return false;
}

static bool lent_fields_take(EmitCtx *ctx, struct Iron_ObjectDecl *od, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, lent_fields_take(ctx, od, &start));
    if (!od) return false;
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        Iron_Type *ft = emit_field_type(f);
        if (!ft || !f->name) continue;
        if (lent_type_takes(ctx, ft, seen)) return true;
    }
    return false;
}

/* Whether a value of type `t` holds, by value, a part whose release runs
 * code or gives a resource back: a lock, a channel, a file, an object
 * declared `nocopy` (a `Box` aside, whose cell is pinned) or one with a
 * `drop` block. A copy of the cell of such a value would be a second set
 * of bytes of that part, read by the callee after the `drop` of the
 * caller's has run when the caller's variable is changed where it is
 * (#2320). (The keep counts a lock and a channel since #2381; a value
 * that holds one is lent where the caller keeps it all the same.)
 * `seen`: the types it was in, which are not walked again. */
/* With `drops`, only a part whose release runs a `drop` block of the
 * program (emit_type_drop_part); with LENT_DROPS_UNHELD, only such a part
 * outside the enums and interface values a round of a `for` loop holds
 * by their place (emit_type_drop_part_unheld). */
/* (With LENT_CODE, only a part a copy of its bytes does not keep: one with
 * a `drop` block or declared `nocopy`, and a file, #3098.) */
enum { LENT_DROPS = 1, LENT_DROPS_UNHELD = 2, LENT_CODE = 3 };
static bool lent_fields_unkept(EmitCtx *ctx, struct Iron_ObjectDecl *od, Iron_TypeSeen *seen,
                               int drops);

static bool lent_type_unkept(EmitCtx *ctx, const Iron_Type *t, Iron_TypeSeen *seen, int drops) {
    IRON_TYPE_WALK_START(bool, seen, lent_type_unkept(ctx, t, &start, drops));
    if (!t) return false;
    if (drops == LENT_DROPS_UNHELD && emit_type_round_held(ctx, t)) return false;
    if (!iron_type_enter(seen, t)) return false;
    if (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC || emit_type_is_rc_like(t) ||
        t->kind == IRON_TYPE_STRING || emit_type_is_string_like(t) || t->kind == IRON_TYPE_FUNC ||
        emit_field_is_owned_list(t))
        return false;
    if (emit_type_is_bvec(t)) return lent_type_unkept(ctx, t->array.elem, seen, drops);
    if (t->kind == IRON_TYPE_ARRAY) return lent_type_unkept(ctx, t->array.elem, seen, drops);
    if (t->kind == IRON_TYPE_NULLABLE) return lent_type_unkept(ctx, t->nullable.inner, seen, drops);
    if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (lent_type_unkept(ctx, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL, seen, drops))
                return true;
        return false;
    }
    if (t->kind == IRON_TYPE_ENUM) {
        Iron_EnumDecl *ed = t->enu.decl;
        if (!ed || !ed->has_payloads) return false;
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            for (int k = 0; k < ev->payload_count; k++) {
                if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] &&
                    t->enu.payload_is_boxed[j][k])
                    continue;
                Iron_Type *pt = (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                                ? t->enu.variant_payload_types[j][k] : NULL;
                if (pt && pt->kind != IRON_TYPE_VOID && lent_type_unkept(ctx, pt, seen, drops))
                    return true;
            }
        }
        return false;
    }
    if (t->kind == IRON_TYPE_INTERFACE) {
        Iron_IfaceEntry *e = iface_entry_of(ctx, t);
        if (!e) return false;
        for (int j = 0; j < e->impl_count; j++) {
            Iron_IfaceImpl *im = &e->impls[j];
            if (!im->is_alive || !im->decl) continue;
            if (((!drops || drops == LENT_CODE) && im->decl->is_nocopy) ||
                od_has_block(ctx, im->decl, false, NULL, 0) ||
                lent_fields_unkept(ctx, im->decl, seen, drops))
                return true;
        }
        return false;
    }
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl) {
        struct Iron_ObjectDecl *od = t->object.decl;
        if (od->name && (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0)) return false;
        if (emit_field_is_box(t)) return false;
        if (emit_resource_field_kind(t)) return !drops;
        if (od->name && strcmp(od->name, "FileHandle") == 0) return !drops || drops == LENT_CODE;
        if (((!drops || drops == LENT_CODE) && od->is_nocopy) || od_has_block(ctx, od, false, NULL, 0))
            return true;
        return lent_fields_unkept(ctx, od, seen, drops);
    }
    return false;
}

static bool lent_fields_unkept(EmitCtx *ctx, struct Iron_ObjectDecl *od, Iron_TypeSeen *seen,
                               int drops) {
    IRON_TYPE_WALK_START(bool, seen, lent_fields_unkept(ctx, od, &start, drops));
    if (!od) return false;
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        Iron_Type *ft = emit_field_type(f);
        if (!ft || !f->name) continue;
        if (lent_type_unkept(ctx, ft, seen, drops)) return true;
    }
    return false;
}

/* Whether a value of type `t` is, or holds by value, an object declared
 * `nocopy` (a `Box` aside): an object there is one of, of which the bytes
 * an operation was given a copy of are a second set (#2391). The walk is
 * that of lent_type_unkept; a lock, a channel, a file and an object with a
 * `drop` block that may be copied are not asked for here. */
static bool lent_fields_single(EmitCtx *ctx, struct Iron_ObjectDecl *od, Iron_TypeSeen *seen,
                               bool lists);

static bool lent_type_single(EmitCtx *ctx, const Iron_Type *t, Iron_TypeSeen *seen, bool lists) {
    IRON_TYPE_WALK_START(bool, seen, lent_type_single(ctx, t, &start, lists));
    if (!t || !iron_type_enter(seen, t)) return false;
    if (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC || emit_type_is_rc_like(t) ||
        t->kind == IRON_TYPE_STRING || emit_type_is_string_like(t) || t->kind == IRON_TYPE_FUNC)
        return false;
    if (emit_field_is_owned_list(t)) return lists;
    if (emit_type_is_bvec(t)) return lent_type_single(ctx, t->array.elem, seen, lists);
    if (t->kind == IRON_TYPE_ARRAY) return lent_type_single(ctx, t->array.elem, seen, lists);
    if (t->kind == IRON_TYPE_NULLABLE) return lent_type_single(ctx, t->nullable.inner, seen, lists);
    if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (lent_type_single(ctx, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL, seen, lists))
                return true;
        return false;
    }
    if (t->kind == IRON_TYPE_ENUM) {
        Iron_EnumDecl *ed = t->enu.decl;
        if (!ed || !ed->has_payloads) return false;
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            for (int k = 0; k < ev->payload_count; k++) {
                if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] &&
                    t->enu.payload_is_boxed[j][k])
                    continue;
                Iron_Type *pt = (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                                ? t->enu.variant_payload_types[j][k] : NULL;
                if (pt && pt->kind != IRON_TYPE_VOID && lent_type_single(ctx, pt, seen, lists))
                    return true;
            }
        }
        return false;
    }
    if (t->kind == IRON_TYPE_INTERFACE) {
        Iron_IfaceEntry *e = iface_entry_of(ctx, t);
        if (!e) return false;
        /* A library and the program that links it are two builds, and
         * neither sees the implementors of the other. */
        if (lists && e->library_abi) return true;
        for (int j = 0; j < e->impl_count; j++) {
            Iron_IfaceImpl *im = &e->impls[j];
            if (!im->is_alive || !im->decl) continue;
            if ((!lists && im->decl->is_nocopy) ||
                lent_fields_single(ctx, im->decl, seen, lists))
                return true;
        }
        return false;
    }
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl) {
        struct Iron_ObjectDecl *od = t->object.decl;
        if (od->name && (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0)) return lists;
        if (emit_field_is_box(t)) return lists;
        if (emit_resource_field_kind(t) || (od->name && strcmp(od->name, "FileHandle") == 0))
            return false;
        if (od->is_nocopy && !lists) return true;
        return lent_fields_single(ctx, od, seen, lists);
    }
    return false;
}

static bool lent_fields_single(EmitCtx *ctx, struct Iron_ObjectDecl *od, Iron_TypeSeen *seen,
                               bool lists) {
    IRON_TYPE_WALK_START(bool, seen, lent_fields_single(ctx, od, &start, lists));
    if (!od) return false;
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        Iron_Type *ft = emit_field_type(f);
        if (!ft || !f->name) continue;
        if (lent_type_single(ctx, ft, seen, lists)) return true;
    }
    return false;
}

bool emit_type_lent_single(EmitCtx *ctx, const Iron_Type *t) {
    return lent_type_single(ctx, t, NULL, false);
}

bool emit_impl_lent_single(EmitCtx *ctx, const Iron_IfaceImpl *im) {
    if (!im || !im->is_alive || !im->decl) return false;
    if (im->decl->is_nocopy) return true;
    return lent_fields_single(ctx, im->decl, NULL, false);
}

/* May a value of type `t` reach the cell of a `Box`: is it one, or does it
 * hold one, also in the elements of a list, an array or an optional, or
 * behind an interface value? `Box.unwrap()` hands out a pointer to the
 * cell from a value that cannot itself be changed (a by-value parameter,
 * the receiver of a readonly method), so such a value given by value can
 * still be written through (#2384). Says "yes" when it cannot tell (an
 * interface of a library). */
static bool lent_type_reaches_box(EmitCtx *ctx, const Iron_Type *t, Iron_TypeSeen *seen,
                                  bool ptrs) {
    IRON_TYPE_WALK_START(bool, seen, lent_type_reaches_box(ctx, t, &start, ptrs));
    if (!t) return true;
    if (!iron_type_enter(seen, t)) return false;
    if (ptrs && t->kind == IRON_TYPE_PTR) return true;
    if (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL || t->kind == IRON_TYPE_VOID ||
        t->kind == IRON_TYPE_STRING || emit_type_is_string_like(t) || t->kind == IRON_TYPE_FUNC ||
        t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC || emit_type_is_rc_like(t))
        return false;
    if (t->kind == IRON_TYPE_PTR) return lent_type_reaches_box(ctx, t->ptr.pointee, seen, ptrs);
    if (t->kind == IRON_TYPE_ARRAY) return lent_type_reaches_box(ctx, t->array.elem, seen, ptrs);
    if (t->kind == IRON_TYPE_NULLABLE) return lent_type_reaches_box(ctx, t->nullable.inner, seen, ptrs);
    if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (lent_type_reaches_box(ctx, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL, seen, ptrs))
                return true;
        return false;
    }
    if (t->kind == IRON_TYPE_ENUM) {
        Iron_EnumDecl *ed = t->enu.decl;
        if (!ed || !ed->has_payloads) return false;
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            for (int k = 0; k < ev->payload_count; k++) {
                if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] && t->enu.payload_is_boxed[j][k])
                    return true;
                Iron_Type *pt = (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                                ? t->enu.variant_payload_types[j][k] : NULL;
                if (pt && pt->kind != IRON_TYPE_VOID && lent_type_reaches_box(ctx, pt, seen, ptrs))
                    return true;
            }
        }
        return false;
    }
    if (t->kind == IRON_TYPE_INTERFACE) {
        Iron_IfaceEntry *e = iface_entry_of(ctx, t);
        if (!e || e->library_abi) return true;
        for (int j = 0; j < e->impl_count; j++) {
            Iron_IfaceImpl *im = &e->impls[j];
            if (!im->decl) continue;
            for (int i = 0; i < im->decl->field_count; i++) {
                Iron_Type *ft = emit_field_type((Iron_Field *)im->decl->fields[i]);
                if (ft && lent_type_reaches_box(ctx, ft, seen, ptrs)) return true;
            }
        }
        return false;
    }
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl) {
        struct Iron_ObjectDecl *od = t->object.decl;
        if (od->name && (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0)) {
            if (!t->object.elem) return true;
            if (lent_type_reaches_box(ctx, t->object.elem, seen, ptrs)) return true;
            if (strcmp(od->name, "Set") == 0) return false;
            return lent_type_reaches_box(ctx, t->object.elem2, seen, ptrs);
        }
        if (emit_field_is_box(t)) return true;
        if (emit_resource_field_kind(t) || (od->name && strcmp(od->name, "FileHandle") == 0))
            return false;
        for (int i = 0; i < od->field_count; i++) {
            Iron_Type *ft = emit_field_type((Iron_Field *)od->fields[i]);
            if (ft && lent_type_reaches_box(ctx, ft, seen, ptrs)) return true;
        }
        return false;
    }
    return true;
}

bool emit_type_reaches_box(EmitCtx *ctx, const Iron_Type *t) {
    return lent_type_reaches_box(ctx, t, NULL, false);
}

/* The same, and a pointer held anywhere in the value counts too (it may
 * name the cell of a `Box` of the value around it). */
bool emit_type_holds_pointer(EmitCtx *ctx, const Iron_Type *t) {
    return lent_type_reaches_box(ctx, t, NULL, true);
}

/* A value of type `t` shares nothing with what it was read from: numbers,
 * Bools, Strings, an enum, and an optional, a tuple, an array of fixed
 * size, a bounded vector or an object made of those alone. (No list, map,
 * set or `Box`, no pointer, no handle, no interface value, no function
 * value inside an object.) A copy of such a value is a value of its own,
 * so what is done with it afterwards changes nothing where it was read. */
static bool lent_type_shares_nothing(const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, lent_type_shares_nothing(t, &start));
    if (!t) return false;
    if (!iron_type_enter(seen, t)) return true;
    if (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL || t->kind == IRON_TYPE_VOID ||
        t->kind == IRON_TYPE_STRING)
        return true;
    if (emit_type_is_string_like(t)) return true;
    if (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC || emit_type_is_rc_like(t) ||
        t->kind == IRON_TYPE_FUNC || t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_INTERFACE)
        return false;
    if (t->kind == IRON_TYPE_ARRAY) {
        if (emit_field_is_owned_list(t)) return false;
        return lent_type_shares_nothing(t->array.elem, seen);
    }
    if (t->kind == IRON_TYPE_NULLABLE) return lent_type_shares_nothing(t->nullable.inner, seen);
    if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (!lent_type_shares_nothing(t->tuple.elem_types ? t->tuple.elem_types[i] : NULL, seen))
                return false;
        return true;
    }
    if (t->kind == IRON_TYPE_ENUM) {
        Iron_EnumDecl *ed = t->enu.decl;
        if (!ed) return false;
        if (!ed->has_payloads) return true;
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            for (int k = 0; k < ev->payload_count; k++) {
                if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] && t->enu.payload_is_boxed[j][k])
                    return false;
                Iron_Type *pt = (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                                ? t->enu.variant_payload_types[j][k] : NULL;
                if (!pt) return false;
                if (pt->kind != IRON_TYPE_VOID && !lent_type_shares_nothing(pt, seen)) return false;
            }
        }
        return true;
    }
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl) {
        struct Iron_ObjectDecl *od = t->object.decl;
        if (od->name && (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0)) return false;
        if (emit_field_is_box(t) || od->is_nocopy) return false;
        if (emit_resource_field_kind(t) || (od->name && strcmp(od->name, "FileHandle") == 0)) return false;
        for (int i = 0; i < od->field_count; i++) {
            Iron_Type *ft = emit_field_type((Iron_Field *)od->fields[i]);
            if (!ft || !lent_type_shares_nothing(ft, seen)) return false;
        }
        return true;
    }
    return false;
}

bool emit_type_shares_nothing(const Iron_Type *t) {
    return lent_type_shares_nothing(t, NULL);
}

bool emit_type_lent_listed(EmitCtx *ctx, const Iron_Type *t) {
    return lent_type_single(ctx, t, NULL, true);
}

bool emit_type_value_recorded(EmitCtx *ctx, const Iron_Type *t) {
    return emit_type_lent_single(ctx, t) || emit_type_lent_listed(ctx, t);
}

bool emit_impl_lent_listed(EmitCtx *ctx, const Iron_IfaceImpl *im) {
    if (!im || !im->is_alive || !im->decl) return false;
    return lent_fields_single(ctx, im->decl, NULL, true);
}

/* The object types a copy of an interface value holds the bytes of: every
 * implementor of an interface, and every object one holds by value
 * (through a field, an array of fixed size, a bounded vector, an
 * optional, a tuple, the payload of an enum kept inline). An implementor
 * nothing in this build makes is among them: a library is built without
 * the program that makes its values. */
static void lent_part_walk(EmitCtx *ctx, const Iron_Type *t);

static void lent_part_walk_decl(EmitCtx *ctx, struct Iron_ObjectDecl *od) {
    if (!od || hmgeti(ctx->lent_part_decls, (void *)od) >= 0) return;
    hmput(ctx->lent_part_decls, (void *)od, true);
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        lent_part_walk(ctx, emit_field_type(f));
    }
}

static void lent_part_walk(EmitCtx *ctx, const Iron_Type *t) {
    if (!t) return;
    if (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC || emit_type_is_rc_like(t) ||
        t->kind == IRON_TYPE_STRING || emit_type_is_string_like(t) || t->kind == IRON_TYPE_FUNC ||
        emit_field_is_owned_list(t))
        return;
    if (emit_type_is_bvec(t) || t->kind == IRON_TYPE_ARRAY) {
        lent_part_walk(ctx, t->array.elem);
    } else if (t->kind == IRON_TYPE_NULLABLE) {
        lent_part_walk(ctx, t->nullable.inner);
    } else if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; t->tuple.elem_types && i < t->tuple.elem_count; i++)
            lent_part_walk(ctx, t->tuple.elem_types[i]);
    } else if (t->kind == IRON_TYPE_ENUM) {
        Iron_EnumDecl *ed = t->enu.decl;
        if (!ed || !ed->has_payloads) return;
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            for (int k = 0; k < ev->payload_count; k++) {
                if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] &&
                    t->enu.payload_is_boxed[j][k])
                    continue;
                Iron_Type *pt = (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                                ? t->enu.variant_payload_types[j][k] : NULL;
                if (pt && pt->kind != IRON_TYPE_VOID) lent_part_walk(ctx, pt);
            }
        }
    } else if (t->kind == IRON_TYPE_OBJECT && t->object.decl) {
        struct Iron_ObjectDecl *od = t->object.decl;
        if (od->name && (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0)) return;
        if (emit_field_is_box(t) || emit_resource_field_kind(t)) return;
        lent_part_walk_decl(ctx, od);
    }
    /* (An interface value held by value: its implementors are walked for
     * their own interface.) */
}

bool emit_type_lent_change_listed(EmitCtx *ctx, const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !ctx->iface_reg) return false;
    if (!ctx->lent_parts_walked) {
        ctx->lent_parts_walked = true;
        for (int i = 0; i < (int)shlen(ctx->iface_reg->map); i++) {
            Iron_IfaceEntry *e = &ctx->iface_reg->map[i].value;
            for (int j = 0; j < e->impl_count; j++)
                if (e->impls[j].decl) lent_part_walk_decl(ctx, e->impls[j].decl);
        }
    }
    if (hmgeti(ctx->lent_part_decls, (void *)t->object.decl) < 0) return false;
    return emit_type_lent_listed(ctx, t);
}

/* `<Iface>_lent_cells(key, self, how)` (#2384): records, for the hold with
 * `key`, the cell of a large implementor that `_lent_take` is about to
 * copy for the operation, when the implementor is or holds a list, a map,
 * a set or a `Box`. False, and nothing written, for an interface with no
 * such implementor.
 * The cell of one that is or holds an object declared `nocopy` is
 * recorded the same way, so a method that changes it there stops the program as for one that lies in the bytes (#2391), and
 * guarded as those bytes are (`how`, iron_lent_guard_cell), so releasing
 * a part of it, or all of it where nothing parks the value, stops the
 * program before a `drop` block runs (#2891). For the subject of a type
 * match (`how` IRON_LENT_CELL_SUBJECT, #2972) only the guard is written:
 * an arm that changes its subject and does not read the binding again is
 * ordinary code (call.subject_hold). */
static void emit_copy_guard_stmt(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv,
                                 const char *key, const char *how, int depth);
static const char *emit_impl_round_live_fn(EmitCtx *ctx, const Iron_IfaceImpl *im);
bool emit_ensure_iface_lent_cells(EmitCtx *ctx, const Iron_Type *it) {
    Iron_IfaceEntry *e = iface_entry_of(ctx, it);
    if (!e) return false;
    const char *ic = emit_mangle_name(e->iface_name, ctx->arena);
    char done[600];
    snprintf(done, sizeof(done), "%s:cells", ic);
    size_t dn = strlen(done);
    /* (`<Iface>:cells`, or `<Iface>:cells-` for one that has none. No
     * interface value holds itself by value, so none is reached again
     * while it is looked at.) */
    for (int i = 0; i < (int)arrlen(ctx->emitted_lent); i++) {
        const char *was = ctx->emitted_lent[i];
        if (strncmp(was, done, dn) == 0 && (was[dn] == '\0' || was[dn] == '-')) return was[dn] == '\0';
    }
    Iron_StrBuf body = iron_strbuf_create(128);
    for (int j = 0; j < e->impl_count; j++) {
        Iron_IfaceImpl *im = &e->impls[j];
        bool single = emit_impl_lent_single(ctx, im);
        if (!emit_impl_lent_listed(ctx, im) && !single) continue;
        bool cell = iface_variant_indirect(ctx, ic, im->type_name);
        const char *impl_c = emit_c_user_identifier(im->type_name, ctx->arena);
        /* An implementor that is recorded here may hold an interface
         * value whose own implementor lies in a cell: that one is outside
         * these bytes and is recorded and guarded like the outer (#2972). */
        Iron_StrBuf inner = iron_strbuf_create(64);
        for (int k = 0; single && im->decl && !im->decl->is_nocopy && k < im->decl->field_count; k++) {
            Iron_Field *f = (Iron_Field *)im->decl->fields[k];
            Iron_Type *ft = emit_field_type(f);
            char lv[600];
            if (!ft || !f->name) continue;
            snprintf(lv, sizeof(lv), cell ? "self->data.%s->%s" : "self->data.%s.%s", impl_c,
                     emit_c_user_identifier(f->name, ctx->arena));
            emit_copy_guard_stmt(ctx, &inner, ft, lv, "key", "how", 1);
        }
        if (cell) {
            iron_strbuf_appendf(&body,
                "    case %s_TAG_%s:\n"
                "        if (self->data.%s) {\n"
                "            if (how != IRON_LENT_CELL_SUBJECT) iron_lent_copy_guard(key, (const void *)self->data.%s, sizeof(*self->data.%s));\n",
                ic, impl_c, impl_c, impl_c, impl_c);
            const char *live = single ? emit_impl_round_live_fn(ctx, im) : NULL;
            if (single)
                iron_strbuf_appendf(&body,
                    "            iron_lent_guard_cell_live(key, (const void *)self->data.%s, sizeof(*self->data.%s), how, NULL, %s);\n",
                    impl_c, impl_c, live ? live : "NULL");
            iron_strbuf_appendf(&body, "%s        }\n        break;\n", iron_strbuf_get(&inner));
        } else if (inner.len > 0) {
            iron_strbuf_appendf(&body, "    case %s_TAG_%s:\n%s        break;\n", ic, impl_c,
                                iron_strbuf_get(&inner));
        }
        iron_strbuf_free(&inner);
    }
    bool any = body.len > 0;
    if (!any) snprintf(done + dn, sizeof(done) - dn, "-");
    char *name_copy = iron_arena_strdup(ctx->arena, done, strlen(done));
    if (!name_copy) iron_oom_abort("emit_helpers.c:emit_ensure_iface_lent_cells");
    arrput(ctx->emitted_lent, name_copy);
    if (any)
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "static void %s_lent_cells(const void *key, const %s *self, int how) {\n"
            "    switch (self->tag) {\n%s    default:\n        break;\n    }\n}\n\n",
            ic, ic, iron_strbuf_get(&body));
    iron_strbuf_free(&body);
    return any;
}

/* Does the value `lv` of type `t` hold an object declared `nocopy` in its own
 * bytes as it is now? 1: whatever it is, 0: never, 2: `sb` has statements that
 * return true where it does. The implementor an interface value keeps in a
 * cell, and a boxed payload, lie outside those bytes. */
static int emit_holds_single_now(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv,
                                 int depth) {
    if (!t || !emit_type_lent_single(ctx, t)) return 0;
    if (depth > 32) return 1;
    size_t cap = strlen(lv) + 352;
    char *plv = (char *)malloc(cap);
    if (!plv) iron_oom_abort("emit_helpers.c:emit_holds_single_now");
    const char *always = "        return true;\n";
    int how = 2;
    if (emit_type_is_bvec(t) || t->kind == IRON_TYPE_NULLABLE) {
        bool opt = t->kind == IRON_TYPE_NULLABLE;
        Iron_StrBuf body = iron_strbuf_create(64);
        if (opt) snprintf(plv, cap, "%s.value", lv);
        else snprintf(plv, cap, "%s.data[_g%d]", lv, depth);
        int in = emit_holds_single_now(ctx, &body, opt ? t->nullable.inner : t->array.elem, plv, depth + 1);
        if (in && opt)
            iron_strbuf_appendf(sb, "        if (%s.has_value) {\n%s        }\n", lv,
                                in == 1 ? always : iron_strbuf_get(&body));
        else if (in)
            iron_strbuf_appendf(sb, "        for (int64_t _g%d = 0; _g%d < %s.len; _g%d++) {\n%s        }\n",
                                depth, depth, lv, depth, in == 1 ? always : iron_strbuf_get(&body));
        iron_strbuf_free(&body);
        how = in ? 2 : 0;
    } else if (t->kind == IRON_TYPE_TUPLE) {
        how = 0;
        for (int i = 0; how != 1 && i < t->tuple.elem_count; i++) {
            snprintf(plv, cap, "%s.v%d", lv, i);
            int in = emit_holds_single_now(ctx, sb, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL,
                                           plv, depth + 1);
            if (in) how = in;
        }
    } else if (t->kind == IRON_TYPE_ENUM && t->enu.decl) {
        Iron_EnumDecl *ed = t->enu.decl;
        const char *mangled = emit_type_to_c((Iron_Type *)t, ctx);
        iron_strbuf_appendf(sb, "        switch (%s) {\n", emit_enum_tag(ctx, t, lv));
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            const char *variant_c = emit_c_user_identifier(ev->name, ctx->arena);
            Iron_StrBuf arm = iron_strbuf_create(64);
            for (int k = 0; k < ev->payload_count; k++) {
                if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] && t->enu.payload_is_boxed[j][k])
                    continue;
                Iron_Type *pt = (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                                ? t->enu.variant_payload_types[j][k] : NULL;
                snprintf(plv, cap, "%s.data.%s._%d", lv, variant_c, k);
                if (emit_holds_single_now(ctx, &arm, pt, plv, depth + 1) == 1)
                    iron_strbuf_appendf(&arm, "%s", always);
            }
            if (arm.len > 0)
                iron_strbuf_appendf(sb, "        case %s_TAG_%s:\n%s            break;\n", mangled, variant_c,
                                    iron_strbuf_get(&arm));
            iron_strbuf_free(&arm);
        }
        iron_strbuf_appendf(sb, "        default: break;\n        }\n");
    } else if (t->kind == IRON_TYPE_INTERFACE && iface_entry_of(ctx, t)) {
        Iron_IfaceEntry *e = iface_entry_of(ctx, t);
        const char *ic = emit_mangle_name(e->iface_name, ctx->arena);
        iron_strbuf_appendf(sb, "        switch (%s.tag) {\n", lv);
        for (int j = 0; j < e->impl_count; j++) {
            Iron_IfaceImpl *im = &e->impls[j];
            if (!im->is_alive || !im->decl) continue;
            const char *impl_c = emit_c_user_identifier(im->type_name, ctx->arena);
            iron_strbuf_appendf(sb, "        case %s_TAG_%s:\n", ic, impl_c);
            if (!iface_variant_indirect(ctx, ic, im->type_name)) {
                snprintf(plv, cap, "%s.data.%s", lv, impl_c);
                if (emit_holds_single_now(ctx, sb, iron_type_make_object(ctx->arena, im->decl), plv,
                                          depth + 1) == 1)
                    iron_strbuf_appendf(sb, "%s", always);
            }
            iron_strbuf_appendf(sb, "            break;\n");
        }
        /* (an implementor this build does not know) */
        iron_strbuf_appendf(sb, "        default: return true;\n        }\n");
    } else if (t->kind == IRON_TYPE_OBJECT && t->object.decl && !t->object.decl->is_nocopy) {
        struct Iron_ObjectDecl *od = t->object.decl;
        how = 0;
        for (int i = 0; how != 1 && i < od->field_count; i++) {
            Iron_Field *f = (Iron_Field *)od->fields[i];
            Iron_Type *ft = emit_field_type(f);
            if (!ft || !f->name) continue;
            snprintf(plv, cap, "%s.%s", lv, emit_c_user_identifier(f->name, ctx->arena));
            int in = emit_holds_single_now(ctx, sb, ft, plv, depth + 1);
            if (in) how = in;
        }
    } else {
        how = 1;
    }
    free(plv);
    return how;
}

const char *emit_ensure_holds_single(EmitCtx *ctx, const Iron_Type *t) {
    const char *tc = emit_type_to_c((Iron_Type *)t, ctx);
    Iron_StrBuf name = iron_strbuf_create(64);
    iron_strbuf_appendf(&name, "%s_holds_single", tc);
    char *fn = iron_arena_strdup(ctx->arena, iron_strbuf_get(&name), name.len);
    iron_strbuf_free(&name);
    if (!fn) iron_oom_abort("emit_helpers.c:emit_ensure_holds_single");
    for (int i = 0; i < (int)arrlen(ctx->emitted_lent); i++)
        if (strcmp(ctx->emitted_lent[i], fn) == 0) return fn;
    Iron_StrBuf body = iron_strbuf_create(128);
    bool asks = emit_holds_single_now(ctx, &body, t, "(*_p)", 0) == 2;
    if (asks) {
        arrput(ctx->emitted_lent, fn);
        iron_strbuf_appendf(&ctx->lifted_funcs, "static bool %s(const %s *_p) {\n%s    return false;\n}\n\n",
                            fn, tc, iron_strbuf_get(&body));
    }
    iron_strbuf_free(&body);
    return asks ? fn : NULL;
}

bool emit_type_lent_unkept(EmitCtx *ctx, const Iron_Type *t) {
    return lent_type_unkept(ctx, t, NULL, 0);
}

/* Is a value of type `t` one a round of a `for` loop holds the place of
 * (emit_parts_hold_stmt): an interface value, or an enum whose copy makes
 * another value? */
bool emit_type_round_held(EmitCtx *ctx, const Iron_Type *t) {
    if (!t) return false;
    if (t->kind == IRON_TYPE_INTERFACE)
        return t->interface.decl && iface_needs_glue(ctx, t, false);
    if (t->kind == IRON_TYPE_ENUM)
        return t->enu.decl && t->enu.decl->has_payloads && enum_needs_glue(ctx, t, false) &&
               !iron_lir_copy_is_retain(ctx->module, t);
    return false;
}

bool emit_type_drop_part(EmitCtx *ctx, const Iron_Type *t) {
    return lent_type_unkept(ctx, t, NULL, LENT_DROPS);
}

/* The statements that name each object with a `drop` block that is in the
 * value `lv` of type `t` now: what lent_type_unkept(LENT_DROPS) finds in
 * the type, asked of the value (#2659). `cell`: `lv` lies in the cell of a
 * large implementor, and the interface value `cell`, which is what is
 * released or assigned, stands for all that is in it. */
static void emit_round_live_stmt(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv,
                                 const char *cell, int depth) {
    if (!t || !lent_type_unkept(ctx, t, NULL, LENT_DROPS)) return;
    size_t cap = strlen(lv) + 352;
    char *plv = (char *)malloc(cap);
    if (!plv) iron_oom_abort("emit_helpers.c:emit_round_live_stmt");
    Iron_StrBuf body = iron_strbuf_create(64);
    const char *at = cell ? cell : lv;
    if (depth > 24) {
        iron_strbuf_appendf(sb, "        _part(_to, (const void *)&%s, sizeof(%s), false);\n", at, at);
    } else if (emit_type_is_bvec(t)) {
        snprintf(plv, cap, "%s.data[_g%d]", lv, depth);
        emit_round_live_stmt(ctx, &body, t->array.elem, plv, cell, depth + 1);
        iron_strbuf_appendf(sb, "        for (int64_t _g%d = 0; _g%d < %s.len; _g%d++) {\n%s        }\n",
                            depth, depth, lv, depth, iron_strbuf_get(&body));
    } else if (t->kind == IRON_TYPE_NULLABLE) {
        snprintf(plv, cap, "%s.value", lv);
        emit_round_live_stmt(ctx, &body, t->nullable.inner, plv, cell, depth + 1);
        iron_strbuf_appendf(sb, "        if (%s.has_value) {\n%s        }\n", lv, iron_strbuf_get(&body));
    } else if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++) {
            snprintf(plv, cap, "%s.v%d", lv, i);
            emit_round_live_stmt(ctx, sb, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL, plv, cell,
                                 depth + 1);
        }
    } else if (t->kind == IRON_TYPE_ENUM) {
        Iron_EnumDecl *ed = t->enu.decl;
        const char *mangled = emit_type_to_c((Iron_Type *)t, ctx);
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            const char *variant_c = emit_c_user_identifier(ev->name, ctx->arena);
            Iron_StrBuf arm = iron_strbuf_create(64);
            for (int k = 0; k < ev->payload_count; k++) {
                if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] && t->enu.payload_is_boxed[j][k])
                    continue;
                Iron_Type *pt = (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                                ? t->enu.variant_payload_types[j][k] : NULL;
                if (!pt || pt->kind == IRON_TYPE_VOID) continue;
                snprintf(plv, cap, "%s.data.%s._%d", lv, variant_c, k);
                emit_round_live_stmt(ctx, &arm, pt, plv, cell, depth + 1);
            }
            if (arm.len > 0)
                iron_strbuf_appendf(&body, "        case %s_TAG_%s:\n%s            break;\n",
                                    mangled, variant_c, iron_strbuf_get(&arm));
            iron_strbuf_free(&arm);
        }
        iron_strbuf_appendf(sb, "        switch (%s) {\n%s        default: break;\n        }\n",
                            emit_enum_tag(ctx, t, lv), iron_strbuf_get(&body));
    } else if (t->kind == IRON_TYPE_INTERFACE) {
        Iron_IfaceEntry *e = iface_entry_of(ctx, t);
        const char *ic = emit_mangle_name(e->iface_name, ctx->arena);
        for (int j = 0; j < e->impl_count; j++) {
            Iron_IfaceImpl *im = &e->impls[j];
            if (!im->is_alive || !im->decl) continue;
            bool indirect = iface_variant_indirect(ctx, ic, im->type_name);
            const char *impl_c = emit_c_user_identifier(im->type_name, ctx->arena);
            Iron_Type impl;
            memset(&impl, 0, sizeof(impl));
            impl.kind = IRON_TYPE_OBJECT;
            impl.object.decl = im->decl;
            Iron_StrBuf arm = iron_strbuf_create(64);
            snprintf(plv, cap, indirect ? "(*%s.data.%s)" : "%s.data.%s", lv, impl_c);
            emit_round_live_stmt(ctx, &arm, &impl, plv, indirect ? at : cell, depth + 1);
            if (arm.len > 0 && indirect)
                iron_strbuf_appendf(&body, "        case %s_TAG_%s:\n        if (%s.data.%s) {\n%s        }\n"
                                           "            break;\n",
                                    ic, impl_c, lv, impl_c, iron_strbuf_get(&arm));
            else if (arm.len > 0)
                iron_strbuf_appendf(&body, "        case %s_TAG_%s:\n%s            break;\n", ic, impl_c,
                                    iron_strbuf_get(&arm));
            iron_strbuf_free(&arm);
        }
        /* (A library and the program that links it are two builds, and
         * neither sees the implementors of the other.) */
        iron_strbuf_appendf(sb, "        switch (%s.tag) {\n%s        default:\n", lv, iron_strbuf_get(&body));
        if (e->library_abi)
            iron_strbuf_appendf(sb, "            _part(_to, (const void *)&%s, sizeof(%s), false);\n", at, at);
        iron_strbuf_appendf(sb, "            break;\n        }\n");
    } else if (t->kind == IRON_TYPE_OBJECT && !t->object.elem && !t->object.elem2) {
        struct Iron_ObjectDecl *od = t->object.decl;
        if (od_has_block(ctx, od, false, NULL, 0))
            iron_strbuf_appendf(sb, "        _part(_to, (const void *)&%s, sizeof(%s), %s);\n", at, at,
                                cell ? "false" : "true");
        for (int i = 0; i < od->field_count; i++) {
            Iron_Field *f = (Iron_Field *)od->fields[i];
            if (!f || !f->name) continue;
            snprintf(plv, cap, "%s.%s", lv, emit_c_user_identifier(f->name, ctx->arena));
            emit_round_live_stmt(ctx, sb, emit_field_type(f), plv, cell, depth + 1);
        }
    } else {
        iron_strbuf_appendf(sb, "        _part(_to, (const void *)&%s, sizeof(%s), false);\n", at, at);
    }
    iron_strbuf_free(&body);
    free(plv);
}

const char *emit_round_live_fn(EmitCtx *ctx, const Iron_Type *t) {
    if (!emit_type_drop_part(ctx, t)) return NULL;
    const char *tc = emit_type_to_c((Iron_Type *)t, ctx);
    size_t n = strlen(tc) + 32;
    char *fn = (char *)iron_arena_alloc(ctx->arena, n, 1);
    if (!fn) iron_oom_abort("emit_helpers.c:emit_round_live_fn");
    snprintf(fn, n, "%s_round_live", tc);
    for (int i = 0; i < (int)arrlen(ctx->emitted_lent); i++)
        if (strcmp(ctx->emitted_lent[i], fn) == 0) return fn;
    arrput(ctx->emitted_lent, fn);
    Iron_StrBuf body = iron_strbuf_create(256);
    emit_round_live_stmt(ctx, &body, t, "(*_e)", NULL, 0);
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static void %s(const void *_p, IronLentLivePart _part, void *_to) {\n"
        "    const %s *_e = (const %s *)_p;\n%s}\n\n",
        fn, tc, tc, iron_strbuf_get(&body));
    iron_strbuf_free(&body);
    return fn;
}

/* The same for an implementor kept in a cell. */
static const char *emit_impl_round_live_fn(EmitCtx *ctx, const Iron_IfaceImpl *im) {
    Iron_Type impl;
    memset(&impl, 0, sizeof(impl));
    impl.kind = IRON_TYPE_OBJECT;
    impl.object.decl = im->decl;
    return emit_round_live_fn(ctx, &impl);
}

bool emit_type_drop_part_unheld(EmitCtx *ctx, const Iron_Type *t) {
    /* An array of fixed size is not walked by the holds of a round
     * (emit_parts_hold_stmt): what lies in one is not held. */
    return lent_type_unkept(ctx, t, NULL, LENT_DROPS_UNHELD);
}

/* The same for an operation that is given a copy of what the value owns
 * (#3098): a lock and a channel are kept by the count the copy takes, and
 * only a file and what the code of an object answers for is not. */
bool emit_type_lent_code(EmitCtx *ctx, const Iron_Type *t) {
    return lent_type_unkept(ctx, t, NULL, LENT_CODE);
}

bool emit_impl_lent_code(EmitCtx *ctx, const Iron_IfaceImpl *im) {
    if (!im->is_alive || !im->decl) return false;
    if (im->decl->is_nocopy || od_has_block(ctx, im->decl, false, NULL, 0)) return true;
    return lent_fields_unkept(ctx, im->decl, NULL, LENT_CODE);
}

bool emit_impl_lent_unkept(EmitCtx *ctx, const Iron_IfaceImpl *im) {
    if (!im || !im->is_alive || !im->decl) return false;
    if (im->decl->is_nocopy || od_has_block(ctx, im->decl, false, NULL, 0)) return true;
    return lent_fields_unkept(ctx, im->decl, NULL, 0);
}

bool emit_iface_lent_takes(EmitCtx *ctx, const Iron_Type *it) {
    Iron_IfaceEntry *e = iface_entry_of(ctx, it);
    if (!e) return false;
    const char *ic = emit_mangle_name(e->iface_name, ctx->arena);
    ptrdiff_t known = shgeti(ctx->lent_takes, ic);
    /* An interface reached again while it is looked at lies behind one of
     * its own cells: a value cannot hold itself inline. */
    if (known >= 0) return ctx->lent_takes[known].value != 0;
    /* An interface takes when an implementor gives it something to take: a
     * cell of its own, or one of an interface value it holds. One that is
     * or holds an object declared `nocopy` is copied like the others
     * (#2971): it is the bytes that are copied, as they are for a small
     * one, and the cell is recorded for the operation (`_lent_cells`,
     * #2391, #2891), so a method that changes the object under it stops.
     * A part whose release runs code or gives a resource back (a `drop`
     * block, a lock, a channel, a file) is copied with the cell like the
     * rest, bytes only: the copy never runs the block, keeps a lock or a
     * channel by a count, and the cell it was made from is guarded while
     * the copy is read (`_lent_take`), as the bytes of a small variant are
     * (#2320, #2382). The value is read as it was in either layout. */
    shput(ctx->lent_takes, ic, 2);
    bool takes = false;
    for (int j = 0; j < e->impl_count && !takes; j++) {
        Iron_IfaceImpl *im = &e->impls[j];
        if (!im->is_alive || !im->decl) continue;
        takes = iface_variant_indirect(ctx, ic, im->type_name) || lent_fields_take(ctx, im->decl, 0);
    }
    shput(ctx->lent_takes, ic, takes ? 1 : 0);
    return takes;
}

bool emit_place_may_be_iface_ref(IronLIR_Func *fn, IronLIR_ValueId place) {
    IronLIR_Instr *d = place != IRON_LIR_VALUE_INVALID && place < (IronLIR_ValueId)arrlen(fn->value_table)
                       ? fn->value_table[place] : NULL;
    if (d && d->kind == IRON_LIR_LOAD)
        d = d->load.ptr < (IronLIR_ValueId)arrlen(fn->value_table) ? fn->value_table[d->load.ptr] : NULL;
    if (!d || d->kind != IRON_LIR_ALLOCA) return false;
    Iron_Type *t = d->alloca.alloc_type;
    if (!t || t->kind != IRON_TYPE_INTERFACE || !t->interface.decl) return false;
    if (d->alloca.source_param) return false;
    if (d->alloca.reference_param) return true;
    const Iron_CaptureEntry *cap = iron_lir_slot_capture(fn, d);
    return cap && cap->is_mutable && !cap->is_heap_handle;
}

bool emit_lent_value_takes(EmitCtx *ctx, const Iron_Type *t) {
    /* A value that owns a `Box` is lent through a pointer, to the kept
     * bytes where it is kept (#2319). */
    if (iron_lir_lent_by_copy(ctx->module, t)) return true;
    /* So is one that holds a part the keep does not keep, where its keep
     * yields the bytes (#2420; emit_settle_lent_holds asks for the guard). */
    if (iron_lir_lent_by_guarded_copy(ctx->module, t)) return true;
    return lent_type_takes(ctx, t, 0);
}

/* Is a value of type `t`, read from a copy of its bytes, more than the
 * lists it shares (#2876)? An object, an interface value, an enum and a
 * tuple have bytes of their own beside a list they own; a list, a map, a
 * set and a `Box` given on their own are read where they are and show
 * one state. An optional and an array of such values go by what they
 * hold. */
bool emit_type_lent_ranges(const Iron_Type *t) {
    for (int depth = 0; t && depth < 16; depth++) {
        if (t->kind == IRON_TYPE_NULLABLE) { t = t->nullable.inner; continue; }
        if (t->kind == IRON_TYPE_ARRAY) {
            if (t->array.size < 0 && !t->array.is_bounded) return false;
            t = t->array.elem;
            continue;
        }
        if (t->kind == IRON_TYPE_INTERFACE || t->kind == IRON_TYPE_ENUM || t->kind == IRON_TYPE_TUPLE)
            return true;
        if (t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name) return false;
        const char *n = t->object.decl->name;
        return strcmp(n, "Map") != 0 && strcmp(n, "Set") != 0 && !emit_field_is_box(t) &&
               !emit_resource_field_kind(t) && strcmp(n, "StringBuilder") != 0 &&
               strcmp(n, "FileHandle") != 0;
    }
    return false;
}

/* ── The types that can lie in recorded bytes (#2876) ────────────────────
 * The key of a type says what a place of it is, not how the backend
 * holds it: an object, an interface and an enum by their names, a list,
 * an array and a bounded vector by their element, a primitive by its
 * kind. Two types with one key are both asked about, which costs a test
 * and stops nothing. */
static void lent_type_key(Iron_StrBuf *sb, const Iron_Type *t, int depth) {
    /* (a key cut short would be one key for two types, and the second
     * would not be walked: lists fifteen deep lost their numbers) */
    if (!t || depth > 64) { iron_strbuf_appendf(sb, "?"); return; }
    switch ((int)t->kind) {
    case IRON_TYPE_OBJECT:
        iron_strbuf_appendf(sb, "O:%s", t->object.decl && t->object.decl->name ? t->object.decl->name : "?");
        /* (a `Box`, a map and a set are one declaration for every type
         * they hold: two of them are two types) */
        if (t->object.elem) {
            iron_strbuf_appendf(sb, "<");
            lent_type_key(sb, t->object.elem, depth + 1);
            if (t->object.elem2) {
                iron_strbuf_appendf(sb, ",");
                lent_type_key(sb, t->object.elem2, depth + 1);
            }
            iron_strbuf_appendf(sb, ">");
        }
        return;
    case IRON_TYPE_INTERFACE:
        iron_strbuf_appendf(sb, "I:%s", t->interface.decl && t->interface.decl->name ? t->interface.decl->name : "?");
        return;
    case IRON_TYPE_ENUM:
        iron_strbuf_appendf(sb, "E:%s", t->enu.decl && t->enu.decl->name ? t->enu.decl->name : "?");
        for (int i = 0; i < t->enu.type_arg_count; i++) {
            iron_strbuf_appendf(sb, i ? "," : "<");
            lent_type_key(sb, t->enu.type_args ? t->enu.type_args[i] : NULL, depth + 1);
        }
        if (t->enu.type_arg_count > 0) iron_strbuf_appendf(sb, ">");
        return;
    case IRON_TYPE_ARRAY:
        iron_strbuf_appendf(sb, t->array.size < 0 && !t->array.is_bounded ? "L[" : "A[");
        lent_type_key(sb, t->array.elem, depth + 1);
        iron_strbuf_appendf(sb, "]");
        return;
    case IRON_TYPE_NULLABLE:
        iron_strbuf_appendf(sb, "N[");
        lent_type_key(sb, t->nullable.inner, depth + 1);
        iron_strbuf_appendf(sb, "]");
        return;
    case IRON_TYPE_TUPLE:
        iron_strbuf_appendf(sb, "T[");
        for (int i = 0; i < t->tuple.elem_count; i++) {
            lent_type_key(sb, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL, depth + 1);
            iron_strbuf_appendf(sb, ",");
        }
        iron_strbuf_appendf(sb, "]");
        return;
    default:
        iron_strbuf_appendf(sb, "K%d", (int)t->kind);
        return;
    }
}

static bool lent_type_put(EmitCtx *ctx, const Iron_Type *t) {
    Iron_StrBuf key = iron_strbuf_create(64);
    lent_type_key(&key, t, 0);
    bool had = shgeti(ctx->lent_range_types, iron_strbuf_get(&key)) >= 0;
    if (!had) shput(ctx->lent_range_types, iron_arena_strdup(ctx->arena, iron_strbuf_get(&key), key.len), true);
    iron_strbuf_free(&key);
    return !had;
}

bool emit_lent_type_listed(EmitCtx *ctx, const Iron_Type *t) {
    if (ctx->lent_ranges_all || !t) return true;
    if (!ctx->lent_range_types) return false;
    /* What a pointer names: asked about by the type it points at. */
    if (t->kind == IRON_TYPE_PTR) return emit_lent_type_listed(ctx, t->ptr.pointee);
    Iron_StrBuf key = iron_strbuf_create(64);
    lent_type_key(&key, t, 0);
    bool had = shgeti(ctx->lent_range_types, iron_strbuf_get(&key)) >= 0;
    iron_strbuf_free(&key);
    return had;
}

static void lent_note_fields(EmitCtx *ctx, struct Iron_ObjectDecl *od, bool inside);

/* A place of type `t` lies in recorded bytes, and so does every place in
 * its own bytes: the fields of an object, the elements of an array of
 * fixed size or a bounded vector, the value of an optional, the elements
 * of a tuple, the payloads of an enum, the implementors of an interface.
 * The header of a list or a `Box` in it is such a place, and so are the
 * elements of the list and what the cell holds (emit_lent_deep records
 * them), and what a map lends of its values (lent_note_table). */
static void lent_note_inside(EmitCtx *ctx, const Iron_Type *t);

/* A map or a set in the value: the blocks its lent values own are
 * recorded (emit_lent_deep_table). The types of the values are noted
 * whole: a slot is not recorded, but the cell of an implementor or of a
 * payload is, and it holds one. */
static void lent_note_table(EmitCtx *ctx, const Iron_Type *t) {
    if (t->object.elem && iron_type_map_value_lends(t->object.elem))
        lent_note_inside(ctx, t->object.elem);
    if (t->object.elem2 && iron_type_map_value_lends(t->object.elem2))
        lent_note_inside(ctx, t->object.elem2);
}

static void lent_note_inside(EmitCtx *ctx, const Iron_Type *t) {
    if (!t) return;
    if (!lent_type_put(ctx, t)) return;
    switch ((int)t->kind) {
    case IRON_TYPE_OBJECT: {
        struct Iron_ObjectDecl *od = t->object.decl;
        if (!od || !od->name) { ctx->lent_ranges_all = true; return; }
        /* (what the cell of a `Box` in recorded bytes holds is recorded
         * too, emit_lent_deep) */
        if (emit_field_is_box(t)) {
            if (t->object.elem) lent_note_inside(ctx, t->object.elem);
            else ctx->lent_ranges_all = true;
            return;
        }
        if (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0) {
            lent_note_table(ctx, t);
            return;
        }
        if (emit_resource_field_kind(t) || strcmp(od->name, "FileHandle") == 0 ||
            strcmp(od->name, "StringBuilder") == 0)
            return;
        lent_note_fields(ctx, od, true);
        return;
    }
    case IRON_TYPE_INTERFACE: {
        Iron_IfaceEntry *e = t->interface.decl && ctx->iface_reg
                             ? iron_iface_lookup(ctx->iface_reg, t->interface.decl->name) : NULL;
        if (!e || e->library_abi) { ctx->lent_ranges_all = true; return; }
        for (int j = 0; j < e->impl_count; j++) {
            if (e->impls[j].type) lent_note_inside(ctx, e->impls[j].type);
            else if (e->impls[j].decl) lent_note_fields(ctx, e->impls[j].decl, true);
            /* (an implementor named by its declaration only: its key) */
            if (!e->impls[j].type && e->impls[j].type_name) {
                Iron_StrBuf key = iron_strbuf_create(64);
                iron_strbuf_appendf(&key, "O:%s", e->impls[j].type_name);
                if (shgeti(ctx->lent_range_types, iron_strbuf_get(&key)) < 0)
                    shput(ctx->lent_range_types, iron_arena_strdup(ctx->arena, iron_strbuf_get(&key), key.len), true);
                iron_strbuf_free(&key);
            }
        }
        return;
    }
    case IRON_TYPE_ENUM: {
        Iron_EnumDecl *ed = t->enu.decl;
        if (!ed) { ctx->lent_ranges_all = true; return; }
        for (int j = 0; ed->has_payloads && j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            for (int k = 0; k < ev->payload_count; k++)
                lent_note_inside(ctx, (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                                      ? t->enu.variant_payload_types[j][k] : NULL);
        }
        return;
    }
    case IRON_TYPE_ARRAY:
        /* (the elements of a list in recorded bytes are recorded too) */
        lent_note_inside(ctx, t->array.elem);
        return;
    case IRON_TYPE_NULLABLE:
        lent_note_inside(ctx, t->nullable.inner);
        return;
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            lent_note_inside(ctx, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL);
        return;
    default:
        return;
    }
}

/* What the keep of an operation that is given a value of type `t`
 * records: the walk of emit_lent_stmt, by type alone. The elements of
 * each list and the cell of each `Box` it finds are recorded bytes. */
static void lent_note_walk(EmitCtx *ctx, const Iron_Type *t) {
    if (!t) return;
    if (emit_field_is_owned_list(t)) {
        lent_note_inside(ctx, t->array.elem);
        return;
    }
    switch ((int)t->kind) {
    case IRON_TYPE_ARRAY:
        lent_note_walk(ctx, t->array.elem);
        return;
    case IRON_TYPE_NULLABLE:
        lent_note_walk(ctx, t->nullable.inner);
        return;
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            lent_note_walk(ctx, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL);
        return;
    case IRON_TYPE_ENUM: {
        Iron_EnumDecl *ed = t->enu.decl;
        if (!ed) { ctx->lent_ranges_all = true; return; }
        for (int j = 0; ed->has_payloads && j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            for (int k = 0; k < ev->payload_count; k++) {
                /* (a payload in a cell may be the enum itself, and what
                 * lies behind the cell is not walked) */
                if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] &&
                    t->enu.payload_is_boxed[j][k]) {
                    ctx->lent_ranges_all = true;
                    continue;
                }
                lent_note_walk(ctx, (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                                    ? t->enu.variant_payload_types[j][k] : NULL);
            }
        }
        return;
    }
    case IRON_TYPE_INTERFACE: {
        Iron_IfaceEntry *e = t->interface.decl && ctx->iface_reg
                             ? iron_iface_lookup(ctx->iface_reg, t->interface.decl->name) : NULL;
        if (!e || e->library_abi) { ctx->lent_ranges_all = true; return; }
        for (int j = 0; j < e->impl_count; j++) {
            if (e->impls[j].decl) lent_note_fields(ctx, e->impls[j].decl, false);
            else ctx->lent_ranges_all = true;
        }
        return;
    }
    case IRON_TYPE_OBJECT: {
        struct Iron_ObjectDecl *od = t->object.decl;
        if (!od || !od->name) { ctx->lent_ranges_all = true; return; }
        if (emit_field_is_box(t)) {
            if (t->object.elem) lent_note_inside(ctx, t->object.elem);
            else ctx->lent_ranges_all = true;
            return;
        }
        if (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0) {
            lent_note_table(ctx, t);
            return;
        }
        if (emit_resource_field_kind(t) || strcmp(od->name, "FileHandle") == 0 ||
            strcmp(od->name, "StringBuilder") == 0)
            return;
        lent_note_fields(ctx, od, false);
        return;
    }
    default:
        return;
    }
}

static void lent_note_fields(EmitCtx *ctx, struct Iron_ObjectDecl *od, bool inside) {
    for (int i = 0; od && i < od->field_count; i++) {
        Iron_Type *ft = emit_field_type((Iron_Field *)od->fields[i]);
        if (!ft) { ctx->lent_ranges_all = true; continue; }
        if (inside) lent_note_inside(ctx, ft);
        else lent_note_walk(ctx, ft);
    }
}

void emit_lent_ranges_note(EmitCtx *ctx, const Iron_Type *t) {
    lent_note_walk(ctx, t);
}

void emit_lent_value(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv, bool pin,
                     bool take) {
    emit_lent_stmt(ctx, sb, t, lv, pin, take, 0);
}

/* ── The copy an operation reads of an object declared `nocopy` (#2431) ──
 * A value that holds an interface value is lent as its bytes, and what it
 * owns is kept from them (`$lent_pin`). Where an implementor of that
 * interface is or holds an object declared `nocopy`, the bytes are a
 * second set of an object there is one of, as for an interface value lent
 * on its own (#2391): the implementor where each interface value in the
 * place keeps it inline is recorded for the operation (iron_lent_copy_guard
 * under the key of the guard), and a method that changes its receiver
 * there stops the program (IRON_LENT_CHANGE_CHECK). The walk is that of
 * emit_lent_stmt, over the place: `lv` names it, `key` the guard. An
 * implementor kept behind a pointer lies outside those bytes: its cell is
 * recorded (`_lent_cells`), so the program stops in either layout
 * (#2891). With `how` only the cells are written, with that guard: the
 * bytes `lv` lies in were recorded by the caller (#2972). */
static void emit_copy_guard_stmt(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv,
                                 const char *key, const char *how, int depth) {
    if (!t || !emit_type_lent_single(ctx, t)) return;
    size_t cap = strlen(lv) + 352;
    char *plv = (char *)malloc(cap);
    if (!plv) iron_oom_abort("emit_helpers.c:emit_copy_guard_stmt");
    if (emit_type_is_bvec(t)) {
        Iron_StrBuf body = iron_strbuf_create(64);
        snprintf(plv, cap, "%s.data[_g%d]", lv, depth);
        emit_copy_guard_stmt(ctx, &body, t->array.elem, plv, key, how, depth + 1);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        for (int64_t _g%d = 0; _g%d < %s.len; _g%d++) {\n%s        }\n",
                                depth, depth, lv, depth, iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    } else if (t->kind == IRON_TYPE_NULLABLE) {
        Iron_StrBuf body = iron_strbuf_create(64);
        snprintf(plv, cap, "%s.value", lv);
        emit_copy_guard_stmt(ctx, &body, t->nullable.inner, plv, key, how, depth + 1);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        if (%s.has_value) {\n%s        }\n", lv,
                                iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    } else if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++) {
            snprintf(plv, cap, "%s.v%d", lv, i);
            emit_copy_guard_stmt(ctx, sb, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL, plv,
                                 key, how, depth + 1);
        }
    } else if (t->kind == IRON_TYPE_ENUM) {
        Iron_EnumDecl *ed = t->enu.decl;
        if (ed && ed->has_payloads) {
            const char *mangled = emit_type_to_c((Iron_Type *)t, ctx);
            Iron_StrBuf arms = iron_strbuf_create(128);
            for (int j = 0; j < ed->variant_count; j++) {
                Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
                const char *variant_c = emit_c_user_identifier(ev->name, ctx->arena);
                Iron_StrBuf arm = iron_strbuf_create(64);
                for (int k = 0; k < ev->payload_count; k++) {
                    /* (what lies behind the cell of a boxed payload is
                     * read where it is) */
                    if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] &&
                        t->enu.payload_is_boxed[j][k])
                        continue;
                    Iron_Type *pt = (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                                    ? t->enu.variant_payload_types[j][k] : NULL;
                    if (!pt || pt->kind == IRON_TYPE_VOID) continue;
                    snprintf(plv, cap, "%s.data.%s._%d", lv, variant_c, k);
                    emit_copy_guard_stmt(ctx, &arm, pt, plv, key, how, depth + 1);
                }
                if (arm.len > 0)
                    iron_strbuf_appendf(&arms, "        case %s_TAG_%s:\n%s            break;\n",
                                        mangled, variant_c, iron_strbuf_get(&arm));
                iron_strbuf_free(&arm);
            }
            if (arms.len > 0)
                iron_strbuf_appendf(sb, "        switch (%s) {\n%s        default: break;\n        }\n",
                                    emit_enum_tag(ctx, t, lv), iron_strbuf_get(&arms));
            iron_strbuf_free(&arms);
        }
    } else if (t->kind == IRON_TYPE_INTERFACE) {
        if (!how)
            iron_strbuf_appendf(sb, "        iron_lent_copy_guard_in(%s, (const void *)&%s.data, sizeof(%s.data), &%s, %s);\n",
                                key, lv, lv, lv, emit_lent_parts_fn(ctx, t));
        /* A large implementor with such a part lies outside those bytes:
         * its cell is recorded as well (#2891). */
        if (emit_ensure_iface_lent_cells(ctx, t))
            iron_strbuf_appendf(sb, "        %s_lent_cells(%s, &%s, %s);\n",
                                emit_type_to_c((Iron_Type *)t, ctx), key, lv,
                                how ? how : "IRON_LENT_CELL_OPERATION");
    } else if (t->kind == IRON_TYPE_OBJECT && t->object.decl) {
        struct Iron_ObjectDecl *od = t->object.decl;
        if (od->is_nocopy) {
            if (!how)
            iron_strbuf_appendf(sb, "        iron_lent_copy_guard_object(%s, (const void *)&%s, sizeof(%s));\n",
                                key, lv, lv);
        } else {
            for (int i = 0; i < od->field_count; i++) {
                Iron_Field *f = (Iron_Field *)od->fields[i];
                Iron_Type *ft = emit_field_type(f);
                if (!ft || !f->name) continue;
                snprintf(plv, cap, "%s.%s", lv, emit_c_user_identifier(f->name, ctx->arena));
                emit_copy_guard_stmt(ctx, sb, ft, plv, key, how, depth + 1);
            }
        }
    }
    free(plv);
}

void emit_copy_guard_value(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv,
                           const char *key) {
    emit_copy_guard_stmt(ctx, sb, t, lv, key, NULL, 0);
}

/* `elem`: the glue of an element of a list of interface values lent to an
 * operation (#2033), `<Iface>_lent_pin_elem` / `_lent_unpin_elem`. The
 * operation is given a copy of a large implementor that the caller keeps
 * (emit_c.c, `$match_hold`), not the cell the element lies in, so what
 * the copy owns is walked like the fields of a small one. The operation
 * reads the key of that hold, so an interface value the element holds
 * that can lie behind a pointer is taken as well (#2088).
 * `take`: `<Iface>_lent_take` / `_lent_untake` (#2088, above). Every
 * implementor kept behind a pointer is copied, also one that is or holds an
 * object declared `nocopy` (#2971): the copy is bytes, runs nothing and is
 * read as the bytes of a small one are, and `_lent_cells` records the cell. */
static void ensure_iface_lent_glue(EmitCtx *ctx, const Iron_Type *it, bool take, bool elem) {
    Iron_IfaceEntry *e = iface_entry_of(ctx, it);
    if (!e) return;
    const char *ic = emit_mangle_name(e->iface_name, ctx->arena);
    char done[600];
    snprintf(done, sizeof(done), "%s%s", ic, elem ? "#elem" : take ? ":take" : "");
    for (int i = 0; i < (int)arrlen(ctx->emitted_lent); i++)
        if (strcmp(ctx->emitted_lent[i], done) == 0) return;
    char *name_copy = iron_arena_strdup(ctx->arena, done, strlen(done));
    if (!name_copy) iron_oom_abort("emit_helpers.c:emit_ensure_iface_lent_glue");
    arrput(ctx->emitted_lent, name_copy);
    /* A value in a cell may hold an interface value that holds this one:
     * the glue of that one is written first and calls this one. */
    if (take)
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "static void %s_lent_take(%s *self, int how);\nstatic void %s_lent_untake(%s *self);\n",
            ic, ic, ic, ic);
    /* One glue for every use: the pin of an operation. An interface value
     * held in a cell that is taken is taken with the guard of the one
     * that holds it (`how`); the glue of an element is that of an
     * operation. */
    const char *how = ctx->lent_take_how;
    ctx->lent_take_how = take ? "how" : "IRON_LENT_CELL_OPERATION";
    for (int pass = 0; pass < 2; pass++) {
        bool pin = pass == 0;
        /* Built aside: the glue of an interface value held in a field
         * lands in lifted_funcs first. */
        Iron_StrBuf body = iron_strbuf_create(256);
        for (int j = 0; j < e->impl_count; j++) {
            Iron_IfaceImpl *im = &e->impls[j];
            if (!im->is_alive || !im->decl) continue;
            const char *impl_c = emit_c_user_identifier(im->type_name, ctx->arena);
            Iron_StrBuf arm = iron_strbuf_create(64);
            char lv[300];
            if (iface_variant_indirect(ctx, ic, im->type_name) && elem) {
                snprintf(lv, sizeof(lv), "(*self->data.%s)", impl_c);
                emit_lent_fields(ctx, &arm, im->decl, lv, pin, true, 0);
            } else if (iface_variant_indirect(ctx, ic, im->type_name) && take) {
                const char *impl_t = emit_mangle_name(im->type_name, ctx->arena);
                Iron_StrBuf parts = iron_strbuf_create(64);
                snprintf(lv, sizeof(lv), "(*self->data.%s)", impl_c);
                emit_lent_fields(ctx, &parts, im->decl, lv, pin, true, 0);
                /* An implementor that is or holds a part the copy keeps by
                 * its bytes alone (an object with a `drop` block, a lock, a
                 * channel, a file): the cell the copy was made from is
                 * guarded for as long as the copy is read, keyed by the
                 * copy, as the bytes of a small variant are by the hold
                 * (#2320) or by the round (#2382). Releasing such a part
                 * there, or moving it out, or the whole cell where nothing
                 * parks the interface value, stops the program before
                 * anything of it is released (#2891). */
                bool guarded = emit_impl_lent_unkept(ctx, im);
                const char *live = guarded && pin ? emit_impl_round_live_fn(ctx, im) : NULL;
                if (pin)
                    iron_strbuf_appendf(&arm,
                        "        if (self->data.%s) {\n"
                        "            %s *_cell = (%s *)iron_mem_alloc(sizeof(%s));\n"
                        "            *_cell = *self->data.%s;\n"
                        "%s%s%s%s%s%s%s"
                        "            self->data.%s = _cell;\n%s        }\n",
                        impl_c, impl_t, impl_t, impl_t, impl_c,
                        guarded ? "            iron_lent_guard_cell_live((const void *)_cell, (const void *)self->data." : "",
                        guarded ? impl_c : "",
                        guarded ? ", sizeof(" : "",
                        guarded ? impl_t : "",
                        guarded ? "), how, (const void *)self, " : "",
                        !guarded ? "" : live ? live : "NULL",
                        guarded ? ");\n" : "",
                        impl_c, iron_strbuf_get(&parts));
                else
                    iron_strbuf_appendf(&arm,
                        "        if (self->data.%s) {\n%s%s%s%s"
                        "            iron_mem_free(self->data.%s);\n"
                        "            self->data.%s = NULL;\n        }\n",
                        impl_c, iron_strbuf_get(&parts),
                        guarded ? "            IRON_LENT_UNGUARD(self->data." : "",
                        guarded ? impl_c : "",
                        guarded ? ");\n" : "",
                        impl_c, impl_c);
                iron_strbuf_free(&parts);
            } else if (iface_variant_indirect(ctx, ic, im->type_name)) {
                iron_strbuf_appendf(&arm, "        %s((const void *)self->data.%s);\n",
                                    pin ? "iron_list_iter_pin" : "iron_list_iter_unpin", impl_c);
            } else {
                snprintf(lv, sizeof(lv), "self->data.%s", impl_c);
                emit_lent_fields(ctx, &arm, im->decl, lv, pin, take || elem, 0);
            }
            if (arm.len > 0)
                iron_strbuf_appendf(&body, "    case %s_TAG_%s:\n%s        break;\n", ic, impl_c,
                                    iron_strbuf_get(&arm));
            iron_strbuf_free(&arm);
        }
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "static void %s_lent_%s%s(%s *self%s) {\n%s"
            "    switch (self->tag) {\n%s    default:\n        break;\n    }\n}\n\n",
            ic, take ? (pin ? "take" : "untake") : (pin ? "pin" : "unpin"), elem ? "_elem" : "", ic,
            take && pin ? ", int how" : "", take && pin ? "    (void)how;\n" : "",
            iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    }
    ctx->lent_take_how = how;
}

void emit_ensure_iface_lent_glue(EmitCtx *ctx, const Iron_Type *it, bool take) {
    ensure_iface_lent_glue(ctx, it, take, false);
}

void emit_ensure_iface_lent_elem_glue(EmitCtx *ctx, const Iron_Type *it) {
    ensure_iface_lent_glue(ctx, it, false, true);
}

/* ── A value handed over in place of its copy (#2315) ────────────────────
 * A copy of a list holds exactly its elements: `capacity == count`, no
 * room asked for with spare() left pending, no buffer when it is empty.
 * A value that is handed over where the program wrote a copy (keep_move.c)
 * keeps the buffers it had, so `$adopt` on the slot of its bytes makes
 * every list in it read as the copy would: a push to it while it is pinned
 * stops the program in the build that hands over exactly where it stops in
 * the build that copies (`--debug`). The walk goes where the copy glue
 * goes: objects, tuples, optionals, vectors, enums (by tag, into a boxed
 * payload), interface values (into the cell of a large one) and the
 * elements of lists. A list kept in columns or with one buffer for each
 * implementor is cloned and freed: its elements have no one address.
 * Named types get a function each, since a type may hold itself. */
/* The types on the way down: an object or an interface by its declaration,
 * an enum by the name of its instance (`Opt[Opt[[Int]]]` holds another
 * `Opt`, not itself: enum_needs_glue). */
typedef struct {
    const void *decl[26];
    const char *name[26];
} AdoptSeen;

static bool adopt_needed(EmitCtx *ctx, const Iron_Type *t, AdoptSeen *seen, int depth) {
    if (!t) return false;
    if (depth >= 24) return true;
    switch ((int)t->kind) {
    case IRON_TYPE_ARRAY:
        if (emit_field_is_owned_list(t)) return true;
        return emit_type_is_bvec(t) && adopt_needed(ctx, t->array.elem, seen, depth);
    case IRON_TYPE_NULLABLE:
        return adopt_needed(ctx, t->nullable.inner, seen, depth);
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (t->tuple.elem_types && adopt_needed(ctx, t->tuple.elem_types[i], seen, depth))
                return true;
        return false;
    case IRON_TYPE_ENUM: {
        Iron_EnumDecl *ed = t->enu.decl;
        if (!ed || !ed->has_payloads || !t->enu.variant_payload_types) return false;
        const char *en = emit_type_to_c((Iron_Type *)t, ctx);
        for (int i = 0; i < depth; i++)
            if (seen->name[i] && strcmp(seen->name[i], en) == 0) return false;
        seen->decl[depth] = NULL;
        seen->name[depth] = en;
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            if (!ev || !t->enu.variant_payload_types[j]) continue;
            for (int k = 0; k < ev->payload_count; k++)
                if (adopt_needed(ctx, t->enu.variant_payload_types[j][k], seen, depth + 1))
                    return true;
        }
        return false;
    }
    case IRON_TYPE_INTERFACE: {
        Iron_IfaceEntry *e = iface_entry_of(ctx, t);
        if (!e) return false;
        for (int i = 0; i < depth; i++)
            if (seen->decl[i] == (const void *)e) return false;
        seen->decl[depth] = e;
        seen->name[depth] = NULL;
        for (int j = 0; j < e->impl_count; j++) {
            Iron_IfaceImpl *im = &e->impls[j];
            if (!im->is_alive || !im->decl) continue;
            Iron_Type ot = { .kind = IRON_TYPE_OBJECT };
            ot.object.decl = im->decl;
            if (adopt_needed(ctx, &ot, seen, depth + 1)) return true;
        }
        return false;
    }
    case IRON_TYPE_OBJECT: {
        struct Iron_ObjectDecl *od = t->object.decl;
        if (!od || !od->name || t->object.elem || emit_field_is_box(t) ||
            emit_resource_field_kind(t) || strcmp(od->name, "Map") == 0 ||
            strcmp(od->name, "Set") == 0 || strcmp(od->name, "FileHandle") == 0)
            return false;
        for (int i = 0; i < depth; i++)
            if (seen->decl[i] == (const void *)od) return false;
        seen->decl[depth] = od;
        seen->name[depth] = NULL;
        for (int i = 0; i < od->field_count; i++) {
            Iron_Field *f = (Iron_Field *)od->fields[i];
            if (f && adopt_needed(ctx, emit_field_type(f), seen, depth + 1)) return true;
        }
        return false;
    }
    default:
        return false;
    }
}

static bool adopt_type_needed(EmitCtx *ctx, const Iron_Type *t) {
    AdoptSeen seen = { { 0 }, { 0 } };
    return adopt_needed(ctx, t, &seen, 0);
}

static void adopt_stmt(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv,
                       int depth);

/* `<name>_adopt(<name> *self)` for an object, an enum or an interface
 * value. The prototype goes out before the body is built, so a type that
 * holds itself finds its own function declared. */
static const char *adopt_func(EmitCtx *ctx, const Iron_Type *t) {
    const char *tc = emit_type_to_c((Iron_Type *)t, ctx);
    for (int i = 0; i < (int)arrlen(ctx->emitted_adopt); i++)
        if (strcmp(ctx->emitted_adopt[i], tc) == 0) return tc;
    char *name_copy = iron_arena_strdup(ctx->arena, tc, strlen(tc));
    if (!name_copy) iron_oom_abort("emit_helpers.c:adopt_func");
    arrput(ctx->emitted_adopt, name_copy);
    iron_strbuf_appendf(&ctx->lifted_funcs, "static void %s_adopt(%s *self);\n", tc, tc);
    Iron_StrBuf body = iron_strbuf_create(256);
    if (t->kind == IRON_TYPE_OBJECT) {
        struct Iron_ObjectDecl *od = t->object.decl;
        for (int i = 0; i < od->field_count; i++) {
            Iron_Field *f = (Iron_Field *)od->fields[i];
            Iron_Type *ft = f ? emit_field_type(f) : NULL;
            if (!ft || !f->name) continue;
            const char *fc = emit_c_user_identifier(f->name, ctx->arena);
            size_t fcap = strlen(fc) + 16;
            char *flv = (char *)malloc(fcap);
            if (!flv) iron_oom_abort("emit_helpers.c:adopt_func");
            snprintf(flv, fcap, "self->%s", fc);
            adopt_stmt(ctx, &body, ft, flv, 0);
            free(flv);
        }
    } else if (t->kind == IRON_TYPE_ENUM) {
        Iron_EnumDecl *ed = t->enu.decl;
        Iron_StrBuf arms = iron_strbuf_create(128);
        for (int j = 0; j < ed->variant_count; j++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
            const char *variant_c = emit_c_user_identifier(ev->name, ctx->arena);
            size_t pcap = strlen(variant_c) + 64;
            char *plv = (char *)malloc(pcap);
            if (!plv) iron_oom_abort("emit_helpers.c:adopt_func");
            Iron_StrBuf arm = iron_strbuf_create(64);
            for (int k = 0; k < ev->payload_count; k++) {
                bool boxed = t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] &&
                             t->enu.payload_is_boxed[j][k];
                Iron_Type *pt = (t->enu.variant_payload_types && t->enu.variant_payload_types[j])
                                ? t->enu.variant_payload_types[j][k] : NULL;
                if (!pt || pt->kind == IRON_TYPE_VOID || !adopt_type_needed(ctx, pt)) continue;
                if (boxed) {
                    Iron_StrBuf in = iron_strbuf_create(64);
                    snprintf(plv, pcap, "(*self->data.%s._%d)", variant_c, k);
                    adopt_stmt(ctx, &in, pt, plv, 0);
                    if (in.len > 0)
                        iron_strbuf_appendf(&arm, "        if (self->data.%s._%d) {\n%s        }\n",
                                            variant_c, k, iron_strbuf_get(&in));
                    iron_strbuf_free(&in);
                } else {
                    snprintf(plv, pcap, "self->data.%s._%d", variant_c, k);
                    adopt_stmt(ctx, &arm, pt, plv, 0);
                }
            }
            if (arm.len > 0)
                iron_strbuf_appendf(&arms, "    case %s_TAG_%s:\n%s        break;\n", tc, variant_c,
                                    iron_strbuf_get(&arm));
            iron_strbuf_free(&arm);
            free(plv);
        }
        if (arms.len > 0)
            iron_strbuf_appendf(&body, "    switch (%s) {\n%s    default:\n        break;\n    }\n",
                                emit_enum_tag(ctx, t, "(*self)"), iron_strbuf_get(&arms));
        iron_strbuf_free(&arms);
    } else if (t->kind == IRON_TYPE_INTERFACE) {
        Iron_IfaceEntry *e = iface_entry_of(ctx, t);
        const char *ic = e ? emit_mangle_name(e->iface_name, ctx->arena) : tc;
        Iron_StrBuf arms = iron_strbuf_create(128);
        for (int j = 0; e && j < e->impl_count; j++) {
            Iron_IfaceImpl *im = &e->impls[j];
            if (!im->is_alive || !im->decl) continue;
            Iron_Type ot = { .kind = IRON_TYPE_OBJECT };
            ot.object.decl = im->decl;
            if (!adopt_type_needed(ctx, &ot)) continue;
            const char *impl_c = emit_c_user_identifier(im->type_name, ctx->arena);
            const char *oc = adopt_func(ctx, iron_type_make_object(ctx->arena, im->decl));
            if (iface_variant_indirect(ctx, ic, im->type_name))
                iron_strbuf_appendf(&arms,
                    "    case %s_TAG_%s:\n        if (self->data.%s) %s_adopt(self->data.%s);\n"
                    "        break;\n", ic, impl_c, impl_c, oc, impl_c);
            else
                iron_strbuf_appendf(&arms,
                    "    case %s_TAG_%s:\n        %s_adopt(&self->data.%s);\n        break;\n",
                    ic, impl_c, oc, impl_c);
        }
        if (arms.len > 0)
            iron_strbuf_appendf(&body, "    switch (self->tag) {\n%s    default:\n        break;\n    }\n",
                                iron_strbuf_get(&arms));
        iron_strbuf_free(&arms);
    }
    iron_strbuf_appendf(&ctx->lifted_funcs, "static void %s_adopt(%s *self) {\n    (void)self;\n%s}\n\n",
                        tc, tc, iron_strbuf_get(&body));
    iron_strbuf_free(&body);
    return tc;
}

static void adopt_stmt(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv,
                       int depth) {
    if (!t || depth > 24 || !adopt_type_needed(ctx, t)) return;
    size_t cap = strlen(lv) + 96;
    char *elv = (char *)malloc(cap);
    if (!elv) iron_oom_abort("emit_helpers.c:adopt_stmt");
    if (emit_field_is_owned_list(t)) {
        const char *lc = emit_type_to_c((Iron_Type *)t, ctx);
        bool split = t->array.elem && t->array.elem->kind == IRON_TYPE_INTERFACE &&
                     t->array.elem->interface.decl;
        if (split || emit_list_has_columns(ctx, t)) {
            iron_strbuf_appendf(sb, "        { %s _a%d = %s_clone(&%s); %s_free(&%s); %s = _a%d; }\n",
                                lc, depth, lc, lv, lc, lv, lv, depth);
        } else {
            Iron_StrBuf body = iron_strbuf_create(64);
            snprintf(elv, cap, "%s.items[_i%d]", lv, depth);
            adopt_stmt(ctx, &body, t->array.elem, elv, depth + 1);
            /* (An empty copy has no buffer: a pin of it pins nothing.) */
            iron_strbuf_appendf(sb, "        if (%s.count == 0) %s_free(&%s);\n"
                                    "        %s.capacity = %s.count;\n", lv, lc, lv, lv, lv);
            if (body.len > 0)
                iron_strbuf_appendf(sb, "        for (int64_t _i%d = 0; _i%d < %s.count; _i%d++) {\n%s        }\n",
                                    depth, depth, lv, depth, iron_strbuf_get(&body));
            iron_strbuf_free(&body);
        }
    } else if (emit_type_is_bvec(t)) {
        Iron_StrBuf body = iron_strbuf_create(64);
        snprintf(elv, cap, "%s.data[_i%d]", lv, depth);
        adopt_stmt(ctx, &body, t->array.elem, elv, depth + 1);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        for (int64_t _i%d = 0; _i%d < %s.len; _i%d++) {\n%s        }\n",
                                depth, depth, lv, depth, iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    } else if (t->kind == IRON_TYPE_NULLABLE) {
        Iron_StrBuf body = iron_strbuf_create(64);
        snprintf(elv, cap, "%s.value", lv);
        adopt_stmt(ctx, &body, t->nullable.inner, elv, depth + 1);
        if (body.len > 0)
            iron_strbuf_appendf(sb, "        if (%s.has_value) {\n%s        }\n", lv,
                                iron_strbuf_get(&body));
        iron_strbuf_free(&body);
    } else if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++) {
            snprintf(elv, cap, "%s.v%d", lv, i);
            adopt_stmt(ctx, sb, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL, elv, depth + 1);
        }
    } else if (t->kind == IRON_TYPE_ENUM || t->kind == IRON_TYPE_INTERFACE ||
               (t->kind == IRON_TYPE_OBJECT && t->object.decl)) {
        iron_strbuf_appendf(sb, "        %s_adopt(&%s);\n", adopt_func(ctx, t), lv);
    }
    free(elv);
}

void emit_adopt_value(EmitCtx *ctx, Iron_StrBuf *sb, const Iron_Type *t, const char *lv) {
    adopt_stmt(ctx, sb, t, lv, 0);
}

/* The statement that ends field `field_name_c` (of type `ft`) of `self`. */
static void emit_field_drop_stmt(EmitCtx *ctx, Iron_Type *ft, const char *field_name_c) {
    if (emit_type_is_rc_like(ft)) {
        emit_rc_field_op(&ctx->lifted_funcs, ft, field_name_c, true);
        return;
    }
    if (emit_type_is_string_like(ft)) {
        emit_string_field_op(&ctx->lifted_funcs, ft, field_name_c, true);
        return;
    }
    if (ft->kind == IRON_TYPE_FUNC) {
        iron_strbuf_appendf(&ctx->lifted_funcs, "    iron_closure_end(&self->%s);\n", field_name_c);
        return;
    }
    if (emit_field_is_owned_list(ft)) {
        iron_strbuf_appendf(&ctx->lifted_funcs, "    %s_free(&self->%s);\n",
                            emit_type_to_c(ft, ctx), field_name_c);
        return;
    }
    if (emit_field_is_box(ft)) {
        emit_ensure_box(ctx, ft->object.elem);
        iron_strbuf_appendf(&ctx->lifted_funcs, "    %s_free(&self->%s);\n",
                            emit_type_to_c(ft, ctx), field_name_c);
        return;
    }
    if (ft->kind == IRON_TYPE_INTERFACE) {
        if (iface_needs_glue(ctx, ft, false))
            iron_strbuf_appendf(&ctx->lifted_funcs, "    %s_drop(&self->%s);\n",
                                emit_type_to_c(ft, ctx), field_name_c);
        return;
    }
    if (emit_type_is_bvec(ft)) {
        if (bvec_needs_glue(ctx, ft, false))
            iron_strbuf_appendf(&ctx->lifted_funcs, "    %s_drop(&self->%s);\n",
                                emit_type_to_c(ft, ctx), field_name_c);
        return;
    }
    if (ft->kind == IRON_TYPE_NULLABLE) {
        if (optional_needs_glue(ctx, ft, false))
            iron_strbuf_appendf(&ctx->lifted_funcs, "    %s_drop(&self->%s);\n",
                                emit_type_to_c(ft, ctx), field_name_c);
        return;
    }
    if (ft->kind == IRON_TYPE_ENUM) {
        if (enum_needs_glue(ctx, ft, false))
            iron_strbuf_appendf(&ctx->lifted_funcs, "    %s_drop(&self->%s);\n",
                                emit_type_to_c(ft, ctx), field_name_c);
        return;
    }
    if (ft->kind == IRON_TYPE_TUPLE) {
        /* A tuple field owns its elements (#450). */
        if (tuple_needs_glue(ctx, ft, false))
            iron_strbuf_appendf(&ctx->lifted_funcs, "    %s_drop(&self->%s);\n",
                                emit_type_to_c(ft, ctx), field_name_c);
        return;
    }
    const char *resource = emit_resource_field_kind(ft);
    if (resource && strcmp(resource, "Arena") == 0) {
        iron_strbuf_appendf(&ctx->lifted_funcs, "    iron_arena_rt_destroy(self->%s);\n",
                            field_name_c);
        return;
    }
    if (resource) {
        (void)emit_type_to_c(ft, ctx);   /* seats the resource's helpers */
        iron_strbuf_appendf(&ctx->lifted_funcs, "    Iron_%s_%s_destroy(&self->%s);\n",
                            resource, emit_elem_c_escaped(ctx, ft->object.elem), field_name_c);
        return;
    }
    if (ft->kind != IRON_TYPE_OBJECT || !ft->object.decl) return;
    struct Iron_ObjectDecl *field_od = ft->object.decl;
    if (od_needs_drop(ctx, field_od)) {
        const char *field_c_name = emit_type_to_c(ft, ctx);
        /* Phase 24 DROP-04 (Plan 24-03): the field's drop function sets
         * iron_in_destructor=true internally (emit_func_body prologue).
         * No call-site wrap needed — just invoke the synthesized drop. */
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "    %s_drop(&self->%s);\n",
            field_c_name, field_name_c);
    }
}

void emit_ensure_drop(EmitCtx *ctx, const char *obj_c_name,
                      struct Iron_ObjectDecl *od) {
    if (!ctx || !obj_c_name || !od) return;
    if (od->name && (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0))
        return;   /* <Iron_Map_K_V>_drop comes with the table (emit_ensure_hash) */
    if (od->name && strcmp(od->name, "FileHandle") == 0) {
        emit_ensure_filehandle(ctx);   /* defines Iron_FileHandle_drop */
        return;
    }

    /* Dedupe: guard against double-synthesis (and self-referential loops) */
    for (int i = 0; i < (int)arrlen(ctx->emitted_drops); i++) {
        if (strcmp(ctx->emitted_drops[i], obj_c_name) == 0) return;
    }
    char *name_copy = iron_arena_strdup(ctx->arena, obj_c_name, strlen(obj_c_name));
    if (!name_copy) iron_oom_abort("emit_helpers.c:emit_ensure_drop name_copy");
    arrput(ctx->emitted_drops, name_copy);

    /* Recurse for field types with drop blocks so inner destructors land first
     * (forward-declaration safety — lifted_funcs ordering, Pitfall 3).
     * Check via od_has_drop_lir — methods are LIR top-level functions, NOT od->methods. */
    for (int i = 0; i < od->field_count; i++) {
        Iron_Type *ft = emit_field_type((Iron_Field *)od->fields[i]);
        /* What the type of the field brings with it comes now, not while
         * the function is being written: the glue of a `Box[B]` whose B
         * holds a `Box` of this type (#2868). */
        if (ft) (void)emit_type_to_c(ft, ctx);
        if (ft && ft->kind == IRON_TYPE_INTERFACE) {
            emit_ensure_iface_glue(ctx, ft, true);
            continue;
        }
        if (emit_type_is_bvec(ft)) {
            emit_ensure_bvec_glue(ctx, ft, true);
            continue;
        }
        if (ft && ft->kind == IRON_TYPE_NULLABLE) {
            emit_ensure_optional_glue(ctx, ft, true);
            continue;
        }
        if (ft && ft->kind == IRON_TYPE_TUPLE) {
            emit_ensure_tuple_glue(ctx, ft, true);
            continue;
        }
        if (!ft || ft->kind != IRON_TYPE_OBJECT || !ft->object.decl) continue;
        struct Iron_ObjectDecl *field_od = ft->object.decl;
        if (od_needs_drop(ctx, field_od)) {
            const char *field_c_name = emit_type_to_c(ft, ctx);
            emit_ensure_drop(ctx, field_c_name, field_od);
        }
    }

    /* The code of the block while the globals are released (#2831), in a
     * function of its own: <TypeName>_drop keeps no frame for it. */
    char block_name[256];
    IronLIR_Func *block_fn = od->name && build_drop_lir_name(od->name, block_name, sizeof(block_name))
        ? emit_find_ir_func(ctx, block_name) : NULL;
    if (block_fn)
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "static IRON_COLD_FN void %s_drop_code(%s *self) {\n"
            "    IronEndingRange outer = iron_ending_range((IronEndingRange){ 0, 0 });\n"
            "    %s(self);\n"
            "    (void)iron_ending_range(outer);\n}\n",
            obj_c_name, obj_c_name, emit_resolve_func_c_name(ctx, block_name));

    /* Synthesize <TypeName>_drop into ctx->lifted_funcs (Pitfall 3 — NOT struct_bodies) */
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "/* Phase 24 DROP-01: destructor for %s — static-type dispatch (DROP-03) */\n"
        "/* Phase 26 POL-06: static dispatch via <TypeName>_rc_drop symbol -- "
        "synthesized by emit_ensure_rc_drop in Plan 26-03; called by "
        "iron_rc_release on refcount == 0. */\n"
        "static void %s_drop(%s *self) {\n"
        "    if (!self) return;\n",
        obj_c_name, obj_c_name, obj_c_name);
    /* (noted while its glue runs code of the program, #2805) */
    bool noted = iron_lir_object_drop_runs_code(ctx->module, od);
    if (noted)
        iron_strbuf_appendf(&ctx->lifted_funcs, "    IRON_ENDING_ENTER(self, \"%s\");\n", obj_c_name);

    /* B4 fix: emit user drop body inline by calling the compiled LIR method.
     * Build the LIR mangled name (hir_lower.c: lowercase first word + "_drop"),
     * resolve to the C function name, and emit a call if the function exists.
     * The marker comment is required for acceptance grep
     * (grep -c 'user drop body lowered' src/lir/emit_helpers.c >= 1). */
    {
        char lir_name[256];
        if (od->name && build_drop_lir_name(od->name, lir_name, sizeof(lir_name))) {
            IronLIR_Func *lir_fn = emit_find_ir_func(ctx, lir_name);
            if (lir_fn) {
                /* An operation that was given a copy of the bytes of this
                 * object, inside a value it was lent, is still running:
                 * the `drop` block does not run under it (#2320). */
                iron_strbuf_appendf(&ctx->lifted_funcs,
                    "    IRON_LENT_GUARD_CHECK(self, sizeof(*self));\n");
                iron_strbuf_appendf(&ctx->lifted_funcs,
                    "    /* user drop body lowered: %s (Phase 24 DROP-01 / B4) */\n",
                    obj_c_name);
                const char *c_func = emit_resolve_func_c_name(ctx, lir_name);
                iron_strbuf_appendf(&ctx->lifted_funcs,
                    "    if (__builtin_expect(IRON_ENDING_ANY(), 0)) %s_drop_code(self);\n    else %s(self);\n",
                    obj_c_name, c_func);
            }
        }
    }

    /* Field destructors REVERSE declaration order (Pitfall 6 + DROP-02).
     * Check via od_has_drop_lir — methods are LIR functions, NOT od->methods. */
    for (int i = od->field_count - 1; i >= 0; i--) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        Iron_Type *ft = emit_field_type(f);
        if (!ft || !f->name) continue;
        const char *field_name_c = emit_c_user_identifier(f->name, ctx->arena);
        size_t before = ctx->lifted_funcs.len;
        emit_field_drop_stmt(ctx, ft, field_name_c);
        /* A field that ends later may run code that can still name this one
         * (a global at the end of the program): it finds nothing there. */
        bool later = false;
        for (int j = i - 1; j >= 0 && !later; j--)
            later = iron_lir_drop_runs_code(ctx->module, emit_field_type((Iron_Field *)od->fields[j]));
        if (later && ctx->lifted_funcs.len > before) {
            size_t cap = strlen(field_name_c) + 8;
            char *lv = (char *)malloc(cap);
            if (!lv) iron_oom_abort("emit_helpers.c:emit_drop_body");
            snprintf(lv, cap, "self->%s", field_name_c);
            emit_part_left(ctx, &ctx->lifted_funcs, ft, lv);
            free(lv);
        }
    }
    if (noted) iron_strbuf_appendf(&ctx->lifted_funcs, "    IRON_ENDING_LEAVE();\n");
    iron_strbuf_appendf(&ctx->lifted_funcs, "}\n\n");
}

/* Phase 26 POL-06 (Plan 26-03): does this object type have any drop need
 * (user drop body OR any field with its own drop)?
 *
 * Mirrors emit_ensure_rc_drop's drop-need check so emit_c.c IRON_LIR_RC_ALLOC
 * can decide whether to pass <TypeName>_rc_drop or NULL as drop_fn. Anti-Pattern
 * 4 (RESEARCH:251): types without drop need pass NULL — iron_rc_release just
 * frees the block. */
bool od_has_rc_drop_need(EmitCtx *ctx, struct Iron_ObjectDecl *od) {
    if (!ctx || !od) return false;
    return od_needs_drop(ctx, od);
}

/* Phase 26 POL-06 (Plan 26-03): synthesize <TypeName>_rc_drop trampoline.
 *
 * Emits a void*-signature wrapper around the Phase 24 <TypeName>_drop helper:
 *   static void <TypeName>_rc_drop(void *self_void) {
 *       <TypeName>_drop((<TypeName> *)self_void);
 *   }
 *
 * The trampoline goes into ctx->lifted_funcs (NOT struct_bodies, Pitfall 3).
 * Iron_RcHeader.drop_fn stores this function pointer; iron_rc_release invokes
 * it on the last-reference path before freeing the block (drop chain order:
 * user drop -> field destructors reverse-decl -> free, all inherited from
 * Phase 24 _drop machinery).
 *
 * Only emits when the type has drop need (od_has_rc_drop_need). For pure-data
 * rc types, the caller passes NULL drop_fn at iron_rc_alloc time.
 *
 * Dedup via ctx->emitted_rc_drops (mirrors Phase 24 emitted_drops). */
void emit_ensure_rc_drop(EmitCtx *ctx, const char *obj_c_name,
                          const Iron_Type *t) {
    struct Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    if (!ctx || !obj_c_name || !od) return;
    if (!od_has_rc_drop_need(ctx, od)) return;

    /* Dedup */
    for (int i = 0; i < (int)arrlen(ctx->emitted_rc_drops); i++) {
        if (strcmp(ctx->emitted_rc_drops[i], obj_c_name) == 0) return;
    }
    char *name_copy = iron_arena_strdup(ctx->arena, obj_c_name, strlen(obj_c_name));
    if (!name_copy) iron_oom_abort("emit_helpers.c:emit_ensure_rc_drop name_copy");
    arrput(ctx->emitted_rc_drops, name_copy);

    /* Ensure the Phase 24 <TypeName>_drop exists (trampoline calls into it) */
    emit_ensure_drop(ctx, obj_c_name, od);

    /* Synthesize the trampoline into ctx->lifted_funcs */
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "/* Phase 26 POL-06 (Plan 26-03): rc drop trampoline for %s.\n"
        " * Iron_RcHeader.drop_fn stores this; iron_rc_release calls it\n"
        " * on last reference (before freeing the block). Delegates to\n"
        " * the Phase 24 <TypeName>_drop machinery: user drop body ->\n"
        " * field destructors reverse-decl -> free. */\n", obj_c_name);
    char name[320], body[640], lv[320];
    int n = snprintf(name, sizeof(name), "%s_rc_drop", obj_c_name);
    int bn = snprintf(body, sizeof(body), "    %s_drop((%s *)self_void);\n", obj_c_name, obj_c_name);
    int ln = snprintf(lv, sizeof(lv), "(*(%s *)self_void)", obj_c_name);
    if (n < 0 || (size_t)n >= sizeof(name) || bn < 0 || (size_t)bn >= sizeof(body) ||
        ln < 0 || (size_t)ln >= sizeof(lv))
        iron_oom_abort("emit_ensure_rc_drop: the name of the object is too long");
    emit_shared_cell_drop(ctx, name, body, t, lv);
}

/* Synthesize a shallow copy function for an object type.
 * Emits `static void <TypeName>_copy(<TypeName> *dest, const <TypeName> *src)`
 * into ctx->lifted_funcs. Dedupes via ctx->emitted_copies.
 * No-op when od->is_nocopy (Pitfall 5). Per-field copy hooks call
 * <FieldType>_copy for fields whose has_user_copy_transitive is true (I8). */
void emit_ensure_copy(EmitCtx *ctx, const char *obj_c_name,
                      struct Iron_ObjectDecl *od) {
    if (!ctx || !obj_c_name || !od) return;
    if (od->is_nocopy) return;  /* Pitfall 5: no _copy synthesized for nocopy types */

    /* Dedupe */
    for (int i = 0; i < (int)arrlen(ctx->emitted_copies); i++) {
        if (strcmp(ctx->emitted_copies[i], obj_c_name) == 0) return;
    }
    char *name_copy = iron_arena_strdup(ctx->arena, obj_c_name, strlen(obj_c_name));
    if (!name_copy) iron_oom_abort("emit_helpers.c:emit_ensure_copy name_copy");
    arrput(ctx->emitted_copies, name_copy);

    /* Recurse for field types that have user copy hooks */
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        if (!f || !f->field_type_cached) continue;
        Iron_Type *ft = f->field_type_cached;
        if (!ft->has_user_copy_cached || !ft->has_user_copy_transitive) continue;
        if (ft->kind != IRON_TYPE_OBJECT || !ft->object.decl) continue;
        const char *field_c_name = emit_type_to_c(ft, ctx);
        emit_ensure_copy(ctx, field_c_name, ft->object.decl);
    }

    iron_strbuf_appendf(&ctx->lifted_funcs,
        "/* Phase 24 DROP-06: shallow memberwise copy for %s */\n"
        "static void %s_copy(%s *dest, const %s *src) {\n"
        "    if (!dest || !src) return;\n"
        "    *dest = *src;\n",
        obj_c_name, obj_c_name, obj_c_name, obj_c_name);

    /* Per-field copy hooks — read cached field directly (I8 fix) */
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        if (!f || !f->field_type_cached) continue;
        Iron_Type *ft = f->field_type_cached;
        if (!ft->has_user_copy_cached || !ft->has_user_copy_transitive) continue;
        const char *field_c_name = emit_type_to_c(ft, ctx);
        const char *field_name_c = emit_c_user_identifier(f->name, ctx->arena);
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "    %s_copy(&dest->%s, &src->%s);\n",
            field_c_name, field_name_c, field_name_c);
    }
    iron_strbuf_appendf(&ctx->lifted_funcs, "}\n\n");
}

/* ── Cleanup ─────────────────────────────────────────────────────────────── */

/* A stage is in one chain at most, which owns the arguments read for it. */
void emit_fusion_chains_free(EmitCtx *ctx) {
    for (ptrdiff_t c = 0; c < arrlen(ctx->fusion_chains); c++) {
        FusionChain *chain = &ctx->fusion_chains[c];
        for (ptrdiff_t n = 0; n < arrlen(chain->nodes); n++) arrfree(chain->nodes[n].lambda_args);
        arrfree(chain->nodes);
        arrfree(chain->post_drops);
    }
    arrfree(ctx->fusion_chains);
}

void emit_ctx_cleanup(EmitCtx *ctx) {
    /* Free StrBuf sections */
    iron_strbuf_free(&ctx->includes);
    iron_strbuf_free(&ctx->forward_decls);
    iron_strbuf_free(&ctx->struct_bodies);
    iron_strbuf_free(&ctx->enum_defs);
    iron_strbuf_free(&ctx->global_consts);
    iron_strbuf_free(&ctx->prototypes);
    iron_strbuf_free(&ctx->lifted_funcs);
    iron_strbuf_free(&ctx->implementations);
    iron_strbuf_free(&ctx->main_wrapper);
    iron_strbuf_free(&ctx->debug_anchors);

    /* Free stb_ds maps and arrays */
    arrfree(ctx->emitted_optionals);
    shfree(ctx->literal_cache);
    arrfree(ctx->boxed_vids);
    shfree(ctx->cell_drop_fns);
    arrfree(ctx->emitted_tuples);
    arrfree(ctx->emitted_bvecs);
    arrfree(ctx->emitted_drops);
    arrfree(ctx->emitted_copies);
    arrfree(ctx->emitted_copy_fixups);
    arrfree(ctx->emitted_lent);
    shfree(ctx->lent_takes);
    hmfree(ctx->lent_part_decls);
    ctx->lent_parts_walked = false;
    arrfree(ctx->emitted_adopt);
    arrfree(ctx->emitted_rc_lists);
    arrfree(ctx->emitted_boxes);  /* Phase 25 UNCK-01/02 (Plan 25-02) */
    arrfree(ctx->emitted_rc_drops);  /* Phase 26 POL-06 (Plan 26-03) */
    arrfree(ctx->emitted_env_drops); /* Phase 26 OQ-03 (Plan 26-03) */
    arrfree(ctx->pending_tables);   /* (emptied by the flush of each) */
    arrfree(ctx->pending_bodies);
    arrfree(ctx->emitted_mutexes);
    arrfree(ctx->emitted_channels);
    arrfree(ctx->emitted_rwlocks);
    arrfree(ctx->emitted_hashes);
    arrfree(ctx->emitted_hash_lists);
    shfree(ctx->emitted_unions);
    shfree(ctx->emitted_split_structs);
    shfree(ctx->emitted_mono_list_types);
    hmfree(ctx->lent_change_sites);
    hmfree(ctx->lent_param_scans);
    shfree(ctx->lent_range_types);
    hmfree(ctx->capture_alias_map);
    hmfree(ctx->assert_texts);
    hmfree(ctx->fusion_dead);
    shfree(ctx->mono_registry);
    hmfree(ctx->param_alias_ids);
    hmfree(ctx->phi_hoisted);
    hmfree(ctx->split_collection_ids);
    shfree(ctx->indirect_variants);
    shfree(ctx->emitted_unions);
    shfree(ctx->emitted_structs);
    shfree(ctx->layout_overrides);
    shfree(ctx->iface_unordered_lit);
    shfree(ctx->iface_ordered_lit);
    shfree(ctx->iface_order_used);
    iron_layout_free(&ctx->layout);
    shfree(ctx->reduced_storage_types);
    shfree(ctx->iface_elem_assigned);
    shfree(ctx->iface_elem_lent);
    shfree(ctx->iface_elem_viewed);
    shfree(ctx->iface_elem_held);
    shfree(ctx->iface_elem_round);
    hmfree(ctx->view_place_only);
    hmfree(ctx->round_var_elements);
    hmfree(ctx->round_slots);
    hmfree(ctx->held_split_keys);
    hmfree(ctx->held_ref_keys);
    shfree(ctx->soa_types);
    shfree(ctx->soa_object_types);
    shfree(ctx->native_rows);
    shfree(ctx->rows_only);
    arrfree(ctx->soa_borrows);
    hmfree(ctx->dyn_fill_sites);
    /* Fusion chain cleanup */
    emit_fusion_chains_free(ctx);
    hmfree(ctx->fusion_chain_member);
    hmfree(ctx->fusion_chain_position);
    iron_lir_fusion_safety_free(ctx->fusion_safety);
    if (ctx->call_summaries_made)
        iron_lir_func_summaries_free((IronLIR_FuncSummaryEntry *)ctx->call_summaries);
    hmfree(ctx->self_calls);
    ctx->fusion_safety = NULL;
    hmfree(ctx->monomorphic_collections);
    shfree(ctx->specialization_registry);
    iron_vr_free(&ctx->value_range);

    /* Per-function residuals (may already be freed, but safe to call on NULL) */
    hmfree(ctx->adt_boxed_allocas);
    hmfree(ctx->boxed_early);
    hmfree(ctx->cell_named);
    hmfree(ctx->texts_in_place);
    shfree(ctx->text_funcs);
    iron_lir_shared_change_free(ctx->text_changes);
}

/* ── Map[K, V] / Set[T] hash tables (#193) ──────────────────────────────── */

/* The C name of method `method` of a key object. The method lowering in
 * hir_to_lir.c lowercases the type name up to its first `_`, so an instance
 * of a generic key object keeps its type arguments as they are
 * (`Iron_tagged__String_hash`; lowercasing them all named an undefined
 * `Iron_tagged__string_hash`). */
static const char *hash_method_name(EmitCtx *ctx, const char *type_name, const char *method) {
    size_t cap = strlen(type_name) + strlen(method) + 2;
    char *buf = (char *)iron_arena_alloc(ctx->arena, cap, 1);
    if (!buf) iron_oom_abort("emit_helpers.c:hash_method_name");
    snprintf(buf, cap, "%s_%s", type_name, method);
    for (size_t i = 0; buf[i] && buf[i] != '_'; i++)
        if (buf[i] >= 'A' && buf[i] <= 'Z') buf[i] = (char)(buf[i] + ('a' - 'A'));
    return emit_mangle_func_name(buf, ctx->arena);
}

/* The interface `Hashable`, the one interface type that is a key type. */
static bool hash_key_is_hashable_iface(const Iron_Type *k) {
    return k && k->kind == IRON_TYPE_INTERFACE && k->interface.decl &&
           k->interface.decl->name && strcmp(k->interface.decl->name, "Hashable") == 0;
}

/* A key's hash() and equals() take self through a const pointer when it
 * holds a nocopy part (a nocopy object, or one with a Box field): such a
 * receiver is lent, not copied (#1333). */
static bool hash_self_lent(const Iron_Type *k) {
    return iron_type_lent_part(k) != NULL;
}

/* The hash expression for a key of type k held at `*k`. NULL when the type
 * cannot be a key (the type checker enforces Hashable, so this is only
 * reached for the kinds it admits). */
static const char *hash_key_expr(EmitCtx *ctx, const Iron_Type *k, Iron_StrBuf *protos) {
    switch ((int)k->kind) {
        case IRON_TYPE_INT: case IRON_TYPE_INT8: case IRON_TYPE_INT16:
        case IRON_TYPE_INT32: case IRON_TYPE_INT64:
        case IRON_TYPE_UINT: case IRON_TYPE_UINT8: case IRON_TYPE_UINT16:
        case IRON_TYPE_UINT32: case IRON_TYPE_UINT64:
        case IRON_TYPE_BOOL:
            return "iron_hash_u64((uint64_t)*k)";
        case IRON_TYPE_FLOAT: case IRON_TYPE_FLOAT32: case IRON_TYPE_FLOAT64:
            return "iron_hash_f64((double)*k)";
        case IRON_TYPE_STRING:
            return "iron_string_hash(k)";
        case IRON_TYPE_OBJECT: {
            if (!k->object.decl || !k->object.decl->name) return NULL;
            const char *tc = emit_type_to_c(k, ctx);
            const char *hash_c = hash_method_name(ctx, k->object.decl->name, "hash");
            bool lent = hash_self_lent(k);
            Iron_StrBuf sb = iron_strbuf_create(96);
            iron_strbuf_appendf(protos, "int64_t %s(%s%s self);\n", hash_c, tc,
                                lent ? " const *" : "");
            iron_strbuf_appendf(&sb, "iron_hash_u64((uint64_t)%s(%sk))", hash_c,
                                lent ? "" : "*");
            const char *r = iron_arena_strdup(ctx->arena, iron_strbuf_get(&sb), sb.len);
            iron_strbuf_free(&sb);
            return r;
        }
        case IRON_TYPE_INTERFACE:
            /* A `Hashable` key (#1214): through the hash() dispatcher,
             * declared with the dispatchers in the prototypes. */
            if (hash_key_is_hashable_iface(k))
                return "iron_hash_u64((uint64_t)Iron__iron_dispatch8_Hashable_hash(*k))";
            return NULL;
        default: return NULL;
    }
}

/* Key equality of `*a` and `*b`. User objects go through their Hashable
 * `equals(other: Hashable)`, which takes the interface box. */
static const char *hash_key_eq_expr(EmitCtx *ctx, const Iron_Type *k, Iron_StrBuf *protos) {
    if (k->kind == IRON_TYPE_STRING) return "iron_string_equals(a, b)";
    /* A `Hashable` key (#1214): keys of two concrete types are never
     * equal, and an implementor's equals sees only its own type. */
    if (hash_key_is_hashable_iface(k))
        return "((a->tag & ~IRON_IFACE_REF) == (b->tag & ~IRON_IFACE_REF) && "
               "Iron__iron_dispatch8_Hashable_equals(*a, *b))";
    if (k->kind == IRON_TYPE_INTERFACE) return NULL;
    if (k->kind != IRON_TYPE_OBJECT) return "(*a == *b)";
    if (!k->object.decl || !k->object.decl->name) return NULL;
    const char *tc = emit_type_to_c(k, ctx);
    const char *name = k->object.decl->name;
    const char *equals_c = hash_method_name(ctx, name, "equals");
    /* A key type the program never constructs (a `Counter[Pt]()` whose
     * table stays empty): its Hashable conversion is not emitted (dead
     * implementor), so the comparison, which can never run, must not
     * name it (undefined Iron_Hashable_from_Pt at link time). */
    if (ctx->iface_reg) {
        Iron_IfaceEntry *he = iron_iface_lookup(ctx->iface_reg, "Hashable");
        bool alive = false;
        for (int j = 0; he && j < he->impl_count; j++)
            if (he->impls[j].is_alive && strcmp(he->impls[j].type_name, name) == 0)
                alive = true;
        if (he && !alive) return "((void)a, (void)b, false)";
    }
    char ikey[512];
    snprintf(ikey, sizeof(ikey), "Iron_Hashable:%s", name);
    bool indirect = ctx->indirect_variants && shgeti(ctx->indirect_variants, ikey) >= 0;
    bool lent = hash_self_lent(k);
    const char *self_arg = lent ? "a" : "*a";
    iron_strbuf_appendf(protos,
        "bool %s(%s%s self, Iron_Hashable other);\n"
        "static inline Iron_Hashable Iron_Hashable_from_%s(%s val);\n",
        equals_c, tc, lent ? " const *" : "", name, tc);
    Iron_StrBuf sb = iron_strbuf_create(160);
    if (indirect)
        iron_strbuf_appendf(&sb,
            "({ Iron_Hashable _hb = Iron_Hashable_from_%s(*b); bool _r = %s(%s, _hb); "
            "iron_mem_free(_hb.data.%s); _r; })", name, equals_c, self_arg, name);
    else
        iron_strbuf_appendf(&sb, "%s(%s, Iron_Hashable_from_%s(*b))", equals_c, self_arg,
                            name);
    const char *r = iron_arena_strdup(ctx->arena, iron_strbuf_get(&sb), sb.len);
    iron_strbuf_free(&sb);
    return r;
}

/* Prototypes the inline table helpers need for an element type whose
 * lifecycle glue is defined later in the file (lifted_funcs). */
static void hash_elem_protos(EmitCtx *ctx, const Iron_Type *t, Iron_StrBuf *protos) {
    if (!t) return;
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl) {
        const char *tc = emit_type_to_c(t, ctx);
        if (od_needs_copy_fixup(ctx, t->object.decl))
            iron_strbuf_appendf(protos, "static void %s_copied(%s *self);\n", tc, tc);
        if (od_needs_drop(ctx, t->object.decl))
            iron_strbuf_appendf(protos, "static void %s_drop(%s *self);\n", tc, tc);
    }
    /* An interface value: its glue switches over the implementors and is
     * emitted with the lifted functions as well. */
    if (t->kind == IRON_TYPE_INTERFACE && t->interface.decl) {
        const char *tc = emit_type_to_c(t, ctx);
        if (iface_needs_glue(ctx, t, true))
            iron_strbuf_appendf(protos, "static void %s_copied(%s *self);\n", tc, tc);
        if (iface_needs_glue(ctx, t, false))
            iron_strbuf_appendf(protos, "static void %s_drop(%s *self);\n", tc, tc);
    }
    /* A `T?` value (#289): its optional glue is emitted with the lifted
     * functions too. */
    if (t->kind == IRON_TYPE_NULLABLE) {
        const char *tc = emit_type_to_c(t, ctx);
        if (optional_needs_glue(ctx, t, true))
            iron_strbuf_appendf(protos, "static void %s_copied(%s *self);\n", tc, tc);
        if (optional_needs_glue(ctx, t, false))
            iron_strbuf_appendf(protos, "static void %s_drop(%s *self);\n", tc, tc);
    }
    /* A vector value (`Map[String, [String; 2]]`): its glue is emitted with
     * the lifted functions as well. */
    if (emit_type_is_bvec(t)) {
        const char *tc = emit_type_to_c(t, ctx);
        if (bvec_needs_glue(ctx, t, true))
            iron_strbuf_appendf(protos, "static void %s_copied(%s *self);\n", tc, tc);
        if (bvec_needs_glue(ctx, t, false))
            iron_strbuf_appendf(protos, "static void %s_drop(%s *self);\n", tc, tc);
    }
    /* A tuple value (#450): its glue is emitted with the lifted functions
     * as well (`Map[String, (Int, func(Int) -> Int)]`). */
    if (t->kind == IRON_TYPE_TUPLE) {
        const char *tc = emit_type_to_c(t, ctx);
        if (tuple_needs_glue(ctx, t, true))
            iron_strbuf_appendf(protos, "static void %s_copied(%s *self);\n", tc, tc);
        if (tuple_needs_glue(ctx, t, false))
            iron_strbuf_appendf(protos, "static void %s_drop(%s *self);\n", tc, tc);
    }
}

/* What the functions of a table wait for: the interfaces its key or value
 * holds whose union is not emitted yet (the table is named by an implementor
 * of one of them, #1281), and the object or enum it stores whose struct is
 * not (a table of its holder's own type, #2613). They take the values by
 * size. A list only points to its objects and enums. */
static void hash_waiting_ifaces(EmitCtx *ctx, const Iron_Type *t, const char ***out, int depth,
                                bool in_list) {
    if (!t || depth > 12) return;
    if (t->kind == IRON_TYPE_NULLABLE) {
        hash_waiting_ifaces(ctx, t->nullable.inner, out, depth + 1, in_list);
    } else if (t->kind == IRON_TYPE_ARRAY) {
        hash_waiting_ifaces(ctx, t->array.elem, out, depth + 1, in_list || t->array.size < 0);
    } else if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            hash_waiting_ifaces(ctx, t->tuple.elem_types[i], out, depth + 1, in_list);
    } else if (t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
               t->object.elem && (strcmp(t->object.decl->name, "Map") == 0 ||
                                  strcmp(t->object.decl->name, "Set") == 0)) {
        hash_waiting_ifaces(ctx, t->object.elem, out, depth + 1, in_list);
        hash_waiting_ifaces(ctx, t->object.elem2, out, depth + 1, in_list);
    } else if (t->kind == IRON_TYPE_INTERFACE && t->interface.decl && t->interface.decl->name &&
               ctx->iface_reg && iron_iface_lookup(ctx->iface_reg, t->interface.decl->name)) {
        const char *m = emit_mangle_name(t->interface.decl->name, ctx->arena);
        if (shgeti(ctx->emitted_unions, m) < 0) arrput(*out, m);
    } else {
        const char *m = in_list ? NULL : unwritten_struct(ctx, t);
        if (m) arrput(*out, m);
    }
}

static void emit_hash_glue(EmitCtx *ctx, const Iron_Type *t, const char *name, bool declared);

/* Emits the table functions whose unions are all emitted now (all of them
 * with force, once every union is out). */
void emit_flush_pending_tables(EmitCtx *ctx, bool force) {
    for (int i = 0; i < (int)arrlen(ctx->pending_tables); i++) {
        struct EmitPendingTable pt = ctx->pending_tables[i];
        bool ready = true;
        for (int j = 0; j < (int)arrlen(pt.ifaces) && ready && !force; j++)
            if (!type_is_written(ctx, pt.ifaces[j])) ready = false;
        if (!ready) continue;
        arrfree(pt.ifaces);
        arrdel(ctx->pending_tables, i);
        i--;
        emit_hash_glue(ctx, pt.t, pt.name, true);
    }
}

const char *emit_ensure_hash(EmitCtx *ctx, const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.elem) return NULL;
    bool is_map = strcmp(t->object.decl->name, "Map") == 0;
    const Iron_Type *K = t->object.elem;
    const Iron_Type *V = is_map ? t->object.elem2 : NULL;
    if (is_map && !V) return NULL;

    /* Dependencies first: their typedefs land in struct_bodies before ours. */
    const char *k_c = emit_type_to_c(K, ctx);
    const char *v_c = V ? emit_type_to_c(V, ctx) : NULL;
    const char *k_esc = emit_elem_c_escaped(ctx, K);
    const char *v_esc = V ? emit_elem_c_escaped(ctx, V) : NULL;
    if (!k_c || !k_esc || (is_map && (!v_c || !v_esc))) return NULL;

    const char *name = iron_c_table_name(K, V, ctx->module, ctx->arena);
    for (int i = 0; i < (int)arrlen(ctx->emitted_hashes); i++)
        if (strcmp(ctx->emitted_hashes[i], name) == 0) return name;
    arrput(ctx->emitted_hashes, (char *)name);

    /* A table naming a union or a struct that is not out yet declares its
     * own struct now, for the type holding it; its functions, and the glue
     * they call, wait (#1281, #2613). */
    const char **waiting = NULL;
    hash_waiting_ifaces(ctx, K, &waiting, 0, false);
    if (V) hash_waiting_ifaces(ctx, V, &waiting, 0, false);
    if (arrlen(waiting) > 0) {
        if (V)
            iron_strbuf_appendf(&ctx->struct_bodies, "IRON_HMAP_TYPE(%s, %s, %s)\n", name, k_c, v_c);
        else
            iron_strbuf_appendf(&ctx->struct_bodies, "IRON_HSET_TYPE(%s, %s)\n", name, k_c);
        struct EmitPendingTable pt = { t, name, waiting };
        arrput(ctx->pending_tables, pt);
        return name;
    }
    emit_hash_glue(ctx, t, name, false);
    return name;
}

/* The functions of table `name` (and its struct unless declared). */
static void emit_hash_glue(EmitCtx *ctx, const Iron_Type *t, const char *name, bool declared) {
    bool is_map = strcmp(t->object.decl->name, "Map") == 0;
    const Iron_Type *K = t->object.elem;
    const Iron_Type *V = is_map ? t->object.elem2 : NULL;
    const char *k_c = emit_type_to_c(K, ctx);
    const char *v_c = V ? emit_type_to_c(V, ctx) : NULL;
    bool defer = declared;

    /* The glue below frees and clones a list key or value (`Map[String,
     * [Gb[Bool]]]` in a list, a local or a field) through its _free and
     * _clone, which must be declared before it. */
    emit_early_list_decls(ctx, t);

    /* The drop thunks of the element types. */
    const char *k_drop = emit_cell_drop_fn(ctx, (Iron_Type *)K);
    const char *v_drop = V ? emit_cell_drop_fn(ctx, (Iron_Type *)V) : "NULL";

    Iron_StrBuf protos = iron_strbuf_create(256);
    const char *k_hash = hash_key_expr(ctx, K, &protos);
    const char *k_eq = hash_key_eq_expr(ctx, K, &protos);
    if (!k_hash || !k_eq) { iron_strbuf_free(&protos); return; }
    hash_elem_protos(ctx, K, &protos);
    if (V) hash_elem_protos(ctx, V, &protos);

    Iron_StrBuf body = iron_strbuf_create(2048);
    iron_strbuf_appendf(&body, "/* %s: %s */\n%s",
                        name, is_map ? "Map[K, V] hash table" : "Set[T] hash table",
                        iron_strbuf_get(&protos));
    iron_strbuf_free(&protos);
    if (K->kind == IRON_TYPE_OBJECT || K->kind == IRON_TYPE_INTERFACE) {
        /* An object key is compared through its equals(other: Hashable),
         * which takes the Iron_Hashable union by value, and a `Hashable`
         * key through the dispatchers (#1214): a table emitted
         * with the struct of an object that holds it (a generic
         * `Counter[Pt]` with a Map[K, Int] field) came before that union
         * was complete. Declare the helpers here, define them with the
         * lifted functions, after every type. */
        iron_strbuf_appendf(&body,
            "static inline uint64_t %s_khash(const %s *k);\n"
            "static inline bool %s_keq(const %s *a, const %s *b);\n",
            name, k_c, name, k_c, k_c);
        iron_strbuf_appendf(&ctx->lifted_funcs,
            "static inline uint64_t %s_khash(const %s *k) { return %s; }\n"
            "static inline bool %s_keq(const %s *a, const %s *b) { return %s; }\n\n",
            name, k_c, k_hash, name, k_c, k_c, k_eq);
    } else {
        iron_strbuf_appendf(&body,
            "static inline uint64_t %s_khash(const %s *k) { return %s; }\n"
            "static inline bool %s_keq(const %s *a, const %s *b) { return %s; }\n",
            name, k_c, k_hash, name, k_c, k_c, k_eq);
    }
    /* Whether cloning the table may run code of the program (#2009). */
    iron_strbuf_appendf(&body, "enum { %s_copy_runs = %d };\n", name,
                        (iron_lir_copy_runs_code(ctx->module, K) ||
                         (V && iron_lir_copy_runs_code(ctx->module, V))) ? 1 : 0);
    iron_strbuf_appendf(&body, "static inline void %s_kcopy(%s *k) {\n", name, k_c);
    emit_copy_fixup_lvalue(&body, 1, ctx, (Iron_Type *)K, "(*k)");
    iron_strbuf_appendf(&body, "    (void)k;\n}\n");
    iron_strbuf_appendf(&body, "static inline void %s_kdrop(%s *k) { %s%s }\n",
                        name, k_c, strcmp(k_drop, "NULL") == 0 ? "(void)k;" : k_drop,
                        strcmp(k_drop, "NULL") == 0 ? "" : "(k);");
    if (V) {
        iron_strbuf_appendf(&body, "static inline void %s_vcopy(%s *v) {\n", name, v_c);
        emit_copy_fixup_lvalue(&body, 1, ctx, (Iron_Type *)V, "(*v)");
        iron_strbuf_appendf(&body, "    (void)v;\n}\n");
        iron_strbuf_appendf(&body, "static inline void %s_vdrop(%s *v) { %s%s }\n",
                            name, v_c, strcmp(v_drop, "NULL") == 0 ? "(void)v;" : v_drop,
                            strcmp(v_drop, "NULL") == 0 ? "" : "(v);");
        const char *v_ends = emit_lent_ends_fn(ctx, V);
        if (v_ends && !defer)
            iron_strbuf_appendf(&body, "IRON_HMAP_TYPE(%s, %s, %s)\n", name, k_c, v_c);
        if (v_ends)
            /* `put` over a key replaces the value (#3234). */
            iron_strbuf_appendf(&body,
                "static void %s(const void *_p, IronLentEnds *_to);\n"
                "static inline void %s_vends(const %s *v) { IRON_LENT_ENDS_CHECK(v, %s, false); }\n"
                "IRON_HMAP_FUNCS_ENDS(%s, %s, %s, %s_vends)\n",
                v_ends, name, v_c, v_ends, name, k_c, v_c, name);
        else
            iron_strbuf_appendf(&body, "%s(%s, %s, %s)\n",
                                defer ? "IRON_HMAP_FUNCS" : "IRON_HMAP_DEFINE", name, k_c, v_c);
        iron_strbuf_appendf(&body,
            "#define %s_get(m, ...) %s_get_at((m), (__VA_ARGS__), IRON_SITE)\n"
            "#define %s_lend(m, ...) %s_lend_at((m), (__VA_ARGS__), IRON_SITE)\n",
            name, name, name, name);
    } else {
        iron_strbuf_appendf(&body, "%s(%s, %s)\n",
                            defer ? "IRON_HSET_FUNCS" : "IRON_HSET_DEFINE", name, k_c);
    }
    /* The lifecycle entry points the drop pump and copy glue call. */
    iron_strbuf_appendf(&body,
        "static inline void %s_drop(%s *self) { %s_free(self); }\n"
        "static inline void %s_copied(%s *self) { *self = %s_clone(self); }\n\n",
        name, name, name, name, name, name);
    iron_strbuf_appendf(&ctx->struct_bodies, "%s", iron_strbuf_get(&body));
    iron_strbuf_free(&body);
}

/* `<table>_keys` / `<table>_values`: a fresh list of copies of the keys or
 * values, emitted the first time a program calls it (its list type may
 * exist nowhere else in the program). The builder goes to lifted_funcs,
 * after every struct and list definition. */
static void emit_hash_list_builder(EmitCtx *ctx, const char *table, const Iron_Type *t,
                                   const char *method) {
    bool is_map = strcmp(t->object.decl->name, "Map") == 0;
    bool values = strcmp(method, "values") == 0;
    const Iron_Type *E = (is_map && values) ? t->object.elem2 : t->object.elem;
    if (!E) return;
    char key[512];
    snprintf(key, sizeof(key), "%s_%s", table, method);
    for (int i = 0; i < (int)arrlen(ctx->emitted_hash_lists); i++)
        if (strcmp(ctx->emitted_hash_lists[i], key) == 0) return;
    char *kcopy = iron_arena_strdup(ctx->arena, key, strlen(key));
    if (!kcopy) iron_oom_abort("emit_helpers.c:emit_hash_list_builder");
    arrput(ctx->emitted_hash_lists, kcopy);

    if (E->kind == IRON_TYPE_OBJECT) emit_ensure_object_list(ctx, E);
    Iron_Type list; memset(&list, 0, sizeof list);
    list.kind = IRON_TYPE_ARRAY; list.array.elem = (Iron_Type *)E; list.array.size = -1;
    const char *list_c = emit_type_to_c(&list, ctx);
    const char *e_c = emit_type_to_c(E, ctx);
    const char *slot = is_map ? (values ? "vals" : "keys") : "items";
    const char *fix = (is_map && values) ? "vcopy" : "kcopy";
    /* A list of an interface type stores its elements per implementor and
     * has no push of an interface value: each copy goes to the array of
     * the implementor its tag names (a boxed payload moves out of its
     * box, as in a push of an interface value). */
    Iron_IfaceEntry *ie = iface_entry_of(ctx, E);
    if (ie) {
        const char *ic = emit_mangle_name(ie->iface_name, ctx->arena);
        Iron_StrBuf *sb = &ctx->lifted_funcs;
        iron_strbuf_appendf(sb,
            "static %s %s(const %s *t_) {\n"
            "    %s out = {0};\n"
            /* The storage the walk reads is pinned while copy glue that
             * runs code of the program is at work (#2009). */
            "    const %s from = *t_, *t = &from;\n"
            "    if (%s_copy_runs) iron_list_iter_pin(from.st);\n"
            "    for (int64_t i = 0; i < t->cap; i++) {\n"
            "        if (t->st[i] != IRON_HSLOT_FULL) continue;\n"
            "        %s e = t->%s[i]; %s_%s(&e);\n"
            "        switch (e.tag) {\n",
            list_c, key, table, list_c, table, table, e_c, slot, table, fix);
        for (int j = 0; j < ie->impl_count; j++) {
            Iron_IfaceImpl *im = &ie->impls[j];
            if (!im->is_alive) continue;
            const char *impl_c = emit_c_user_identifier(im->type_name, ctx->arena);
            if (iface_variant_indirect(ctx, ic, im->type_name))
                iron_strbuf_appendf(sb,
                    "        case %d: Iron_SplitList_%s_push_%s(&out, *e.data.%s); "
                    "iron_mem_free(e.data.%s); break;\n",
                    im->tag, ic, impl_c, impl_c, impl_c);
            else
                iron_strbuf_appendf(sb,
                    "        case %d: Iron_SplitList_%s_push_%s(&out, e.data.%s); break;\n",
                    im->tag, ic, impl_c, impl_c);
        }
        iron_strbuf_appendf(sb,
            "        default: break;\n"
            "        }\n"
            "    }\n"
            "    if (%s_copy_runs) iron_list_iter_unpin(from.st);\n"
            "    return out;\n"
            "}\n\n", table);
        iron_strbuf_appendf(&ctx->struct_bodies, "static %s %s(const %s *t);\n",
                            list_c, key, table);
        return;
    }
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static %s %s(const %s *t_) {\n"
        "    %s out = %s_create();\n"
        "    const %s from = *t_, *t = &from;\n"
        "    if (%s_copy_runs) iron_list_iter_pin(from.st);\n"
        "    for (int64_t i = 0; i < t->cap; i++) {\n"
        "        if (t->st[i] != IRON_HSLOT_FULL) continue;\n"
        "        %s e = t->%s[i]; %s_%s(&e); %s_push(&out, e);\n"
        "    }\n"
        "    if (%s_copy_runs) iron_list_iter_unpin(from.st);\n"
        "    return out;\n"
        "}\n\n",
        list_c, key, table, list_c, list_c, table, table, e_c, slot, table, fix, list_c, table);
    /* The call sites precede the definition in the file: declare it. */
    iron_strbuf_appendf(&ctx->struct_bodies, "static %s %s(const %s *t);\n", list_c, key, table);
}

/* `<table>_lookup`, the C name of `m.find(k)` (`<table>_find` is the
 * table's own slot search): a copy of the value as a `V?`, or null when
 * the key is absent (#1874). Emitted the first time a program calls it,
 * because the optional's C type may exist nowhere else in the program. */
static void emit_hash_lookup(EmitCtx *ctx, const char *table, const Iron_Type *t) {
    const Iron_Type *K = t->object.elem, *V = t->object.elem2;
    if (!K || !V || strcmp(t->object.decl->name, "Map") != 0) return;
    char key[512];
    snprintf(key, sizeof(key), "%s_lookup", table);
    for (int i = 0; i < (int)arrlen(ctx->emitted_hash_lists); i++)
        if (strcmp(ctx->emitted_hash_lists[i], key) == 0) return;
    char *kcopy = iron_arena_strdup(ctx->arena, key, strlen(key));
    if (!kcopy) iron_oom_abort("emit_helpers.c:emit_hash_lookup");
    arrput(ctx->emitted_hash_lists, kcopy);

    emit_ensure_optional(ctx, V);
    const char *opt_c = emit_optional_struct_name(V, ctx);
    const char *k_c = emit_type_to_c(K, ctx);
    iron_strbuf_appendf(&ctx->lifted_funcs,
        "static %s %s(const %s *m, %s key) {\n"
        "    %s out;\n"
        "    iron_mem_set(&out, 0, sizeof out);\n"
        "    int64_t at = %s_find(m, &key);\n"
        "    if (at < 0) return out;\n"
        "    out.value = m->vals[at];\n"
        "    %s_vcopy(&out.value);\n"
        "    out.has_value = true;\n"
        "    return out;\n"
        "}\n\n",
        opt_c, key, table, k_c, opt_c, table, table);
    /* The call sites precede the definition in the file: declare it. */
    iron_strbuf_appendf(&ctx->struct_bodies, "static %s %s(const %s *m, %s key);\n",
                        opt_c, key, table, k_c);
}

/* `<table>_walk_get` and `<table>_walk_lend` name the line of their loop, as
 * `<table>_get` does the line of its call. */
static void emit_hash_walk(EmitCtx *ctx, const char *table) {
    char key[512];
    snprintf(key, sizeof(key), "%s_walk", table);
    for (int i = 0; i < (int)arrlen(ctx->emitted_hash_lists); i++)
        if (strcmp(ctx->emitted_hash_lists[i], key) == 0) return;
    char *kcopy = iron_arena_strdup(ctx->arena, key, strlen(key));
    if (!kcopy) iron_oom_abort("emit_helpers.c:emit_hash_walk");
    arrput(ctx->emitted_hash_lists, kcopy);
    iron_strbuf_appendf(&ctx->struct_bodies,
        "#define %s_get(m, ...) %s_get_at((m), (__VA_ARGS__), IRON_SITE)\n"
        "#define %s_lend(m, ...) %s_lend_at((m), (__VA_ARGS__), IRON_SITE)\n",
        key, key, key, key);
}

void emit_resolve_hash_calls(EmitCtx *ctx) {
    if (!ctx || !ctx->module) return;
    for (int fi = 0; fi < ctx->module->func_count; fi++) {
        IronLIR_Func *fn = ctx->module->funcs[fi];
        if (!fn) continue;
        for (int vi = 0; vi < (int)arrlen(fn->value_table); vi++) {
            IronLIR_Instr *call = fn->value_table[vi];
            if (!call || call->kind != IRON_LIR_CALL || call->call.func_decl) continue;
            IronLIR_ValueId fp = call->call.func_ptr;
            if (fp == IRON_LIR_VALUE_INVALID || fp >= (IronLIR_ValueId)arrlen(fn->value_table)) continue;
            IronLIR_Instr *ref = fn->value_table[fp];
            if (!ref || ref->kind != IRON_LIR_FUNC_REF || !ref->func_ref.func_name) continue;
            const char *nm = ref->func_ref.func_name;
            if (strncmp(nm, "__hash.", 7) != 0) continue;
            const char *method = nm + 7;
            Iron_Type *recv = strcmp(method, "create") == 0 || call->call.arg_count == 0
                ? call->type : emit_get_value_type(fn, call->call.args[0]);
            if (recv && recv->kind == IRON_TYPE_RC) recv = recv->rc.inner;
            const char *tc = recv ? emit_ensure_hash(ctx, recv) : NULL;
            if (!tc) continue;
            if (strcmp(method, "keys") == 0 || strcmp(method, "values") == 0)
                emit_hash_list_builder(ctx, tc, recv, method);
            if (strcmp(method, "lookup") == 0) emit_hash_lookup(ctx, tc, recv);
            if (strcmp(method, "walk") == 0) emit_hash_walk(ctx, tc);
            size_t n = strlen(tc) + strlen(method) + 2;
            char *out = (char *)iron_arena_alloc(ctx->arena, n, 1);
            if (!out) iron_oom_abort("emit_helpers.c:emit_resolve_hash_calls");
            snprintf(out, n, "%s_%s", tc, method);
            ref->func_ref.func_name = out;
        }
    }
}

/* Layout travels with the value, while lists of one element type keep a
 * common C ABI so parameters and nested containers can accept either mode. */
bool emit_list_has_columns(EmitCtx *ctx, const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_ARRAY || t->array.size >= 0 ||
        t->array.is_bounded || !t->array.elem ||
        !iron_type_has_columns(t->array.elem))
        return false;
    const char *name = emit_mangle_name(t->array.elem->object.decl->name, ctx->arena);
    return shgeti(ctx->soa_object_types, name) >= 0;
}
/* The C name of the object type `type_name` when some list of the program
 * keeps objects of it in columns, NULL otherwise. An object of such a type
 * reached through an address may be a row lent out of such a list
 * (iron_row_lend): the bytes behind the address are then a copy that only
 * names the row, and what reads, assigns, releases or guards the object
 * goes to the columns (`Iron_List_<T>_read_ref` and its kin). */
const char *emit_object_in_columns(EmitCtx *ctx, const char *type_name) {
    if (!type_name || !ctx->soa_object_types) return NULL;
    const char *name = emit_mangle_name(type_name, ctx->arena);
    return shgeti(ctx->soa_object_types, name) >= 0 ? name : NULL;
}
static void prescan_soa_type(EmitCtx *ctx, Iron_Type *t, int depth) {
    if (!t || depth > 32) return;
    if (t->kind == IRON_TYPE_ARRAY) {
        Iron_Type *e = t->array.elem;
        if (iron_type_list_in_columns(t)) {
            shput(ctx->soa_object_types,
                  emit_mangle_name(e->object.decl->name, ctx->arena), e);
        }
        prescan_soa_type(ctx, e, depth + 1);
    } else if (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC) {
        prescan_soa_type(ctx, t->rc.inner, depth + 1);
    } else if (t->kind == IRON_TYPE_OBJECT && t->object.decl && depth < 4) {
        Iron_ObjectDecl *od = t->object.decl;
        for (int i = 0; i < od->field_count; i++) {
            Iron_Field *f = (Iron_Field *)od->fields[i];
            if (f) prescan_soa_type(ctx, f->resolved_type, depth + 1);
        }
    } else if (t->kind == IRON_TYPE_NULLABLE) {
        prescan_soa_type(ctx, t->nullable.inner, depth + 1);
    }
}
void emit_prescan_object_soa(EmitCtx *ctx) {
    for (int i = 0; i < ctx->module->type_decl_count; i++) {
        IronLIR_TypeDecl *td = ctx->module->type_decls[i];
        prescan_soa_type(ctx, td->type, 0);
        /* What this build's own lists say is not enough for a type that a
         * library and its program share (#3117). */
        if (td->kind == IRON_LIR_TYPE_OBJECT && iron_type_has_columns(td->type) &&
            td->type->object.decl->generic_param_count == 0 &&
            iron_lir_object_crosses_library(td->type->object.decl))
            shput(ctx->soa_object_types,
                  emit_mangle_name(td->type->object.decl->name, ctx->arena), td->type);
    }
    for (int i = 0; i < ctx->module->func_count; i++) {
        IronLIR_Func *fn = ctx->module->funcs[i];
        prescan_soa_type(ctx, fn->return_type, 0);
        for (int j = 0; j < fn->param_count; j++)
            prescan_soa_type(ctx, fn->params[j].type, 0);
        for (int b = 0; b < fn->block_count; b++)
            for (int j = 0; j < fn->blocks[b]->instr_count; j++) {
                IronLIR_Instr *in = fn->blocks[b]->instrs[j];
                prescan_soa_type(ctx, in->type, 0);
                if (in->kind == IRON_LIR_ALLOCA)
                    prescan_soa_type(ctx, in->alloca.alloc_type, 0);
            }
    }
    /* A type C reaches lists of keeps them in rows. (One that is shared with
     * a library has the same C struct in both builds, and its lists ask the
     * runtime when they are made.) */
    if (shlen(ctx->soa_object_types) == 0) return;
    emit_find_rows_only(ctx);
    for (int i = 0; i < (int)shlen(ctx->rows_only); i++) {
        ptrdiff_t at = shgeti(ctx->soa_object_types, ctx->rows_only[i].key);
        if (at < 0 || iron_lir_object_crosses_library(ctx->soa_object_types[at].value->object.decl)) continue;
        (void)shdel(ctx->soa_object_types, ctx->rows_only[i].key);
    }
}

const char *iron_int_check_suffix(const Iron_Type *t, const char **name) {
    switch (t ? (int)t->kind : -1) {
        case IRON_TYPE_INT:    *name = "Int";    return "i64";
        case IRON_TYPE_INT8:   *name = "Int8";   return "i8";
        case IRON_TYPE_INT16:  *name = "Int16";  return "i16";
        case IRON_TYPE_INT32:  *name = "Int32";  return "i32";
        case IRON_TYPE_INT64:  *name = "Int64";  return "i64";
        case IRON_TYPE_UINT:   *name = "UInt";   return "u64";
        case IRON_TYPE_UINT8:  *name = "UInt8";  return "u8";
        case IRON_TYPE_UINT16: *name = "UInt16"; return "u16";
        case IRON_TYPE_UINT32: *name = "UInt32"; return "u32";
        case IRON_TYPE_UINT64: *name = "UInt64"; return "u64";
        default:               return NULL;
    }
}
