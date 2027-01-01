/* borrow_handles.h: whose object a handle under another name shares (#3664). */
#ifndef IRON_BORROW_HANDLES_H
#define IRON_BORROW_HANDLES_H

#include "analyzer/borrow_summary.h"

/* Can a write through a handle matter to the thread rule at all? Only when
 * the program has a global that can be written or that holds a handle, or
 * is a library, whose consumers may have one, or a type with a `copy` or a
 * `drop` block (#4129), also a generic one that nothing makes yet. Asked once
 * for a program. */
bool iron_borrow_handles_matter(const Iron_Program *program);

/* The same from what each declaration adds to it, for a check of a part of
 * the program (check_ifaces.h), which does not have them all: the bits of
 * every declaration joined are the answer for the program. */
enum { IRON_HANDLES_MAIN = 1, IRON_HANDLES_MATTER = 2 };
unsigned iron_borrow_handles_of(const Iron_Node *decl);
bool iron_borrow_handles_joined(unsigned bits);

/* Until `known` is false again, `answer` is what the whole program says. Of
 * the calling thread. */
void iron_borrow_handles_say(bool known, bool answer);

/* Adds to the summary `own` of `decl`, a function or a method with a body,
 * what its body does with handles it was given or read from globals: the
 * globals and the parameters whose shared objects it writes under another
 * name, and where it hands them on. Reads the summaries of its callees;
 * facts are only added. True when one was. */
bool iron_borrow_handles_infer(const Iron_Node *decl, const Iron_BorrowSummaries *table,
                               Iron_BorrowSummary *own, Iron_Arena *arena);

/* Every write in the body of `decl` of an object a global holds or shares
 * whose place does not name the global: `at` is the assignment or the call
 * that makes it, `name` the global as the program names it, `fixed` that
 * the way there is by fields alone: one place, whoever writes it (#3788). */
typedef void (*Iron_BorrowHandleWrite)(void *ctx, const Iron_Node *at, const Iron_Node *global,
                                       const char *name, bool fixed);
void iron_borrow_handle_writes(const Iron_Node *decl, const Iron_BorrowSummaries *table,
                               Iron_BorrowHandleWrite write, void *ctx);

#endif /* IRON_BORROW_HANDLES_H */
