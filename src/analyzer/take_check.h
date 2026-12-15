#ifndef IRON_TAKE_CHECK_H
#define IRON_TAKE_CHECK_H

#include "parser/ast.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"
#include <stdatomic.h>

/* A local binding moved by `x.take()` is not used again until it is
 * assigned (E0337), and take() is written only where the frame is the one
 * way to the value (E0338). Runs in every build (#1473); see take_check.c. */
void iron_take_check(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags,
                     const _Atomic bool *cancel_flag);

#endif
