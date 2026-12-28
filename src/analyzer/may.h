/* may.h: what a function may do that a reader cannot see: allocate, or
 * stop the program (#3341, a prototype).
 *
 * `ironc check --report-allocs` and `--report-panics` answer, for every
 * function of the package, "may it allocate?" and "may it panic?", each
 * with one path of calls to an operation that does. The answers are:
 *
 *   no       nothing the function can reach does;
 *   may      something it can reach does, on the path printed;
 *   unknown  nothing it can reach is known to, and something it can reach
 *            is not known not to: a foreign function, a function of the
 *            runtime with no fact stated here, a stored function value.
 *
 * Nothing is enforced and nothing is written in a program. The graph is the
 * one of the capabilities (effects.c): calls, the methods behind an
 * interface, and the `drop`, `copy`, `hash` and `equals` blocks a value may
 * run. This file states what one operation does.
 *
 * What counts:
 *
 *   - An allocation is memory asked for by the program's own operations: a
 *     list, a map, a String that does not fit in place, `heap`, `shared`, an
 *     arena, a closure with captures, a task. Buffers of the C library
 *     (standard output) and the runtime's own records are not counted.
 *   - A panic is a stop because a value broke the contract of an operation
 *     (a zero divisor, an index outside, a failed `assert`). The run-time
 *     checks of pointers and of values held by a loop, a view or a call
 *     count for a function the borrow checker did not verify, at what it
 *     found. In a verified one they cannot fire, given verified callers and
 *     what the checker takes on trust.
 *   - A resource that runs out is neither: out of memory, a stack
 *     overflow, a thread the system refuses. It can happen at any call or
 *     allocation, so counting it would make every answer `may`; the
 *     first report says where memory is asked for.
 *
 * A function that calls a function value it is given as a parameter is
 * answered for its own code; the parameter is listed (`calls`), and what
 * the value does counts where the value is made, as for capabilities. */
#ifndef IRON_MAY_H
#define IRON_MAY_H

#include "analyzer/borrow.h"
#include "parser/ast.h"
#include "util/arena.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef enum { IRON_MAY_ALLOCATE = 0, IRON_MAY_PANIC, IRON_MAY_QUESTIONS } Iron_MayQuestion;
typedef enum { IRON_MAY_NO = 0, IRON_MAY_UNKNOWN, IRON_MAY_YES } Iron_MayAnswer;

/* One step of a path: the function it is in, where in that function, and
 * what happens there: a call of the next function, or at the last step the
 * operation. */
typedef struct {
    const char *func;
    const char *file;
    uint32_t    line;
    const char *what;
} Iron_MayStep;

typedef struct {
    const char    *name;
    const char    *file;
    uint32_t       line;
    bool           is_initializer;
    const char   **calls;        /* its function-valued parameters that it calls */
    int            call_count;
    Iron_MayAnswer answer[IRON_MAY_QUESTIONS];
    Iron_MayStep  *path[IRON_MAY_QUESTIONS];
    int            path_len[IRON_MAY_QUESTIONS];
} Iron_MayFunc;

typedef struct Iron_MayResult {
    Iron_MayFunc *funcs;  /* sorted by file, line and name */
    int           count;
} Iron_MayResult;

/* Per thread: the analysis runs only when a report asked for it. */
void iron_may_request(bool on);
bool iron_may_requested(void);

/* `json` for the JSON form. */
void iron_may_report(const Iron_MayResult *result, Iron_MayQuestion q, FILE *out, bool json);

/* ── For effects.c, which holds the graph ───────────────────────────────── */

typedef struct Iron_May Iron_May;

Iron_May *iron_may_new(const Iron_BorrowResult *borrow, Iron_Arena *arena);
void      iron_may_free(Iron_May *m);
/* Adds a function (or the initializer of a global); its number is the
 * number of those added before. `caps`: what a function without a body
 * declares. */
void iron_may_add(Iron_May *m, const Iron_Node *decl, const char *label, bool foreign,
                  uint8_t caps, bool reported);
/* The node `n` is in the body of function `self`; `target` is what a call
 * calls (iron_borrow_call_target). */
void iron_may_node(Iron_May *m, int self, const Iron_Node *n, const Iron_Node *target);
/* A value of `self` runs blocks a library's stub does not describe. */
void iron_may_library(Iron_May *m, int self, const char *what, Iron_Span at);
/* `from` calls `to`; `implicit`: a block the compiler runs. */
void iron_may_edge(Iron_May *m, int from, int to, Iron_Span at, bool implicit);
Iron_MayResult *iron_may_solve(Iron_May *m);

#endif /* IRON_MAY_H */
