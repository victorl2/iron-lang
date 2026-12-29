#ifndef IRON_LSP_FACADE_BUILTIN_MEMBERS_H
#define IRON_LSP_FACADE_BUILTIN_MEMBERS_H

/* Functions and methods the compiler provides by name, with no
 * declaration in the stdlib to read: `println`, `len`, the list
 * methods (`push`, `pop`...), and the `Map` / `Set` methods. Completion
 * lists them with these signatures and signature help shows them.
 *
 * The signatures name the element types T (list and Set item), K and V
 * (Map key and value); ilsp_builtin_signature substitutes the
 * receiver's own types for them. */

#include "analyzer/intrinsics.h"
#include "analyzer/types.h"
#include "parser/ast.h"
#include "util/arena.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    const char *name;
    const char *detail;   /* `func push(item: T)` */
} IronLsp_BuiltinMember;

static const IronLsp_BuiltinMember ilsp_builtin_funcs[] = {
    { "print",     "func print(value: String)" },
    { "println",   "func println(value: String)" },
    { "len",       "func len(s: String) -> Int" },
    { "min",       "func min(a: Int, b: Int) -> Int" },
    { "max",       "func max(a: Int, b: Int) -> Int" },
    { "clamp",     "func clamp(value: Int, lo: Int, hi: Int) -> Int" },
    { "abs",       "func abs(x: Int) -> Int" },
    { "range",     "func range(n: Int) -> [Int]" },
    { "assert",    "func assert(condition: Bool, message: String)" },
    { "fill",      "func fill(count: Int, value: T) -> [T]" },
    { "read_file", "func read_file(path: String) -> String" },
    { NULL, NULL },
};

static const IronLsp_BuiltinMember ilsp_list_builtins[] = {
    { "len", "func len() -> Int" },          { "push", "func push(item: T)" },
    { "pop", "func pop() -> T" },            { "get", "func get(i: Int) -> T" },
    { "set", "func set(i: Int, item: T)" },  { "insert", "func insert(i: Int, item: T)" },
    { "remove", "func remove(i: Int) -> T" },{ "clear", "func clear()" },
    { "reverse", "func reverse()" },         { "contains", "func contains(item: T) -> Bool" },
    { "sort", "func sort()" },               { "copy", "func copy() -> [T]" },
    { "take", "func take() -> [T]" },        { NULL, NULL },
};

static const IronLsp_BuiltinMember ilsp_map_builtins[] = {
    { "put", "func put(key: K, value: V)" }, { "get", "func get(key: K) -> V" },
    { "get_or", "func get_or(key: K, default: V) -> V" },
    { "find", "func find(key: K) -> V?" },
    { "has", "func has(key: K) -> Bool" },   { "remove", "func remove(key: K) -> Bool" },
    { "len", "func len() -> Int" },          { "clear", "func clear()" },
    { "keys", "func keys() -> [K]" },        { "values", "func values() -> [V]" },
    { "copy", "func copy() -> Map[K, V]" },  { "take", "func take() -> Map[K, V]" },
    { NULL, NULL },
};

static const IronLsp_BuiltinMember ilsp_set_builtins[] = {
    { "add", "func add(item: T) -> Bool" },  { "has", "func has(item: T) -> Bool" },
    { "remove", "func remove(item: T) -> Bool" }, { "len", "func len() -> Int" },
    { "clear", "func clear()" },             { "values", "func values() -> [T]" },
    { "copy", "func copy() -> Set[T]" },     { "take", "func take() -> Set[T]" },
    { NULL, NULL },
};

/* The methods of the prelude's Result[T, E]: the checker calls a library
 * function for each (src/stdlib/result.iron), and an enum declares none. */
static const IronLsp_BuiltinMember ilsp_result_builtins[] = {
    { "is_ok", "func is_ok() -> Bool" },
    { "is_err", "func is_err() -> Bool" },
    { "value_or", "func value_or(default: T) -> T" },
    { "expect", "func expect(message: String) -> T" },
    { NULL, NULL },
};

/* The checked conversions every integer type has (manual 2.9): the
 * checker calls a library function for each (src/stdlib/int.iron), and no
 * integer type declares them. */
static const IronLsp_BuiltinMember ilsp_int_conversion_builtins[] = {
    { "to_int", "func to_int() -> Result[Int, RangeError]" },
    { "to_int_or", "func to_int_or(default: Int) -> Int" },
    { "to_int8", "func to_int8() -> Result[Int8, RangeError]" },
    { "to_int8_or", "func to_int8_or(default: Int8) -> Int8" },
    { "to_int16", "func to_int16() -> Result[Int16, RangeError]" },
    { "to_int16_or", "func to_int16_or(default: Int16) -> Int16" },
    { "to_int32", "func to_int32() -> Result[Int32, RangeError]" },
    { "to_int32_or", "func to_int32_or(default: Int32) -> Int32" },
    { "to_int64", "func to_int64() -> Result[Int64, RangeError]" },
    { "to_int64_or", "func to_int64_or(default: Int64) -> Int64" },
    { "to_uint", "func to_uint() -> Result[UInt, RangeError]" },
    { "to_uint_or", "func to_uint_or(default: UInt) -> UInt" },
    { "to_uint8", "func to_uint8() -> Result[UInt8, RangeError]" },
    { "to_uint8_or", "func to_uint8_or(default: UInt8) -> UInt8" },
    { "to_uint16", "func to_uint16() -> Result[UInt16, RangeError]" },
    { "to_uint16_or", "func to_uint16_or(default: UInt16) -> UInt16" },
    { "to_uint32", "func to_uint32() -> Result[UInt32, RangeError]" },
    { "to_uint32_or", "func to_uint32_or(default: UInt32) -> UInt32" },
    { "to_uint64", "func to_uint64() -> Result[UInt64, RangeError]" },
    { "to_uint64_or", "func to_uint64_or(default: UInt64) -> UInt64" },
    { NULL, NULL },
};

/* What a checked conversion does, for hover. */
static inline const char *ilsp_int_conversion_doc(const char *name) {
    if (!name) return NULL;
    size_t n = strlen(name);
    if (n > 3 && strcmp(name + n - 3, "_or") == 0)
        return "The value as the type asked for, or `default` when it does not fit.";
    return "The value as the type asked for: `Ok` when it fits, `Err(RangeError.TooSmall)` "
           "or `Err(RangeError.TooLarge)` when it does not. Handle it with `try`, `match` "
           "or `expect(message)`.";
}

/* What a Result method does, for hover. */
static inline const char *ilsp_result_method_doc(const char *name) {
    if (!name) return NULL;
    if (strcmp(name, "is_ok") == 0) return "True when the Result is `Ok`.";
    if (strcmp(name, "is_err") == 0) return "True when the Result is `Err`.";
    if (strcmp(name, "value_or") == 0)
        return "A copy of the value of an `Ok`, or `default` for an `Err`. "
               "For a value that is copied implicitly; `match` reads any other in place.";
    if (strcmp(name, "expect") == 0)
        return "A copy of the value of an `Ok`. An `Err` stops the program with `message`: "
               "for a failure that is a bug in the program.";
    return NULL;
}

/* The Result method a node stands for: the checker rewrites `r.is_ok()`
 * into a call of `__result_is_ok` (of its instance for the Result's types,
 * `__result_is_ok__Int__ParseError`), and marks the callee. NULL for any
 * other node, and for the function written by its own name, which a
 * program cannot use (E0320). */
static inline bool ilsp_is_place_take(const Iron_Node *node);
static inline const char *ilsp_result_method_of(const Iron_Node *node) {
    if (ilsp_is_place_take(node)) return NULL;
    if (node && node->kind == IRON_NODE_CALL) node = ((const Iron_CallExpr *)node)->callee;
    if (!node || node->kind != IRON_NODE_IDENT) return NULL;
    const Iron_Ident *id = (const Iron_Ident *)node;
    if (id->result_method) return id->result_method;
    const char *n = id->name;
    if (!n || strncmp(n, "__result_", 9) != 0) return NULL;
    n += 9;
    if (strncmp(n, "void_", 5) == 0) n += 5;
    for (int i = 0; ilsp_result_builtins[i].name; i++) {
        size_t l = strlen(ilsp_result_builtins[i].name);
        if (strncmp(n, ilsp_result_builtins[i].name, l) == 0 &&
            n[l] == '_' && n[l + 1] == '_')
            return ilsp_result_builtins[i].name;
    }
    return NULL;
}

/* `place.take()` on an optional field, element, `var` parameter or global
 * (#1473): the checker calls a library function for it too (`__opt_take`),
 * and marks the callee with the method's name. */
static inline bool ilsp_is_place_take(const Iron_Node *node) {
    if (node && node->kind == IRON_NODE_CALL) node = ((const Iron_CallExpr *)node)->callee;
    if (!node || node->kind != IRON_NODE_IDENT) return false;
    const Iron_Ident *id = (const Iron_Ident *)node;
    if (id->result_method) return strcmp(id->result_method, "take") == 0;
    /* An instance (`__opt_take__Shape`); the function written by its own
     * name is one a program cannot use (E0320). */
    return id->name && (strncmp(id->name, "__opt_take__", 12) == 0 ||
                        strncmp(id->name, "__opt_take_some__", 17) == 0);
}

/* What take() does on a value that is never copied implicitly, for hover
 * and completion. */
#define ILSP_TAKE_PLACE_DOC \
    "Moves the value out of the place, which keeps `null`. Nothing is copied. " \
    "Inside a null test of the place the result is the value the test found."
#define ILSP_TAKE_BINDING_DOC \
    "Moves the value out of the binding, which cannot be used until it is assigned " \
    "again. Nothing is copied. On an optional field, element, `var` parameter or " \
    "global the place keeps `null` instead."

static inline bool ilsp_type_is_result(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_ENUM && t->enu.decl && t->enu.decl->name &&
           strcmp(t->enu.decl->name, "Result") == 0 && t->enu.type_arg_count == 2;
}

static inline const char *ilsp_builtin_find(const IronLsp_BuiltinMember *table,
                                            const char *name) {
    if (!table || !name) return NULL;
    for (int i = 0; table[i].name; i++) {
        if (strcmp(table[i].name, name) == 0) return table[i].detail;
    }
    return NULL;
}

/* The builtin method table for a receiver of type `t` (handles already
 * stripped): lists, Map, Set, Result and the integer types; NULL for any
 * other type. */
static inline const IronLsp_BuiltinMember *ilsp_builtin_table_for(const Iron_Type *t) {
    if (!t) return NULL;
    if (t->kind == IRON_TYPE_ARRAY) return ilsp_list_builtins;
    if (ilsp_type_is_result(t)) return ilsp_result_builtins;
    if (iron_type_is_integer(t)) return ilsp_int_conversion_builtins;
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name) {
        if (strcmp(t->object.decl->name, "Map") == 0) return ilsp_map_builtins;
        if (strcmp(t->object.decl->name, "Set") == 0) return ilsp_set_builtins;
    }
    return NULL;
}

/* `detail` with the element types of `recv` written in for T / K / V
 * (`func push(item: Int)` for an [Int]); `detail` itself when `recv`
 * has none. Arena-owned. */
static inline const char *ilsp_builtin_signature(const char *detail, const Iron_Type *recv,
                                                 Iron_Arena *arena) {
    if (!detail) return NULL;
    const char *t = NULL, *k = NULL, *v = NULL;
    if (recv && recv->kind == IRON_TYPE_ARRAY && recv->array.elem) {
        t = iron_type_to_string(recv->array.elem, arena);
    } else if (ilsp_type_is_result(recv) && recv->enu.type_args && recv->enu.type_args[0]) {
        t = iron_type_to_string(recv->enu.type_args[0], arena);
    } else if (recv && recv->kind == IRON_TYPE_OBJECT && recv->object.elem &&
               recv->object.decl && recv->object.decl->name) {
        /* Map[K, V]: elem is K and elem2 V; Set[T]: elem is T. */
        const char *a0 = iron_type_to_string(recv->object.elem, arena);
        if (strcmp(recv->object.decl->name, "Map") == 0) {
            k = a0;
            v = recv->object.elem2 ? iron_type_to_string(recv->object.elem2, arena) : NULL;
        } else {
            t = a0;
        }
    }
    if (!t && !k && !v) return detail;
    char buf[512];
    size_t n = 0;
    for (const char *p = detail; *p && n + 1 < sizeof(buf); p++) {
        bool alone = (p == detail || !(p[-1] == '_' || (p[-1] >= 'a' && p[-1] <= 'z') ||
                                       (p[-1] >= 'A' && p[-1] <= 'Z') ||
                                       (p[-1] >= '0' && p[-1] <= '9'))) &&
                     !(p[1] == '_' || (p[1] >= 'a' && p[1] <= 'z') ||
                       (p[1] >= 'A' && p[1] <= 'Z') || (p[1] >= '0' && p[1] <= '9'));
        const char *sub = NULL;
        if (alone && *p == 'T') sub = t;
        else if (alone && *p == 'K') sub = k;
        else if (alone && *p == 'V') sub = v;
        if (sub) {
            size_t l = strlen(sub);
            if (n + l + 1 >= sizeof(buf)) break;
            memcpy(buf + n, sub, l);
            n += l;
        } else {
            buf[n++] = *p;
        }
    }
    buf[n] = '\0';
    return iron_arena_strdup(arena, buf, n);
}

/* Intrinsic receiver categories shared with the type checker. */
static inline unsigned ilsp_intrinsic_receiver(const Iron_Type *t) {
    if (!t) return 0;
    if (iron_type_is_integer(t)) {
        bool is_signed = t->kind >= IRON_TYPE_INT && t->kind <= IRON_TYPE_INT64;
        return IRON_INTR_RECV_INT | (is_signed ? IRON_INTR_RECV_SIGNED : 0);
    }
    if (iron_type_is_float(t)) return IRON_INTR_RECV_FLOAT;
    if (t->kind == IRON_TYPE_STRING) return IRON_INTR_RECV_STRING;
    if (t->kind == IRON_TYPE_BOOL) return IRON_INTR_RECV_BOOL;
    if (t->kind == IRON_TYPE_ARRAY) return IRON_INTR_RECV_LIST;
    if (t->kind == IRON_TYPE_SIMD)
        return t->simd.mask ? IRON_INTR_RECV_MASK : IRON_INTR_RECV_VECTOR;
    if (t->kind == IRON_TYPE_VIEW) {
        unsigned result = IRON_INTR_RECV_VIEW;
        if (t->view.is_mut) result |= IRON_INTR_RECV_VIEW_MUT;
        if (iron_type_is_bytes(t)) result |= IRON_INTR_RECV_BYTES;
        return result;
    }
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name) {
        if (strcmp(t->object.decl->name, "Hint") == 0) return IRON_INTR_RECV_HINT;
        if (strcmp(t->object.decl->name, "StringBuilder") == 0) return IRON_INTR_RECV_SB;
    }
    return 0;
}

static inline unsigned ilsp_static_intrinsic_receiver(const char *name) {
    if (!name) return 0;
    if (strcmp(name, "Target") == 0) return IRON_INTR_RECV_TARGET;
    if (strcmp(name, "Simd") == 0) return IRON_INTR_RECV_SIMD_NS;
    if (strcmp(name, "Hint") == 0) return IRON_INTR_RECV_HINT;
    if (strcmp(name, "String") == 0) return IRON_INTR_RECV_STRING;
    if (strcmp(name, "StringBuilder") == 0) return IRON_INTR_RECV_SB;
    if (strcmp(name, "Float") == 0 || strcmp(name, "Float32") == 0 ||
        strcmp(name, "Float64") == 0) return IRON_INTR_RECV_FLOAT;
    if (strcmp(name, "Int") == 0 || strcmp(name, "Int8") == 0 ||
        strcmp(name, "Int16") == 0 || strcmp(name, "Int32") == 0 ||
        strcmp(name, "Int64") == 0) return IRON_INTR_RECV_INT | IRON_INTR_RECV_SIGNED;
    return 0;
}

static inline const Iron_Type *ilsp_primitive_type_named(const char *name) {
    static const char *const names[] = {
        "Int", "Int8", "Int16", "Int32", "Int64", "UInt", "UInt8", "UInt16",
        "UInt32", "UInt64", "Float", "Float32", "Float64",
    };
    if (!name) return NULL;
    for (int i = 0; i <= IRON_TYPE_FLOAT64; i++)
        if (strcmp(name, names[i]) == 0) return iron_type_make_primitive((Iron_TypeKind)i);
    return NULL;
}

static inline const char *ilsp_unsigned_type_name(const Iron_Type *t) {
    if (!t) return NULL;
    switch ((int)t->kind) {
        case IRON_TYPE_INT: case IRON_TYPE_INT64:
        case IRON_TYPE_FLOAT: case IRON_TYPE_FLOAT64: return "UInt64";
        case IRON_TYPE_INT8: return "UInt8";
        case IRON_TYPE_INT16: return "UInt16";
        case IRON_TYPE_INT32: case IRON_TYPE_FLOAT32: return "UInt32";
        case IRON_TYPE_UINT: return "UInt";
        case IRON_TYPE_UINT8: return "UInt8";
        case IRON_TYPE_UINT16: return "UInt16";
        case IRON_TYPE_UINT32: return "UInt32";
        case IRON_TYPE_UINT64: return "UInt64";
        default: return NULL;
    }
}

/* Substitute the T, U, E and Self placeholders used by intrinsics.h. */
static inline const char *ilsp_intrinsic_signature(const Iron_IntrinsicInfo *info,
                                                    const Iron_Type *recv,
                                                    Iron_Arena *arena) {
    if (!info || !info->signature) return NULL;
    const Iron_Type *elem = NULL;
    if (recv && recv->kind == IRON_TYPE_ARRAY) elem = recv->array.elem;
    else if (recv && recv->kind == IRON_TYPE_VIEW) elem = recv->view.elem;
    else if (recv && recv->kind == IRON_TYPE_SIMD) elem = recv->simd.elem;
    const char *self = recv ? iron_type_to_string(recv, arena) : NULL;
    const char *e = elem ? iron_type_to_string(elem, arena) : NULL;
    const char *u = ilsp_unsigned_type_name(recv);
    const char *vector = NULL, *mask = NULL;
    char count[16] = "";
    if (recv && recv->kind == IRON_TYPE_SIMD) {
        snprintf(count, sizeof(count), "%u", recv->simd.lanes);
        Iron_Type shape = *recv;
        shape.simd.mask = false;
        vector = iron_type_to_string(&shape, arena);
        shape.simd.mask = true;
        mask = iron_type_to_string(&shape, arena);
    }
    char buf[512];
    size_t n = 0;
    for (const char *p = info->signature; *p && n + 1 < sizeof(buf);) {
        const char *start = p;
        if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || *p == '_') {
            p++;
            while ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
                   (*p >= '0' && *p <= '9') || *p == '_') p++;
        } else {
            p++;
        }
        size_t len = (size_t)(p - start);
        const char *sub = NULL;
        if (len == 1 && start[0] == 'T') sub = self;
        else if (len == 1 && start[0] == 'U') sub = u;
        else if (len == 1 && start[0] == 'E') sub = e;
        else if (len == 1 && start[0] == 'V') sub = vector;
        else if (len == 1 && start[0] == 'M') sub = mask;
        else if (len == 1 && start[0] == 'N' && *count) sub = count;
        else if (len == 4 && memcmp(start, "Self", 4) == 0) sub = self;
        if (sub) {
            len = strlen(sub);
            if (n + len + 1 >= sizeof(buf)) break;
            memcpy(buf + n, sub, len);
        } else {
            if (n + len + 1 >= sizeof(buf)) break;
            memcpy(buf + n, start, len);
        }
        n += len;
    }
    buf[n] = '\0';
    return iron_arena_strdup(arena, buf, n);
}

#endif /* IRON_LSP_FACADE_BUILTIN_MEMBERS_H */
