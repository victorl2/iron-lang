/* borrow_builtins.h — summaries of the built-in methods (#969).
 *
 * The methods of lists, maps, sets, views, String and StringBuilder are
 * resolved by name in the type checker and have no Iron declaration, so
 * there is nothing to write `//iron:summary` above. Their summaries are
 * stated here instead, in the syntax of the hint, with the parameter names
 * of the method's documented signature. */
#ifndef IRON_BORROW_BUILTINS_H
#define IRON_BORROW_BUILTINS_H

typedef enum {
    IRON_BORROW_BUILTIN_LIST = 0,       /* [T], [T; N], [T; <=N] */
    IRON_BORROW_BUILTIN_MAP,            /* Map[K, V] */
    IRON_BORROW_BUILTIN_SET,            /* Set[T] */
    IRON_BORROW_BUILTIN_STRING,
    IRON_BORROW_BUILTIN_VIEW,           /* View[T], ViewMut[T], Bytes */
    IRON_BORROW_BUILTIN_STRING_BUILDER,
    IRON_BORROW_BUILTIN_RECV_COUNT
} Iron_BorrowBuiltinRecv;

typedef struct {
    Iron_BorrowBuiltinRecv recv;
    const char            *method;
    /* Parameter names, comma separated, in order (`self` is implied). */
    const char            *params;
    /* The summary as `//iron:summary` would state it. Never "none": a
     * method with the default summary has no entry. */
    const char            *summary;
} Iron_BorrowBuiltin;

/* The entry of a built-in method, or NULL when it has the default summary
 * (or is not a built-in of that receiver). */
const Iron_BorrowBuiltin *iron_borrow_builtin(Iron_BorrowBuiltinRecv recv, const char *method);

/* Every entry, for tests and reports. */
const Iron_BorrowBuiltin *iron_borrow_builtins(int *count);

#endif /* IRON_BORROW_BUILTINS_H */
