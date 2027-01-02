/* borrow_tensors.h: tensors and modules that two threads use at once (#4184). */
#ifndef IRON_BORROW_TENSORS_H
#define IRON_BORROW_TENSORS_H

#include "analyzer/borrow_summary.h"

typedef struct Iron_Tensors Iron_Tensors;

/* One use of a tensor, a module or something made of them. */
typedef struct {
    const Iron_Node *at;
    const char      *name;    /* what is used, for the message; NULL: no name */
    bool             write;
    void            *from;    /* where its storage may have been made */
    bool             adds;    /* `backward`: reads it, and adds to its gradient under a lock of LibTorch */
    bool             runs;    /* the function values and the layers in it are run */
    const Iron_Node *given_to; /* the function value that is run with it, when that is not in view */
    void            *gave;      /* stb_ds: the parameters of the function that gave it when they were run */
    bool        sends;   /* it sends it, and does no more with it */
} Iron_TensorUse;

/* Does the program have tensors at all? */
bool iron_tensors_in(const Iron_Program *program);

/* Reads the function `decl`, for the questions below. */
Iron_Tensors *iron_tensors_read(const Iron_Node *decl, const Iron_Program *program,
                                const Iron_BorrowSummaries *table);
void iron_tensors_free(Iron_Tensors *t);

/* The uses the node makes itself, and those of everything in a body. */
void iron_tensors_uses(Iron_Tensors *t, const Iron_Node *n, Iron_TensorUse **uses);
void iron_tensors_uses_in(Iron_Tensors *t, Iron_Node *body, Iron_TensorUse **uses);
void iron_tensors_uses_free(Iron_TensorUse *uses);

/* The uses of a task that the call `n` leaves running, of what it is given:
 * `write` when its summary says the task writes a tensor. */
void iron_tensors_given(Iron_Tensors *t, const Iron_Node *n, bool write, Iron_TensorUse **uses);

/* The same of tasks that do more than read and write what the call is given:
 * they run what is in it, compute gradients, or use what globals hide. */
enum { IRON_TENSORS_RUN, IRON_TENSORS_GRADIENT, IRON_TENSORS_GLOBALS, IRON_TENSORS_LOCKED, IRON_TENSORS_UNLOCKED };
void iron_tensors_left(Iron_Tensors *t, const Iron_Node *n, int what, bool write, Iron_TensorUse **uses);

/* Does the task reach it behind a lock (`*locked`: only under it) or on a
 * channel that the function was given? */
bool iron_tensors_behind_param(Iron_Tensors *t, const Iron_TensorUse *u, bool *locked);

/* May the two be of one storage, one of them a write? `a`
 * and `b` are uses of two tasks that `start`, a node of a loop, started: what
 * the turn of that loop made is another in each. */
bool iron_tensors_clash(Iron_Tensors *t, const Iron_TensorUse *a, const Iron_TensorUse *b,
                        const Iron_Node *start);

/* The same of a task that `start` starts and code that runs beside it. */
bool iron_tensors_beside(Iron_Tensors *t, const Iron_TensorUse *task, const Iron_TensorUse *code,
                         const Iron_Node *start);

/* Is the task that `start` starts over when `code` runs: its handle, the list
 * of handles it is in or its group has ended by then, which waits for it, or a
 * loop has awaited them all? With NULL for `code`: is it when the node starts
 * the next one? */
bool iron_tensors_over(Iron_Tensors *t, const Iron_Node *start, const Iron_Node *code);
/* Does the task end in the function whatever way it is left? */
bool iron_tensors_ends_here(Iron_Tensors *t, const Iron_Node *start);

/* May the storage be one that the caller of the function holds? */
bool iron_tensors_from_outside(const Iron_TensorUse *u);
/* Is it what a global has, in a lock or in a channel too? */
bool iron_tensors_of_global(Iron_Tensors *t, const Iron_TensorUse *u);
/* Did the function make it, and hand it to its caller? */
bool iron_tensors_handed_out(Iron_Tensors *t, const Iron_TensorUse *u);
/* The use of what the call `n` gives back by a task it leaves. */
void iron_tensors_result(const Iron_Node *n, bool write, Iron_TensorUse **uses);

/* What a function does with tensors that its callers are told: with those
 * behind the lock or in the channel of a parameter or a global, and with
 * function values and layers it is given, gives back or runs
 * (Iron_BorrowParamSummary.behind and what follows it, `tensor_globals`,
 * `result_tensors`). iron_tensors_infer adds that to `own`, true when it
 * grew. The others say whether it is worth asking: `hidden` and
 * `runs_given` by the types of the function, `tells` by a node of its body
 * (`s`: the summary of what it calls). */
bool iron_tensors_hidden(const Iron_Node *decl, const Iron_BorrowSummary *own);
bool iron_tensors_runs_given(const Iron_Node *decl, const Iron_BorrowSummary *own);
bool iron_tensors_tells(const Iron_BorrowSummary *s, const Iron_Node *n);
bool iron_tensors_infer(Iron_Tensors *t, Iron_BorrowSummary *own, Iron_Arena *arena);

/* A function may start a task that is right for some arguments and a race for
 * others: it runs a function value beside code that uses another argument.
 * iron_tensors_assume puts that in its summary for the uses `a` of a task
 * and `b` of what runs beside it (`code`, NULL: another task of the start),
 * and the caller is asked with iron_tensors_demand. */
typedef enum { IRON_DEMAND_BESIDE, IRON_DEMAND_APART, IRON_DEMAND_READS_GIVEN, IRON_DEMAND_LOCKS_APART, IRON_DEMAND_PUT_APART } Iron_TensorDemandKind;
typedef struct {
    Iron_TensorDemandKind what;
    const Iron_Node      *at;       /* the argument */
    const Iron_Node      *callee;
    const char           *name;     /* of the tensor, NULL: not known */
} Iron_TensorDemand;
bool iron_tensors_assume(Iron_Tensors *t, const Iron_TensorUse *a, const Iron_TensorUse *b, const Iron_Node *start,
                         const Iron_Node *code, Iron_BorrowSummary *own, Iron_Arena *arena);
bool iron_tensors_demands(const Iron_BorrowSummary *s);
bool iron_tensors_demand(Iron_Tensors *t, const Iron_Node *n, Iron_TensorDemand *d);

#endif /* IRON_BORROW_TENSORS_H */
