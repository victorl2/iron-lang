#ifndef IRON_TYPES_H
#define IRON_TYPES_H

#include "util/arena.h"
#include <stdbool.h>

/* Forward-declare AST declaration types to avoid circular includes. */
struct Iron_ObjectDecl;
struct Iron_InterfaceDecl;
struct Iron_EnumDecl;

/* ── Type kind ───────────────────────────────────────────────────────────── */

typedef enum {
    /* Primitive integer types */
    IRON_TYPE_INT,
    IRON_TYPE_INT8,
    IRON_TYPE_INT16,
    IRON_TYPE_INT32,
    IRON_TYPE_INT64,

    /* Primitive unsigned integer types */
    IRON_TYPE_UINT,
    IRON_TYPE_UINT8,
    IRON_TYPE_UINT16,
    IRON_TYPE_UINT32,
    IRON_TYPE_UINT64,

    /* Primitive float types */
    IRON_TYPE_FLOAT,
    IRON_TYPE_FLOAT32,
    IRON_TYPE_FLOAT64,

    /* Other primitive types */
    IRON_TYPE_BOOL,
    IRON_TYPE_STRING,

    /* User-defined types */
    IRON_TYPE_OBJECT,
    IRON_TYPE_INTERFACE,
    IRON_TYPE_ENUM,

    /* Compound / wrapper types */
    IRON_TYPE_NULLABLE,      /* T?         */
    IRON_TYPE_FUNC,          /* func(...)->R */
    IRON_TYPE_ARRAY,         /* [T; N] or [T] */
    IRON_TYPE_RC,            /* rc T       */
    IRON_TYPE_WEAK_RC,       /* weak rc T  (Phase 27 POL-08 — non-owning ref; implicitly nullable) */
    IRON_TYPE_PTR,           /* Checked or unchecked pointer */
    IRON_TYPE_VIEW,          /* View[T], ViewMut[T], Bytes (= View[UInt8]): a borrowed window */

    IRON_TYPE_SIMD,          /* Lane vector or comparison mask. */

    /* Meta types */
    IRON_TYPE_GENERIC_PARAM, /* generic type parameter */
    IRON_TYPE_VOID,
    IRON_TYPE_NULL,
    IRON_TYPE_TUPLE,         /* Phase 59 01d: heterogeneous tuple (T0, T1, ...) */
    IRON_TYPE_ERROR          /* sentinel for error recovery */
} Iron_TypeKind;

/* ── Type node (discriminated union) ─────────────────────────────────────── */

typedef struct Iron_Type {
    Iron_TypeKind kind;

    union {
        /* IRON_TYPE_OBJECT */
        struct {
            struct Iron_ObjectDecl    *decl;
            /* Phase 33 OQ-02 (Plan 33-07): Box[T] element type. Set ONLY for
             * the builtin generic object `Box` by the by-name Box dispatch in
             * typecheck.c (Box.new / Box.null). NULL for every other object
             * type — arena-zeroed, so the 126 pre-existing `object.decl`-only
             * sites are unaffected. Carries the concrete element through to
             * `boxed.unwrap()` (which returns `*unchecked elem`) and to
             * emit_ensure_box at codegen. Box has no general object-monomorph
             * machinery (only enums carry enu.type_args), so this single-arg
             * side channel is the narrowest Box-specific representation. */
            struct Iron_Type          *elem;
            /* Map[K, V]: the value type (elem is the key type). NULL for
             * every other object type. */
            struct Iron_Type          *elem2;
            /* The items type of a shared [T, unordered] handle. Its
             * __RcList[T] declaration is shared with ordered lists. */
            struct Iron_Type          *unordered_items;
        } object;

        /* IRON_TYPE_INTERFACE */
#ifdef interface
#undef interface   /* windows.h defines it as a macro */
#endif
        struct {
            struct Iron_InterfaceDecl *decl;
        } interface;

        /* IRON_TYPE_ENUM */
        struct {
            struct Iron_EnumDecl      *decl;
            struct Iron_Type        ***variant_payload_types; /* [variant_idx][payload_idx]; populated by Phase 33 type checker */
            struct Iron_Type         **type_args;             /* NULL for non-generic enums */
            int                        type_arg_count;        /* 0 for non-generic enums */
            const char                *mangled_name;          /* e.g. "Iron_Option_Int"; NULL for non-generic */
            bool                     **payload_is_boxed;      /* [variant_idx][payload_idx]; NULL if no recursion */
        } enu;

        /* IRON_TYPE_NULLABLE */
        struct {
            struct Iron_Type          *inner;
        } nullable;

        /* IRON_TYPE_RC */
        struct {
            struct Iron_Type          *inner;
        } rc;

        /* IRON_TYPE_WEAK_RC — Phase 27 POL-08 (Plan 27-02). Non-owning
         * reference into the same allocation block as the strong rc
         * counterpart. Constructed via `.downgrade()` on rc T or
         * `weak rc null`. Cannot be dereferenced directly (E0299).
         * `.upgrade()` returns a nullable strong reference (T?) atomically
         * against the last strong drop (POL-09). */
        struct {
            struct Iron_Type          *inner;
        } weak_rc;

        /* A nullable pointer wraps this type in IRON_TYPE_NULLABLE.
         * Checked pointers are read-only. Unchecked pointers use the C ABI. */
        struct {
            struct Iron_Type          *pointee;
            bool                       is_unchecked; /* Phase 25 PTR-02 (Plan 25-01) */
        } ptr;

        /* IRON_TYPE_FUNC */
        struct {
            struct Iron_Type         **param_types;
            int                        param_count;
            struct Iron_Type          *return_type; /* IRON_TYPE_VOID for a procedure */
            bool                       is_threadsafe;
        } func;

        /* IRON_TYPE_ARRAY */
        struct {
            struct Iron_Type          *elem;
            int                        size;  /* -1 = dynamic */
            uint16_t                   storage_align; /* dynamic list storage alignment */
            int                        layout_hint;   /* Phase 48: 0=none, 1=soa, 2=aos */
            bool                       is_unordered;  /* Phase 48: [T, unordered] */
            /* Phase 23 VEC-01: distinguishes [T; <=N] (true) from [T; N] (false).
             * Three states: dynamic (size=-1, is_bounded=false), strict (size>=0, is_bounded=false),
             * bounded (size>=0, is_bounded=true). */
            bool                       is_bounded;
            /* A [T; N] the backend now holds as [T; <=N] (see
             * iron_type_fixed_arrays_as_bounded). Only the stub writer reads
             * it, to spell the type as the checker of a consumer will see it. */
            bool                       was_fixed;
        } array;

        /* IRON_TYPE_VIEW: a borrowed window onto contiguous elements (a
         * list, a fixed array or a string's bytes), lowered to the value
         * struct Iron_View_<elem> { ptr, len }. It never owns its elements;
         * the view rules (manual 2.15, analyzer/view_check.c) keep it from
         * outliving or resizing its source. */
        struct {
            struct Iron_Type          *elem;
            bool                       is_mut;   /* ViewMut[T] */
        } view;

        struct {
            struct Iron_Type *elem;
            unsigned lanes;
            bool mask;
        } simd;

        /* IRON_TYPE_GENERIC_PARAM */
        struct {
            const char                *name;
            struct Iron_Type          *constraint;  /* NULL if unconstrained */
            bool                       is_threadsafe;
        } generic_param;

        /* IRON_TYPE_TUPLE — Phase 59 01d */
        struct {
            struct Iron_Type         **elem_types;   /* arena-owned array */
            int                        elem_count;
            const char                *mangled_name; /* e.g. "Iron_Tuple_int64_t_Iron_Error" */
        } tuple;
    };

    /* Phase 22 READ-06: cache for is_readonly_compatible_type to break
     * self-referential recursion (RESEARCH Pitfall 6).
     * Default-zeroed by iron_arena_alloc; uncached + not-compatible =
     * conservative safe state until first walk populates. */
    bool readonly_compat_cached;
    bool is_readonly_compatible;
    /* Phase 24 DROP-06 (Plan 24-02): user-copy transitivity cache.
     * True when this IRON_TYPE_OBJECT type (or any field recursively)
     * has a copy block. Populated by compute_has_user_copy_transitive
     * during the analyzer pass; codegen reads the cached field directly
     * without a cross-TU helper call (I8 fix). */
    bool has_user_copy_transitive;
    bool has_user_copy_cached;
} Iron_Type;

/* ── Public API ──────────────────────────────────────────────────────────── */

/* Initialize the interned primitive singletons.  Must be called once before
 * any iron_type_make_primitive() call.  The arena is used only for
 * future heap-allocated (non-primitive) types. */
void iron_types_init(Iron_Arena *arena);

/* Return the interned singleton for a primitive type kind.
 * kind must be a primitive kind (INT, BOOL, etc.).
 * Returns NULL if kind is not a primitive. */
Iron_Type *iron_type_make_primitive(Iron_TypeKind kind);

/* Construct a nullable wrapper type T? */
Iron_Type *iron_type_make_nullable(Iron_Arena *a, Iron_Type *inner);

/* Construct an Rc<T> wrapper type */
Iron_Type *iron_type_make_rc(Iron_Arena *a, Iron_Type *inner);

/* Phase 27 POL-08 (Plan 27-02): construct a weak rc T wrapper type.
 * Mirrors iron_type_make_rc; structurally distinct enum tag so the
 * -Werror=switch-enum guard surfaces every consumer site at build time.
 * Constructor never returns NULL on success; OOM propagates to the
 * established IRON_TYPE_ERROR poison via the caller (HARD-09 pattern). */
Iron_Type *iron_type_make_weak_rc(Iron_Arena *a, Iron_Type *inner);

/* Construct a pointer type in the selected pointer regime. */
Iron_Type *iron_type_make_ptr(Iron_Arena *a, Iron_Type *pointee, bool is_unchecked);

/* A fixed-width lane vector or its comparison mask. Invalid shapes return NULL. */
Iron_Type *iron_type_make_simd(Iron_Arena *a, Iron_Type *elem, unsigned lanes, bool mask);
unsigned iron_simd_lane_bits(Iron_TypeKind kind);

/* Construct a view type: View[elem] (is_mut false) or ViewMut[elem]. */
Iron_Type *iron_type_make_view(Iron_Arena *a, Iron_Type *elem, bool is_mut);

/* True for View[UInt8] (Bytes); ViewMut[UInt8] is not Bytes. */
bool iron_type_is_bytes(const Iron_Type *t);

/* Construct a function type func(params...) -> ret */
Iron_Type *iron_type_make_func(Iron_Arena *a, Iron_Type **params, int count, Iron_Type *ret);

/* Construct an array type [elem; size] (size == -1 for dynamic).
 * Phase 23 VEC-01: is_bounded=true for [T; <=N], false for [T; N] / dynamic. */
Iron_Type *iron_type_make_array(Iron_Arena *a, Iron_Type *elem, int size, bool is_bounded);

/* The backend represents a fixed-size array [T; N] as the bounded vector
 * [T; <=N] whose length is always N: an inline value struct that is copied
 * on assignment and passed by value. The checker keeps the two apart (no
 * push on [T; N], the literal must have exactly N elements). The compiler
 * calls iron_type_track_fixed_arrays() before checking and
 * iron_type_fixed_arrays_as_bounded() once the checker has run: every
 * [T; N] created in between becomes [T; <=N], and later constructions
 * produce the bounded form directly. Tools that only check never call
 * either. */
void iron_type_track_fixed_arrays(void);
void iron_type_fixed_arrays_as_bounded(void);

/* The length of a value of type `t` where the backend may write it as a
 * constant in an index check: N for a [T; N] of numbers or Bools, else -1.
 *
 * The representation has a length field that always holds N, but the C
 * compiler sees only a field that was loaded from somewhere, so the check
 * stayed in every loop. Numbers and Bools only: their storage is N plain
 * values from the start, so an index below N reads the array whatever the
 * field says, and there is no empty state to notice (an array whose elements
 * own something can be left without them).
 *
 * -1 as well when the program also has a [T; <=N] of the same T and N: the
 * two have one representation and one C name, and an instance of a generic
 * type made for one may serve the other. */
int iron_type_fixed_len(const Iron_Type *t);

/* iron_type_to_string as the checker saw the type: a [T; N] that the backend
 * turned into [T; <=N] is spelled `[T; N]` again, at any depth. A library stub
 * names types for a consumer's checker, to which the two are different types. */
const char *iron_type_to_string_as_checked(const Iron_Type *t, Iron_Arena *a);

/* Construct an object type backed by a declaration node */
Iron_Type *iron_type_make_object(Iron_Arena *a, struct Iron_ObjectDecl *decl);

/* Construct an interface type backed by a declaration node */
Iron_Type *iron_type_make_interface(Iron_Arena *a, struct Iron_InterfaceDecl *decl);

/* Construct an enum type backed by a declaration node */
Iron_Type *iron_type_make_enum(Iron_Arena *a, struct Iron_EnumDecl *decl);

/* Construct a generic type parameter (e.g. T with optional constraint) */
Iron_Type *iron_type_make_generic_param(Iron_Arena *a, const char *name, Iron_Type *constraint);

/* Phase 59 01d: Construct a tuple type (T0, T1, ..., Tn-1).
 * `elem_types` is copied into an arena-allocated array of length `count`; caller
 * retains ownership of the input buffer. `count` must be >= 2 — the parser is
 * responsible for rejecting 0-tuples and 1-tuples. Returns NULL on failure. */
Iron_Type *iron_type_make_tuple(Iron_Arena *a, Iron_Type **elem_types, int count);

/* Structural equality — two types are equal iff they have the same structure.
 * Primitive singletons compare by pointer, compound types compare recursively. */
bool iron_type_equals(const Iron_Type *a, const Iron_Type *b);
/* Whether `==` is defined on enum type t: every payload is a number, Bool,
 * String, or an enum for which it is. A payload that is t itself (a
 * recursive payload) is skipped; another instance of the same generic enum
 * is not. True for a type that is not an enum. The checker and the emitter
 * both ask this. */
bool iron_type_enum_has_equality(const Iron_Type *t);
/* The same type but for the `threadsafe` promise of a function type, at
 * any depth: the promise is checked where a value is stored (manual
 * 5.3.1) and changes nothing about the value, so code after the type
 * checker compares with this. */
bool iron_type_same_value(const Iron_Type *a, const Iron_Type *b);

/* Return a human-readable string for the type (arena-allocated).
 * Examples: "Int", "Bool", "Int?", "[Int; 5]", "func(Int, Bool) -> String"
 */
/* Stable spelling used in generated C identifiers. */
const char *iron_type_for_mangling(const Iron_Type *t, Iron_Arena *a);
const char *iron_type_to_string(const Iron_Type *t, Iron_Arena *a);
/* For parsing a specialized template only. Includes the internal spelling
 * of an optional function (#1643). */
const char *iron_type_for_instance(const Iron_Type *t, Iron_Arena *a);

/* Type category predicates */
bool iron_type_is_void_pointer(const Iron_Type *t);
bool iron_type_is_numeric(const Iron_Type *t);

/* Mutex, Channel, RWLock or Arena: a reference counted runtime handle that a
 * closure or thread holds its own reference to (manual 7.1). */
bool iron_type_is_shared_handle(const Iron_Type *t);

/* ── The types a walk has been in ────────────────────────────────────────────
 * A walk over a type ends at a type it has been in before, never at a
 * number of levels: a type may be nested as deep as the program says, and a
 * walk that stopped at the seventeenth object answered "owns nothing" for
 * the list below it (#3034). What a type adds to an answer is the same
 * wherever it is met, so a second visit adds nothing: a walk that looks
 * for a part answers "not here" there, and one that asks something of
 * every part answers "yes". It also visits a type once however many ways
 * lead to it.
 *
 * iron_type_enter() is false for an object, an interface or an enum the
 * walk was in before, and true for any other type (a list, an optional or a
 * tuple is as deep as it is written). iron_seen_enter() is the same for a
 * declaration. A walk whose answer for a part depends on the way that led
 * to it needs a set of its own for that part.
 *
 * A walk is started with no set (a null pointer), and makes the one it
 * hands down: IRON_TYPE_WALK_START, first in the function, where `call` is
 * the call of the function itself with `&start`. */
typedef struct {
    int          count;
    const void  *few[24];
    const void **more;      /* a hash set, once there are more */
    int          cap;
} Iron_TypeSeen;

void iron_seen_init(Iron_TypeSeen *seen);
void iron_seen_free(Iron_TypeSeen *seen);
bool iron_seen_enter(Iron_TypeSeen *seen, const void *decl);
bool iron_type_enter(Iron_TypeSeen *seen, const Iron_Type *t);

#define IRON_TYPE_WALK_START(result, seen, call) \
    do {                                         \
        if (!(seen)) {                           \
            Iron_TypeSeen start;                 \
            iron_seen_init(&start);              \
            result whole = (call);               \
            iron_seen_free(&start);              \
            return whole;                        \
        }                                        \
    } while (0)

/* Whether `test` is true of an implementor of the interface `t`. True where
 * they cannot be told: no program is known, or one is generic. */
bool iron_type_any_implementor(const Iron_Type *t, bool (*test)(const Iron_Type *, void *), void *arg);

/* Is `t` an interface value, or does it hold one by value: in an object
 * field, a tuple part, an optional, an enum payload, or an element of a
 * fixed array or a bounded vector (#1376, #1566)? Such a value is never
 * copied implicitly (E0328). Dynamic lists, maps, sets, handles and
 * pointers do not count: they own or share what they refer to. */
bool iron_type_holds_interface(const Iron_Type *t);
/* Whether the bytes of a value of type `t` include an interface value (the
 * type is one, or keeps one in a field, a tuple part, an optional, a fixed
 * array or an enum payload): a store of such a value replaces it (#2105). */
bool iron_type_stores_interface(const Iron_Type *t);
/* Whether the bytes of a value of type `t` may hold the flag of an optional
 * a call can pin (#2336), or the length of a bounded vector a call can pin
 * an element of (#2483): an optional or a bounded vector, or one in a
 * field, a tuple part or an element of a fixed array. Unknown types say
 * yes. */
bool iron_type_stores_optional(const Iron_Type *t);
/* Whether the bytes of a value of type `t` are known to include the
 * elements of an array of fixed size or a bounded vector: the type is one,
 * or keeps one in a field, a tuple part or an optional. A copy of such a
 * value reads every element (#2418). Unknown types say no. */
bool iron_type_stores_inline_array(const Iron_Type *t);
/* Whether the bytes of a value of type `t` may include a bounded vector or
 * an optional (itself, or in a field, a tuple part, a fixed array, an enum
 * payload or an interface value): a write of such a value ends the
 * pointers to the elements the vector no longer has (#2848) and into the
 * value the optional no longer holds (#2995). Unknown types say yes. */
bool iron_type_stores_emptied(const Iron_Type *t);
/* The same of a bounded vector alone: a view of one ends when a shorter one
 * takes its place (#3167). */
bool iron_type_stores_bounded(const Iron_Type *t);
/* Whether the bytes of a value of type `t` include a place that generated
 * code may hold by its address (iron_match_hold): an interface value or
 * an enum with payloads, kept as above. An operation that moves such
 * bytes tells the holds (#2045). */
bool iron_type_stores_held_place(const Iron_Type *t);
/* Has a value of type `t` a `shared` handle in its own bytes? (An element
 * of a list, a map or a set lies elsewhere.) */
bool iron_type_has_inline_handle(const Iron_Type *t);
/* As iron_type_holds_interface, and also inside a list, a map or a set: a copy
 * of `t` would copy an interface value (#1523). */
bool iron_type_held_interface(const Iron_Type *t);
/* Whether a value of this type can hold a view of, or a pointer into,
 * memory it does not own: false for a type made of numbers, Strings,
 * handles, function values, interface values, and objects, tuples,
 * optionals, enums and lists of these. */
bool iron_type_may_borrow(const Iron_Type *t);
bool iron_type_map_value_lends(const Iron_Type *t);
/* A type that owns a list buffer or a hash table, directly or through
 * object fields (the E0328 rule, list_ownership.c): copying its bytes
 * shares the storage, so a second owner would free it twice. */
bool iron_type_owns_list_storage(const Iron_Type *t);
/* A recursive enum keeps its recursive payloads in heap cells that the
 * value owns. */
bool iron_type_enum_has_boxed_payload(const Iron_Type *t);
/* Does a `match` arm that binds a payload of type `t` view it where the
 * subject keeps it, neither copying nor dropping it? A payload that owns
 * a list, is or holds an interface value (never copied implicitly, #1376)
 * or a nocopy part (the subject is its single owner). The lowering of a
 * pattern binding (hir_to_lir.c) and the rule that keeps the subject from
 * being replaced under such a binding (borrow_operands.c, #1571) both ask
 * here. A payload of a recursive enum is viewed as well
 * (iron_type_enum_has_boxed_payload). */
bool iron_type_pattern_views_payload(const Iron_Type *t);
const Iron_Type *iron_type_lent_part(const Iron_Type *t);
/* Whether a value of type `t` is or keeps a checked pointer: in a field, a
 * tuple part, an optional, an element of an array, a list, a map or a set,
 * or an enum payload. */
bool iron_type_holds_pointer(const Iron_Type *t);
/* The optional of an object declared `nocopy`: a by-value parameter of
 * this type is also lent a place of the object itself (#3180). */
bool iron_type_lends_plain(const Iron_Type *t);
/* A value whose bytes, or whose elements, lie in the value itself: a
 * String (23 bytes or less are kept in it), an array of fixed size and a
 * bounded vector. A view of a parameter of such a type taken in the
 * callee's own copy would end with the call (#2781). True also where the
 * elements are or hold a part that is never copied: an array that is lent
 * by its kind is given to the callee as a copy of its bytes (#2420), and a
 * view of that copy shows no later change of the array (#3111). */
bool iron_type_keeps_bytes_inline(const Iron_Type *t);
/* Whether parameter `i` of a function of type `ft` is given the address of
 * the caller's place beside its value (#2781): the function returns a
 * view, which comes from its one view, String or list parameter (manual
 * 2.3.1), and the parameter keeps its bytes inline. The answer follows
 * from the signature alone, so that a function, a lambda and a function
 * value agree with every caller. */
bool iron_func_type_lends_source(const Iron_Type *ft, int i);
const Iron_Type *iron_type_nocopy_part(const Iron_Type *t);
/* Whether a value of this type holds a `StringBuilder`, in its own bytes or
 * through a list, a view, a map, a `Box` or a payload in a cell (#3091). */
bool iron_type_reaches_builder(const Iron_Type *t);
/* The same, also through the elements of dynamic lists, maps and sets: a
 * value a container read cannot copy (a copy of the list or table would
 * copy its nocopy elements, #1313). */
const Iron_Type *iron_type_held_nocopy_part(const Iron_Type *t);
/* The same, and an interface value counts when one of its implementors
 * keeps a nocopy part in a list, a map or a set of its own: what a copy of
 * the whole value, made element by element and field by field, would copy
 * (the env of a closure or a task, #2400). */
const Iron_Type *iron_type_kept_nocopy_part(const Iron_Type *t);
/* The type `Arena` when `t` is an arena or an optional of one, or NULL. The
 * object that holds one in a field owns it (#1872): the object counts as
 * one with a nocopy part, and the arena is not copied into or out of the
 * field (list_ownership.c). */
const Iron_Type *iron_type_arena(const Iron_Type *t);
/* The name of a library type whose C type the runtime declares. */
bool iron_type_name_is_runtime_provided(const char *name);
/* A growable list whose type says that it keeps its elements in columns:
 * `layout: soa` on a list of objects. The attribute changes nothing for
 * any other element type. A list written `[T]` may be in columns too: the
 * two are one type, and the list value carries its layout. */
bool iron_type_list_in_columns(const Iron_Type *t);
/* Whether a list of `elem` can be kept in columns at all: an object that is
 * no table, set or channel and none the runtime declares. */
bool iron_type_has_columns(const Iron_Type *elem);
/* An interface type is the nocopy part of a value when one of its declared
 * implementors is or holds a nocopy object (#1341): adding such an
 * implementor makes the interface's values move-only program-wide. The
 * declarations are read from the program set here (per thread; the
 * analyzer sets it before resolving, and to NULL when the analysis's arena
 * is freed). Setting it forgets every answer given for the program before. */
void iron_type_set_program(const void *program);   /* an Iron_Program */
/* May a value of type `t` be a list, an array or a String that a view of
 * elements of type `elem` is a view of, or have one somewhere in it? An
 * interface value is asked by its implementors. True when it is not known: a
 * type parameter, an instance of a generic object, a handle, a map, a
 * function value, a pointer. */
bool iron_type_may_hold_list_of(const Iron_Type *t, const Iron_Type *elem);
/* The implementor that makes interface type `iface` nocopy, or NULL. */
const struct Iron_ObjectDecl *iron_type_iface_nocopy_impl(const Iron_Type *iface);
/* The same, counting an implementor that keeps the part in a list, a map
 * or a set it owns (iron_type_kept_nocopy_part). */
const struct Iron_ObjectDecl *iron_type_iface_keeping_impl(const Iron_Type *iface);
bool iron_type_is_integer(const Iron_Type *t);
bool iron_type_is_float(const Iron_Type *t);

#endif /* IRON_TYPES_H */
