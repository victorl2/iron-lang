/* borrow_sure.h: what a function does on every call of it (#1826). See
 * borrow_sure.c. */
#ifndef IRON_BORROW_SURE_H
#define IRON_BORROW_SURE_H

#include "analyzer/borrow_summary.h"

#include <stdbool.h>

/* Does `n`, a node of the function or global `decl`, run every time `decl`
 * does? Inside a lambda bound to a `val`: every time the lambda runs. */
bool iron_borrow_runs_surely(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                             const Iron_Node *n);

/* Does the callee of `call` run the function it is given as argument
 * `index` every time it is called? */
bool iron_borrow_argument_runs_surely(const Iron_BorrowSummaries *table, const Iron_Node *call,
                                      int index);

/* Does the body of the loop `loop` (a `for` or a `while`) run whenever the
 * loop is reached? `within`: the outermost loop around it that is in
 * question, or NULL. A list may be empty in one turn of that loop and not in
 * a later one: only a list behind `global`, a copy of it or a handle
 * parameter that the turns do not name elsewhere counts as filled. */
bool iron_borrow_loop_turns_surely(const Iron_Node *loop, const Iron_Node *within,
                                   const Iron_Node *global);

/* Does `n` leave the function, or the lambda, it is written in? */
bool iron_borrow_leaves_function(const Iron_Node *n);

/* Forgets what is kept of the program. */
void iron_borrow_sure_forget(void);

#endif
