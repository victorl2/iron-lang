/* borrow_loans.h — the loan model shared by the rules that follow borrows
 * (docs/plans/2026-12-05-borrow-checker-design.md, "Model").
 *
 * Internal to the borrow checker: borrow_loans.c implements the model and
 * B1 on it; B3 and B4 are further checks on the same state.
 *
 * The model, per function:
 *
 *   origin   a binding whose storage something may borrow: a local that has
 *            its address taken or a view made of it, a `heap` binding, an
 *            arena, an arena save point. Each origin has a column.
 *   carrier  a binding whose value may hold a borrow. Every binding has a
 *            row; one more row stands for the value being returned.
 *   state    at each point: for each row, the set of origins it may borrow
 *            from, and whether a borrow it held has ended (on some path, on
 *            every path). An aggregate is one carrier.
 *
 * When an origin ends (its block ends, it is freed, its arena is reset),
 * every row that borrows from it stops doing so and becomes dangling. B1
 * reports the next use of a dangling row.
 *
 * B3 adds one origin, the payload of a nullable `var` (`&opt.field`), which
 * ends when the binding is assigned a value that may be null. The borrows
 * of list elements last for one loop or one call and are checked on the
 * tree (borrow_structural.c). */
#ifndef IRON_BORROW_LOANS_H
#define IRON_BORROW_LOANS_H

#include <stdbool.h>

/* What a call does with one of its arguments. The answer comes from one
 * place, call_effect() in borrow_loans.c, which is where function
 * summaries (#964) are to be connected. */
typedef struct Iron_LoanCallEffect {
    bool to_result;     /* the result may carry what the argument borrows */
    bool to_receiver;   /* it may be stored in the receiver */
    bool escapes;       /* it may be stored in a long-lived place (B4) */
    bool restructures;  /* a list reached from it may be restructured (B3) */
    bool resets;        /* an arena reached from it may be reset or restored */
} Iron_LoanCallEffect;

/* The argument index that stands for the receiver of a method call. */
#define IRON_LOAN_RECEIVER (-1)

/* Why a borrow ended. */
typedef enum {
    IRON_LOAN_END_SCOPE,    /* the origin's block ended */
    IRON_LOAN_END_FREE,     /* `free` */
    IRON_LOAN_END_RESET,    /* `arena.reset()` */
    IRON_LOAN_END_RESTORE,  /* `arena.restore(point)` */
    IRON_LOAN_END_REPLACED  /* B3: the nullable it points into was set to a value that may be null */
} Iron_LoanEnd;

#endif /* IRON_BORROW_LOANS_H */
