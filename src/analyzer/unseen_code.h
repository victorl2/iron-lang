/* unseen_code.h — the places where code runs that the code around them
 * cannot see into (#2080, #2219).
 *
 * A null check or a type test says what a place holds at the test. Two
 * rules of the checker keep that knowledge only while nothing can have
 * written the place: the narrowing of a field path that other code may
 * write (#2080) and the narrowing of a `var` parameter, which is the
 * caller's variable (#2219). Both end at a call that can run user code, and at every
 * place where a program runs code without a call being written: the
 * `copy`, `drop`, `equals`, `hash` and `to_string` blocks of a value that
 * is copied, replaced, destroyed, compared, used as a key or printed, and
 * the bodies that run at another time.
 *
 * This file is the one definition of those places. Every kind of node has
 * a class here (iron_unseen_code_of), and the types whose values run no
 * code of the program are listed here (iron_type_runs_no_user_code): any
 * other type is taken to run some. A kind of node added without a class
 * does not compile, and tests/unit/test_unseen_code.c pins the kinds that
 * run code; tests/integration/unseen_code_places.py requires a program
 * for every one of them. A new statement, expression or kind of block
 * that runs code is added here, and nowhere else.
 */
#ifndef IRON_UNSEEN_CODE_H
#define IRON_UNSEEN_CODE_H

#include <stdbool.h>
#include "parser/ast.h"
#include "analyzer/types.h"

typedef enum {
    /* Not a kind of node: treated as IRON_UNSEEN_ALWAYS. */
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
    /* A call, except for a standard library method on scalar values. */
    IRON_UNSEEN_METHOD,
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

/* One line for each kind of node; the line of a kind that runs code names
 * what runs. There is no `default`: a kind added to Iron_NodeKind without a
 * line here does not compile (-Werror=switch-enum). (In the header: the
 * checker asks for every expression it checks.) */
static inline Iron_UnseenCode iron_unseen_code_of(Iron_NodeKind kind) {
    switch (kind) {
        /* Declarations. */
        case IRON_NODE_PROGRAM:         return IRON_UNSEEN_NOT_CODE;
        case IRON_NODE_IMPORT_DECL:     return IRON_UNSEEN_NOT_CODE;
        case IRON_NODE_OBJECT_DECL:     return IRON_UNSEEN_NOT_CODE;
        case IRON_NODE_INTERFACE_DECL:  return IRON_UNSEEN_NOT_CODE;
        case IRON_NODE_ENUM_DECL:       return IRON_UNSEEN_NOT_CODE;
        case IRON_NODE_FUNC_DECL:       return IRON_UNSEEN_NOT_CODE;
        case IRON_NODE_METHOD_DECL:     return IRON_UNSEEN_NOT_CODE;
        case IRON_NODE_PARAM:           return IRON_UNSEEN_NOT_CODE;
        case IRON_NODE_FIELD:           return IRON_UNSEEN_NOT_CODE;
        case IRON_NODE_MATCH_CASE:      return IRON_UNSEEN_NOT_CODE;  /* see IRON_NODE_MATCH */
        case IRON_NODE_ENUM_VARIANT:    return IRON_UNSEEN_NOT_CODE;
        case IRON_NODE_TYPE_ANNOTATION: return IRON_UNSEEN_NOT_CODE;
        case IRON_NODE_PATTERN:         return IRON_UNSEEN_NOT_CODE;  /* see IRON_NODE_MATCH */

        /* Statements. */
        case IRON_NODE_VAL_DECL:        return IRON_UNSEEN_BY_VALUE;  /* the binding takes a copy: `copy` */
        case IRON_NODE_VAR_DECL:        return IRON_UNSEEN_BY_VALUE;  /* the same */
        case IRON_NODE_ASSIGN:          return IRON_UNSEEN_BY_VALUE;  /* `drop` of the value replaced, `copy` of the new one */
        case IRON_NODE_MATCH:           return IRON_UNSEEN_BY_VALUE;  /* an arm binds a copy of a payload and destroys it: `copy`, `drop` */
        case IRON_NODE_FREE:            return IRON_UNSEEN_ALWAYS;  /* `drop` of what is freed */
        case IRON_NODE_SPAWN:           return IRON_UNSEEN_LATER;  /* the body runs on another thread, from here on */
        case IRON_NODE_DEFER:           return IRON_UNSEEN_LATER;  /* the body runs when the block ends */
        case IRON_NODE_WHILE:           return IRON_UNSEEN_AGAIN;
        case IRON_NODE_FOR:             return IRON_UNSEEN_AGAIN;  /* and each round binds a copy of an element */
        case IRON_NODE_RETURN:          return IRON_UNSEEN_NOTHING;  /* nothing of the function runs after it */
        case IRON_NODE_IF:              return IRON_UNSEEN_NOTHING;
        case IRON_NODE_BLOCK:           return IRON_UNSEEN_NOTHING;  /* its `defer` bodies: see IRON_NODE_DEFER */
        case IRON_NODE_BREAK:           return IRON_UNSEEN_NOTHING;
        case IRON_NODE_CONTINUE:        return IRON_UNSEEN_NOTHING;
        case IRON_NODE_LEAK:            return IRON_UNSEEN_NOTHING;  /* marks a binding: nothing runs */
        case IRON_NODE_IN_ARENA:        return IRON_UNSEEN_NOTHING;  /* what the block builds is built by its statements */

        /* Expressions. */
        case IRON_NODE_INT_LIT:         return IRON_UNSEEN_NOTHING;
        case IRON_NODE_FLOAT_LIT:       return IRON_UNSEEN_NOTHING;
        case IRON_NODE_STRING_LIT:      return IRON_UNSEEN_NOTHING;
        case IRON_NODE_BOOL_LIT:        return IRON_UNSEEN_NOTHING;
        case IRON_NODE_NULL_LIT:        return IRON_UNSEEN_NOTHING;
        case IRON_NODE_IDENT:           return IRON_UNSEEN_NOTHING;
        case IRON_NODE_UNARY:           return IRON_UNSEEN_NOTHING;
        case IRON_NODE_FIELD_ACCESS:    return IRON_UNSEEN_NOTHING;
        case IRON_NODE_IS:              return IRON_UNSEEN_NOTHING;
        case IRON_NODE_ERROR:           return IRON_UNSEEN_NOTHING;  /* reported where it was made */
        case IRON_NODE_INTERP_STRING:   return IRON_UNSEEN_BY_VALUE;  /* the text of an object: `to_string` */
        case IRON_NODE_BINARY:          return IRON_UNSEEN_BY_VALUE;  /* `==` and `!=`: `equals` */
        case IRON_NODE_INDEX:           return IRON_UNSEEN_BY_VALUE;  /* a map subscript: `hash`, `equals` */
        case IRON_NODE_CALL:            return IRON_UNSEEN_METHOD;
        case IRON_NODE_METHOD_CALL:     return IRON_UNSEEN_METHOD;
        case IRON_NODE_AWAIT:           return IRON_UNSEEN_ALWAYS;  /* other tasks run while this one waits */
        case IRON_NODE_SLICE:           return IRON_UNSEEN_ALWAYS;  /* copies the elements */
        case IRON_NODE_HEAP:            return IRON_UNSEEN_ALWAYS;  /* builds a value */
        case IRON_NODE_RC:              return IRON_UNSEEN_ALWAYS;
        case IRON_NODE_WEAK_RC_NULL:    return IRON_UNSEEN_ALWAYS;
        case IRON_NODE_COMPTIME:        return IRON_UNSEEN_ALWAYS;  /* stands for the value it computed */
        case IRON_NODE_CONSTRUCT:       return IRON_UNSEEN_ALWAYS;  /* `init`, and copies of the arguments */
        case IRON_NODE_ENUM_CONSTRUCT:  return IRON_UNSEEN_ALWAYS;  /* copies of the payloads */
        case IRON_NODE_ARRAY_LIT:       return IRON_UNSEEN_ALWAYS;  /* copies of the elements */
        case IRON_NODE_MATCH_EXPR:      return IRON_UNSEEN_ALWAYS;  /* arms, and copies of what they bind and give */
        case IRON_NODE_LAMBDA:          return IRON_UNSEEN_LATER;  /* copies what it captures; the body runs when called */

        case IRON_NODE_COUNT:
            break;
    }
    return IRON_UNSEEN_UNCLASSIFIED;
}

/* How a diagnostic names a node of this kind as what ended a check ("this
 * call"); "this expression" or "this statement" when it has no name of its
 * own. */
const char *iron_unseen_code_name(Iron_NodeKind kind);

/* Exactly the primitive numbers, Bool and String. */
static inline bool iron_unseen_scalar(const Iron_Type *t) {
    return t && (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL || t->kind == IRON_TYPE_STRING);
}

/* Copying, replacing, destroying, comparing, hashing and printing a value
 * of this type runs no code a program wrote. */
bool iron_type_runs_no_user_code(const Iron_Type *t);

#endif /* IRON_UNSEEN_CODE_H */
