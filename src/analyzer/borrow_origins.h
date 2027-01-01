/* Which of its own parameters a function value of a function may be (#2148). */
#ifndef IRON_BORROW_ORIGINS_H
#define IRON_BORROW_ORIGINS_H

#include "analyzer/borrow_summary.h"

/* What a function value may be where it is run or given away. Both lists
 * are stb_ds arrays without duplicates (iron_borrow_origins_free). */
typedef struct {
    int              *params;    /* parameters of the function, by their index */
    const Iron_Node **lambdas;   /* lambdas written in the function */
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
/* Forget what was read of a program (iron_borrow_operand_forget). */
void iron_borrow_origins_forget(void);

#endif /* IRON_BORROW_ORIGINS_H */
