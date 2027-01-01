#include "analyzer/types.h"
#include "parser/ast.h"
#include "util/arena.h"
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stddef.h>
#include "util/os.h"   /* iron_once */

/* ── The types a walk has been in (types.h) ──────────────────────────────── */

void iron_seen_init(Iron_TypeSeen *seen) {
    seen->count = 0;
    seen->more = NULL;
    seen->cap = 0;
}

void iron_seen_free(Iron_TypeSeen *seen) {
    free((void *)seen->more);
    iron_seen_init(seen);
}

/* Puts `decl` in the hash set; false when it was there. */
static bool seen_put(const void **set, int cap, const void *decl) {
    size_t i = ((uintptr_t)decl >> 4) * (size_t)0x9e3779b97f4a7c15ull;
    for (i ^= i >> 32;; i++) {
        const void **slot = &set[i & (size_t)(cap - 1)];
        if (*slot == decl) return false;
        if (!*slot) { *slot = decl; return true; }
    }
}

bool iron_seen_enter(Iron_TypeSeen *seen, const void *decl) {
    const int few = (int)(sizeof(seen->few) / sizeof(seen->few[0]));
    if (!decl) return true;
    if (seen->count < few) {
        for (int i = 0; i < seen->count; i++)
            if (seen->few[i] == decl) return false;
        seen->few[seen->count++] = decl;
        return true;
    }
    if (seen->count * 2 >= seen->cap) {
        int cap = seen->cap ? seen->cap * 2 : 128;
        const void **more = (const void **)calloc((size_t)cap, sizeof(*more));
        if (!more) iron_oom_abort("types.c:iron_seen_enter");
        for (int i = 0; !seen->cap && i < few; i++) seen_put(more, cap, seen->few[i]);
        for (int i = 0; i < seen->cap; i++)
            if (seen->more[i]) seen_put(more, cap, seen->more[i]);
        free((void *)seen->more);
        seen->more = more;
        seen->cap = cap;
    }
    if (!seen_put(seen->more, seen->cap, decl)) return false;
    seen->count++;
    return true;
}

bool iron_type_enter(Iron_TypeSeen *seen, const Iron_Type *t) {
    switch ((int)t->kind) {
    case IRON_TYPE_OBJECT:
        /* (a map, a set, a box and a lock are one declaration for every
         * type they hold) */
        return iron_seen_enter(seen, t->object.elem || t->object.elem2 || !t->object.decl
                                         ? (const void *)t : (const void *)t->object.decl);
    case IRON_TYPE_INTERFACE:
        return iron_seen_enter(seen, t->interface.decl ? (const void *)t->interface.decl
                                                       : (const void *)t);
    case IRON_TYPE_ENUM:
        /* (an instance of a generic enum has payload types of its own) */
        return iron_seen_enter(seen, t->enu.type_arg_count > 0 || t->enu.mangled_name || !t->enu.decl
                                         ? (const void *)t : (const void *)t->enu.decl);
    default:
        return true;
    }
}

/* Saturating snprintf-append into a fixed buffer. snprintf returns the
 * WOULD-BE length on truncation, so the naive `pos += snprintf(...)`
 * accumulation lets pos exceed the buffer; the next append then computes an
 * out-of-bounds base pointer and an underflowed (huge) size_t remaining
 * size. This helper clamps pos to bufsz-1 before and after each append so
 * truncation degrades to a shortened string instead of a buffer overflow. */
static int iron_sat_appendf(char *buf, int pos, size_t bufsz,
                            const char *fmt, ...) {
    if (pos < 0) pos = 0;
    if ((size_t)pos > bufsz - 1) pos = (int)(bufsz - 1);
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + pos, bufsz - (size_t)pos, fmt, ap);
    va_end(ap);
    if (n > 0) {
        pos += n;
        if ((size_t)pos > bufsz - 1) pos = (int)(bufsz - 1);
    }
    return pos;
}

/* ── Primitive-type singleton table (HARD-07) ────────────────────────────── */
/* Process-wide: iron_types_init is idempotent across all calls in a process.
 * pthread_once matches process lifetime (not test-fixture lifetime) — see
 * RESEARCH.md §Pitfall 3. s_primitives is read-only after init, so concurrent
 * readers after the first iron_types_init call do not race.
 *
 * The original implementation used `static bool s_initialized;` which was
 * prone to a torn-init race under concurrent ASTWorkers. pthread_once
 * guarantees types_init_impl() runs exactly once per process, with all
 * subsequent callers blocking until init completes.
 *
 * Indexed directly by Iron_TypeKind value.
 * Only kinds in the "primitive" range are populated; others are left zeroed.
 */
static Iron_Type       s_primitives[IRON_TYPE_ERROR + 1];
static iron_once_t     s_primitives_once = IRON_ONCE_INIT;

/* Kinds that have interned singletons (IRON_TYPE_VOID and IRON_TYPE_NULL
 * and IRON_TYPE_ERROR are also interned for convenience). */
static bool is_primitive_kind(Iron_TypeKind kind) {
    switch ((int)(kind)) {
        case IRON_TYPE_INT:
        case IRON_TYPE_INT8:
        case IRON_TYPE_INT16:
        case IRON_TYPE_INT32:
        case IRON_TYPE_INT64:
        case IRON_TYPE_UINT:
        case IRON_TYPE_UINT8:
        case IRON_TYPE_UINT16:
        case IRON_TYPE_UINT32:
        case IRON_TYPE_UINT64:
        case IRON_TYPE_FLOAT:
        case IRON_TYPE_FLOAT32:
        case IRON_TYPE_FLOAT64:
        case IRON_TYPE_BOOL:
        case IRON_TYPE_STRING:
        case IRON_TYPE_VOID:
        case IRON_TYPE_NULL:
        case IRON_TYPE_ERROR:
            return true;
        /* -Wswitch-enum opt-out: non-primitive kinds (OBJECT, INTERFACE, ENUM,
         * ARRAY, NULLABLE, FUNC, TUPLE, POINTER, ...) intentionally return
         * false — they are not interned in the s_primitives table. */
        default:
            return false;
    }
}

/* One-shot body run under pthread_once. Idempotent by construction. */
static void types_init_impl(void) {
    memset(s_primitives, 0, sizeof(s_primitives));
    /* Stamp the kind field for every internable slot */
    for (int k = IRON_TYPE_INT; k <= IRON_TYPE_ERROR; k++) {
        s_primitives[k].kind = (Iron_TypeKind)k;
    }
}

void iron_types_init(Iron_Arena *arena) {
    (void)arena; /* reserved for future use; pthread_once ignores it */
    /* HARD-07: process-wide one-time init. Concurrent callers block until the
     * first caller's types_init_impl() returns, then return immediately. */
    iron_once(&s_primitives_once, types_init_impl);
}

Iron_Type *iron_type_make_primitive(Iron_TypeKind kind) {
    if (!is_primitive_kind(kind)) return NULL;
    return &s_primitives[kind];
}

/* ── Compound type constructors ──────────────────────────────────────────── */

Iron_Type *iron_type_make_nullable(Iron_Arena *a, Iron_Type *inner) {
    Iron_Type *t = ARENA_ALLOC(a, Iron_Type);
    /* HARD-09 REPLACE (CR-02, types.c:iron_type_make_nullable): return NULL
     * on OOM. Callers propagate to iron_type_make_primitive(IRON_TYPE_ERROR)
     * poison — see typecheck.c:618 for the established pattern. */
    if (!t) return NULL;
    memset(t, 0, sizeof(*t));
    t->kind           = IRON_TYPE_NULLABLE;
    t->nullable.inner = inner;
    return t;
}

Iron_Type *iron_type_make_rc(Iron_Arena *a, Iron_Type *inner) {
    Iron_Type *t = ARENA_ALLOC(a, Iron_Type);
    /* HARD-09 REPLACE (CR-02, types.c:iron_type_make_rc). */
    if (!t) return NULL;
    memset(t, 0, sizeof(*t));
    t->kind     = IRON_TYPE_RC;
    t->rc.inner = inner;
    return t;
}

/* Phase 27 POL-08 (Plan 27-02): weak rc T constructor — mirrors the rc
 * constructor with a distinct enum tag so consumers branch on kind without
 * a flag check.  HARD-09 OOM contract: returns NULL on allocation failure
 * for the caller to propagate as IRON_TYPE_ERROR poison. */
Iron_Type *iron_type_make_weak_rc(Iron_Arena *a, Iron_Type *inner) {
    Iron_Type *t = ARENA_ALLOC(a, Iron_Type);
    if (!t) return NULL;
    memset(t, 0, sizeof(*t));
    t->kind          = IRON_TYPE_WEAK_RC;
    t->weak_rc.inner = inner;
    return t;
}

/* Phase 20 PTR-01 + Phase 25 PTR-02: pointer type constructor.
 * Mirrors iron_type_make_nullable shape; no interning because
 * (pointee, is_var, is_unchecked) identity is structural and pointer types
 * are routinely used in unique combinations across the program.
 * Phase 25: third bool is_unchecked distinguishes *unchecked T (bare 8B C
 * pointer, no generation tracking) from *T (Iron_FatPtr 16B checked pointer).
 * All existing call sites for checked-regime pointers pass is_unchecked=false.
 * RESEARCH Pitfall 3: C compiler flags any missed call site immediately. */
Iron_Type *iron_type_make_ptr(Iron_Arena *a, Iron_Type *pointee, bool is_unchecked) {
    Iron_Type *t = ARENA_ALLOC(a, Iron_Type);
    if (!t) return NULL;
    memset(t, 0, sizeof(*t));
    t->kind             = IRON_TYPE_PTR;
    t->ptr.pointee      = pointee;
    t->ptr.is_unchecked = is_unchecked; /* Phase 25 PTR-02 (Plan 25-01) */
    return t;
}

unsigned iron_simd_lane_bits(Iron_TypeKind kind) {
    switch ((int)kind) {
        case IRON_TYPE_INT8: case IRON_TYPE_UINT8: return 8;
        case IRON_TYPE_INT16: case IRON_TYPE_UINT16: return 16;
        case IRON_TYPE_INT32: case IRON_TYPE_UINT32: case IRON_TYPE_FLOAT32: return 32;
        case IRON_TYPE_INT64: case IRON_TYPE_UINT64: case IRON_TYPE_FLOAT64: return 64;
        default: return 0;
    }
}

Iron_Type *iron_type_make_simd(Iron_Arena *a, Iron_Type *elem, unsigned lanes, bool mask) {
    unsigned bits = elem ? iron_simd_lane_bits(elem->kind) : 0;
    if (!bits || !lanes || lanes > 128 || (lanes & (lanes - 1))) return NULL;
    unsigned bytes = lanes * bits / 8;
    if (bytes < 8 || (bytes > 64 && !(bits == 8 && bytes == 128))) return NULL;
    Iron_Type *t = iron_arena_alloc(a, sizeof(*t), _Alignof(Iron_Type));
    if (!t) return NULL;
    t->kind = IRON_TYPE_SIMD;
    t->simd.elem = elem;
    t->simd.lanes = lanes;
    t->simd.mask = mask;
    return t;
}

Iron_Type *iron_type_make_view(Iron_Arena *a, Iron_Type *elem, bool is_mut) {
    Iron_Type *t = ARENA_ALLOC(a, Iron_Type);
    if (!t) return NULL;
    memset(t, 0, sizeof(*t));
    t->kind        = IRON_TYPE_VIEW;
    t->view.elem   = elem;
    t->view.is_mut = is_mut;
    return t;
}

bool iron_type_is_bytes(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_VIEW && !t->view.is_mut && t->view.elem &&
           t->view.elem->kind == IRON_TYPE_UINT8;
}

Iron_Type *iron_type_make_func(Iron_Arena *a, Iron_Type **params, int count, Iron_Type *ret) {
    Iron_Type *t = ARENA_ALLOC(a, Iron_Type);
    /* HARD-09 REPLACE (CR-02, types.c:iron_type_make_func). */
    if (!t) return NULL;
    memset(t, 0, sizeof(*t));
    t->kind              = IRON_TYPE_FUNC;
    t->func.param_count  = count;
    t->func.return_type  = ret ? ret : iron_type_make_primitive(IRON_TYPE_VOID);
    if (count > 0 && params) {
        Iron_Type **copy = (Iron_Type **)iron_arena_alloc(a,
            sizeof(Iron_Type *) * (size_t)count, _Alignof(Iron_Type *));
        /* HARD-09 REPLACE (CR-02, types.c:iron_type_make_func param copy). */
        if (!copy) return NULL;
        memcpy(copy, params, sizeof(Iron_Type *) * (size_t)count);
        t->func.param_types = copy;
    } else {
        t->func.param_types = NULL;
    }
    return t;
}

/* Fixed-size array tracking (see types.h): 0 = off, 1 = recording the
 * [T; N] types the checker creates, 2 = rewritten, new ones are bounded. */
static int         g_fixed_mode = 0;
static bool        g_spell_fixed = false;
static Iron_Type **g_fixed_types = NULL;
static size_t      g_fixed_count = 0, g_fixed_cap = 0;

/* The bounded vectors [T; <=N] of numbers and Bools a compilation has made,
 * by element kind and N (iron_type_fixed_len). */
typedef struct { Iron_TypeKind elem; int size; } PlainBounded;
static PlainBounded *g_plain_bounded = NULL;
static size_t g_plain_bounded_count = 0, g_plain_bounded_cap = 0;

void iron_type_track_fixed_arrays(void) {
    /* A previous build in this process (iron test) may have stopped before
     * its rewrite; its types are gone with its arena. */
    free(g_fixed_types);
    g_fixed_types = NULL;
    g_fixed_count = g_fixed_cap = 0;
    g_plain_bounded_count = 0;
    g_fixed_mode = 1;
}

void iron_type_fixed_arrays_as_bounded(void) {
    for (size_t i = 0; i < g_fixed_count; i++) {
        Iron_Type *t = g_fixed_types[i];
        if (t->kind == IRON_TYPE_ARRAY && t->array.size >= 0) {
            t->array.is_bounded = true;
            t->array.was_fixed = true;
        }
    }
    free(g_fixed_types);
    g_fixed_types = NULL;
    g_fixed_count = g_fixed_cap = 0;
    g_fixed_mode = 2;
}

static bool plain_bounded_seen(Iron_TypeKind elem, int size) {
    for (size_t i = 0; i < g_plain_bounded_count; i++)
        if (g_plain_bounded[i].elem == elem && g_plain_bounded[i].size == size) return true;
    return false;
}

static void plain_bounded_add(const Iron_Type *elem, int size) {
    if (!elem || !(iron_type_is_numeric(elem) || elem->kind == IRON_TYPE_BOOL) ||
        plain_bounded_seen(elem->kind, size)) return;
    if (g_plain_bounded_count == g_plain_bounded_cap) {
        size_t ncap = g_plain_bounded_cap ? g_plain_bounded_cap * 2 : 16;
        PlainBounded *nb = (PlainBounded *)realloc(g_plain_bounded, ncap * sizeof(*nb));
        if (!nb) iron_oom_abort("types.c:plain_bounded_add");
        g_plain_bounded = nb;
        g_plain_bounded_cap = ncap;
    }
    g_plain_bounded[g_plain_bounded_count++] = (PlainBounded){ elem->kind, size };
}

int iron_type_fixed_len(const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_ARRAY || !t->array.was_fixed || t->array.size <= 0) return -1;
    const Iron_Type *elem = t->array.elem;
    if (!elem || !(iron_type_is_numeric(elem) || elem->kind == IRON_TYPE_BOOL)) return -1;
    return plain_bounded_seen(elem->kind, t->array.size) ? -1 : t->array.size;
}

Iron_Type *iron_type_make_array(Iron_Arena *a, Iron_Type *elem, int size, bool is_bounded) {
    Iron_Type *t = ARENA_ALLOC(a, Iron_Type);
    /* HARD-09 REPLACE (CR-02, types.c:iron_type_make_array). */
    if (!t) return NULL;
    memset(t, 0, sizeof(*t));
    if (size >= 0 && is_bounded && g_fixed_mode) plain_bounded_add(elem, size);
    if (size >= 0 && !is_bounded) {
        if (g_fixed_mode == 2) {
            is_bounded = true;
            t->array.was_fixed = true;
        } else if (g_fixed_mode == 1) {
            if (g_fixed_count == g_fixed_cap) {
                size_t ncap = g_fixed_cap ? g_fixed_cap * 2 : 64;
                Iron_Type **nt = (Iron_Type **)realloc(g_fixed_types, ncap * sizeof(*nt));
                if (!nt) iron_oom_abort("types.c:iron_type_make_array fixed registry");
                g_fixed_types = nt;
                g_fixed_cap = ncap;
            }
            g_fixed_types[g_fixed_count++] = t;
        }
    }
    t->kind              = IRON_TYPE_ARRAY;
    t->array.elem        = elem;
    t->array.size        = size;
    /* Phase 23 VEC-01: bounded flag distinguishes [T; <=N] from [T; N]. */
    t->array.is_bounded  = is_bounded;
    return t;
}

Iron_Type *iron_type_make_object(Iron_Arena *a, struct Iron_ObjectDecl *decl) {
    Iron_Type *t = ARENA_ALLOC(a, Iron_Type);
    /* HARD-09 REPLACE (CR-02, types.c:iron_type_make_object). */
    if (!t) return NULL;
    memset(t, 0, sizeof(*t));
    t->kind        = IRON_TYPE_OBJECT;
    t->object.decl = decl;
    return t;
}

Iron_Type *iron_type_make_interface(Iron_Arena *a, struct Iron_InterfaceDecl *decl) {
    Iron_Type *t = ARENA_ALLOC(a, Iron_Type);
    /* HARD-09 REPLACE (CR-02, types.c:iron_type_make_interface). */
    if (!t) return NULL;
    memset(t, 0, sizeof(*t));
    t->kind            = IRON_TYPE_INTERFACE;
    t->interface.decl  = decl;
    return t;
}

Iron_Type *iron_type_make_enum(Iron_Arena *a, struct Iron_EnumDecl *decl) {
    Iron_Type *t = ARENA_ALLOC(a, Iron_Type);
    /* HARD-09 REPLACE (CR-02, types.c:iron_type_make_enum). */
    if (!t) return NULL;
    memset(t, 0, sizeof(*t));
    t->kind     = IRON_TYPE_ENUM;
    t->enu.decl = decl;
    return t;
}

Iron_Type *iron_type_make_generic_param(Iron_Arena *a, const char *name, Iron_Type *constraint) {
    Iron_Type *t = ARENA_ALLOC(a, Iron_Type);
    /* HARD-09 REPLACE (CR-02, types.c:iron_type_make_generic_param). */
    if (!t) return NULL;
    memset(t, 0, sizeof(*t));
    t->kind                    = IRON_TYPE_GENERIC_PARAM;
    t->generic_param.name       = name;
    t->generic_param.constraint = constraint;
    return t;
}

/* ── Tuple mangling helper ────────────────────────────────────────────────── */

/* Sanitize a component type's C name for use in a mangled struct identifier:
 * replace non-alphanumeric characters with '_'. Mirrors the sanitization style
 * used in emit_helpers.c for array list type names. */
static void tuple_append_mangled_component(char *buf, size_t *pos, size_t cap,
                                            const char *component) {
    if (!component) component = "error";
    for (const char *p = component; *p; p++) {
        if (*pos + 1 >= cap) break;
        char c = *p;
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '_';
        buf[(*pos)++] = ok ? c : '_';
    }
}

/* Build the human-readable mangled name for a tuple type.
 * Uses iron_type_to_string for each element (so nested tuples get their own
 * parenthesized string, which is then sanitized to underscores). */
static const char *tuple_build_mangled_name(Iron_Arena *a, Iron_Type **elems,
                                              int count) {
    char buf[1024];
    size_t pos = 0;
    const char *prefix = "Iron_Tuple";
    for (const char *p = prefix; *p && pos < sizeof(buf) - 1; p++)
        buf[pos++] = *p;
    for (int i = 0; i < count; i++) {
        if (pos < sizeof(buf) - 1) buf[pos++] = '_';
        const char *comp = iron_type_for_mangling(elems[i], a);
        tuple_append_mangled_component(buf, &pos, sizeof(buf), comp);
    }
    if (pos >= sizeof(buf)) pos = sizeof(buf) - 1;
    buf[pos] = '\0';
    const char *mangled = iron_arena_strdup(a, buf, pos);
    /* HARD-09 REPLACE (CR-02, types.c:tuple_build_mangled_name): fall back
     * to a stable static name on OOM so callers can still construct the
     * tuple type (IRON_TYPE_ERROR poison is surfaced at emit time). */
    if (!mangled) mangled = "Iron_Tuple_OOM";
    return mangled;
}

Iron_Type *iron_type_make_tuple(Iron_Arena *a, Iron_Type **elem_types, int count) {
    if (count < 2 || !elem_types) return NULL;
    Iron_Type *t = ARENA_ALLOC(a, Iron_Type);
    /* HARD-09 REPLACE (CR-02, types.c:iron_type_make_tuple). */
    if (!t) return NULL;
    memset(t, 0, sizeof(*t));
    t->kind = IRON_TYPE_TUPLE;
    /* Copy the element pointer array into the arena (caller retains ownership
     * of their input buffer, matching iron_type_make_func semantics). */
    Iron_Type **copy = (Iron_Type **)iron_arena_alloc(a,
        sizeof(Iron_Type *) * (size_t)count, _Alignof(Iron_Type *));
    /* HARD-09 REPLACE (CR-02, types.c:iron_type_make_tuple elem copy). */
    if (!copy) return NULL;
    memcpy(copy, elem_types, sizeof(Iron_Type *) * (size_t)count);
    t->tuple.elem_types  = copy;
    t->tuple.elem_count  = count;
    t->tuple.mangled_name = tuple_build_mangled_name(a, copy, count);
    return t;
}

/* ── Structural equality ─────────────────────────────────────────────────── */

static bool type_equals(const Iron_Type *a, const Iron_Type *b, bool promises) {
    if (a == b) return true;          /* pointer equality covers all interned primitives */
    if (!a || !b) return false;
    if (a->kind != b->kind) return false;

    switch (a->kind) {
        /* Interned primitives: pointer equality already handled above.
         * If we arrive here with matching kind, they must be the same singleton
         * because iron_type_make_primitive always returns the same pointer.
         * However, we compare structural fields for robustness. */
        case IRON_TYPE_INT:   case IRON_TYPE_INT8:  case IRON_TYPE_INT16:
        case IRON_TYPE_INT32: case IRON_TYPE_INT64:
        case IRON_TYPE_UINT:  case IRON_TYPE_UINT8: case IRON_TYPE_UINT16:
        case IRON_TYPE_UINT32: case IRON_TYPE_UINT64:
        case IRON_TYPE_FLOAT: case IRON_TYPE_FLOAT32: case IRON_TYPE_FLOAT64:
        case IRON_TYPE_BOOL:  case IRON_TYPE_STRING:
        case IRON_TYPE_VOID:  case IRON_TYPE_NULL:  case IRON_TYPE_ERROR:
            return true; /* same kind == same primitive */

        case IRON_TYPE_NULLABLE:
            return type_equals(a->nullable.inner, b->nullable.inner, promises);

        case IRON_TYPE_RC:
            return type_equals(a->rc.inner, b->rc.inner, promises);

        /* Phase 27 POL-08 (Plan 27-02): weak rc T equality is structural on
         * the inner type — mirrors the rc arm.  weak rc T and rc T are NEVER
         * equal (distinct enum tags); the caller must explicitly upgrade()
         * or downgrade() to move between the two regimes. */
        case IRON_TYPE_WEAK_RC:
            return type_equals(a->weak_rc.inner, b->weak_rc.inner, promises);

        /* Phase 20 PTR-01 + Phase 25 PTR-02: structural equality on
         * (pointee, is_var, is_unchecked). RESEARCH Pitfall 2: is_unchecked
         * MUST be included so `*T` and `*unchecked T` are NOT equal. Without
         * this, regime isolation in types_assignable would be silently broken. */
        case IRON_TYPE_PTR:
            return a->ptr.is_unchecked == b->ptr.is_unchecked &&
                   type_equals(a->ptr.pointee, b->ptr.pointee, promises);

        case IRON_TYPE_SIMD:
            return a->simd.lanes == b->simd.lanes && a->simd.mask == b->simd.mask &&
                   type_equals(a->simd.elem, b->simd.elem, promises);
        case IRON_TYPE_VIEW:
            return a->view.is_mut == b->view.is_mut &&
                   type_equals(a->view.elem, b->view.elem, promises);

        case IRON_TYPE_ARRAY:
            /* Phase 23 VEC: [T; <=N] and [T; N] are DISJOINT types — is_bounded must match. */
            return a->array.size == b->array.size &&
                   a->array.storage_align == b->array.storage_align &&
                   a->array.is_bounded == b->array.is_bounded &&
                   type_equals(a->array.elem, b->array.elem, promises);

        case IRON_TYPE_FUNC: {
            if (promises && a->func.is_threadsafe != b->func.is_threadsafe) return false;
            if (a->func.param_count != b->func.param_count) return false;
            if (!type_equals(a->func.return_type, b->func.return_type, promises)) return false;
            for (int i = 0; i < a->func.param_count; i++) {
                if (!type_equals(a->func.param_types[i], b->func.param_types[i], promises))
                    return false;
            }
            return true;
        }

        case IRON_TYPE_OBJECT:
            if (a->object.decl != b->object.decl) return false;
            /* Runtime containers carry their element types on the object
             * type; a side without them (an elem-less constructor result
             * waiting for the binding's annotation) matches any. */
            if (a->object.elem && b->object.elem &&
                !type_equals(a->object.elem, b->object.elem, promises)) return false;
            if (a->object.elem2 && b->object.elem2 &&
                !type_equals(a->object.elem2, b->object.elem2, promises)) return false;
            return true;

        case IRON_TYPE_INTERFACE:
            return a->interface.decl == b->interface.decl;

        case IRON_TYPE_ENUM:
            if (a->enu.decl != b->enu.decl) return false;
            if (a->enu.type_arg_count != b->enu.type_arg_count) return false;
            for (int i = 0; i < a->enu.type_arg_count; i++) {
                if (!type_equals(a->enu.type_args[i], b->enu.type_args[i], promises))
                    return false;
            }
            return true;

        case IRON_TYPE_GENERIC_PARAM: {
            if (!a->generic_param.name || !b->generic_param.name) return false;
            return strcmp(a->generic_param.name, b->generic_param.name) == 0 &&
                   type_equals(a->generic_param.constraint, b->generic_param.constraint, promises);
        }

        case IRON_TYPE_TUPLE: {
            if (a->tuple.elem_count != b->tuple.elem_count) return false;
            for (int i = 0; i < a->tuple.elem_count; i++) {
                if (!type_equals(a->tuple.elem_types[i],
                                      b->tuple.elem_types[i], promises)) {
                    return false;
                }
            }
            return true;
        }
    }
    return false;
}

bool iron_type_equals(const Iron_Type *a, const Iron_Type *b) {
    return type_equals(a, b, true);
}

bool iron_type_same_value(const Iron_Type *a, const Iron_Type *b) {
    return type_equals(a, b, false);
}

/* Type trees are finite, so the limit only guards the stack; past it the
 * answer is "no equality", which keeps it monotone: every enum payload of
 * an enum with an equality has one too, as its <Enum>_eq needs. */
#define ENUM_EQUALITY_MAX_DEPTH 64

static bool enum_has_equality(const Iron_Type *t, int depth) {
    if (!t || t->kind != IRON_TYPE_ENUM) return true;
    if (depth > ENUM_EQUALITY_MAX_DEPTH) return false;
    const Iron_EnumDecl *ed = t->enu.decl;
    if (!ed || !t->enu.variant_payload_types) return true;
    for (int j = 0; j < ed->variant_count; j++) {
        const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[j];
        if (!ev || !t->enu.variant_payload_types[j]) continue;
        for (int k = 0; k < ev->payload_count; k++) {
            const Iron_Type *pt = t->enu.variant_payload_types[j][k];
            if (!pt || pt == t || pt->kind == IRON_TYPE_VOID) continue;
            if (pt->kind == IRON_TYPE_ENUM) {
                /* t itself (a recursive payload, boxed by the same test)
                 * is skipped; another instance of the same generic enum
                 * is not: Opt[Pt] inside Opt[Opt[Pt]]. */
                if (iron_type_equals(pt, t)) continue;
                if (!enum_has_equality(pt, depth + 1)) return false;
            } else if (pt->kind != IRON_TYPE_STRING && pt->kind != IRON_TYPE_BOOL &&
                       !iron_type_is_numeric(pt)) {
                return false;
            }
        }
    }
    return true;
}

bool iron_type_enum_has_equality(const Iron_Type *t) {
    return enum_has_equality(t, 0);
}

/* ── Type to string ──────────────────────────────────────────────────────── */

typedef enum { SPELL_DISPLAY, SPELL_ABI, SPELL_INSTANCE } TypeSpelling;

static const char *type_spelling(const Iron_Type *t, Iron_Arena *a, TypeSpelling form) {
    bool abi = form == SPELL_ABI;
    if (!t) return "<null>";

    switch (t->kind) {
        case IRON_TYPE_INT:     return "Int";
        case IRON_TYPE_INT8:    return "Int8";
        case IRON_TYPE_INT16:   return "Int16";
        case IRON_TYPE_INT32:   return "Int32";
        case IRON_TYPE_INT64:   return "Int64";
        case IRON_TYPE_UINT:    return "UInt";
        case IRON_TYPE_UINT8:   return "UInt8";
        case IRON_TYPE_UINT16:  return "UInt16";
        case IRON_TYPE_UINT32:  return "UInt32";
        case IRON_TYPE_UINT64:  return "UInt64";
        case IRON_TYPE_FLOAT:   return "Float";
        case IRON_TYPE_FLOAT32: return "Float32";
        case IRON_TYPE_FLOAT64: return "Float64";
        case IRON_TYPE_BOOL:    return "Bool";
        case IRON_TYPE_STRING:  return "String";
        case IRON_TYPE_VOID:    return "Void";
        case IRON_TYPE_NULL:    return "Null";
        case IRON_TYPE_ERROR:   return "<error>";

        case IRON_TYPE_NULLABLE: {
            const char *inner = type_spelling(t->nullable.inner, a, form);
            bool fn = t->nullable.inner && t->nullable.inner->kind == IRON_TYPE_FUNC;
            size_t len = strlen(inner) + (fn && form == SPELL_DISPLAY ? sizeof("optional ") : 2);
            char *buf = (char *)iron_arena_alloc(a, len, 1);
            /* HARD-09 REPLACE (CR-02, types.c:iron_type_to_string NULLABLE):
             * fall back to a stable static label so the analyzer can keep
             * formatting diagnostic messages even under arena pressure. */
            if (!buf) return "<oom?>";
            /* A nullable pointer is spelled as written, `?*T`: `*T?` is a
             * pointer to a `T?`, and generic instances are parsed back from
             * this text (`Holder[?*Cell]` had a `*Cell?` field). */
            /* Distinguish an optional function from a function returning
             * an optional, even as an argument of another instance. */
            if (fn && form == SPELL_DISPLAY)
                snprintf(buf, len, "optional %s", inner);
            else if (fn || (!abi && t->nullable.inner && t->nullable.inner->kind == IRON_TYPE_PTR))
                snprintf(buf, len, "?%s", inner);
            else
                snprintf(buf, len, "%s?", inner);
            return buf;
        }

        case IRON_TYPE_RC: {
            const char *prefix = abi ? "rc" : "shared";
            /* `shared [T]` is spelled as written, not as its wrapper object.
             * Not in mangled names (#1215): the wrapper's `items` field has
             * a type only once the instance is materialized, so a name built
             * before that and one built after named the same type twice. The
             * wrapper's name is fixed when it is requested. An unordered
             * annotation already supplies its element type and must name
             * a different generic instance from the ordered one (#1675). */
            if (t->rc.inner && t->rc.inner->kind == IRON_TYPE_OBJECT &&
                (!abi || t->rc.inner->object.unordered_items) &&
                t->rc.inner->object.decl && t->rc.inner->object.decl->name &&
                strncmp(t->rc.inner->object.decl->name, "__RcList__", 10) == 0 &&
                t->rc.inner->object.decl->field_count > 0) {
                Iron_Field *f0 = (Iron_Field *)t->rc.inner->object.decl->fields[0];
                Iron_Type *lt = t->rc.inner->object.unordered_items;
                const char *attr = lt ? ", unordered" : "";
                if (!lt && f0) lt = f0->resolved_type;
                if (lt && lt->kind == IRON_TYPE_ARRAY && lt->array.elem) {
                    const char *el = type_spelling(lt->array.elem, a, form);
                    size_t blen = strlen(prefix) + strlen(el) + strlen(attr) + sizeof(" []");
                    char *b = (char *)iron_arena_alloc(a, blen, 1);
                    if (!b) return "<oom shared>";
                    snprintf(b, blen, "%s [%s%s]", prefix, el, attr);
                    return b;
                }
            }
            const char *inner = type_spelling(t->rc.inner, a, form);
            /* A handle to an optional is not `shared T?`, the optional
             * handle (#1306): it is spelled with the parentheses. */
            bool paren = !abi && t->rc.inner && t->rc.inner->kind == IRON_TYPE_NULLABLE;
            size_t len = strlen(prefix) + strlen(inner) + 4;
            char *buf = (char *)iron_arena_alloc(a, len, 1);
            /* HARD-09 REPLACE (CR-02, types.c:iron_type_to_string RC). */
            if (!buf) return "<oom shared>";
            snprintf(buf, len, paren ? "%s (%s)" : "%s %s", prefix, inner);
            return buf;
        }

        /* Phase 27 POL-08 (Plan 27-02): weak rc T rendering. */
        case IRON_TYPE_WEAK_RC: {
            const char *inner = type_spelling(t->weak_rc.inner, a, form);
            const char *prefix = abi ? "weak rc" : "weak";
            size_t len = strlen(prefix) + strlen(inner) + 2;
            char *buf = (char *)iron_arena_alloc(a, len, 1);
            if (!buf) return "<oom weak>";
            snprintf(buf, len, "%s %s", prefix, inner);
            return buf;
        }

        /* The enclosing nullable type supplies the optional prefix. */
        case IRON_TYPE_PTR: {
            const char *inner = type_spelling(t->ptr.pointee, a, form);
            /* Reserve space for the unchecked qualifier and the terminator. */
            size_t len = strlen(inner) + 20;
            char *buf = (char *)iron_arena_alloc(a, len, 1);
            if (!buf) return "<oom ptr>";
            snprintf(buf, len, "*%s%s",
                     t->ptr.is_unchecked ? "unchecked " : "",
                     inner);
            return buf;
        }

        case IRON_TYPE_SIMD: {
            char buf[64];
            snprintf(buf, sizeof(buf), "%s[%s, %u]", t->simd.mask ? "Mask" : "Simd",
                     type_spelling(t->simd.elem, a, form), t->simd.lanes);
            return iron_arena_strdup(a, buf, strlen(buf));
        }
        case IRON_TYPE_VIEW: {
            if (iron_type_is_bytes(t)) return "Bytes";
            const char *elem = type_spelling(t->view.elem, a, form);
            size_t len = strlen(elem) + 12; /* "ViewMut[" + elem + "]" + NUL */
            char *buf = (char *)iron_arena_alloc(a, len, 1);
            if (!buf) return "<oom view>";
            snprintf(buf, len, "%s[%s]", t->view.is_mut ? "ViewMut" : "View", elem);
            return buf;
        }

        case IRON_TYPE_ARRAY: {
            const char *elem = type_spelling(t->array.elem, a, form);
            /* Build into arena directly; estimate max size generously */
            size_t elem_len = strlen(elem);
            size_t buf_size = elem_len + 36; /* "[" + elem + "; <=" + number + "]" + NUL */
            char *buf = (char *)iron_arena_alloc(a, buf_size, 1);
            /* HARD-09 REPLACE (CR-02, types.c:iron_type_to_string ARRAY). */
            if (!buf) return "<oom array>";
            if (t->array.storage_align == IRON_ALIGN_CACHELINE) {
                snprintf(buf, buf_size, "[%s, align: cacheline]", elem);
            } else if (t->array.storage_align) {
                snprintf(buf, buf_size, "[%s, align: %u]", elem, (unsigned)t->array.storage_align);
            } else if (t->array.size < 0) {
                snprintf(buf, buf_size, "[%s]", elem);
            } else if (t->array.is_bounded && !(g_spell_fixed && t->array.was_fixed)) {
                /* Phase 23 VEC: emit `[T; <=N]` form for bounded vector (Pitfall 6). */
                snprintf(buf, buf_size, "[%s; <=%d]", elem, t->array.size);
            } else {
                snprintf(buf, buf_size, "[%s; %d]", elem, t->array.size);
            }
            return buf;
        }

        case IRON_TYPE_FUNC: {
            /* Build "func(T1, T2, ...) -> R" (saturating on truncation) */
            char buf[512];
            int  pos = 0;
            pos = iron_sat_appendf(buf, pos, sizeof(buf), "%sfunc(", t->func.is_threadsafe ? "threadsafe " : "");
            for (int i = 0; i < t->func.param_count; i++) {
                if (i > 0)
                    pos = iron_sat_appendf(buf, pos, sizeof(buf), ", ");
                const char *ps = type_spelling(t->func.param_types[i], a, form);
                pos = iron_sat_appendf(buf, pos, sizeof(buf), "%s", ps);
            }
            const char *rs = type_spelling(t->func.return_type, a, form);
            pos = iron_sat_appendf(buf, pos, sizeof(buf), ") -> %s", rs);
            size_t len = (size_t)pos + 1;
            char *out = (char *)iron_arena_alloc(a, len, 1);
            /* HARD-09 REPLACE (CR-02, types.c:iron_type_to_string FUNC). */
            if (!out) return "<oom func>";
            memcpy(out, buf, len);
            return out;
        }

        case IRON_TYPE_OBJECT:
            /* Phase 59 02: return the concrete object decl name so tuple
             * mangling in tuple_build_mangled_name produces distinct struct
             * names for tuples containing different object types. Prior to
             * this fix both (Foo, Int) and (Bar, Int) mangled to
             * `Iron_Tuple__object__Int` causing silent C-level name
             * collisions. */
            if (t->object.decl && t->object.decl->name) {
                /* Map[K, V], Set[T] and the runtime containers (Channel[T],
                 * Mutex[T], Box[T], ...) print their element types, which is
                 * how a user wrote them ("expected 'Channel', got 'Channel'"
                 * named neither). */
                const char *on = t->object.decl->name;
                if (strcmp(on, "IronTaskHandle") == 0) on = "Task";
                if (t->object.elem) {
                    const char *k = type_spelling(t->object.elem, a, form);
                    const char *v = t->object.elem2 ? type_spelling(t->object.elem2, a, form) : NULL;
                    size_t n = strlen(on) + strlen(k) + (v ? strlen(v) + 2 : 0) + 3;
                    char *buf = (char *)iron_arena_alloc(a, n, 1);
                    if (!buf) return on;
                    if (v) snprintf(buf, n, "%s[%s, %s]", on, k, v);
                    else snprintf(buf, n, "%s[%s]", on, k);
                    return buf;
                }
                return on;
            }
            return "<object>";

        case IRON_TYPE_INTERFACE:
            /* Phase 59 02: same rationale as IRON_TYPE_OBJECT above. */
            if (t->interface.decl && t->interface.decl->name) return t->interface.decl->name;
            return "<interface>";

        case IRON_TYPE_ENUM: {
            if (!t->enu.decl) return "<enum>";
            if (t->enu.type_arg_count == 0) return t->enu.decl->name;
            /* Generic enum: build "Option[Int]" style string (saturating) */
            char buf[512];
            int pos = 0;
            pos = iron_sat_appendf(buf, pos, sizeof(buf), "%s[", t->enu.decl->name);
            for (int i = 0; i < t->enu.type_arg_count; i++) {
                if (i > 0)
                    pos = iron_sat_appendf(buf, pos, sizeof(buf), ", ");
                const char *as = type_spelling(t->enu.type_args[i], a, form);
                pos = iron_sat_appendf(buf, pos, sizeof(buf), "%s", as);
            }
            pos = iron_sat_appendf(buf, pos, sizeof(buf), "]");
            size_t len = (size_t)pos + 1;
            char *out = (char *)iron_arena_alloc(a, len, 1);
            /* HARD-09 REPLACE (CR-02, types.c:iron_type_to_string ENUM generic). */
            if (!out) return "<oom enum>";
            memcpy(out, buf, len);
            return out;
        }

        case IRON_TYPE_GENERIC_PARAM:
            /* A template's Result[T, E] and an instance with user types
             * named T and E must have distinct keys, also inside composite
             * arguments. A source type name cannot start with a digit. */
            if (abi && t->generic_param.name) {
                size_t n = strlen(t->generic_param.name);
                char *out = iron_arena_alloc(a, n + 2, 1);
                if (!out) return "<oom parameter>";
                out[0] = '0';
                memcpy(out + 1, t->generic_param.name, n + 1);
                return out;
            }
            return t->generic_param.name ? t->generic_param.name : "<T>";

        case IRON_TYPE_TUPLE: {
            /* Build "(T0, T1, ...)" — recurse into each element (saturating). */
            char buf[1024];
            int pos = 0;
            pos = iron_sat_appendf(buf, pos, sizeof(buf), "(");
            for (int i = 0; i < t->tuple.elem_count; i++) {
                if (i > 0)
                    pos = iron_sat_appendf(buf, pos, sizeof(buf), ", ");
                const char *es = type_spelling(t->tuple.elem_types[i], a, form);
                pos = iron_sat_appendf(buf, pos, sizeof(buf), "%s",
                                       es ? es : "<null>");
                if (pos >= (int)sizeof(buf) - 2) break;
            }
            pos = iron_sat_appendf(buf, pos, sizeof(buf), ")");
            size_t len = (size_t)pos + 1;
            char *out = (char *)iron_arena_alloc(a, len, 1);
            /* HARD-09 REPLACE (CR-02, types.c:iron_type_to_string TUPLE). */
            if (!out) return "<oom tuple>";
            memcpy(out, buf, len);
            return out;
        }
    }
    return "<unknown>";
}

const char *iron_type_to_string(const Iron_Type *t, Iron_Arena *a) {
    return type_spelling(t, a, SPELL_DISPLAY);
}

const char *iron_type_for_instance(const Iron_Type *t, Iron_Arena *a) {
    return type_spelling(t, a, SPELL_INSTANCE);
}

const char *iron_type_to_string_as_checked(const Iron_Type *t, Iron_Arena *a) {
    bool was = g_spell_fixed;
    g_spell_fixed = true;
    const char *text = iron_type_to_string(t, a);
    g_spell_fixed = was;
    return text;
}

const char *iron_type_for_mangling(const Iron_Type *t, Iron_Arena *a) {
    return type_spelling(t, a, SPELL_ABI);
}

/* ── Type predicates ─────────────────────────────────────────────────────── */

bool iron_type_is_integer(const Iron_Type *t) {
    if (!t) return false;
    switch ((int)(t->kind)) {
        case IRON_TYPE_INT:   case IRON_TYPE_INT8:  case IRON_TYPE_INT16:
        case IRON_TYPE_INT32: case IRON_TYPE_INT64:
        case IRON_TYPE_UINT:  case IRON_TYPE_UINT8: case IRON_TYPE_UINT16:
        case IRON_TYPE_UINT32: case IRON_TYPE_UINT64:
            return true;
        /* -Wswitch-enum opt-out: predicate is strictly for integer kinds;
         * every other Iron_TypeKind (FLOAT*, BOOL, STRING, OBJECT, ...) is
         * intentionally non-integer. */
        default:
            return false;
    }
}

bool iron_type_is_float(const Iron_Type *t) {
    if (!t) return false;
    switch ((int)(t->kind)) {
        case IRON_TYPE_FLOAT:
        case IRON_TYPE_FLOAT32:
        case IRON_TYPE_FLOAT64:
            return true;
        /* -Wswitch-enum opt-out: predicate is strictly for float kinds; every
         * other Iron_TypeKind is intentionally non-float. */
        default:
            return false;
    }
}

/* Is `t` one of the runtime's reference counted handles a closure or a
 * task may share (manual 7.1)? Their guards are not: they stay nocopy. */
bool iron_type_is_shared_handle(const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name)
        return false;
    const char *n = t->object.decl->name;
    return strcmp(n, "Mutex") == 0 || strcmp(n, "Channel") == 0 ||
           strcmp(n, "RWLock") == 0 || strcmp(n, "Arena") == 0;
}

/* ── Interfaces with a nocopy implementor (#1341) ─────────────────────── */

/* The program whose declarations say which objects implement an
 * interface. Per thread: the language server analyzes on several. */
static _Thread_local const Iron_Program *g_impl_program;

static void iface_cache_forget(void);

void iron_type_set_program(const void *program) {
    g_impl_program = (const Iron_Program *)program;
    iface_cache_forget();
}

/* All visits in a walk answer the same question. In particular an
 * interface in a held value asks about its implementors by value, even
 * if we reached the interface through a container. That question starts
 * a separate walk (iface_nocopy_cached). */
typedef struct {
    Iron_TypeSeen seen;
    bool include_handles;
    int through_containers;
    bool in_impl;
} NocopyWalk;

static const Iron_Type *nocopy_part(const Iron_Type *t, NocopyWalk *walk);

static bool object_names_iface(const Iron_ObjectDecl *od, const char *iface) {
    for (int j = 0; j < od->implements_count; j++)
        if (od->implements_names[j] && strcmp(od->implements_names[j], iface) == 0) return true;
    return false;
}

/* The declaration of the object named `name` (not a patch), or NULL. */
static const Iron_ObjectDecl *object_decl_named(const Iron_Program *p, int n, const char *name) {
    for (int i = 0; name && i < n; i++) {
        const Iron_Node *d = p->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
        if (!od->is_patch && od->name && strcmp(od->name, name) == 0) return od;
    }
    return NULL;
}

static bool may_hold_list(const Iron_Type *t, const Iron_Type *elem, Iron_TypeSeen *seen);

static bool impl_may_hold_list(const Iron_InterfaceDecl *iface, const Iron_Type *elem,
                               Iron_TypeSeen *seen) {
    const Iron_Program *p = g_impl_program;
    if (!p || !iface || !iface->name) return true;
    int n = p->decl_count + p->prelude_decl_count;
    for (int i = 0; i < n; i++) {
        const Iron_Node *d = p->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
        if (!object_names_iface(od, iface->name)) continue;
        if (od->is_patch) od = object_decl_named(p, n, od->target_type_name ? od->target_type_name
                                                                            : od->name);
        if (!od) return true;
        Iron_Type probe;
        memset(&probe, 0, sizeof(probe));
        probe.kind = IRON_TYPE_OBJECT;
        probe.object.decl = (Iron_ObjectDecl *)od;
        if (may_hold_list(&probe, elem, seen)) return true;
    }
    return false;
}

/* What was met before said no, or is still being asked. */
static bool may_hold_list(const Iron_Type *t, const Iron_Type *elem, Iron_TypeSeen *seen) {
    if (!t) return true;
    bool numbers = iron_type_is_numeric(elem);
    switch ((int)t->kind) {
        case IRON_TYPE_BOOL: case IRON_TYPE_VOID: case IRON_TYPE_NULL: case IRON_TYPE_SIMD:
        case IRON_TYPE_ERROR:
            return false;
        case IRON_TYPE_STRING:
            return elem->kind == IRON_TYPE_UINT8;
        case IRON_TYPE_NULLABLE:
            return may_hold_list(t->nullable.inner, elem, seen);
        case IRON_TYPE_VIEW:
            return iron_type_equals(t->view.elem, elem) || may_hold_list(t->view.elem, elem, seen);
        case IRON_TYPE_ARRAY:
            return iron_type_equals(t->array.elem, elem) || may_hold_list(t->array.elem, elem, seen);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (may_hold_list(t->tuple.elem_types[i], elem, seen)) return true;
            return false;
        case IRON_TYPE_ENUM: {
            const Iron_EnumDecl *ed = t->enu.decl;
            if (!ed) return true;
            if (!ed->has_payloads) return false;
            if (!t->enu.variant_payload_types || iron_type_enum_has_boxed_payload(t)) return true;
            for (int i = 0; i < ed->variant_count; i++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[i];
                const Iron_Type **pts = (const Iron_Type **)t->enu.variant_payload_types[i];
                if (ev && ev->payload_count > 0 && !pts) return true;
                for (int k = 0; ev && k < ev->payload_count; k++)
                    if (may_hold_list(pts[k], elem, seen)) return true;
            }
            return false;
        }
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            /* (The numbers of an object that is not copied may be a buffer,
             * #2344: one of numbers.) */
            if (!od || t->object.elem || t->object.elem2 || od->generic_param_count > 0 ||
                (od->is_nocopy && numbers))
                return true;
            if (!iron_seen_enter(seen, od)) return false;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (!f || f->kind != IRON_NODE_FIELD ||
                    may_hold_list(f->resolved_type ? f->resolved_type : f->field_type_cached, elem,
                                  seen))
                    return true;
            }
            return false;
        }
        case IRON_TYPE_INTERFACE:
            if (!t->interface.decl) return true;
            if (!iron_seen_enter(seen, t->interface.decl)) return false;
            return impl_may_hold_list(t->interface.decl, elem, seen);
        default:
            return !iron_type_is_numeric(t);
    }
}

bool iron_type_may_hold_list_of(const Iron_Type *t, const Iron_Type *elem) {
    if (!t || !elem || elem->kind == IRON_TYPE_GENERIC_PARAM) return true;
    Iron_TypeSeen seen;
    iron_seen_init(&seen);
    bool may = may_hold_list(t, elem, &seen);
    iron_seen_free(&seen);
    return may;
}

/* The first declared implementor of `iface` (an `impl` on the object or
 * on a patch of it, in this program or a module it imports) that is or
 * holds a nocopy part; NULL when none does. */
static const Iron_ObjectDecl *iface_nocopy_impl(const Iron_InterfaceDecl *iface,
                                               NocopyWalk *walk) {
    const Iron_Program *p = g_impl_program;
    if (!p || !iface || !iface->name) return NULL;
    int n = p->decl_count + p->prelude_decl_count;
    for (int i = 0; i < n; i++) {
        const Iron_Node *d = p->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
        if (od->generic_param_count > 0 || !object_names_iface(od, iface->name)) continue;
        if (od->is_patch) od = object_decl_named(p, n, od->target_type_name ? od->target_type_name
                                                                            : od->name);
        if (!od) continue;
        Iron_Type probe;
        memset(&probe, 0, sizeof(probe));
        probe.kind = IRON_TYPE_OBJECT;
        probe.object.decl = (Iron_ObjectDecl *)od;
        if (od->is_nocopy || nocopy_part(&probe, walk)) return od;
    }
    return NULL;
}

/* A cached answer must cover the whole interface. Do not inherit visited
 * types from the path that asked, or cache a partial answer inside a cycle. */
static const Iron_ObjectDecl *iface_nocopy_walk(const Iron_InterfaceDecl *iface, int level) {
    NocopyWalk walk = { .through_containers = level, .in_impl = true };
    iron_seen_enter(&walk.seen, iface);
    const Iron_ObjectDecl *r = iface_nocopy_impl(iface, &walk);
    iron_seen_free(&walk.seen);
    return r;
}

/* The answer per interface, for the declarations as they are: a generic
 * instance materialized later adds declarations and clears it. */
typedef struct { const Iron_InterfaceDecl *key; const Iron_ObjectDecl *value; } IfaceNocopyEntry;
static _Thread_local IfaceNocopyEntry *g_iface_cache;
static _Thread_local size_t g_iface_cache_n, g_iface_cache_cap;
static _Thread_local const Iron_Program *g_iface_cache_program;
static _Thread_local int g_iface_cache_decls;

/* An entry answers for one analysis only: a later program may be allocated
 * where this one was, with as many declarations (#1526). */
static void iface_cache_forget(void) {
    free(g_iface_cache);
    g_iface_cache = NULL;
    g_iface_cache_n = g_iface_cache_cap = 0;
    g_iface_cache_program = NULL;
    g_iface_cache_decls = 0;
}

static const Iron_ObjectDecl *iface_nocopy_cached(const Iron_InterfaceDecl *iface) {
    const Iron_Program *p = g_impl_program;
    if (!p) return NULL;
    int n = p->decl_count + p->prelude_decl_count;
    if (g_iface_cache_program != p || g_iface_cache_decls != n) {
        g_iface_cache_n = 0;
        g_iface_cache_program = p;
        g_iface_cache_decls = n;
    }
    for (size_t i = 0; i < g_iface_cache_n; i++)
        if (g_iface_cache[i].key == iface) return g_iface_cache[i].value;
    const Iron_ObjectDecl *r = iface_nocopy_walk(iface, 0);
    if (g_iface_cache_n == g_iface_cache_cap) {
        size_t cap = g_iface_cache_cap ? g_iface_cache_cap * 2 : 16;
        IfaceNocopyEntry *grown = realloc(g_iface_cache, cap * sizeof(*grown));
        if (!grown) return r;
        g_iface_cache = grown;
        g_iface_cache_cap = cap;
    }
    g_iface_cache[g_iface_cache_n].key = iface;
    g_iface_cache[g_iface_cache_n].value = r;
    g_iface_cache_n++;
    return r;
}

const struct Iron_ObjectDecl *iron_type_iface_nocopy_impl(const Iron_Type *iface) {
    if (!iface || iface->kind != IRON_TYPE_INTERFACE) return NULL;
    return iface_nocopy_cached(iface->interface.decl);
}

const struct Iron_ObjectDecl *iron_type_iface_keeping_impl(const Iron_Type *iface) {
    if (!iface || iface->kind != IRON_TYPE_INTERFACE) return NULL;
    return iface_nocopy_walk(iface->interface.decl, 2);
}

const Iron_Type *iron_type_arena(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
           strcmp(t->object.decl->name, "Arena") == 0 ? t : NULL;
}

/* The nocopy object type `t` is or holds by value (through fields, fixed
 * arrays, optionals, tuples and enum payloads), or NULL. A dynamic list is
 * left to the list rule (E0328); rc, weak rc and pointers share. The
 * counted handles (Mutex, Channel, RWLock) are nocopy like any other: only
 * a capture of a binding that is itself one shares it, and that exception
 * is the capture rule's (capture.c), not this function's (#1828). An
 * interface counts as the nocopy part when one of its declared
 * implementors is or holds one (#1341): its values are move-only. The
 * parameter ABI (include_handles, iron_type_lent_part) leaves interfaces
 * out: an interface parameter stays a value the callee does not drop. */
static const Iron_Type *nocopy_part(const Iron_Type *t, NocopyWalk *walk) {
    if (!t) return NULL;
    /* A tuple can share its children too. Keep the recursion guard for
     * wrappers that have no declaration of their own. */
    if (t->kind == IRON_TYPE_TUPLE || t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_ARRAY) {
        if (!iron_seen_enter(&walk->seen, t)) return NULL;
    } else if (!iron_type_enter(&walk->seen, t)) return NULL;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE:
            return nocopy_part(t->nullable.inner, walk);
        case IRON_TYPE_ARRAY:
            if (t->array.size < 0 && !t->array.is_bounded && !walk->through_containers) return NULL;
            return nocopy_part(t->array.elem, walk);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++) {
                const Iron_Type *r = nocopy_part(t->tuple.elem_types[i], walk);
                if (r) return r;
            }
            return NULL;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types) return NULL;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                Iron_EnumVariant *ev = (Iron_EnumVariant *)t->enu.decl->variants[v];
                if (!ev || !t->enu.variant_payload_types[v]) continue;
                for (int k = 0; k < ev->payload_count; k++) {
                    const Iron_Type *r =
                        nocopy_part(t->enu.variant_payload_types[v][k], walk);
                    if (r) return r;
                }
            }
            return NULL;
        case IRON_TYPE_OBJECT: {
            if (!t->object.decl) return NULL;
            Iron_ObjectDecl *od = t->object.decl;
            if (od->is_nocopy) return t;
            if (walk->through_containers && t->object.elem && od->name &&
                (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0)) {
                const Iron_Type *r = nocopy_part(t->object.elem, walk);
                return r ? r : nocopy_part(t->object.elem2, walk);
            }
            for (int i = 0; i < od->field_count; i++) {
                Iron_Field *f = (Iron_Field *)od->fields[i];
                /* An object destroys the arena in its field, so it has one
                 * owner, as one that holds a lock has (#1872). */
                const Iron_Type *r = f ? iron_type_arena(f->resolved_type) : NULL;
                if (r) return r;
                r = f ? nocopy_part(f->resolved_type, walk) : NULL;
                if (r) return r;
            }
            return NULL;
        }
        case IRON_TYPE_INTERFACE:
            if (walk->include_handles || !t->interface.decl) return NULL;
            /* Level 2 follows containers in implementors too (#2400).
             * Only the by-value answer belongs in the cache. */
            if (walk->in_impl || walk->through_containers == 2)
                return iface_nocopy_impl(t->interface.decl, walk) ? t : NULL;
            return iface_nocopy_cached(t->interface.decl) ? t : NULL;
        default:
            return NULL;
    }
}

static const Iron_Type *find_nocopy_part(const Iron_Type *t, bool include_handles, int level) {
    NocopyWalk walk = { .include_handles = include_handles, .through_containers = level };
    const Iron_Type *r = nocopy_part(t, &walk);
    iron_seen_free(&walk.seen);
    return r;
}

/* A type that holds an interface value by value (an object field, a tuple
 * part, an element of a fixed array or a bounded vector, an enum payload,
 * each through an optional): never copied implicitly (#1376).
 * `through_containers` also looks inside what owns its elements and is
 * never copied implicitly itself: a list, a map or a set (#1523). A value
 * of such a type is not an interface holder for the binding rules (a list
 * has its own rule), but handing out a copy of it copies every interface
 * value in it. A fixed array, a bounded vector and an enum payload hold
 * their parts by value like an object field (#1566). */
static bool holds_interface(const Iron_Type *t, Iron_TypeSeen *seen,
                            bool through_containers) {
    IRON_TYPE_WALK_START(bool, seen, holds_interface(t, &start, through_containers));
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t) return false;
    if (t->kind == IRON_TYPE_INTERFACE) return true;
    if (!iron_type_enter(seen, t)) return false;
    if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (holds_interface(t->tuple.elem_types[i], seen, through_containers)) return true;
        return false;
    }
    if (t->kind == IRON_TYPE_ARRAY) {
        /* A fixed array and a bounded vector keep their elements in the
         * value itself (#1566); a dynamic list owns them elsewhere. */
        if (t->array.size >= 0 || t->array.is_bounded)
            return holds_interface(t->array.elem, seen, through_containers);
        return through_containers && holds_interface(t->array.elem, seen, true);
    }
    if (t->kind == IRON_TYPE_ENUM) {
        /* An enum keeps its payloads by value (#1566). */
        if (!t->enu.decl || !t->enu.variant_payload_types) return false;
        for (int v = 0; v < t->enu.decl->variant_count; v++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)t->enu.decl->variants[v];
            if (!ev || !t->enu.variant_payload_types[v]) continue;
            for (int k = 0; k < ev->payload_count; k++)
                if (holds_interface(t->enu.variant_payload_types[v][k], seen,
                                    through_containers))
                    return true;
        }
        return false;
    }
    if (t->kind != IRON_TYPE_OBJECT || !t->object.decl) return false;
    if (t->object.elem && t->object.decl->name &&
        (strcmp(t->object.decl->name, "Map") == 0 || strcmp(t->object.decl->name, "Set") == 0))
        return through_containers &&
               (holds_interface(t->object.elem, seen, true) ||
                holds_interface(t->object.elem2, seen, true));
    if (through_containers && iron_type_is_shared_handle(t)) return false;
    Iron_ObjectDecl *od = t->object.decl;
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
        if (holds_interface(ft, seen, through_containers)) return true;
    }
    return false;
}

static bool holds_pointer(const Iron_Type *t, Iron_TypeSeen *seen) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t) return false;
    if (t->kind == IRON_TYPE_PTR) return !t->ptr.is_unchecked;
    if (!iron_type_enter(seen, t)) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_ARRAY:
            return holds_pointer(t->array.elem, seen);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (holds_pointer(t->tuple.elem_types[i], seen)) return true;
            return false;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types) return false;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                Iron_EnumVariant *ev = (Iron_EnumVariant *)t->enu.decl->variants[v];
                if (!ev || !t->enu.variant_payload_types[v]) continue;
                for (int k = 0; k < ev->payload_count; k++)
                    if (holds_pointer(t->enu.variant_payload_types[v][k], seen)) return true;
            }
            return false;
        case IRON_TYPE_OBJECT: {
            if (!t->object.decl) return false;
            if (t->object.elem && (holds_pointer(t->object.elem, seen) ||
                                   holds_pointer(t->object.elem2, seen))) return true;
            const Iron_ObjectDecl *od = t->object.decl;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                const Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
                if (holds_pointer(ft, seen)) return true;
            }
            return false;
        }
        default:
            return false;
    }
}

bool iron_type_holds_pointer(const Iron_Type *t) {
    Iron_TypeSeen seen = {0};
    bool r = holds_pointer(t, &seen);
    iron_seen_free(&seen);
    return r;
}

/* Whether the bytes of a value of type `t` include an interface value: the
 * type is one, or keeps one in a field, a tuple part, an optional, an
 * element of a fixed or bounded array or an enum payload. A list, a map, a
 * set, a pointer and a shared handle keep theirs elsewhere. Writing such a
 * value into a place replaces the interface values that were there
 * (#2105). A payload the enum keeps in a box counts too: saying yes for a
 * place that holds none costs a lookup, saying no would miss one. */
static bool stores_interface(const Iron_Type *t, Iron_TypeSeen *seen,
                             bool enums) {
    IRON_TYPE_WALK_START(bool, seen, stores_interface(t, &start, enums));
    if (!t) return false;
    if (t->kind == IRON_TYPE_INTERFACE) return true;
    if (!iron_type_enter(seen, t)) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE:
            return stores_interface(t->nullable.inner, seen, enums);
        case IRON_TYPE_ARRAY:
            if (t->array.size < 0 && !t->array.is_bounded) return false;
            return stores_interface(t->array.elem, seen, enums);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (stores_interface(t->tuple.elem_types[i], seen, enums)) return true;
            return false;
        case IRON_TYPE_ENUM:
            if (enums && t->enu.decl && t->enu.decl->has_payloads) return true;
            if (!t->enu.decl || !t->enu.variant_payload_types) return false;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                Iron_EnumVariant *ev = (Iron_EnumVariant *)t->enu.decl->variants[v];
                if (!ev || !t->enu.variant_payload_types[v]) continue;
                for (int k = 0; k < ev->payload_count; k++)
                    if (stores_interface(t->enu.variant_payload_types[v][k], seen, enums))
                        return true;
            }
            return false;
        case IRON_TYPE_OBJECT: {
            Iron_ObjectDecl *od = t->object.decl;
            if (!od) return false;
            if (t->object.elem && od->name &&
                (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0))
                return false;
            for (int i = 0; i < od->field_count; i++) {
                Iron_Field *f = (Iron_Field *)od->fields[i];
                Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
                if (stores_interface(ft, seen, enums)) return true;
            }
            return false;
        }
        default:
            return false;
    }
}

bool iron_type_stores_interface(const Iron_Type *t) {
    return stores_interface(t, NULL, false);
}

/* Whether the bytes of a value of type `t` may hold the flag of an
 * optional that a call can pin (#2336, iron_runtime.h): the type is an
 * optional, or keeps one in a field, a tuple part or an element of a fixed
 * or bounded array. A list, a map, a set, a pointer and a handle keep
 * theirs elsewhere. A call pins an optional it reaches from a place
 * through fields, such elements and other optionals only, but that place
 * may itself lie in the payload of an enum or in an interface value (the
 * `self` of a method of an implementor), so those say yes as well.
 * Every type that is not known says yes: a yes for a place that holds no
 * optional costs one load, a no would miss a write. */
static bool stores_optional(const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, stores_optional(t, &start));
    if (!t) return true;
    if (!iron_type_enter(seen, t)) return false;
    if (iron_type_is_numeric(t)) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE:
        case IRON_TYPE_NULL:
            return true;
        case IRON_TYPE_BOOL:
        case IRON_TYPE_VOID:
        case IRON_TYPE_STRING:
        case IRON_TYPE_PTR:
        case IRON_TYPE_RC:
        case IRON_TYPE_WEAK_RC:
        case IRON_TYPE_FUNC:
        case IRON_TYPE_VIEW:
        case IRON_TYPE_SIMD:
            return false;
        case IRON_TYPE_ENUM:
            /* A write of an enum with payloads or of an interface value
             * may put another variant over an object a call is running
             * in: the look at the pins costs one load there. */
            return t->enu.decl ? t->enu.decl->has_payloads : true;
        case IRON_TYPE_INTERFACE:
            return true;
        case IRON_TYPE_ARRAY:
            if (t->array.size < 0 && !t->array.is_bounded) return false;
            /* The length of a bounded vector says which of its elements
             * are there, as the flag of an optional does (#2483). */
            if (t->array.is_bounded) return true;
            return stores_optional(t->array.elem, seen);
        case IRON_TYPE_TUPLE:
            if (!t->tuple.elem_types) return true;
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (stores_optional(t->tuple.elem_types[i], seen)) return true;
            return false;
        case IRON_TYPE_OBJECT: {
            Iron_ObjectDecl *od = t->object.decl;
            if (!od || !od->name) return true;
            if (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0) return false;
            /* An instance of a generic object: its fields are written
             * with the parameters, which may stand for an optional. */
            if (od->generic_param_count > 0 || od->extends_name || t->object.elem || t->object.elem2)
                return true;
            for (int i = 0; i < od->field_count; i++) {
                Iron_Field *f = (Iron_Field *)od->fields[i];
                Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
                if (stores_optional(ft, seen)) return true;
            }
            return false;
        }
        default:
            return true;
    }
}

bool iron_type_stores_optional(const Iron_Type *t) {
    return stores_optional(t, NULL);
}

/* Whether the bytes of a value of type `t` may include a bounded vector or
 * an optional: the type is one, or keeps one in a field, a tuple part, an optional, an
 * element of a fixed array, an enum payload or an interface value. A
 * write of such a value may leave a vector that was there with fewer
 * elements, or an optional with no value, which ends the pointers made to
 * the elements (#2848) and into the value (#2995). Every type that is not known says yes: a yes for a place that holds none
 * costs one load, a no would miss a write. */
static bool stores_emptied(const Iron_Type *t, bool optionals, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, stores_emptied(t, optionals, &start));
    if (!t) return true;
    if (!iron_type_enter(seen, t)) return false;
    if (iron_type_is_numeric(t)) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_BOOL:
        case IRON_TYPE_VOID:
        case IRON_TYPE_STRING:
        case IRON_TYPE_PTR:
        case IRON_TYPE_RC:
        case IRON_TYPE_WEAK_RC:
        case IRON_TYPE_FUNC:
        case IRON_TYPE_VIEW:
        case IRON_TYPE_SIMD:
            return false;
        case IRON_TYPE_NULLABLE:
            return optionals || stores_emptied(t->nullable.inner, optionals, seen);
        case IRON_TYPE_NULL:
            return true;
        case IRON_TYPE_INTERFACE:
            return true;
        case IRON_TYPE_ENUM:
            /* By the payload types of this instance; one that is not
             * known counts as holding a vector. */
            if (!t->enu.decl) return true;
            if (!t->enu.decl->has_payloads) return false;
            if (!t->enu.variant_payload_types) return true;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                Iron_EnumVariant *ev = (Iron_EnumVariant *)t->enu.decl->variants[v];
                if (!ev || ev->payload_count == 0) continue;
                if (!t->enu.variant_payload_types[v]) return true;
                for (int k = 0; k < ev->payload_count; k++)
                    if (stores_emptied(t->enu.variant_payload_types[v][k], optionals, seen)) return true;
            }
            return false;
        case IRON_TYPE_ARRAY:
            if (t->array.is_bounded) return true;
            if (t->array.size < 0) return false;
            return stores_emptied(t->array.elem, optionals, seen);
        case IRON_TYPE_TUPLE:
            if (!t->tuple.elem_types) return true;
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (stores_emptied(t->tuple.elem_types[i], optionals, seen)) return true;
            return false;
        case IRON_TYPE_OBJECT: {
            Iron_ObjectDecl *od = t->object.decl;
            if (!od || !od->name) return true;
            if (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0) return false;
            /* A field of a generic object whose type is a parameter is
             * not looked into and counts (the default below). */
            if (od->extends_name || t->object.elem || t->object.elem2)
                return true;
            for (int i = 0; i < od->field_count; i++) {
                Iron_Field *f = (Iron_Field *)od->fields[i];
                Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
                if (stores_emptied(ft, optionals, seen)) return true;
            }
            return false;
        }
        default:
            return true;
    }
}

bool iron_type_stores_emptied(const Iron_Type *t) {
    return stores_emptied(t, true, NULL);
}

bool iron_type_stores_bounded(const Iron_Type *t) {
    return stores_emptied(t, false, NULL);
}

static bool stores_inline_array(const Iron_Type *t, const Iron_Type **path, int depth) {
    if (!t || depth >= 32) return false;
    for (int i = 0; i < depth; i++)
        if (path[i] == t) return false;
    path[depth] = t;
    switch ((int)t->kind) {
        case IRON_TYPE_ARRAY:
            return t->array.is_bounded || t->array.size >= 0;
        case IRON_TYPE_NULLABLE:
            return stores_inline_array(t->nullable.inner, path, depth + 1);
        case IRON_TYPE_TUPLE:
            if (!t->tuple.elem_types) return false;
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (stores_inline_array(t->tuple.elem_types[i], path, depth + 1)) return true;
            return false;
        case IRON_TYPE_OBJECT: {
            Iron_ObjectDecl *od = t->object.decl;
            if (!od || !od->name) return false;
            for (int i = 0; i < od->field_count; i++) {
                Iron_Field *f = (Iron_Field *)od->fields[i];
                Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
                if (stores_inline_array(ft, path, depth + 1)) return true;
            }
            return false;
        }
        default:
            return false;
    }
}

bool iron_type_stores_inline_array(const Iron_Type *t) {
    const Iron_Type *path[64];
    return stores_inline_array(t, path, 0);
}

bool iron_type_stores_held_place(const Iron_Type *t) {
    return stores_interface(t, NULL, true);
}

bool iron_type_holds_interface(const Iron_Type *t) {
    return holds_interface(t, NULL, false);
}

static bool inline_handle(const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, inline_handle(t, &start));
    if (!t) return false;
    /* (the implementors of an interface are not looked at) */
    if (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_INTERFACE) return true;
    if (t->kind == IRON_TYPE_NULLABLE) return inline_handle(t->nullable.inner, seen);
    if (t->kind == IRON_TYPE_ARRAY)
        return (t->array.size >= 0 || t->array.is_bounded) && inline_handle(t->array.elem, seen);
    if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (inline_handle(t->tuple.elem_types[i], seen)) return true;
        return false;
    }
    if (t->kind == IRON_TYPE_ENUM) {
        if (!t->enu.decl || !t->enu.variant_payload_types || !iron_type_enter(seen, t)) return false;
        for (int j = 0; j < t->enu.decl->variant_count; j++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[j];
            for (int k = 0; t->enu.variant_payload_types[j] && k < ev->payload_count; k++)
                if (inline_handle(t->enu.variant_payload_types[j][k], seen)) return true;
        }
        return false;
    }
    if (t->kind != IRON_TYPE_OBJECT || !t->object.decl || !iron_type_enter(seen, t)) return false;
    for (int i = 0; i < t->object.decl->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)t->object.decl->fields[i];
        if (f && inline_handle(f->resolved_type ? f->resolved_type : f->field_type_cached, seen))
            return true;
    }
    return false;
}

bool iron_type_has_inline_handle(const Iron_Type *t) {
    return inline_handle(t, NULL);
}

bool iron_type_held_interface(const Iron_Type *t) {
    return holds_interface(t, NULL, true);
}

/* Whether a value of this type can hold a view of, or a pointer into,
 * memory it does not own. A local of a type that cannot owns what it
 * holds: a binding and an assignment copy (a count for a String, a
 * handle or a function value; a list is never duplicated implicitly,
 * E0328), and a view is
 * stored in no field, tuple, optional, list, enum payload or closure
 * (E0369). What is
 * left is a view and a pointer, and a type that is not looked into counts
 * as one that can (iron_lir_settle_round_ends). */
static bool may_borrow_in(const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, may_borrow_in(t, &start));
    if (!t) return true;
    if (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL || t->kind == IRON_TYPE_STRING) return false;
    /* A function value owns what it captured, by a count (a closure
     * captures no view, E0369, and no list it would have to duplicate,
     * E0328). */
    if (t->kind == IRON_TYPE_FUNC) return false;
    /* An interface value owns the value of its implementor. */
    if (t->kind == IRON_TYPE_INTERFACE) return false;
    /* A type that contains itself adds nothing the first visit misses. */
    if (!iron_type_enter(seen, t)) return false;
    if (t->kind == IRON_TYPE_NULLABLE) return may_borrow_in(t->nullable.inner, seen);
    if (t->kind == IRON_TYPE_ARRAY) return may_borrow_in(t->array.elem, seen);
    if (t->kind == IRON_TYPE_RC) return may_borrow_in(t->rc.inner, seen);
    if (t->kind == IRON_TYPE_WEAK_RC) return may_borrow_in(t->weak_rc.inner, seen);
    if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (may_borrow_in(t->tuple.elem_types[i], seen)) return true;
        return false;
    }
    if (t->kind == IRON_TYPE_ENUM) {
        if (!t->enu.decl) return true;
        if (!t->enu.decl->has_payloads) return false;
        if (!t->enu.variant_payload_types) return true;
        for (int v = 0; v < t->enu.decl->variant_count; v++) {
            Iron_EnumVariant *ev = (Iron_EnumVariant *)t->enu.decl->variants[v];
            if (!ev || ev->payload_count == 0) continue;
            if (!t->enu.variant_payload_types[v]) return true;
            for (int k = 0; k < ev->payload_count; k++)
                if (may_borrow_in(t->enu.variant_payload_types[v][k], seen)) return true;
        }
        return false;
    }
    if (t->kind == IRON_TYPE_OBJECT) {
        Iron_ObjectDecl *od = t->object.decl;
        if (!od) return true;
        for (int i = 0; i < od->field_count; i++) {
            Iron_Field *f = (Iron_Field *)od->fields[i];
            Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
            if (may_borrow_in(ft, seen)) return true;
        }
        return false;
    }
    return true;
}

bool iron_type_may_borrow(const Iron_Type *t) {
    return may_borrow_in(t, NULL);
}

bool iron_type_map_value_lends(const Iron_Type *t) {
    return iron_type_held_interface(t) || iron_type_held_nocopy_part(t) != NULL;
}

/* Does a value of this type reach a `StringBuilder`, in its own bytes or
 * through a list, a view, a map, a `Box` or a payload in a cell? Not
 * through a handle, a pointer or a function value, which share. An
 * interface counts by its declared implementors. */
static bool reaches_builder(const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, reaches_builder(t, &start));
    if (!t) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE: return reaches_builder(t->nullable.inner, seen);
        case IRON_TYPE_ARRAY:    return reaches_builder(t->array.elem, seen);
        case IRON_TYPE_VIEW:     return reaches_builder(t->view.elem, seen);
        case IRON_TYPE_TUPLE:
            for (int i = 0; t->tuple.elem_types && i < t->tuple.elem_count; i++)
                if (reaches_builder(t->tuple.elem_types[i], seen)) return true;
            return false;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types || !iron_type_enter(seen, t)) return false;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                for (int k = 0; ev && t->enu.variant_payload_types[v] && k < ev->payload_count; k++)
                    if (reaches_builder(t->enu.variant_payload_types[v][k], seen)) return true;
            }
            return false;
        case IRON_TYPE_INTERFACE: {
            const Iron_Program *p = g_impl_program;
            if (!p || !t->interface.decl || !t->interface.decl->name || !iron_type_enter(seen, t)) return false;
            int n = p->decl_count + p->prelude_decl_count;
            for (int i = 0; i < n; i++) {
                const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)p->decls[i];
                if (!od || p->decls[i]->kind != IRON_NODE_OBJECT_DECL || od->generic_param_count > 0 ||
                    !object_names_iface(od, t->interface.decl->name))
                    continue;
                if (od->is_patch) od = object_decl_named(p, n, od->target_type_name ? od->target_type_name
                                                                                    : od->name);
                Iron_Type probe;
                memset(&probe, 0, sizeof(probe));
                probe.kind = IRON_TYPE_OBJECT;
                probe.object.decl = (Iron_ObjectDecl *)od;
                if (od && reaches_builder(&probe, seen)) return true;
            }
            return false;
        }
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od || !od->name) return false;
            if (strcmp(od->name, "StringBuilder") == 0) return od->is_nocopy;
            /* (one declaration for every map and every `Box`: by what it
             * holds, and the declaration is not entered) */
            if (t->object.elem || t->object.elem2) {
                if (iron_type_is_shared_handle(t)) return false;
                return reaches_builder(t->object.elem, seen) || reaches_builder(t->object.elem2, seen);
            }
            if (!iron_type_enter(seen, t)) return false;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && reaches_builder(f->resolved_type ? f->resolved_type : f->field_type_cached, seen))
                    return true;
            }
            return false;
        }
        default:
            return false;
    }
}

bool iron_type_any_implementor(const Iron_Type *t, bool (*test)(const Iron_Type *, void *), void *arg) {
    const Iron_Program *p = g_impl_program;
    if (!p || !t || t->kind != IRON_TYPE_INTERFACE || !t->interface.decl || !t->interface.decl->name) return true;
    int n = p->decl_count + p->prelude_decl_count;
    for (int i = 0; i < n; i++) {
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)p->decls[i];
        if (!od || p->decls[i]->kind != IRON_NODE_OBJECT_DECL || !object_names_iface(od, t->interface.decl->name))
            continue;
        if (od->generic_param_count > 0) return true;
        if (od->is_patch) od = object_decl_named(p, n, od->target_type_name ? od->target_type_name : od->name);
        if (!od) return true;
        Iron_Type probe;
        memset(&probe, 0, sizeof(probe));
        probe.kind = IRON_TYPE_OBJECT;
        probe.object.decl = (Iron_ObjectDecl *)od;
        if (test(&probe, arg)) return true;
    }
    return false;
}

bool iron_type_reaches_builder(const Iron_Type *t) {
    return reaches_builder(t, NULL);
}

const Iron_Type *iron_type_nocopy_part(const Iron_Type *t) {
    return find_nocopy_part(t, false, 0);
}

const Iron_Type *iron_type_held_nocopy_part(const Iron_Type *t) {
    return find_nocopy_part(t, false, 1);
}

const Iron_Type *iron_type_kept_nocopy_part(const Iron_Type *t) {
    return find_nocopy_part(t, false, 2);
}

bool iron_type_name_is_runtime_provided(const char *name) {
    if (!name) return false;
    return strcmp(name, "IronTaskTicket") == 0 ||
           strcmp(name, "Arena")     == 0 ||
           strcmp(name, "ArenaSave") == 0 ||
           strcmp(name, "Box")       == 0 ||
           /* Phase 33 STDLIB-07/08/09 (Plan 33-05): the nocopy resource-type
            * surfaces are Iron-side stand-ins. Mutex / Channel collide with the
            * runtime-owned Iron_Mutex / Iron_Channel typedefs in iron_runtime.h;
            * RWLock + the *Guard surfaces have no plain C struct (their real
            * storage is emit_ensure_*-synthesized on the positive path). Skip
            * the forward decl + struct body for all of them so the always-
            * prepended surfaces never break a compilation. */
           strcmp(name, "Mutex")        == 0 ||
           strcmp(name, "MutexGuard")   == 0 ||
           strcmp(name, "RWLock")       == 0 ||
           strcmp(name, "RWReadGuard")  == 0 ||
           strcmp(name, "RWWriteGuard") == 0 ||
           strcmp(name, "Channel")      == 0 ||
           strcmp(name, "FileHandle")   == 0;
}

bool iron_type_list_in_columns(const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_ARRAY || t->array.layout_hint != 1 || t->array.size >= 0 ||
        t->array.is_bounded)
        return false;
    return iron_type_has_columns(t->array.elem);
}

bool iron_type_has_columns(const Iron_Type *e) {
    if (!e || e->kind != IRON_TYPE_OBJECT || !e->object.decl) return false;
    const char *name = e->object.decl->name;
    if (iron_type_name_is_runtime_provided(name)) return false;
    return !(e->object.elem && name &&
             (strcmp(name, "Map") == 0 || strcmp(name, "Set") == 0 || strcmp(name, "Channel") == 0));
}

/* Reference-counted resource handles also lend at a parameter boundary.
 * Their separate closure-capture convention retains a handle instead. */
const Iron_Type *iron_type_lent_part(const Iron_Type *t) {
    return find_nocopy_part(t, true, 0);
}

bool iron_type_lends_plain(const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_NULLABLE) return false;
    const Iron_Type *v = t->nullable.inner;
    return v && v->kind == IRON_TYPE_OBJECT && v->object.decl && v->object.decl->is_nocopy;
}

bool iron_type_keeps_bytes_inline(const Iron_Type *t) {
    return t && (t->kind == IRON_TYPE_STRING || (t->kind == IRON_TYPE_ARRAY && t->array.size >= 0));
}

bool iron_func_type_lends_source(const Iron_Type *ft, int i) {
    if (!ft || ft->kind != IRON_TYPE_FUNC || i < 0 || i >= ft->func.param_count) return false;
    if (!ft->func.return_type || ft->func.return_type->kind != IRON_TYPE_VIEW) return false;
    return iron_type_keeps_bytes_inline(ft->func.param_types[i]);
}

bool iron_type_is_void_pointer(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_PTR && t->ptr.is_unchecked &&
           t->ptr.pointee && t->ptr.pointee->kind == IRON_TYPE_VOID;
}

bool iron_type_is_numeric(const Iron_Type *t) {
    return iron_type_is_integer(t) || iron_type_is_float(t);
}

static bool owns_list_storage(const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, owns_list_storage(t, &start));
    if (!t || !iron_type_enter(seen, t)) return false;
    if (t->kind == IRON_TYPE_ARRAY) return t->array.size < 0 && !t->array.is_bounded;
    if (t->kind != IRON_TYPE_OBJECT || !t->object.decl) return false;
    if (t->object.elem && t->object.decl->name &&
        (strcmp(t->object.decl->name, "Map") == 0 || strcmp(t->object.decl->name, "Set") == 0))
        return true;
    const Iron_ObjectDecl *od = t->object.decl;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        const Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
        if (owns_list_storage(ft, seen)) return true;
    }
    return false;
}

bool iron_type_owns_list_storage(const Iron_Type *t) {
    return owns_list_storage(t, NULL);
}

bool iron_type_enum_has_boxed_payload(const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_ENUM || !t->enu.decl) return false;
    const Iron_EnumDecl *ed = t->enu.decl;
    for (int j = 0; j < ed->variant_count; j++) {
        const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[j];
        for (int k = 0; k < ev->payload_count; k++) {
            /* The type checker's flag (plain enums), or structurally: a
             * payload naming the enum itself (generic ones carry the flag
             * only on their monomorphized types). */
            if (ev->payload_is_boxed && ev->payload_is_boxed[k]) return true;
            const Iron_Node *ann = ev->payload_type_anns ? ev->payload_type_anns[k] : NULL;
            if (ann && ann->kind == IRON_NODE_TYPE_ANNOTATION) {
                const char *tn = ((const Iron_TypeAnnotation *)ann)->name;
                if (tn && ed->name && strcmp(tn, ed->name) == 0) return true;
            }
        }
    }
    return false;
}

bool iron_type_pattern_views_payload(const Iron_Type *t) {
    return iron_type_owns_list_storage(t) || iron_type_held_interface(t) ||
           iron_type_held_nocopy_part(t) != NULL;
}
