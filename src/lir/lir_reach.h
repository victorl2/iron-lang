/* lir_reach.h -- drop the functions a program cannot call (#1123).
 *
 * A program is one C translation unit, so every function the prelude and
 * the imported modules declare used to be lowered, optimized and emitted
 * with external linkage whether or not anything called it. This pass runs
 * on the LIR before optimization and removes the functions that are not
 * reachable from the roots:
 *
 *   - main (Iron_main), the test functions of a test build and the
 *     compiler's own entry points (__iron_module_init / _deinit);
 *   - in a library archive, every function of the package itself (its pub
 *     functions and the methods of its types are linked by name by the
 *     consumers; only the standard library's functions are pruned there);
 *   - functions the emitter finds by name rather than through a call:
 *     the lifecycle and hash hooks (drop, copy, clone, hash, equals,
 *     to_string) and every method named like a method of an interface,
 *     since the interface dispatchers call implementors by name;
 *   - lifted functions (closures, spawn and parallel-for bodies).
 *
 * Edges are every function name an instruction carries: call targets
 * (direct and through a FUNC_REF), function values, closures, spawn and
 * parallel-for bodies. Names are compared case-insensitively with any
 * Iron_ prefix removed, which can only keep more functions than needed.
 * Extern functions and runtime stubs are never removed: the emitter looks
 * up their C names in the module. */
#ifndef IRON_LIR_REACH_H
#define IRON_LIR_REACH_H

#include "lir/lir.h"
#include "analyzer/iface_collect.h"
#include <stdbool.h>

typedef struct {
    /* A library archive: keep every function that is not the standard
     * library's (from_stdlib false). */
    bool archive;
    /* The interface registry of the program (may be NULL). */
    Iron_IfaceRegistry *ifaces;
} IronLIR_ReachOptions;

/* Remove the unreachable functions from `module`; returns how many. */
int iron_lir_prune_unreachable(IronLIR_Module *module, const IronLIR_ReachOptions *opts);

#endif /* IRON_LIR_REACH_H */
