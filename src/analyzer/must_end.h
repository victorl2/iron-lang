#ifndef IRON_MUST_END_H
#define IRON_MUST_END_H

/* A value that has to be ended by a call (#3332): E0315, E0316, E0317.
 *
 * The standard library marks a method of a `nocopy` object with
 * `//iron:must_end`. Every value of that type is then ended by the method,
 * and what the method returns is looked at. Runs in every build, whatever
 * --borrow-check says: nothing it relies on comes from the borrow checker.
 *
 * What is not followed (a value in a field, an optional, a tuple, a
 * container, a global) is left to the `drop` block of the type, which stops
 * the program when the method was not called. */

#include "parser/ast.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

#include <stdatomic.h>

/* Runs on the type-checked instances. Reads the AST and changes nothing. */
void iron_must_end_check(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags,
                         const _Atomic bool *cancel_flag);

#endif /* IRON_MUST_END_H */
