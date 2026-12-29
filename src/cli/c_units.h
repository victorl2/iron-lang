/* c_units.h: the generated C of a large program, cut into units that are
 * compiled apart (#3513).
 *
 * One C file keeps one processor busy, and an edit of one function compiles
 * all of it again. A default build of a program with many functions is so
 * cut into several files; the object cache (cc_cache.h) compiles them in
 * parallel and has an entry for each.
 *
 * The cut works on the finished C text. It is read as a list of top-level
 * items, and a unit is made of its own functions and of what they reach, by
 * name, in the order of the text:
 *
 *   - A function with external linkage is defined in the unit of its Iron
 *     source file; another unit that calls it has its prototype. One that
 *     must be inlined (`//iron:inline`) has a static copy there.
 *   - Module globals and large constant tables are defined in unit 0 and
 *     declared `extern` and hidden elsewhere, so there is one of each.
 *   - Types, static helpers, string literals and small constants are
 *     repeated in each unit that reaches them, as a library archive and its
 *     consumer repeat them (IRON_BUILDING_ARCHIVE). A literal's cached value
 *     is interned, so every copy holds the same string.
 *   - `main`, functions compiled for several CPUs and the borrow audit are
 *     in unit 0.
 *
 * An edit changes few units: a file with many functions is a unit of its
 * own, the others are grouped by a hash of their path, and the numbers of
 * lambdas, tasks and literals are counted within the unit.
 *
 * What the cut does not understand it does not cut: the program is then
 * compiled as one file, as it is when a unit does not compile. */
#ifndef IRON_CLI_C_UNITS_H
#define IRON_CLI_C_UNITS_H

#include <stdbool.h>

/* IRON_C_UNITS: "force" cuts every default build, by function and into few
 * units, and makes a cut that fails an error (for the tests); "off" cuts
 * none. */
typedef enum { IRON_C_UNITS_AUTO, IRON_C_UNITS_FORCE, IRON_C_UNITS_OFF } IronCUnitsMode;
IronCUnitsMode iron_c_units_mode(void);

/* Cuts `c` into units. Returns an array of *n texts (the caller frees each
 * and the array), or NULL with `*why` when the program stays one file:
 * `*why` is NULL when it is only too small. */
char **iron_c_units_cut(const char *c, bool force, int *n, const char **why);

#endif /* IRON_CLI_C_UNITS_H */
