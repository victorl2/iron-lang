/* borrow_loans.h — the loan model shared by the rules that follow borrows
 * (docs/plans/2026-12-05-borrow-checker-design.md, "Model").
 *
 * Internal to the borrow checker: borrow_loans.c implements the model and
 * B1, B4 and the nullable part of B3 on it.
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
 * B3 adds one origin, the payload of a nullable `var` (`&opt.field`, or the
 * `var` passed by reference where it is known not to be null), which ends
 * when the binding is assigned a value that may be null; and the value an
 * interface `var` holds, which ends at any assignment. The borrows
 * of list elements last for one loop or one call: that the list is not
 * changed meanwhile is checked on the tree (borrow_structural.c), and that
 * the pointer is not kept past the call is B1's, with one origin for every
 * element lent. An `rc` object whose handles are confined to locals has its own
 * origin. */
#ifndef IRON_BORROW_LOANS_H
#define IRON_BORROW_LOANS_H

#include "analyzer/borrow_summary.h"

#include <stdatomic.h>
#include <stdbool.h>

/* What a call does with one of its arguments. The answer comes from one
 * place, call_effect() in borrow_loans.c: the callee's summary
 * (borrow_summary.h), or what is known of an operation of the language
 * itself. */
typedef struct Iron_LoanCallEffect {
    bool to_result;     /* the result may carry what the argument borrows */
    bool to_receiver;   /* it may be stored in the receiver */
    bool escapes;       /* it may be stored in a long-lived place (B4) */
    bool restructures;  /* a list reached from it may be restructured (B3) */
    bool resets;        /* an arena reached from it may be reset or restored */
    /* to_result also holds for the argument's own storage (the place a
     * pointer argument points to, the receiver itself), not only for what
     * its value carries. */
    bool to_result_direct;
    /* Not from a summary: the result, or the receiver, takes exactly what
     * the argument expression carries. */
    bool plain;
    /* The argument is passed by reference: the receiver, a `var` or a
     * pointer parameter. */
    bool by_ref;
    const Iron_Node *callee;    /* the declaration the summary is of, or NULL */
    const char      *param_name;/* the callee's name for the argument (`self`: the receiver) */
    Iron_Span        cause;     /* where the callee does it (line 0: not known) */
} Iron_LoanCallEffect;

/* A direct rc argument keeps its local identity across this call. */
bool iron_loan_rc_local_call(const Iron_BorrowSummaries *table, const Iron_Node *call,
                             const Iron_Node *id);
/* The same of a built-in method of a map, a set or a StringBuilder called
 * on the handle `id`, which has no summary to ask. */
bool iron_loan_rc_table_call(const Iron_Node *call, const Iron_Node *id);

/* A call from which B7 can receive a handle independently of the
 * caller's existing handles. It supplies identity only. */
bool iron_loan_rc_factory(const Iron_BorrowSummaries *table, const Iron_Node *value);

/* The argument index that stands for the receiver of a method call. */
#define IRON_LOAN_RECEIVER (-1)

/* May a value of the interface type `iface` hold a function value, in an
 * object that implements it? What the result of a call that is given a lambda
 * holds depends on it (#4122), and the calling function names no such object:
 * it is in the key of a cached result (type_sig). */
bool iron_borrow_interface_holds_function(Iron_Program *program, const struct Iron_Type *iface);

/* Infers the summary of one function or method from its body, with its
 * parameters as origins, and joins what it finds into the function's entry
 * of `summaries`, reading the entries of its callees. Reports nothing.
 * `scratch` holds the working state; what is kept goes to `keep`. True
 * when the entry changed. */
bool iron_borrow_loans_infer(const Iron_Node *decl, Iron_Program *program,
                             Iron_BorrowSummaries *summaries, Iron_Arena *keep,
                             Iron_Arena *scratch, const _Atomic bool *cancel_flag);

/* Size of the dense matrix and its two dangling-row masks, in bytes. */
size_t iron_loan_state_bytes(size_t rows, size_t col_words, size_t row_words);

/* Why a borrow ended. */
typedef enum {
    IRON_LOAN_END_CAPTURE,  /* a lambda invocation returned */
    IRON_LOAN_END_SCOPE,    /* the origin's block ended */
    IRON_LOAN_END_FREE,     /* `free` */
    IRON_LOAN_END_RESET,    /* `arena.reset()` */
    IRON_LOAN_END_RESTORE,  /* `arena.restore(point)` */
    IRON_LOAN_END_REPLACED, /* B3: the nullable it points into was set to a value that may be
                               null, or the interface variable it points into was assigned */
    IRON_LOAN_END_CALL,     /* the call a list element was lent to returned */
    IRON_LOAN_END_LEFT,     /* a callee left a pointer to a list element that was lent to a
                               call of its own (summary: stale) */
    IRON_LOAN_END_HANDLE,   /* the only handle to the `rc` object it points into was replaced */
    IRON_LOAN_END_PAYLOAD   /* the place of interface type it points into the value of took
                               another value (#2124) */
} Iron_LoanEnd;

/* Can an object of this type hold a handle to anything? An interface value
 * is what the program's implementations of it are, when all are in view.
 * Read by the rule for the last handle of a `shared` object, and by the key
 * of its results. */
bool iron_borrow_may_hold_handle(const Iron_Program *program, const struct Iron_Type *t);

#endif /* IRON_BORROW_LOANS_H */
