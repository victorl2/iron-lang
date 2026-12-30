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
 *     the lifecycle and hash hooks (drop, copy, hash, equals, to_string)
 *     and every method named like a method of an interface, since the
 *     interface dispatchers call implementors by name. A hook of a declared
 *     type is a root once a live function uses the type (#1287): the hooks
 *     of types nothing uses are not emitted, nor the types they name. A
 *     name that only ends like a hook (`Ml.as_strided_copy`) is no hook;
 *     one with no declared type before it (a builtin's) is always a root;
 *   - lifted functions (closures, spawn and parallel-for bodies).
 *
 * Edges are every function name an instruction carries: call targets
 * (direct and through a FUNC_REF), function values, closures, spawn and
 * parallel-for bodies. Names are compared case-insensitively with any
 * Iron_ prefix removed, which can only keep more functions than needed.
 * Extern functions and runtime stubs follow the same rules: one nothing
 * calls needs no prototype, and the types of its signature none. */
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

/* Keep every implementor the functions of `module` use (#2897). The analyzer
 * takes an implementor for dead when no `T(...)` constructs it, but code that
 * holds a `T` may still be emitted and convert it to the interface: a helper
 * with a parameter of the type, the arm of a type match, the elements of an
 * empty list, a value made by a named init (`T.make(...)`). Such an
 * implementor has its place in the union, its conversion and its cases in the
 * dispatchers. Run after iron_lir_prune_unreachable and before anything reads
 * the registry to lay out an interface. */
void iron_lir_keep_used_implementors(const IronLIR_Module *module, Iron_IfaceRegistry *ifaces);

/* Remove the type declarations nothing left in `module` uses (#1287), so
 * that the emitter writes no struct, enum or helper for them and numbers
 * the type tags and string literals over what remains. Run after the
 * optimizer, on the functions that are emitted. A type is used when a
 * function's signature, an instruction or a global names it, directly or
 * through a field, a payload, an element or a parameter of a type in use.
 * Every interface of the registry stays (its union and dispatchers are
 * emitted even without an implementor), and so do its live implementors
 * and the types its method signatures name. Returns how many were
 * removed. */
int iron_lir_prune_unused_types(IronLIR_Module *module, const Iron_IfaceRegistry *ifaces);

/* The types some functions of a module use, collected as they are given,
 * for a pass that runs before iron_lir_prune_unreachable and has to tell
 * which functions the program can run (#3098). The implementors of an
 * interface are not walked: the function that makes one uses its type. */
typedef struct IronLIR_TypeUse IronLIR_TypeUse;
IronLIR_TypeUse *iron_lir_type_use_new(void);
void iron_lir_type_use_add(IronLIR_TypeUse *use, const IronLIR_Module *module, const IronLIR_Func *fn);
/* Whether something may run `fn` without a call that names it, as the code
 * of a value of a type in use: its hook (drop, copy, hash, equals,
 * to_string), or a method an interface in use declares. True also for
 * one with no declared type before it, a builtin type's. */
bool iron_lir_type_use_runs(IronLIR_TypeUse *use, const IronLIR_Func *fn);
void iron_lir_type_use_free(IronLIR_TypeUse *use);

#endif /* IRON_LIR_REACH_H */
