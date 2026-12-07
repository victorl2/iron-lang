/* borrow_summary.h — function summaries (#964).
 *
 * What a call may do with the loans its arguments carry, in the terms the
 * loan rules need: there is no lifetime syntax, so a rule that reaches a
 * call applies the callee's summary to the arguments.
 *
 * A function with no Iron body (an `extern func`, a runtime stub of the
 * standard library, a declaration of a `.iron-stub`) may declare its
 * summary with `//iron:summary`; without one it has the default: it borrows
 * its arguments for the call and keeps, ends and restructures nothing.
 *
 * Every fact is "may": the join is the union and the bottom is the default. */
#ifndef IRON_BORROW_SUMMARY_H
#define IRON_BORROW_SUMMARY_H

#include "parser/ast.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

#include <stdbool.h>
#include <stdint.h>

/* The facts a summary states about one parameter. */
typedef enum {
    IRON_BORROW_FACT_TO_RESULT = 0, /* the result may carry its loans */
    IRON_BORROW_FACT_TO_PARAM,      /* another parameter may come to carry them */
    IRON_BORROW_FACT_ESCAPES,       /* it may be stored in a long-lived place (B4) */
    IRON_BORROW_FACT_RESTRUCTURES,  /* a list reached from it may change structurally (B3) */
    IRON_BORROW_FACT_RESETS,        /* an arena reached from it may be reset or restored (B1) */
    IRON_BORROW_FACT_COUNT
} Iron_BorrowFact;

/* to_param is one bit per slot: a summary describes the first 64 slots. */
#define IRON_BORROW_SUMMARY_MAX_SLOTS 64

typedef struct Iron_BorrowParamSummary {
    const char *name;         /* `self` for the receiver */
    bool        to_result;
    uint64_t    to_param;     /* bit j: may be stored in something reached from slot j */
    bool        escapes;
    bool        restructures;
    bool        resets;
    /* Where each fact comes from, for the note of a diagnostic that depends
     * on it: the `//iron:summary` line of a declared summary (line 0 when
     * the fact does not hold). */
    Iron_Span   cause[IRON_BORROW_FACT_COUNT];
} Iron_BorrowParamSummary;

typedef struct Iron_BorrowSummary {
    /* One slot per parameter. Slot 0 is the receiver when has_self; the
     * declared parameters follow in order. The receiver is a slot whether
     * the method writes it (receiver form, a method in an object body) or
     * leaves it implicit (`func T.m()`): use iron_borrow_summary_slot to
     * go from an index into the declaration's params[] to a slot. */
    Iron_BorrowParamSummary *params;
    int                      param_count;
    bool                     has_self;
    bool                     has_result;
    /* Element types of the shared lists (reached through an `rc` handle or
     * a global) it may structurally change, as written, sorted. */
    const char             **shared_types;
    int                      shared_type_count;
    bool                     reads_globals;   /* reads a mutable global */
    bool                     writes_globals;  /* writes one */
    bool                     detaches;        /* starts a task it does not await */
    /* Stated by `//iron:summary` (hint_span is its first line); false for
     * the default. */
    bool                     declared;
    Iron_Span                hint_span;
} Iron_BorrowSummary;

/* The summaries of one program. */
typedef struct Iron_BorrowSummaries Iron_BorrowSummaries;

/* Reads and validates every `//iron:summary` of the program (E0382, an
 * error whatever the borrow-check mode) and builds the table. Never NULL.
 * A hint that is rejected leaves its function with the default. */
Iron_BorrowSummaries *iron_borrow_summaries_build(Iron_Program *program, Iron_Arena *arena,
                                                  Iron_DiagList *diags);

/* The summary of a function or method declaration of the program: the
 * declared one, else the default. NULL for anything else (a lambda, a
 * declaration of another program); every accessor below reads NULL as the
 * default. */
const Iron_BorrowSummary *iron_borrow_summary_of(const Iron_BorrowSummaries *table,
                                                 const Iron_Node *callee_decl);

/* The same, writable: inference (#964) joins what it finds into it. */
Iron_BorrowSummary *iron_borrow_summary_mut(Iron_BorrowSummaries *table,
                                            const Iron_Node *callee_decl);

/* The slot of the receiver: 0, or -1 when the callee has none. */
int iron_borrow_summary_self_slot(const Iron_BorrowSummary *s);

/* The slot of params[param_index] of the callee's declaration; -1 when it
 * is out of range. */
int iron_borrow_summary_slot(const Iron_BorrowSummary *s, const Iron_Node *callee_decl,
                             int param_index);

/* The facts of one slot; those of the default when `s` is NULL or the slot
 * is out of range. Never NULL. */
const Iron_BorrowParamSummary *iron_borrow_summary_param(const Iron_BorrowSummary *s, int slot);

/* May the loans of slot `from` end up in something reached from slot `to`? */
bool iron_borrow_summary_flows(const Iron_BorrowSummary *s, int from, int to);

/* Nothing but the default. */
bool iron_borrow_summary_is_default(const Iron_BorrowSummary *s);

/* A default summary shaped for a declaration (a function, a method, an
 * interface method signature), allocated from the arena. NULL for any
 * other node. A signature read on its own has no receiver slot: take the
 * one of the table, which knows it belongs to an interface. */
Iron_BorrowSummary *iron_borrow_summary_default(const Iron_Node *decl, Iron_Arena *arena);

/* dst becomes the union of dst and src, slot by slot (for an interface
 * call: the join over the implementors, whose slots line up). True when
 * dst changed. */
bool iron_borrow_summary_join(Iron_BorrowSummary *dst, const Iron_BorrowSummary *src,
                              Iron_Arena *arena);

/* The summary in the syntax of the hint, in a fixed order, `none` for the
 * default: what `--report-borrow` prints. Arena-owned. */
const char *iron_borrow_summary_text(const Iron_BorrowSummary *s, Iron_Arena *arena);

#endif /* IRON_BORROW_SUMMARY_H */
