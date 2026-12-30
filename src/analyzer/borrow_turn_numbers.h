/* borrow_turn_numbers.h: loops that only calculate with numbers, run at once
 * (#3901). borrow_turn_run.c follows a program node by node with all that it
 * may hold, which is too slow for a loop of thirty thousand rounds. */
#ifndef IRON_BORROW_TURN_NUMBERS_H
#define IRON_BORROW_TURN_NUMBERS_H

#include "analyzer/borrow_summary.h"

struct Iron_Type;

/* Is `n` a number of the type? One that is not is left unknown. */
bool iron_turn_fits(const struct Iron_Type *t, long long n);
/* A number as it is written, in the base ten. */
bool iron_turn_literal(const char *s, long long *n);
/* `x op y` in the type; false for what is not calculated here. */
bool iron_turn_calculated(int op, long long x, long long y, const struct Iron_Type *type, long long *n);
/* `+` for `+=`, and so on; IRON_TOK_EOF for one that is not calculated. */
int iron_turn_plain_operator(int op);

/* A name from outside the loop. The caller says what it holds (`known`, `n`;
 * a `Bool` is 0 or 1), and reads there what the loop left in one it writes. */
typedef struct {
    const struct Iron_Symbol *sym;
    bool               truth;     /* a `Bool` */
    bool               written;
    bool               known;
    long long          n;
} Iron_TurnNumber;

typedef struct Iron_TurnNumbers Iron_TurnNumbers;

typedef enum {
    IRON_NUMBERS_NO,      /* it was not run: it may stop the program, or never end */
    IRON_NUMBERS_DONE,
    IRON_NUMBERS_LOST     /* it ends, and what it leaves is not known */
} Iron_NumbersEnd;

/* Reads a `for` over a range or a `while`; NULL when it does anything else
 * than to calculate with numbers that lie in variables. */
Iron_TurnNumbers *iron_turn_numbers(const Iron_BorrowSummaries *table, const Iron_Node *loop);
void iron_turn_numbers_free(Iron_TurnNumbers *t);
Iron_TurnNumber *iron_turn_numbers_names(Iron_TurnNumbers *t, int *count);

/* Runs it: a `for` from the round `from` on. `left`: how many nodes may still
 * be looked at. */
Iron_NumbersEnd iron_turn_numbers_run(Iron_TurnNumbers *t, long long from, long long to, long long *left);

#endif /* IRON_BORROW_TURN_NUMBERS_H */
