#ifndef IRON_BORROW_CONFIG_H
#define IRON_BORROW_CONFIG_H

#include "parser/ast.h"

#include <stdbool.h>
#include <stdint.h>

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

/* The mode of a compile that is told nothing (#3252). */
#define IRON_BORROW_DEFAULT IRON_BORROW_ON

/* Back to the default: IRON_BORROW_DEFAULT, no path rules. */
void iron_borrow_config_reset(void);

void iron_borrow_config_set_default(Iron_BorrowMode mode);
Iron_BorrowMode iron_borrow_config_default(void);

/* `--no-borrow-check` on the command line: the author asked for a build
 * with no borrow-check error at all. The few violations that are errors
 * on every build (Iron_BorrowViolation.always) are then not reported
 * either, in code whose mode is off. A package default of off, from the
 * manifest or from `--borrow-check=off`, does not waive them. The tools that build a
 * rejected program to show what it does at run time pass the flag
 * (borrow_witness.c, the memcheck tests). */
void iron_borrow_config_set_waived(bool waived);
bool iron_borrow_config_waived(void);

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

/* `borrow_check = "changed"` (manual 6.9.2): the lines changed since a git
 * revision, which `iron` reads from `git diff` and writes to a file, one
 * `<file> <first> <last>` per range, or `<file> *` for a file git does not
 * track yet. Loading it sets the ranges; `only` makes the package default
 * apply to the declarations that touch a range and `off` to the others.
 * Path rules (vendored code) are not affected. False with *error set when
 * the file cannot be read or has a line of another shape. */
bool iron_borrow_config_load_changed(const char *path, const char **error);
void iron_borrow_config_set_changed_only(bool only);
bool iron_borrow_config_changed_only(void);
bool iron_borrow_config_changed_loaded(void);
/* Whether lines first..last of `filename` touch a changed range. */
bool iron_borrow_config_lines_changed(const char *filename, uint32_t first, uint32_t last);
/* Whether the declaration, from its first directive to the end of its
 * body, touches a changed range. False when no ranges are loaded. */
bool iron_borrow_decl_changed(const Iron_Node *decl);

typedef struct {
    Iron_BorrowMode mode;     /* off: a failure is not reported */
    bool            vouched;  /* `//iron:noborrow`, its own or its object's */
} Iron_BorrowEnforcement;

/* The enforcement of a function, method, test block or global: the hint on
 * the declaration, then the hint on its object (methods declared in the
 * object's own body, not in a patch), then the file's mode. `//iron:borrow`
 * enforces at least `on` and keeps a `strict` package strict.
 * Lambdas, spawn bodies and parallel-for bodies take the answer of the
 * declaration they are written in. `objects` indexes the program's
 * declarations decls[0 .. decl_count + prelude_decl_count), where a method's
 * object is looked up. */
struct Iron_ObjectIndex;
Iron_BorrowEnforcement iron_borrow_enforcement(const struct Iron_ObjectIndex *objects,
                                               const Iron_Node *decl);

/* The `//iron:noborrow` directive that vouches for `decl`: its own, or
 * the one on the object a method was declared in (*owner is then the
 * object). NULL when the declaration is not vouched by a directive.
 * `objects` as for iron_borrow_enforcement. */
const Iron_Directive *iron_borrow_vouch_directive(const struct Iron_ObjectIndex *objects,
                                                  const Iron_Node *decl,
                                                  const Iron_Node **owner);

/* The reason of a vouch directive, `//iron:noborrow: <reason>`, without
 * the spaces around it; "" when it gives none. Arena-free: points into
 * the directive's value. *len is its length. */
const char *iron_borrow_vouch_reason(const Iron_Directive *d, size_t *len);

#endif /* IRON_BORROW_CONFIG_H */
