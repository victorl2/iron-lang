#ifndef IRON_UNREAD_RESULT_H
#define IRON_UNREAD_RESULT_H

/* W0620 for a name (#3274): a local `val` or `var` that holds a Result, or
 * the handle of a task that returns one, and is never read. The statement
 * forms of the same warning are in the type checker (check_stmt). */

#include "parser/ast.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

#include <stdatomic.h>

/* Runs on the type-checked instances. Reads the AST and changes nothing. */
void iron_unread_result_check(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags,
                              const _Atomic bool *cancel_flag);

#endif /* IRON_UNREAD_RESULT_H */
