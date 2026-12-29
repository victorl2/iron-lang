#ifndef IRON_BORROW_ENTRY_H
#define IRON_BORROW_ENTRY_H

#include "analyzer/borrow.h"

#include <stdbool.h>
#include <stdio.h>

/* What one entry point of the program can reach that the checker did not
 * establish itself (#3338, manual 6.9.2): the part of `--report-borrow`
 * that is rooted at a function, where the foreign boundary beside it is
 * that of every function of the package.
 *
 * It decides nothing: no stamp, no diagnostic and no condition for
 * dropping a run-time check (borrow_elide.h) reads it. */

const char *iron_borrow_origin_name(Iron_BorrowOrigin origin);

/* How control gets from one function to the next. */
typedef enum {
    IRON_BORROW_VIA_CALL = 0,   /* the call names it */
    IRON_BORROW_VIA_INTERFACE,  /* a call through an interface it implements */
    IRON_BORROW_VIA_VALUE,      /* its value is taken: whoever holds it may call it */
    IRON_BORROW_VIA_INSERTED    /* a drop, copy, hash or equals the compiler calls */
} Iron_BorrowVia;

typedef struct {
    const char       *name;
    const char       *file;     /* of its declaration; NULL for a built-in function */
    uint32_t          line;
    Iron_BorrowStamp  stamp;
    Iron_BorrowOrigin origin;
    Iron_BorrowVia    via;      /* from the step before; not for the first */
    Iron_Span         call;
} Iron_BorrowEntryStep;

typedef struct {
    const Iron_BorrowFunc *fn;       /* NULL for a built-in function */
    const char            *name;
    Iron_BorrowOrigin      origin;
    bool                   builtin;
    bool                   from_initializer;  /* the entry point itself does not reach it */
    Iron_BorrowEntryStep  *path;     /* from the entry point or the initializer to it */
    int                    path_count;
} Iron_BorrowAssumption;

typedef enum {
    IRON_BORROW_UNRESOLVED_VALUE = 0,   /* a call through a function value */
    IRON_BORROW_UNRESOLVED_INTERFACE,   /* a call through an interface value */
    IRON_BORROW_UNRESOLVED_LIBRARY_INIT /* the initializers of a library's globals */
} Iron_BorrowUnresolvedKind;

/* A call whose callee is known only when the program runs. */
typedef struct {
    Iron_BorrowUnresolvedKind kind;
    const Iron_BorrowFunc    *in;          /* NULL for a library's initialization */
    Iron_Span                 at;
    const char              **candidates;  /* sorted; what it may call, all of it followed */
    int                       candidate_count;
} Iron_BorrowUnresolved;

typedef struct Iron_BorrowEntry {
    const char            *name;
    const Iron_BorrowFunc *fn;
    int                    reached[IRON_BORROW_ORIGIN_COUNT];
    Iron_BorrowAssumption *assumptions;    /* by name, file and line */
    int                    assumption_count;
    Iron_BorrowUnresolved *unresolved;     /* by file and position */
    int                    unresolved_count;
} Iron_BorrowEntry;

/* `check --report-borrow` asks for the view before it analyzes: `name` is
 * the function `--borrow-entry` names, NULL for `main`. Per thread, like
 * the borrow configuration; off unless asked, so that no other build pays
 * for it. */
void iron_borrow_entry_request(bool on, const char *name);
bool iron_borrow_entry_requested(void);

/* The call graph as borrow_reach.c knows it. Units below `unit_count` are
 * those of the result, then the blocks of library types. */
typedef struct {
    int             to;
    Iron_BorrowVia  via;
    Iron_Span       at;
} Iron_BorrowEdge;

typedef struct {
    Iron_BorrowUnresolvedKind kind;
    int                       arity;     /* of a function value */
    const int                *targets;   /* of an interface call */
    int                       target_count;
    Iron_Span                 at;
} Iron_BorrowOpenCall;

typedef struct {
    const Iron_BorrowFunc *units;
    int                    unit_count;
    Iron_BorrowEdge      **edges;      /* per unit, stb_ds */
    Iron_BorrowOpenCall  **open;       /* per unit, stb_ds */
    const char          ***builtins;   /* per unit, stb_ds */
    Iron_Span            **builtin_at; /* per unit, stb_ds: the first call of each */
    int                  **lambdas;    /* per unit, stb_ds: parameters of each lambda it writes */
    const int             *arity;      /* per unit: its parameters, -1 for none */
} Iron_BorrowGraph;

/* Fills result->entry, or leaves it NULL when the program has no such
 * function. */
void iron_borrow_entry_build(const Iron_Program *program, Iron_BorrowResult *result,
                             const Iron_BorrowGraph *graph, Iron_Arena *arena);

/* The value of the "entry" key, an object or `null`, no newline after it. */
void iron_borrow_entry_json(FILE *out, const Iron_BorrowResult *result);
void iron_borrow_entry_text(FILE *out, const Iron_BorrowResult *result);

#endif /* IRON_BORROW_ENTRY_H */
