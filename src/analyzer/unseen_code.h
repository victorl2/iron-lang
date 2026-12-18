/* unseen_code.h — the places where code runs that the code around them
 * cannot see into (#2080, #2219).
 *
 * A null check or a type test says what a place holds at the test. Two
 * rules of the checker keep that knowledge only while nothing can have
 * written the place: the narrowing of a field path that other code may
 * write (#2080) and the narrowing of a `var` parameter, which is the
 * caller's variable (#2219). Both end at a written call, and at every
 * place where a program runs code without a call being written: the
 * `copy`, `drop`, `equals`, `hash` and `to_string` blocks of a value that
 * is copied, replaced, destroyed, compared, used as a key or printed, and
 * the bodies that run at another time.
 *
 * This file is the one definition of those places. Every kind of node has
 * a class here (iron_unseen_code_of), and the types whose values run no
 * code of the program are listed here (iron_type_runs_no_user_code). A
 * kind without a class is treated as running code, and
 * tests/unit/test_unseen_code.c fails for it; tests/integration/
 * unseen_code_places.py requires a program for every kind that has one of
 * the classes that run code. A new statement, expression or kind of block
 * that runs code is added here, and nowhere else.
 */
#ifndef IRON_UNSEEN_CODE_H
#define IRON_UNSEEN_CODE_H

#include <stdbool.h>
#include "parser/ast.h"
#include "analyzer/types.h"

typedef enum {
    /* Not classified: treated as IRON_UNSEEN_ALWAYS. No kind may stay here. */
    IRON_UNSEEN_UNCLASSIFIED = 0,
    /* Not executed where it stands: a declaration, an annotation, a pattern. */
    IRON_UNSEEN_NOT_CODE,
    /* Runs nothing of its own: a literal, a name, a field read, a test, and
     * the statements that only order their parts (what the parts run is
     * found at the parts). */
    IRON_UNSEEN_NOTHING,
    /* Always runs code written elsewhere, or builds and copies values: a
     * call, a construction, a list literal, a closure value. */
    IRON_UNSEEN_ALWAYS,
    /* Runs the blocks of the values it copies, replaces, destroys, compares,
     * hashes or prints: only for a type that may have such a block. */
    IRON_UNSEEN_BY_VALUE,
    /* Its body runs at another time, after or between code that is not
     * written before it: a closure, a `defer`, a `spawn`. Inside the body
     * nothing is known; a `defer` body runs when its block ends. */
    IRON_UNSEEN_LATER,
    /* Its body may run again, after the code written below in it: a loop. */
    IRON_UNSEEN_AGAIN
} Iron_UnseenCode;

/* The class of a kind of node. */
Iron_UnseenCode iron_unseen_code_of(Iron_NodeKind kind);

/* How a diagnostic names a node of this kind as what ended a check ("this
 * call"); "this expression" or "this statement" when it has no name of its
 * own. */
const char *iron_unseen_code_name(Iron_NodeKind kind);

/* Copying, replacing, destroying, comparing, hashing and printing a value
 * of this type runs no code a program wrote. */
bool iron_type_runs_no_user_code(const Iron_Type *t);

#endif /* IRON_UNSEEN_CODE_H */
