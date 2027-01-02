#ifndef IRON_CONCURRENCY_H
#define IRON_CONCURRENCY_H

#include "parser/ast.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

#include <stdatomic.h>
#include <stdbool.h>

/* Run concurrency checks on a type-checked program.
 * Validates parallel-for bodies do not mutate outer non-mutex variables.
 * Validates spawn block captures (future: more checks).
 *
 * HARD-05: cancel_flag (NULL = never cancel) polled at entry and walkers.
 */
void iron_concurrency_check(Iron_Program *program, Iron_Scope *global_scope,
                            Iron_Arena *arena, Iron_DiagList *diags,
                            const _Atomic bool *cancel_flag);

struct Iron_MethodIndex;

/* The turns of a parallel `for` run one at a time: the first statement of
 * the body takes a lock declared outside the loop (`val g = l.lock()`, or
 * `write()` of an `RWLock`), the guard is used by `get()` and `set()`
 * only, so it is held to the end of the turn, and the body starts no
 * task. What such a turn does to an object every turn reaches is ordered
 * by the lock, whatever the lock holds (#1830). A task that a function
 * it calls leaves behind is not: borrow_turn_run.c follows those (#4306). */
bool iron_parallel_for_one_turn_at_a_time(const Iron_Node *loop);

/* Does the pass above report E0208 in the parallel `for` `loop` (a write
 * of an outer binding by a statement of its body)? For the thread rule,
 * which runs first and adds nothing to a loop this one reports (#1830).
 * `*methods` is the program's method index, built here when it is NULL
 * and needed; the caller frees it. */
bool iron_parallel_for_writes_outer(Iron_Program *program, Iron_Node *loop,
                                    struct Iron_MethodIndex **methods, Iron_Arena *arena);

#endif /* IRON_CONCURRENCY_H */
