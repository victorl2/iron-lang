/* borrow_turn_run.h: what the first turns of a parallel `for` surely do to
 * the objects of globals (#3818). */
#ifndef IRON_BORROW_TURN_RUN_H
#define IRON_BORROW_TURN_RUN_H

#include "analyzer/borrow_summary.h"
#include "util/arena.h"

/* Two turns at one place of a global, or of what the function has, that they
 * both write, or that one writes and the other one reads. */
typedef struct {
    const Iron_Node *global;    /* its declaration, and which of its names; of a name from outside the
                                 * loop that is no global, when the place lies behind a handle in it */
    const char      *name;
    const Iron_Node *call;      /* the call in the body of the loop that does it, in the later turn */
    const Iron_Node *callee;    /* the function, or the lambda, that call runs; NULL: `call` is a statement of the body */
    const char      *place;     /* `pages[0].n` */
    long long        first, second;   /* the turns: their numbers, or the values of the variable of the loop */
    bool             first_reads, second_reads;   /* that turn reads it */
    bool             counted;   /* the loop surely has both */
    /* A lock that each of them holds there, not the same one; NULL: none
     * that another turn can take (#3829). */
    const char      *first_lock, *second_lock;
} Iron_TurnClash;

/* Follows the first turns of `loop`, one after the other and each on its
 * own, for as long as it is known what they do. Appends the writes that two
 * of them make of one place to `out` (stb_ds), one for each global. False: that
 * nothing was found says little, since no turn was followed to its end whatever
 * it asked, or one asked more than whether a value holds anything. `quiet` (stb_ds, or NULL): the copies in
 * the loop of a value whose blocks are known to do nothing there. `all` (or NULL, which costs
 * less): what each turn writes and reads is told, so that no two of them race when nothing was found. */
bool iron_borrow_turn_run(const Iron_BorrowSummaries *table, const Iron_Program *program, const Iron_ForStmt *loop,
                          Iron_Arena *arena, Iron_TurnClash **out, const Iron_Node ***quiet, bool *all);

/* Does the `copy` or `drop` block the same whenever it is given the same, but
 * for what a clock, a random number or the log gives (Iron_BorrowSummary.passes)? */
bool iron_borrow_only_passes(const Iron_BorrowSummaries *table, const Iron_Node *block);

/* The same as a number, for the key of the function that has the loops. */
uint64_t iron_borrow_turn_run_hash(const Iron_BorrowSummaries *table, const Iron_Program *program, const Iron_Node *decl);

#endif /* IRON_BORROW_TURN_RUN_H */
