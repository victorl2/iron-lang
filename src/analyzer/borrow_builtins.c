/* borrow_builtins.c — summaries of the built-in methods (#969). */
#include "analyzer/borrow_builtins.h"

#include <stddef.h>
#include <string.h>

#define L  IRON_BORROW_BUILTIN_LIST
#define M  IRON_BORROW_BUILTIN_MAP
#define S  IRON_BORROW_BUILTIN_SET
#define ST IRON_BORROW_BUILTIN_STRING
#define V  IRON_BORROW_BUILTIN_VIEW
#define SB IRON_BORROW_BUILTIN_STRING_BUILDER

/* A structural change is one that can move or remove elements (the growth
 * of the storage included); writing an element in place is not one, and
 * neither are sort() and reverse(), which keep every slot where it is.
 * A method that hands out an element hands out a copy, which carries
 * whatever pointers the element holds: `self>result`. A view of the
 * receiver's storage points into the receiver itself: `&self>result`. */
static const Iron_BorrowBuiltin BUILTINS[] = {
    /* Lists (typecheck.c resolve_array_builtin_method, intrinsics.h). */
    { L, "push",          "value",        "value>self, restructures(self)" },
    { L, "insert",        "index, value", "value>self, restructures(self)" },
    { L, "set",           "index, value", "value>self" },
    { L, "set_unchecked", "index, value", "value>self" },
    { L, "get",           "index",        "self>result" },
    { L, "get_unchecked", "index",        "self>result" },
    { L, "pop",           "",             "self>result, restructures(self)" },
    { L, "remove",        "index",        "self>result, restructures(self)" },
    { L, "clear",         "",             "restructures(self)" },
    { L, "take",          "",             "self>result, restructures(self)" },
    { L, "copy",          "",             "self>result" },
    { L, "view",          "",             "&self>result" },
    { L, "view_mut",      "",             "&self>result" },
    /* spare(n) grows the storage to make room for n more elements. */
    { L, "spare",         "n",            "&self>result, restructures(self)" },

    /* Map[K, V] (typecheck.c check_hash_method). put() may grow the table,
     * remove() and clear() take entries out. */
    { M, "put",    "key, value",   "key>self, value>self, restructures(self)" },
    { M, "get",    "key",          "self>result" },
    { M, "get_or", "key, default", "self>result, default>result" },
    { M, "find",   "key",          "self>result" },
    { M, "remove", "key",          "restructures(self)" },
    { M, "clear",  "",             "restructures(self)" },
    { M, "keys",   "",             "self>result" },
    { M, "values", "",             "self>result" },
    { M, "copy",   "",             "self>result" },
    { M, "take",   "",             "self>result, restructures(self)" },

    /* Set[T]. */
    { S, "add",    "item", "item>self, restructures(self)" },
    { S, "remove", "item", "restructures(self)" },
    { S, "clear",  "",     "restructures(self)" },
    { S, "values", "",     "self>result" },
    { S, "copy",   "",     "self>result" },
    { S, "take",   "",     "self>result, restructures(self)" },

    /* String: bytes() is a view of the string's own storage. */
    { ST, "bytes", "", "&self>result" },

    /* Views. slice() and as_view() are views of the same storage;
     * to_list() copies the elements; fill() and copy_from() write
     * elements through a ViewMut. */
    { V, "slice",     "start, end", "self>result" },
    { V, "as_view",   "",           "self>result" },
    { V, "to_list",   "",           "self>result" },
    { V, "fill",      "x",          "x>self" },
    { V, "copy_from", "src",        "src>self" },

    /* StringBuilder: bytes() and spare() are views of the buffer; every
     * method that can grow, empty or give away the buffer ends them. */
    { SB, "bytes",      "",  "&self>result" },
    { SB, "spare",      "n", "&self>result, restructures(self)" },
    { SB, "push_byte",  "b", "restructures(self)" },
    { SB, "push_bytes", "b", "restructures(self)" },
    { SB, "push_str",   "s", "restructures(self)" },
    { SB, "push_int",   "n", "restructures(self)" },
    { SB, "push_uint",  "n", "restructures(self)" },
    { SB, "reserve",    "n", "restructures(self)" },
    { SB, "clear",      "",  "restructures(self)" },
    { SB, "finish",     "",  "restructures(self)" },
};

/* Every method of a list, a map, a set and a StringBuilder that has no
 * declaration of a body to read, and whether it changes what it is called
 * on. One list for the type checker, E0208 (concurrency.c), the thread rule
 * and the summaries it reads (borrow_receiver.h) and the purity tiers
 * (effects.c): each kept its own, and each lacked some (#2323, #2453). The
 * type checker knows no method of these types that is not here. */
static const Iron_BuiltinMethod METHODS[] = {
    { L, "len", false },          { L, "get", false },     { L, "get_unchecked", false },
    { L, "contains", false },     { L, "copy", false },    { L, "view", false },
    /* (declared in list.iron, run by the runtime) */
    { L, "map", false },          { L, "filter", false },  { L, "reduce", false },
    { L, "forEach", false },      { L, "sum", false },
    { L, "push", true },          { L, "pop", true },      { L, "set", true },
    { L, "set_unchecked", true }, { L, "insert", true },   { L, "remove", true },
    { L, "clear", true },         { L, "reverse", true },  { L, "sort", true },
    { L, "sort_by", true },       { L, "take", true },     { L, "view_mut", true },
    { L, "spare", true },         { L, "commit", true },   { L, "free", true },

    { M, "len", false },  { M, "get", false },    { M, "get_or", false }, { M, "find", false },
    { M, "has", false },  { M, "keys", false },   { M, "values", false }, { M, "copy", false },
    { M, "put", true },   { M, "remove", true },  { M, "clear", true },   { M, "take", true },

    { S, "len", false },  { S, "has", false },    { S, "values", false }, { S, "copy", false },
    { S, "add", true },   { S, "remove", true },  { S, "clear", true },   { S, "take", true },

    { SB, "len", false },       { SB, "bytes", false },
    { SB, "push_byte", true },  { SB, "push_bytes", true }, { SB, "push_str", true },
    { SB, "push_int", true },   { SB, "push_uint", true },  { SB, "spare", true },
    { SB, "commit", true },     { SB, "reserve", true },    { SB, "finish", true },
    { SB, "clear", true },
};

const Iron_BuiltinMethod *iron_builtin_methods(int *count) {
    if (count) *count = (int)(sizeof(METHODS) / sizeof(METHODS[0]));
    return METHODS;
}

Iron_ReceiverUse iron_builtin_method_use(Iron_BorrowBuiltinRecv recv, const char *method) {
    for (size_t i = 0; method && i < sizeof(METHODS) / sizeof(METHODS[0]); i++)
        if (METHODS[i].recv == recv && strcmp(METHODS[i].method, method) == 0)
            return METHODS[i].changes ? IRON_RECEIVER_CHANGED : IRON_RECEIVER_READ;
    return IRON_RECEIVER_UNKNOWN;
}

bool iron_list_method_changes(const char *method) {
    return iron_builtin_method_use(L, method) == IRON_RECEIVER_CHANGED;
}

bool iron_list_method_stores(const char *method) {
    const Iron_BorrowBuiltin *b = iron_borrow_builtin(L, method);
    return b && strstr(b->summary, "value>self") != NULL;
}

const Iron_BorrowBuiltin *iron_borrow_builtins(int *count) {
    if (count) *count = (int)(sizeof(BUILTINS) / sizeof(BUILTINS[0]));
    return BUILTINS;
}

const Iron_BorrowBuiltin *iron_borrow_builtin(Iron_BorrowBuiltinRecv recv, const char *method) {
    if (!method) return NULL;
    for (size_t i = 0; i < sizeof(BUILTINS) / sizeof(BUILTINS[0]); i++)
        if (BUILTINS[i].recv == recv && strcmp(BUILTINS[i].method, method) == 0)
            return &BUILTINS[i];
    return NULL;
}
