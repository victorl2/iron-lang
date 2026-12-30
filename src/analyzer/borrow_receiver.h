/* borrow_receiver.h: does this call change the value it is called on (#2453)?
 *
 * An assignment shows what it writes. A method call does not: a list, a
 * map, a set and a StringBuilder change by operations that have no body, a
 * method called through an interface has as many bodies as the interface
 * has implementations, and a native method changes what only C sees. The
 * question is asked here for all of them, by the summary of a function
 * (borrow_loans.c, borrow_handles.c), the thread rule (borrow_threads.c,
 * borrow_lent.c), E0208 (concurrency.c) and the purity tiers (effects.c). */
#ifndef IRON_BORROW_RECEIVER_H
#define IRON_BORROW_RECEIVER_H

#include "analyzer/borrow_builtins.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/method_index.h"
#include "parser/ast.h"

#include <stdbool.h>

/* The value a method call runs its method on: the object of `x.m(a)`, and
 * the first argument of `T.m(x, a)`, which names an instance method of
 * `target`'s through its type. NULL when the call has no such value (a
 * static method, a missing argument, no method call). */
const Iron_Node *iron_call_receiver(const Iron_Node *call, const Iron_Node *target);

/* The value behind the optionals, handles and pointers of a type. */
const struct Iron_Type *iron_receiver_type(const struct Iron_Type *t);

/* What a method with no declaration of its own does to a receiver of the
 * type `recv`, which is looked at through optionals, handles and pointers:
 * calling it on a handle changes what the handle shares. UNKNOWN for a
 * type with no such methods and for a method that is declared. */
Iron_ReceiverUse iron_builtin_receiver_use(const struct Iron_Type *recv, const char *method);

/* What a call of the interface method `name` may do, by the tiers: that of
 * the signature decides, and for a signature with none, whether some
 * implementation in the program is neither `readonly` nor `pure`, as E0235
 * has it. UNKNOWN when the interface declares no such method. `methods` is
 * NULL where there is no program to ask: the method then may change it. */
Iron_ReceiverUse iron_iface_receiver_use(const Iron_MethodIndex *methods,
                                         const Iron_InterfaceDecl *iface, const char *name);

/* DOES the call change its receiver? What the methods that may run do is
 * read from their summaries, for an interface the join over its
 * implementations. This is what a function is said to write, and what a
 * write of a global is. */
bool iron_call_changes_receiver(const Iron_BorrowSummaries *table, const Iron_Node *call,
                                const Iron_Node *target);

/* MAY the call change its receiver? A declared method answers by its tier,
 * a promise that E0238 and E0239 keep, so nothing of its body is read.
 * This is what a write of a captured local is (#1829). */
bool iron_call_may_change_receiver(const Iron_MethodIndex *methods, const Iron_Node *call,
                                   const Iron_Node *target);

/* A method of the standard library that its author did not call `readonly`
 * and whose own state is native: what it hands of `self` to C, C may
 * change (#2446). `method` is the method the call is written in. A native
 * function that changes nothing the caller can race on, or that has a lock
 * of its own, says so with a `//iron:summary`. */
bool iron_native_call_changes_self(const Iron_BorrowSummaries *table, const Iron_Node *method,
                                   const Iron_Node *callee);

/* The same for a native method that is called on the value: no body shows
 * the change, so its summary states it from the start. */
bool iron_native_method_changes_self(const Iron_Node *method);

#endif /* IRON_BORROW_RECEIVER_H */
