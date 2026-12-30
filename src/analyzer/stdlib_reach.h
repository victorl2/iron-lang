#ifndef IRON_STDLIB_REACH_H
#define IRON_STDLIB_REACH_H

/* stdlib_reach.h -- analyze only the standard library a program can reach
 * (#1288).
 *
 * Every module a program imports is prepended to it and analyzed whole:
 * about 100k instructions per stdlib line, nearly all of it in the bodies
 * of functions the program never calls. Before name resolution, the bodies
 * of the standard library functions and methods the program cannot reach
 * are set aside: `body` becomes an empty block, as a function the runtime
 * implements has, and body_elided marks it. Declarations stay, so names,
 * signatures, "did you mean" help and completion are as before.
 *
 * Reach is a closure over names, from every declaration that is not a
 * standard library function (the user's code, globals, interfaces, patch
 * blocks) through the bodies it keeps:
 *   - an identifier reaches the free functions and the types of its name;
 *   - a method call or a field reaches the methods of its name of every
 *     type reached, and of the builtin types (String, List, Int...);
 *   - a reached type keeps its init, drop and copy blocks, its clone, hash,
 *     equals and to_string, and every method of the name of an interface
 *     method (interface dispatch, generic constraints);
 *   - a body that writes a lambda or takes a function's value is always
 *     kept: the borrow checker's thread rule and calls through a function
 *     value read every lambda and function value of the program;
 *   - so is a body that sends on a channel, which decides for the whole
 *     program whether the facts about handles are inferred (#3962).
 *
 * The closure is a guess on names; the borrow pass checks it on resolved
 * calls. Its reach (borrow_reach.c) follows every call of every kept
 * function, those through an interface or a function value and the blocks
 * the compiler inserts included. If one lands on an elided function, the
 * analysis is not used: iron_analyze_buffer_for_target analyzes the buffer
 * again, whole (a fall-back). So no fact of an elided body is ever used.
 *
 * Only `ironc check` and the language server elide, and not when a mode
 * reports on the standard library itself (--report-borrow, --why, the
 * borrow fixer). IRON_STDLIB_WHOLE=1 turns it off (the stdlib gate tests
 * and the equivalence test use it); IRON_STDLIB_ELIDE_ALL=1 sets aside
 * every standard library body, so that every program that reaches one
 * falls back (the test of the fall-back). IRON_STDLIB_TRACE=1 prints what
 * each analysis elided and the fall-backs so far. */

#include "parser/ast.h"
#include "util/arena.h"

#include <stdbool.h>

/* Whether the analyses of a buffer on this thread may elide (default
 * false; check.c and the language server turn it on). */
void iron_stdlib_elide_request(bool on);
bool iron_stdlib_elide_requested(void);

/* Start of an analysis: forget the previous one's elisions. */
void iron_stdlib_elide_begin(void);

/* Elide the unreached bodies of `program` when requested and not turned
 * off. Returns how many. */
int iron_stdlib_elide_unreached(Iron_Program *program, Iron_Arena *arena);

/* Did this analysis elide anything? How many bodies? */
bool iron_stdlib_elided_any(void);
int iron_stdlib_elided_count(void);

/* Was the body of `decl` (a function or method) set aside? */
bool iron_decl_body_elided(const Iron_Node *decl);
void iron_decl_set_body_elided(Iron_Node *decl);

/* A kept function reaches an elided one: this analysis is void. */
void iron_stdlib_elide_reached(const Iron_Node *from, const Iron_Node *to);
bool iron_stdlib_elide_void(void);

/* Analyses on this thread redone whole after an elided function was
 * reached (the caller counts them with iron_stdlib_elide_fell_back). */
void iron_stdlib_elide_fell_back(void);
int iron_stdlib_elide_fallbacks(void);

#endif /* IRON_STDLIB_REACH_H */
