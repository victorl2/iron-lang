#ifndef IRON_EFFECTS_H
#define IRON_EFFECTS_H

/* Transitive effects: the purity tiers and checked capabilities.
 *
 * One fixed point over the call graph infers, for every function and
 * method, what running it can do: its capabilities (analyzer/caps.h: I/O,
 * network, spawning, clocks, randomness, foreign code, deliberate aborts)
 * and whether it writes a module global. So it does for the initializer of
 * each global. A function without an Iron body
 * has what its declaration states (`//iron:caps` in the standard library
 * and in library stubs); a program's own `extern func` has every
 * capability.
 *
 * Two checks read the result:
 *
 *   - the purity tiers (spec §6): a `pure` method that calls a function
 *     without a receiver that performs I/O or writes a global (E0242), and a
 *     `readonly` method that calls one that performs I/O (E0278). The type
 *     checker enforces what a method body does directly; this carries it
 *     through calls. I/O here is `io`, `net` or `ffi`.
 *   - capability bounds (manual 5.11): a function whose capabilities exceed
 *     its `//iron:caps`, its object's or its package's `caps` (E0384),
 *     reported at the call that adds the capability.
 *
 * A call reaches the function, method or `init` it names, every
 * implementation of an interface method it names, and the `drop`, `copy`,
 * `hash` and `equals` blocks of the types its expressions have (a pointer
 * is not such a holder: it runs no block of what it points to). An
 * expression of interface type has those of every implementation, and one of
 * function type those of what the closures it may be captured, unless it
 * names a parameter: that value is lent, and ends with its owner. A function
 * value carries its capabilities to where it is made: naming a function as
 * a value, or writing a lambda, adds what it does to the function that
 * does so, and a call through a function value adds nothing.
 *
 * Runs after the borrow check, whose call resolution it reuses. */

#include "parser/ast.h"
#include "analyzer/caps.h"
#include "analyzer/scope.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

#include <stdatomic.h>
#include <stdbool.h>

struct Iron_BorrowResult;
struct Iron_MayResult;

/* Returns the capabilities of the package's functions, for
 * `--report-caps` (arena-owned); NULL when nothing was analyzed. When
 * iron_may_request asked for it (analyzer/may.h), `*may` is what they may
 * allocate and what may stop them, over the same graph; NULL otherwise. */
Iron_CapsResult *iron_effects_check(Iron_Program *program,
                                    Iron_Scope *global_scope,
                                    const struct Iron_BorrowResult *borrow,
                                    Iron_Arena *arena,
                                    Iron_DiagList *diags,
                                    const _Atomic bool *cancel_flag,
                                    struct Iron_MayResult **may);

/* For check_ifaces.c: which files write a closure that owns a value whose end
 * runs a block. The end of any function value may be the end of one of them.
 * Asked for before the check, and good until it is asked for again. */
void iron_effects_note_closures(bool on);
const char *const *iron_effects_closure_files(int *count);

#endif /* IRON_EFFECTS_H */
