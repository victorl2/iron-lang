#ifndef IRON_UNUSED_VAR_H
#define IRON_UNUSED_VAR_H

/* Mutating a binding or passing it to a var parameter requires mutable storage. */

#include "parser/ast.h"
#include "analyzer/scope.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

#include <stdatomic.h>
#include <stdbool.h>

void iron_unused_var_check(Iron_Program *program,
                            Iron_Scope *global_scope,
                            Iron_Arena *arena,
                            Iron_DiagList *diags,
                            const _Atomic bool *cancel_flag);

#endif /* IRON_UNUSED_VAR_H */
