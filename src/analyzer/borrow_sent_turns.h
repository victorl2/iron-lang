#ifndef IRON_BORROW_SENT_TURNS_H
#define IRON_BORROW_SENT_TURNS_H
/* What the turns of the loops around a send give it: one object twice, one
 * place twice, or another object each time (#4026). See borrow_sent_turns.c. */

#include <stdbool.h>

#include "parser/ast.h"

/* Is what the expression makes a new object, that nothing else names? */
typedef enum {
    IRON_SENT_NOT_NEW,
    IRON_SENT_NEW,
    IRON_SENT_NEW_ALONE   /* ... and that leads to no other object, now or later */
} Iron_SentNew;
typedef Iron_SentNew (*Iron_SentNewFn)(void *ctx, const Iron_Node *e);

/* What a call gives a parameter: a number, or a list by a number for each
 * object, -1 for one that is not known. */
typedef struct {
    const Iron_Node *param;
    enum { IRON_SENT_UNKNOWN, IRON_SENT_NUMBER, IRON_SENT_LIST } kind;
    long long number;
    int      *objects;   /* stb_ds */
} Iron_SentGiven;

typedef struct {
    bool same_object;   /* two turns certainly send one object, whatever names it */
    bool surely;        /* ... and nothing that is not known came between */
    bool same_place;    /* two turns read it at one place, with the same numbers */
    bool apart;         /* no two turns send one object: one turn alone sends, or
                         * each a new object */
    bool once;          /* one turn alone sends */
} Iron_SentTurns;

/* What `arg` is each time that `at`, a call in the body of `decl`, is reached.
 * `given` (stb_ds, or NULL) is what parameters of `decl` are given. `steps` is what the questions of one function may cost, and
 * gets what is left of it. `value` (or NULL) gets what
 * `arg` is, where that is a number or a list. */
Iron_SentTurns iron_borrow_sent_turns(const Iron_Node *decl, const Iron_Node *at, const Iron_Node *arg,
                                      const Iron_SentGiven *given,
                                      Iron_SentNewFn is_new, void *ctx, int *steps, Iron_SentGiven *value);

/* Does the function give the local (a `val`, or a `var` that is assigned
 * nowhere and given to no `var` parameter) one value for its whole life? */
bool iron_borrow_sent_fixed(const Iron_Node *decl, const Iron_Node *local);

#endif /* IRON_BORROW_SENT_TURNS_H */
