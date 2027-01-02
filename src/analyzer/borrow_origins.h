/* Which of its own parameters a function value of a function may be (#2148). */
#ifndef IRON_BORROW_ORIGINS_H
#define IRON_BORROW_ORIGINS_H

#include "analyzer/borrow_summary.h"

/* What a function value may be where it is run or given away. Both lists
 * are stb_ds arrays without duplicates (iron_borrow_origins_free). */
typedef struct {
    int              *params;    /* parameters of the function, by their index */
    const Iron_Node **lambdas;   /* lambdas written in the function */
    const Iron_Node **functions; /* functions by name (iron_borrow_function_readings) */
    bool              other;     /* it may also be something else */
} Iron_FnOrigins;

/* What `e`, an expression of function type in the body of `decl` (a
 * function, a method or a lambda read as one), may be. Followed: a `val`; a
 * `var`, by the assignments that reach the read; a field, an element or a
 * part of a tuple that a local `val` was built with; a call that returns
 * one of its arguments (`f>result` in its summary). Anything else is
 * `other`: a list that was added to, a field of a `var` or behind a handle,
 * a `var` that a lambda or a `var` parameter may give another function.
 * `at` is the node that counts for a `var` read in a lambda: the call that
 * may run the lambda, or NULL. */
void iron_borrow_function_origins(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                  const Iron_Node *e, const Iron_Node *at, Iron_FnOrigins *out);
/* The same for what the method call `mc` runs when its "method" is a field
 * that holds a function (`k.run()`). */
void iron_borrow_field_call_origins(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                    const Iron_MethodCallExpr *mc, const Iron_Node *at,
                                    Iron_FnOrigins *out);
void iron_borrow_origins_free(Iron_FnOrigins *o);
/* Every function that the code shows `e`, in the body of `decl`, may be,
 * where iron_borrow_function_value() names none: parameters of `decl`,
 * functions with a name and lambdas, each by its node (#2582). Besides what
 * iron_borrow_function_origins() follows, a `val` of the program is what its
 * initializer shows, and a call is what the `return`s of the function it
 * calls show. It may be something else too: the list adds to what is known
 * of `e` and never says all of it. `e` may be a call through a field that
 * holds a function (`k.run()`): what the field holds. Kept until
 * iron_borrow_origins_forget(). */
const Iron_Node *const *iron_borrow_function_readings(const Iron_BorrowSummaries *table,
                                                      const Iron_Node *decl, const Iron_Node *e,
                                                      int *count);
/* Forget what was read of a program (iron_borrow_operand_forget). */
void iron_borrow_origins_forget(void);
/* May `decl`, a function or a method with a body, call the function it is
 * given for params[index] (the receiver counted) before it returns, in a way
 * the summary's `calls` does not say: by a name, a lambda or a value the
 * readings above show? */
bool iron_borrow_param_read_runs(const Iron_BorrowSummaries *table, const Iron_Node *decl, int index);

#endif /* IRON_BORROW_ORIGINS_H */
