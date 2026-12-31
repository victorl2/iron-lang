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

/* A node that runs while a task may, and a lock of the function (`name` of
 * `decl`) that the name may no longer stand for there: a round of a loop made
 * another one since the task started (#4028). */
typedef struct {
    const Iron_Node *at;
    const Iron_Node *decl;
    const char      *name;
} Iron_LockRenewed;

/* The nodes that run while the task of `spawn` may (stb_ds, added to
 * `*beside`): in `root`, the body the spawn is written in, in the lambdas
 * called there and in the tasks started there (borrow_threads.c). `*renewed`
 * (stb_ds, added to) says where which of `locks` (stb_ds) is another one.
 * `*again`: as below. */
void iron_borrow_spawn_window(Iron_BorrowFunc *fn, Iron_Program *program,
                              const Iron_BorrowSummaries *summaries, Iron_Arena *arena,
                              const _Atomic bool *cancel_flag, Iron_Node *root, Iron_Node *spawn,
                              Iron_Node ***beside, const Iron_Symbol *const *locks, Iron_LockRenewed **renewed,
                              bool *again);

/* The same for the tasks that `start` leaves running, a `spawn` or a call of
 * a function that starts one, whose handle is its result when `by_result`.
 * `around` (stb_ds) has the function, and the lambdas and the tasks between it
 * and `start`: what runs after the call of such a lambda is beside the task
 * too, but for one that returns the handle, whose calls start the task. True
 * when a task may still run when the function, or the task around it, is over;
 * `*handed`: only when its handle is what is returned (#3968). `*again`: `start`
 * may be reached while a task it started before runs, so that two of them do;
 * `*renewed` has `start` itself then (#4048). `beside` may be NULL. */
bool iron_borrow_start_window(Iron_BorrowFunc *fn, Iron_Program *program,
                              const Iron_BorrowSummaries *summaries, Iron_Arena *arena,
                              const _Atomic bool *cancel_flag, Iron_Node *const *around, const Iron_Node *start,
                              bool by_result, bool *handed, Iron_Node ***beside, const Iron_Symbol *const *locks,
                              Iron_LockRenewed **renewed, bool *again);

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
    const Iron_Node        *from;    /* the value a call reaches it from, or NULL */
    const Iron_Node        *lock;    /* the lock global that has it (`lock_name` of it), or NULL */
    const char             *lock_name;
    bool                    under;   /* `from` has it in a lock */
} Iron_SharedObject;

/* The objects a call may write through a `shared` handle that its receiver
 * or an argument holds beyond itself (stb_ds, added to `*objects`;
 * borrow_threads.c). */
void iron_borrow_call_shared_writes(Iron_Program *program, Iron_BorrowFunc *fn,
                                    const Iron_BorrowSummaries *summaries, Iron_Arena *arena,
                                    const Iron_Node *call, Iron_SharedObject **objects);
/* The same for whatever a value of type `t` holds. */
void iron_borrow_type_shared_objects(const struct Iron_Type *t, Iron_SharedObject **objects);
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
/* The same for every object of the declaration `object` (NULL: any) that the
 * local leads to, itself among them: all it was given is new, and no use of it
 * can have put one of them where a global leads to (#3872, #3873). With no
 * `sym`, of the value `value` of an expression that no name holds (#3897). */
bool iron_borrow_reach_stays(Iron_BorrowFunc *fn, Iron_Program *program,
                             const Iron_BorrowSummaries *summaries, Iron_Arena *arena, const Iron_Symbol *sym,
                             const Iron_Node *value, const void *object, const Iron_Node *spawn,
                             Iron_Node *const *beside);
/* Is the value of `n` a `shared` object made for it: `shared T(..)`, or a call
 * of a function that returns one? */
bool iron_borrow_makes_object(Iron_Program *program, const Iron_BorrowSummaries *summaries, const Iron_Node *n);

#endif
