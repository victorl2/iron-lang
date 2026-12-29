/* borrow_handles.h: whose object a handle under another name shares (#3664). */
#ifndef IRON_BORROW_HANDLES_H
#define IRON_BORROW_HANDLES_H

#include "analyzer/borrow_summary.h"

/* Can a write through a handle matter to the thread rule at all? Only when
 * the program has a global that can be written or that holds a handle, or
 * is a library, whose consumers may have one. Asked once for a program. */
bool iron_borrow_handles_matter(const Iron_Program *program);

/* Adds to the summary `own` of `decl`, a function or a method with a body,
 * what its body does with handles it was given or read from globals: the
 * globals and the parameters whose shared objects it writes under another
 * name, and where it hands them on. Reads the summaries of its callees;
 * facts are only added. True when one was. */
bool iron_borrow_handles_infer(const Iron_Node *decl, const Iron_BorrowSummaries *table,
                               Iron_BorrowSummary *own, Iron_Arena *arena);

/* Every write in the body of `decl` of an object a global holds or shares
 * whose place does not name the global: `at` is the assignment or the call
 * that makes it, `name` the global as the program names it. */
typedef void (*Iron_BorrowHandleWrite)(void *ctx, const Iron_Node *at, const Iron_Node *global,
                                       const char *name);
void iron_borrow_handle_writes(const Iron_Node *decl, const Iron_BorrowSummaries *table,
                               Iron_BorrowHandleWrite write, void *ctx);

/* The same, and `result` for a write of what a function returns that the
 * function `decl` was given: `ap(k)`, where `k` is, or holds, the function
 * and `param` the parameter it came in (#3699). `within`: the write may be of
 * any object reached from the result, not only of the one it is a handle
 * to. */
typedef void (*Iron_BorrowResultWrite)(void *ctx, const Iron_Node *at, const Iron_Node *param, bool within);
void iron_borrow_given_writes(const Iron_Node *decl, const Iron_BorrowSummaries *table,
                              Iron_BorrowHandleWrite write, Iron_BorrowResultWrite result, void *ctx);

/* May the function value `f` write an object behind a handle it is given?
 * What the code shows it to be answers (a function by its summary, for a
 * global `val` the one it is bound to); any other may. For a lambda of the
 * function and for a parameter the answer is no: the body of the first is
 * read where it is written, and the second is the caller's to say (#3673). */
bool iron_borrow_function_writes_given(const Iron_BorrowSummaries *table, const Iron_Node *f);

/* Does the callee of summary `s` give a handle of its global `g` to the
 * function it is given in `slot`? */
bool iron_borrow_global_given_to(const Iron_BorrowGlobal *g, int slot);

#endif /* IRON_BORROW_HANDLES_H */
