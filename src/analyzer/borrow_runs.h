/* borrow_runs.h — the `drop` and `copy` blocks a function runs, each as a
 * call of the block (#3673, #3684). See borrow_runs.c. */
#ifndef IRON_BORROW_RUNS_H
#define IRON_BORROW_RUNS_H

#include "analyzer/borrow_summary.h"
#include "parser/ast.h"

#include <stdbool.h>

/* When a block runs, of the node it is filed under. */
typedef enum {
    IRON_RUN_AT,      /* once the node was evaluated, or took effect */
    IRON_RUN_AFTER,   /* when the full expression the node is ends */
    IRON_RUN_LEFT,    /* when the `for` or the `match` entered with the node is left */
    IRON_RUN_SCOPE,   /* when the binding `name` the node declares ends */
    IRON_RUN_TASK     /* in the task the node starts, when it ends */
} Iron_RunWhen;

typedef struct {
    Iron_RunWhen     when;
    const char      *name;   /* IRON_RUN_SCOPE; NULL for the parts `_` stands for */
    const Iron_Node *run;    /* the call: a method call of the block on the value */
} Iron_BlockRun;

/* Reads the body of `decl`: a function, a method, or a global with its
 * initializer. Each run is one node for as long as the program is checked. */
void iron_borrow_runs_read(const Iron_BorrowSummaries *table, const Iron_Node *decl);
/* Those filed under `n`, a node of a body that was read (stb_ds, not the
 * caller's); NULL for none. */
const Iron_BlockRun *iron_borrow_runs_of(const Iron_Node *n);
/* The block `call` runs, NULL when it is a call the program wrote. */
const Iron_Node *iron_borrow_run_block(const Iron_Node *call);
/* The node a run is filed under. */
const Iron_Node *iron_borrow_run_site(const Iron_Node *call);
/* May `b` run after `a`, two runs of the list of one node? Of one value the
 * blocks run in the order its parts end, and those of two closures or two
 * implementors do not both run. */
bool iron_borrow_runs_then(const Iron_BlockRun *a, const Iron_BlockRun *b);
/* `the drop block of D, which runs when x ends`, with the names quoted. */
const char *iron_borrow_run_text(const Iron_Node *call, char *buf, size_t size);
/* `make().part`: is the part surely copied out of the value just made, which
 * ends with all its parts, as it owns something (#4126)? Any doubt is a no. */
bool iron_borrow_part_copied(const Iron_Node *n);
/* The most a block does to an object its value reaches through a handle:
 * 0, or IRON_BORROW_BLOCK_READS or IRON_BORROW_BLOCK_WRITES. For a block of
 * this program, or of a library whose stub says so. */
uint8_t iron_borrow_block_touches(const Iron_BorrowSummaries *table, const Iron_Node *block);

/* Is any block of the program read by the rules above: one whose body may
 * start a task or touch what another thread can reach? */
bool iron_borrow_runs_any(const Iron_BorrowSummaries *table);
void iron_borrow_runs_forget(void);

#endif /* IRON_BORROW_RUNS_H */
