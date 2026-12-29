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

/* What a call reads through the handles in the values it is given (#3852):
 * the receiver or an argument, and the way from it to a handle whose object
 * is read, as in `shared_reads` of a parameter. */
typedef struct {
    const Iron_Node *value;
    const char      *way;
} Iron_BorrowCallRead;
/* (stb_ds, added to `*out`) */
void iron_borrow_call_reads(const Iron_BorrowSummaries *table, const Iron_Node *call,
                            Iron_BorrowCallRead **out);

#endif /* IRON_BORROW_HANDLES_H */
