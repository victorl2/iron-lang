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

/* One list for E0208 (concurrency.c), the thread rule (borrow_threads.c)
 * and the purity tiers (effects.c). Each kept its own and all three lacked
 * the last four (#2323). */
static const char *const LIST_READS[] = { "len", "get", "get_unchecked", "contains",
                                          "copy", "view", NULL };
static const char *const LIST_CHANGES[] = { "push", "pop", "set", "set_unchecked", "insert",
                                            "remove", "clear", "reverse", "sort", "sort_by", "take",
                                            "view_mut", "spare", "commit", "free", NULL };

bool iron_list_method_changes(const char *method) {
    for (int i = 0; method && LIST_CHANGES[i]; i++)
        if (strcmp(method, LIST_CHANGES[i]) == 0) return true;
    return false;
}

bool iron_list_method_stores(const char *method) {
    const Iron_BorrowBuiltin *b = iron_borrow_builtin(L, method);
    return b && strstr(b->summary, "value>self") != NULL;
}

bool iron_list_method_reads(const char *method) {
    for (int i = 0; method && LIST_READS[i]; i++)
        if (strcmp(method, LIST_READS[i]) == 0) return true;
    return false;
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
