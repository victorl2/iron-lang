#ifndef IRON_NO_EFFECT_H
#define IRON_NO_EFFECT_H

#include "parser/ast.h"
#include "util/arena.h"

/* W0621 (#1858): what to say of an expression that stands as a statement
 * and does nothing, and the help in `*help`; NULL when it does something.
 * The expression has been type-checked. See no_effect.c. */
const char *iron_no_effect_message(const Iron_Node *expr, Iron_Arena *arena, const char **help);

#endif
