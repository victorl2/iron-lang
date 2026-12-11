/* borrow_witness.h — a failing run for a borrow-check rejection (#1125, #1156).
 *
 * `iron check --emit-witness[=DIR]`: the program is built with the borrow
 * check off (its `//iron:borrow` and `//iron:strict` hints blanked out) and
 * the borrow audit on, and run with its run-time checks. When a run-time
 * check stops it, the audit names the function and the rule of the check
 * (runtime/iron_panic.c); a rejection of that rule in that function is then
 * confirmed: the program really fails. Nothing else counts as a witness: a
 * panic of another kind, an exit code, a run that does not stop.
 *
 * The program is a single file or a package packed into one source
 * (`iron check` in a package). It runs from its own `main`; for a rejection
 * in another function that run does not confirm, from a test that calls the
 * function (`--test`, one test per run), or from a harness: a `main` added
 * to the blamed function's file that calls it once with arguments built
 * from its parameter types (the program's own `main` renamed). Linux,
 * macOS and Windows.
 *
 * With DIR, each confirmed rejection of a single file is stored as a
 * fixture: DIR/<stem>.iron and DIR/<stem>.expected for tests/compile_fail,
 * and the runnable sibling DIR/witness/<stem>.iron with an `@expect-panic:`
 * marker (tests/integration/borrow_witness.py runs those). */
#ifndef IRON_CLI_BORROW_WITNESS_H
#define IRON_CLI_BORROW_WITNESS_H

#include <stdbool.h>
#include <stddef.h>

#include "parser/ast.h"

typedef struct {
    bool attempted;        /* a run was made */
    bool stopped;          /* a run-time check stopped it */
    char panic[512];       /* the check's message, first line */
    char function[256];    /* the function the audit named */
    char rule[32];         /* `B1`, `B1/B2` */
    char why_not[256];     /* why no run was made, when not attempted */
    int  exit_code;        /* of the run (128 + a signal), -1: not started or killed */
    bool timed_out;        /* the build or the run was killed at its time limit: the
                            * machine was too slow to tell, not an answer */
    char output[256];      /* the first line it printed, when it did not stop at a check
                            * (why it could not start, when it could not) */
} IronWitnessRun;

/* What to build and run. */
typedef struct {
    const char *path;      /* the program's file name (the copy keeps it) */
    const char *text;      /* the source as read */
    size_t      len;
    bool        packed;    /* a package packed into one source (file markers) */
    /* A harness: `harness` (a `func main()`) is added at the end of the
     * part of the program that is `harness_file` (the whole text for a
     * single file), and the program's own `main` is renamed. NULL: none. */
    const char *harness_file;
    const char *harness;
    /* A test to run instead of `main`, by name (a test build). NULL: none. */
    const char *test;
} IronWitnessProgram;

/* Build and run the program with the borrow check off and the audit on. */
void iron_witness_run(const IronWitnessProgram *prog, IronWitnessRun *out);

/* The text that is built for `prog`: the hints blanked, and the harness
 * added. malloc'd; NULL on failure. */
char *iron_witness_program_text(const IronWitnessProgram *prog, size_t *len);

/* Does a run confirm a rejection of `rule` (`B1`) in `function`? */
bool iron_witness_confirms(const IronWitnessRun *run, const char *rule, const char *function);

/* The `main` of a harness that calls `decl` (a function or a method of the
 * program) once: the receiver and the arguments built from the parameter
 * types where that is simple (numbers, `Bool`, `String`, nullables, lists,
 * objects built from such values, pointers to them). malloc'd; NULL, with
 * the reason in `why`, when it cannot be built. */
char *iron_witness_harness(const Iron_Program *program, const Iron_Node *decl, char *why,
                           size_t why_size);

/* Store a confirmed rejection under `dir` (see above). `expected` is the
 * first line `ironc check` prints for it; `runnable` the program that
 * stops (iron_witness_program_text). Returns the path of the trap,
 * malloc'd, or NULL on failure. */
char *iron_witness_store(const char *dir, const char *path, const char *text, size_t len,
                         const char *expected, const char *runnable, size_t runnable_len,
                         const IronWitnessRun *run);

#endif /* IRON_CLI_BORROW_WITNESS_H */
