#ifndef IRON_TYPECHECK_H
#define IRON_TYPECHECK_H

#include "parser/ast.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

#include <stdatomic.h>
#include <stdbool.h>

/* Source names, before copying interface defaults and making instances. */
void iron_check_private_type_names(Iron_Program *program, Iron_Arena *arena,
                                   Iron_DiagList *diags);

/* Run type checking on a name-resolved program.
 * Annotates resolved_type on all expression nodes and declared_type on val/var decls.
 * Validates: type assignments, return types, val immutability, nullable access,
 * interface completeness, ConstructExpr/CallExpr disambiguation.
 * Errors accumulated in diags.
 *
 * HARD-05: cancel_flag (NULL = never cancel) is polled at entry and inside
 * recursive walkers. */
void iron_typecheck(Iron_Program *program, Iron_Scope *global_scope,
                    Iron_Arena *arena, Iron_DiagList *diags,
                    const _Atomic bool *cancel_flag);

/* A static function or a native namespace call such as Math.sqrt.
 * T.m(x, ...) with x as the receiver is still an instance call. */
bool iron_call_without_receiver(const Iron_MethodCallExpr *call, const Iron_MethodDecl *method);

/* Phase 20 PTR-10 (Plan 20-02a): walk a chain of FIELD_ACCESS / INDEX
 * back to the rooted IRON_NODE_IDENT and return its resolved Iron_Symbol.
 * Returns NULL when the chain doesn't terminate at an Iron_Ident or the
 * ident has no resolved_sym. Exposed publicly so the analyzer.c
 * mark_takes_local_addr_pass walker (Plan 20-02a Task 3) can reuse it
 * without pulling typecheck.c internals through a private header. */
Iron_Symbol *iron_walk_to_root_binding(Iron_Node *expr);

/* The value of an integer constant expression (a literal, or literals
 * combined by operators), as the size of a fixed array reads it. */
bool iron_constant_int_value(Iron_Node *node, long long *out);

/* The unary minus and literal that together spell INT64_MIN. The
 * magnitude on its own is outside the range of Int. */
bool iron_is_int_min_literal(const Iron_Node *node);

/* A Result of the prelude, or the handle of a task whose result is one: a
 * value that may carry a failure (W0620). Not one inside an optional, a
 * tuple or a list. */
bool iron_type_carries_result(const Iron_Type *t);

/* Is `n` a call of the method `method` of a TaskGroup (#3348)? */
bool iron_is_task_group_call(const Iron_Node *n, const char *method);

/* The Result[T, E] each answer of `g.all(tasks)` and `g.race(tasks)` is;
 * NULL for any other expression, and when the tasks return something else. */
const Iron_Type *iron_task_group_answer(const Iron_Node *n);

/* The help of W0620, for a Result and for a task that returns one. */
#define IRON_HELP_RESULT_LOST \
    "an Err is dropped here without a trace: handle it with `match`, " \
    "`try` or `.expect(message)`, or write `val _ = ...` to discard " \
    "it on purpose"
#define IRON_HELP_TASK_RESULT_LOST \
    "an Err the task returns is lost without a trace: handle it inside the task, " \
    "or bind the handle and `await` it; write `val _ = ...` to discard it on purpose"

#endif /* IRON_TYPECHECK_H */
