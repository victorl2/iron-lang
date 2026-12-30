/* borrow_lent.h: a value lent to a task and used under another name (#3494).
 *
 * The rest of the thread rule (borrow_threads.c) compares what a task
 * captures with later uses of the same binding. This pass compares places:
 * what the task reaches through each name it uses, and what the code that
 * runs beside it reaches through any other. */
#ifndef IRON_BORROW_LENT_H
#define IRON_BORROW_LENT_H

#include "analyzer/borrow.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/scope.h"

/* Every task of the program and every call of a function that has one.
 * Run once for a check, after the rules and before their findings are
 * reported: it reads the whole program, so nothing of it is kept in the
 * table of results. */
void iron_borrow_lent_check(Iron_Program *program, Iron_BorrowResult *result, Iron_Arena *arena,
                            Iron_DiagList *diags, const _Atomic bool *cancel_flag);

/* Of the global `g`, which `decl` or a function it calls reads: may more be
 * read through it than the summary says (borrow_ways)? The code may take the
 * handle out of a lock or a channel, get it from a function it is given, or
 * have only a pointer. A stub says so in place of the body (#3856). */
typedef struct Iron_BorrowReads Iron_BorrowReads;
Iron_BorrowReads *iron_borrow_reads_open(const Iron_Program *program, const Iron_BorrowSummaries *summaries, Iron_Arena *arena);
bool iron_borrow_reads_unshown(Iron_BorrowReads *r, const Iron_Node *decl, const Iron_BorrowGlobal *g);
void iron_borrow_reads_close(Iron_BorrowReads *r);
/* Does the call write nothing that the objects it is given lead to? True only
 * where the code of the callee shows it. */
bool iron_borrow_call_keeps_beyond(const Iron_Program *program, const Iron_BorrowSummaries *summaries,
                                   Iron_Arena *arena, const Iron_Node *call);

/* The nodes that run while the task of `spawn` may (stb_ds, added to
 * `*beside`): in `root`, the body the spawn is written in, in the lambdas
 * called there and in the tasks started there (borrow_threads.c). */
void iron_borrow_spawn_window(Iron_BorrowFunc *fn, Iron_Program *program,
                              const Iron_BorrowSummaries *summaries, Iron_Arena *arena,
                              const _Atomic bool *cancel_flag, Iron_Node *root, Iron_Node *spawn,
                              Iron_Node ***beside);

/* The place an assignment, or a method that changes a list, a map or a
 * set, writes; NULL for any other node (borrow_threads.c). */
const Iron_Node *iron_borrow_written_place(const Iron_Node *node);

/* The receiver of a method call; NULL for a call on a type. A method that
 * is not `readonly` or `pure` may change it: `*may_change`. */
const Iron_Node *iron_borrow_call_receiver(Iron_Program *program,
                                           const Iron_BorrowSummaries *summaries,
                                           const Iron_Node *call, bool *may_change);

/* An object behind a `shared` handle: its declaration, and for a table the
 * type that says which `Map` or `Set` it is (NULL: none, or not known). */
typedef struct {
    const void             *decl;
    const struct Iron_Type *table;
} Iron_SharedObject;

/* The objects a call may write through a `shared` handle that its receiver
 * or an argument holds beyond itself (stb_ds, added to `*objects`;
 * borrow_threads.c). */
void iron_borrow_call_shared_writes(Iron_Program *program, Iron_BorrowFunc *fn,
                                    const Iron_BorrowSummaries *summaries, Iron_Arena *arena,
                                    const Iron_Node *call, Iron_SharedObject **objects);
/* The same for whatever a value of type `t` holds. */
void iron_borrow_type_shared_objects(const struct Iron_Type *t, Iron_SharedObject **objects);
/* The objects behind the handles that the functions a value of the type
 * holds return (#3699). `within`: at any depth of the result; else only
 * those it is a handle to. */
void iron_borrow_type_returned_objects(const struct Iron_Type *t, bool within, const void ***objects);
/* May a `shared` handle to a `a` and one to a `b`, two declarations of an
 * object or an interface type, share one object? While the hidden table is
 * on (iron_borrow_hidden_table). */
bool iron_borrow_objects_meet(const void *a, const void *b);
/* What tells the global `name` from every other: its declaration, or its
 * place among the names of a destructuring. Compared, never read. */
const Iron_Node *iron_borrow_global_key(const Iron_Node *g, const char *name);
const struct Iron_Type *iron_borrow_global_type(const Iron_Node *g, const char *name);
/* What interface values and closures hide, which both of these read: built
 * (`on`) before they are asked, and released. */
void iron_borrow_hidden_table(Iron_Program *program, bool on);

/* The local `sym` of `fn` holds objects made for it: true when no use of it
 * can have left the handle where a global leads to before the task of
 * `spawn` was over, whose window is `beside` (stb_ds). With no `spawn`, at
 * any time (#3856). */
bool iron_borrow_object_stays(Iron_BorrowFunc *fn, Iron_Program *program,
                              const Iron_BorrowSummaries *summaries, Iron_Arena *arena,
                              const Iron_Symbol *sym, const Iron_Node *spawn, Iron_Node *const *beside);
/* The local `sym` of `fn` holds a new object, and so does each handle that it
 * leads to: no use of the local takes one to another name, nor puts one there
 * that has another. */
bool iron_borrow_object_deep(Iron_BorrowFunc *fn, Iron_Program *program, const Iron_BorrowSummaries *summaries,
                             Iron_Arena *arena, const Iron_Symbol *sym);
/* Is the value of `n` a `shared` object made for it: `shared T(..)`, or a call
 * of a function that returns one? */
bool iron_borrow_makes_object(Iron_Program *program, const Iron_BorrowSummaries *summaries, const Iron_Node *n);

#endif
