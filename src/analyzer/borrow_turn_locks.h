/* borrow_turn_locks.h: where in a body a lock may order two threads that
 * both run it (#3811). Read for the turns of a parallel `for`: the thread
 * rule asks it of the body of the loop, and the summaries carry the answer
 * for the functions the turns call. */
#ifndef IRON_BORROW_TURN_LOCKS_H
#define IRON_BORROW_TURN_LOCKS_H

#include "analyzer/borrow_operands.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/method_index.h"

/* What a value of a type may be, hold or share. */
#define IRON_LOCK_SCOPED   1u   /* a `Mutex` or an `RWLock`: held by a guard, for a block */
#define IRON_LOCK_BY_HAND  2u   /* a channel, an atomic, a task, a value the type does not show */
#define IRON_LOCK_FUNCTION 4u   /* a function value */

/* `methods`: an index of the whole program, or NULL when more than the
 * program may implement its interfaces. */
unsigned iron_lock_kinds(Iron_MethodIndex *methods, const struct Iron_Type *t);

/* The same for the values of an interface. */
unsigned iron_lock_interface_kinds(Iron_MethodIndex *methods, const Iron_InterfaceDecl *d);

/* The index iron_lock_kinds() wants for `program`, NULL for a library. */
Iron_MethodIndex *iron_lock_method_index(Iron_Program *program);

/* A place a global is touched at (Iron_BorrowGlobal.open): no lock can
 * order two threads there. IRON_OPEN_ALWAYS: and every run of the body
 * comes to the place. The bits of IRON_OPEN_OWN say the same of a call
 * whose arguments lead to no lock that another thread can reach. */
#define IRON_OPEN         1u
#define IRON_OPEN_ALWAYS  2u
#define IRON_OPEN_OWN(b)  ((unsigned)(b) << 2)
#define IRON_OPEN_ALL     15u

typedef struct Iron_LockPlaces Iron_LockPlaces;

/* Reads `body`: that of the function `decl`, or that of a loop in it when
 * `loop`. What the body declares is the thread's own; a parameter of the
 * function is the caller's to judge. */
Iron_LockPlaces *iron_lock_places(const Iron_BorrowSummaries *table, Iron_MethodIndex *methods,
                                  const Iron_Node *decl, Iron_Node *body, bool loop);
void iron_lock_places_free(Iron_LockPlaces *p);

/* What is left of `bits` for a touch made at the node `at`. */
unsigned iron_lock_places_open(const Iron_LockPlaces *p, const Iron_Node *at, unsigned bits);
/* The same for a touch by code that runs at a time the body does not
 * show: a function named as a value, a `drop` block. */
unsigned iron_lock_places_open_later(const Iron_LockPlaces *p, unsigned bits);
/* The same for the `drop` or `copy` block `block` of a value at the node
 * `at`: a copy is made there, and a value ends later. */
unsigned iron_lock_places_open_block(const Iron_LockPlaces *p, const Iron_Node *at,
                                     const Iron_BlockReads *reads, const Iron_Node *block,
                                     unsigned bits);
/* May the body use a lock that another thread can reach, at all? One made
 * by hand? */
bool iron_lock_places_any(const Iron_LockPlaces *p);
bool iron_lock_places_by_hand(const Iron_LockPlaces *p);

/* The facts `locks`, `by_hand` and `open` of the function `decl`, from its
 * body and the summaries of its callees. The first two are settled for the
 * whole program before the third is asked for. True when one was added. */
bool iron_lock_uses_infer(const Iron_Node *decl, Iron_Node *body, const Iron_BorrowSummaries *table,
                          Iron_MethodIndex *methods, Iron_BorrowSummary *own);
bool iron_lock_open_infer(const Iron_Node *decl, Iron_Node *body, const Iron_BorrowSummaries *table,
                          Iron_MethodIndex *methods, Iron_BorrowSummary *own);
/* The same facts of `src`, joined into `dst`. */
bool iron_lock_facts_join(Iron_BorrowSummary *dst, const Iron_BorrowSummary *src);

/* Every global written at the node `n` alone, by its name in the program
 * (borrow_threads.c, the thread rule's own list of writes). */
typedef void (*Iron_LockWrite)(void *ctx, const Iron_Node *global, const char *name);
void iron_borrow_global_writes_at(const Iron_BorrowSummaries *table, const Iron_Node *n,
                                  Iron_LockWrite write, void *ctx);

#endif /* IRON_BORROW_TURN_LOCKS_H */
