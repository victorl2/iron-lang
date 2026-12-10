/* borrow_witness.h — a failing run for a borrow-check rejection (#1125).
 *
 * `iron check --emit-witness[=DIR]`: the program is built with the borrow
 * check off (its `//iron:borrow` and `//iron:strict` hints blanked out) and
 * the borrow audit on, and run with its run-time checks. When a run-time
 * check stops it, the audit names the function and the rule of the check
 * (runtime/iron_panic.c); a rejection of that rule in that function is then
 * confirmed: the program really fails. Nothing else counts as a witness: a
 * panic of another kind, an exit code, a run that does not stop.
 *
 * With DIR, each confirmed rejection is stored as a fixture: DIR/<stem>.iron
 * and DIR/<stem>.expected for tests/compile_fail, and the runnable sibling
 * DIR/witness/<stem>.iron with an `@expect-panic:` marker
 * (tests/integration/borrow_witness.py runs those). */
#ifndef IRON_CLI_BORROW_WITNESS_H
#define IRON_CLI_BORROW_WITNESS_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    bool attempted;        /* a run was made (a single file with a `main`) */
    bool stopped;          /* a run-time check stopped it */
    char panic[512];       /* the check's message, first line */
    char function[256];    /* the function the audit named */
    char rule[32];         /* `B1`, `B1/B2` */
    char why_not[256];     /* why no run was made, when not attempted */
} IronWitnessRun;

/* Build and run `text` (the source of `path`) with the borrow check off and
 * the audit on. */
void iron_witness_run(const char *path, const char *text, size_t len, IronWitnessRun *out);

/* Does a run confirm a rejection of `rule` (`B1`) in `function`? */
bool iron_witness_confirms(const IronWitnessRun *run, const char *rule, const char *function);

/* Store a confirmed rejection under `dir` (see above). `expected` is the
 * first line `ironc check` prints for it. Returns the path of the trap,
 * malloc'd, or NULL on failure. */
char *iron_witness_store(const char *dir, const char *path, const char *text, size_t len,
                         const char *expected, const IronWitnessRun *run);

#endif /* IRON_CLI_BORROW_WITNESS_H */
