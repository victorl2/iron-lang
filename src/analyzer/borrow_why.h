/* borrow_why.h — why a borrow is live at a point, and where a function's
 * summary comes from (#1129).
 *
 * `iron check --why <file>:<line>[:<col>]` and `--why-summary <func>`, and
 * the language server's hover on a borrow error and its `iron.borrowWhy`
 * command, read these. Both run on a finished borrow check: the summaries
 * and results of every other function are the ones it stored (borrow_cache.h),
 * and only the function asked about is analyzed again, to see its state at
 * the line. */
#ifndef IRON_BORROW_WHY_H
#define IRON_BORROW_WHY_H

#include "analyzer/borrow.h"
#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "util/arena.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/* Storage a live loan borrows from. */
typedef struct {
    const char *name;     /* `buf`, `p` */
    const char *kind;     /* "local", "heap", "arena value", "save point", "parameter",
                             "caller", "element", "shared", "unknown" */
    Iron_Span   decl;     /* its declaration; line 0 when there is none */
} Iron_WhyOrigin;

/* A value that holds a loan at the line. */
typedef struct {
    const char     *carrier;     /* "binding", "field", "closure", "task" */
    const char     *name;        /* the place: `view`, `h.p` (a field row, or the one field
                                    of `h` that can hold a pointer) */
    /* The checker follows the binding as a whole: the loan is in one of
     * its fields or elements, and the checker does not tell which. */
    bool            whole;
    Iron_Span       decl;
    Iron_Span       created;     /* the last statement that gave it its loans */
    /* The loans came through a call: the callee, and the line of it its
     * summary points at. callee is NULL otherwise. */
    const char     *callee;
    const char     *via;         /* what the callee's summary says */
    Iron_Span       cause;
    Iron_WhyOrigin *origins;
    int             origin_count;
    /* Why it is still live: "use" (a later read), "drop" (its type's
     * `drop` block runs at the end of its block), "defer" (a deferred
     * statement reads it); "dead" when nothing after the line reads it. */
    const char     *live;
    Iron_Span       live_at;
} Iron_WhyLoan;

typedef struct {
    const char   *function;   /* NULL: the line is in no analyzed function */
    Iron_Span     at;         /* the line (and column) asked about */
    Iron_WhyLoan *loans;
    int           count;
    bool          incomplete; /* the analysis did not finish: the list may lack loans */
} Iron_BorrowWhy;

/* The live loans after the code of `line` (up to `col` when it is not 0)
 * in the function of `result` that contains it. `file` NULL matches any
 * file. Returns false when no analyzed function contains the line. */
bool iron_borrow_why(Iron_Program *program, Iron_BorrowResult *result, const char *file,
                     uint32_t line, uint32_t col, Iron_Arena *arena, Iron_BorrowWhy *out);

/* One fact of a summary and how it was derived: the statement of the body
 * that adds it, and when that statement is a call that adds it through
 * the callee's own summary, the same for the callee, `depth` deeper. */
typedef struct {
    const char *param;        /* `a`, `self`, NULL for a fact of the function */
    const char *fact;         /* "result", "param", "escapes", "restructures", "resets",
                                 "stale", "task", "reads-global", "writes-global", "detaches",
                                 "main-thread" */
    const char *text;         /* the item in the hint syntax, `a>result` */
    const char *function;     /* the function whose body adds it */
    Iron_Span   at;           /* the statement; line 0 when not known */
    int         depth;        /* 0: the function asked about */
} Iron_WhySummaryItem;

typedef struct {
    const char          *function;
    const char          *summary;     /* the whole summary, `none` for the default */
    bool                 declared;    /* stated by `//iron:summary` */
    Iron_Span            hint;        /* the hint's line when declared */
    Iron_WhySummaryItem *items;
    int                  count;
} Iron_BorrowWhySummary;

/* The derivation of the summary of the function named `name` (`f`, `T.m`).
 * Returns false when there is no such function. */
bool iron_borrow_why_summary(Iron_Program *program, Iron_BorrowResult *result, const char *name,
                             Iron_Arena *arena, Iron_BorrowWhySummary *out);

/* JSON and text forms. `file` names the spans' file in the JSON when the
 * spans carry none. */
void iron_borrow_why_json(FILE *out, const Iron_BorrowWhy *w, const Iron_DiagList *diags);
void iron_borrow_why_text(FILE *out, const Iron_BorrowWhy *w, const Iron_DiagList *diags);
void iron_borrow_why_summary_json(FILE *out, const Iron_BorrowWhySummary *s);
void iron_borrow_why_summary_text(FILE *out, const Iron_BorrowWhySummary *s);

#endif /* IRON_BORROW_WHY_H */
