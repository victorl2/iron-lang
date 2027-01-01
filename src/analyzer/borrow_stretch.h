/* borrow_stretch.h: the stretches of a function in which a global handle
 * names one object (#1826). See borrow_stretch.c. */
#ifndef IRON_ANALYZER_BORROW_STRETCH_H
#define IRON_ANALYZER_BORROW_STRETCH_H

#include "analyzer/borrow_summary.h"

typedef struct Iron_Stretches Iron_Stretches;

/* What is not known to be in any stretch, and the one a function starts in. */
#define IRON_STRETCH_NONE  0
#define IRON_STRETCH_ENTRY 1

/* A lambda that is being read where it runs, and the call that runs it. */
typedef struct {
    const Iron_Node *lambda;
    const Iron_Node *call;
} Iron_StretchRun;

/* Numbers the nodes of `decl` for the global `global` (its declaration).
 * `but_params`: a call of a function that `decl` was given is taken not to
 * assign the global; whoever gives the function knows. */
Iron_Stretches *iron_borrow_stretches_make(const Iron_BorrowSummaries *table,
                                           const Iron_Node *decl, const Iron_Node *global,
                                           bool but_params);
void iron_borrow_stretches_free(Iron_Stretches *s);

/* The stretch `n` runs in. `runs`: the lambdas bound to a `val` that are
 * being read where they run, outermost first. */
int iron_borrow_stretch_at(const Iron_Stretches *s, const Iron_Node *n,
                           const Iron_StretchRun *runs, int run_count);

/* May the first turn of a loop around `n` whose body assigns the global leave
 * `n` out, or a run of a lambda on the way to it? */
bool iron_borrow_stretch_later(const Iron_Stretches *s, const Iron_Node *n,
                               const Iron_StretchRun *runs, int run_count);

/* The same place for what may not happen there the first time: under a
 * condition that the caller of this knows of. */
int iron_borrow_stretch_maybe(const Iron_Stretches *s, int at);

/* Does the value made at `n` end in the stretch of `n`? One that is bound to a
 * local ends with the block; any other is taken to end where it is made. */
bool iron_borrow_stretch_ends_here(const Iron_Stretches *s, const Iron_Node *n);

/* Does the global name one object at both, on a way through the function on
 * which every statement that is not under a condition runs? */
bool iron_borrow_stretch_same(const Iron_Stretches *s, int a, int b);

/* May `n` itself assign the global (for a call: its callee, or a function
 * given to it by name)? */
bool iron_borrow_stretch_assigns(const Iron_Stretches *s, const Iron_Node *n);

/* The same, or a lambda that the call `n` is given. */
bool iron_borrow_stretch_call_assigns(const Iron_Stretches *s, const Iron_Node *n);

#endif
