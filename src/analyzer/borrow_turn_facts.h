/* borrow_turn_facts.h: which data of the program changes, and whether the
 * turns of a parallel `for` change it or the code around them (#3835). */
#ifndef IRON_BORROW_TURN_FACTS_H
#define IRON_BORROW_TURN_FACTS_H

#include "analyzer/borrow_summary.h"

typedef struct Iron_TurnFacts Iron_TurnFacts;

/* Reads the program, which must be all in view (NULL when it is not). */
Iron_TurnFacts *iron_turn_facts(const Iron_BorrowSummaries *table, const Iron_Program *program,
                                const Iron_ForStmt *loop);
void iron_turn_facts_free(Iron_TurnFacts *f);

/* What is asked of. By kind of place and not by object, so a second name of
 * one changes nothing. */
typedef enum {
    IRON_PLACE_BINDING,    /* `decl` and `name`: a variable is given another value */
    IRON_PLACE_FIELD,      /* `name`: a field of that name, of any object */
    IRON_PLACE_ELEMENT,    /* `type`: an element of a list or a map of these */
    IRON_PLACE_LENGTH,     /* `type`: how many there are of them */
    IRON_PLACE_SYNC        /* what a lock, an atomic or a channel holds: the one that the declaration `decl` made, or any (NULL) */
} Iron_PlaceKind;

/* May the turns change such a place (`turns`), or any other code: what runs
 * before the loop, or beside it? */
bool iron_turn_facts_changes(const Iron_TurnFacts *f, bool turns, Iron_PlaceKind kind,
                             const Iron_Node *decl, const char *name, const struct Iron_Type *type);

#endif /* IRON_BORROW_TURN_FACTS_H */
