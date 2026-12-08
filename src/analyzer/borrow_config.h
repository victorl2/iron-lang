#ifndef IRON_BORROW_CONFIG_H
#define IRON_BORROW_CONFIG_H

#include "parser/ast.h"

#include <stdbool.h>

/* Borrow-check enforcement (docs/plans/2026-12-05-borrow-checker-design.md,
 * "Turning it on and off"). The analysis of a function does not depend on
 * any of this; enforcement only decides whether a failure is an error.
 *
 * The configuration of one compile: the package default (`borrow_check` in
 * iron.toml, or `--borrow-check` / `--no-borrow-check`) and rules for path
 * prefixes, which `iron` writes for vendored code so that a vendored
 * package follows its own manifest. It is per thread, like the stdlib
 * origin registry: the language server analyzes each document on its own
 * worker thread. */

typedef enum {
    IRON_BORROW_OFF    = 0,
    IRON_BORROW_ON     = 1,
    IRON_BORROW_STRICT = 2
} Iron_BorrowMode;

/* Back to the default: off, no path rules. */
void iron_borrow_config_reset(void);

void iron_borrow_config_set_default(Iron_BorrowMode mode);
Iron_BorrowMode iron_borrow_config_default(void);

/* Files whose name starts with `prefix` use `mode` in place of the package
 * default. The longest matching prefix wins. False when the table is full
 * or memory ran out. */
bool iron_borrow_config_add_path(const char *prefix, Iron_BorrowMode mode);

/* "off", "on" or "strict". */
bool iron_borrow_mode_parse(const char *text, Iron_BorrowMode *out);
const char *iron_borrow_mode_name(Iron_BorrowMode mode);

/* `--borrow-check-path=<prefix>=<mode>`: the text after the first `=`. */
bool iron_borrow_config_add_path_arg(const char *arg);

/* The mode of declarations in `filename` before hints are considered: off
 * for the prepended standard library, else the longest path rule, else
 * the package default. */
Iron_BorrowMode iron_borrow_mode_for_file(const char *filename);

typedef struct {
    Iron_BorrowMode mode;     /* off: a failure is not reported */
    bool            vouched;  /* `//iron:noborrow`, its own or its object's */
} Iron_BorrowEnforcement;

/* The enforcement of a function, method, test block or global: the hint on
 * the declaration, then the hint on its object (methods declared in the
 * object's own body, not in a patch), then the file's mode. `//iron:borrow`
 * enforces at least `on` and keeps a `strict` package strict.
 * Lambdas, spawn bodies and parallel-for bodies take the answer of the
 * declaration they are written in. */
Iron_BorrowEnforcement iron_borrow_enforcement(const Iron_Program *program,
                                               const Iron_Node *decl);

#endif /* IRON_BORROW_CONFIG_H */
