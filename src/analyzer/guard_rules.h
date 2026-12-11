#ifndef IRON_GUARD_RULES_H
#define IRON_GUARD_RULES_H

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "util/arena.h"

/* The two rules every program keeps about lock guards (manual 7.3), on a
 * type-checked program: a guard is held only by a local, a parameter or a
 * temporary (E0386), and a lock is not taken while the same code holds a
 * guard of it (E0387). */
void iron_guard_rules_check(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags);

#endif /* IRON_GUARD_RULES_H */
