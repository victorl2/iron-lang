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
/* Did the function make it, and hand it to its caller? */
bool iron_tensors_handed_out(Iron_Tensors *t, const Iron_TensorUse *u);
/* The use of what the call `n` gives back by a task it leaves. */
void iron_tensors_result(const Iron_Node *n, bool write, Iron_TensorUse **uses);

/* Has the function a parameter that keeps tensors behind a lock or in a
 * channel, and what does it do with those (Iron_BorrowParamSummary.behind)?
 * True when the summary grew. */
bool iron_tensors_hidden(const Iron_Node *decl, const Iron_BorrowSummary *own);
bool iron_tensors_behind(Iron_Tensors *t, Iron_BorrowSummary *own);

#endif /* IRON_BORROW_TENSORS_H */
