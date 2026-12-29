/* self_calls.h -- which functions LLVM may turn into a loop (#3453).
 *
 * LLVM's pass `tailcallelim` makes a loop of a function that calls itself
 * when what follows the call can be moved before it, and it is wrong about
 * what can be:
 *
 *   - a call that only reads memory is moved before the call to itself,
 *     even one that writes that memory (llvm/llvm-project#233446);
 *   - an argument passed in memory (`byval`) is replaced by the next one
 *     before the function has read it for the last time (#234334), and
 *     sometimes in the caller's own variable (#235074).
 *
 * The pass runs after inlining, so "calls itself" is any way back into the
 * function whose bodies the C compiler sees: through another function, a
 * method behind an interface, a closure, a destructor. The answer here is a
 * proof over the call graph of the module: without one the function gets
 * IRON_NO_TRE and its calls are ordinary calls. */
#ifndef IRON_LIR_SELF_CALLS_H
#define IRON_LIR_SELF_CALLS_H

#include "lir/lir.h"

typedef enum {
    IRON_SELF_CALLS_UNPROVEN,  /* a call may lead back here, and more may follow it */
    IRON_SELF_CALLS_LAST,      /* calls itself, and only arithmetic follows: right as a
                                * loop when no argument is in memory */
    IRON_SELF_CALLS_NONE,      /* no call leads back here */
} IronSelfCalls;

typedef struct { const IronLIR_Func *key; IronSelfCalls value; } IronSelfCallsEntry;

/* The answer for every function of the module with a body, an stb_ds map
 * (hmfree). A function that is not in it is IRON_SELF_CALLS_UNPROVEN. */
IronSelfCallsEntry *iron_lir_self_calls(const IronLIR_Module *module);

#endif /* IRON_LIR_SELF_CALLS_H */
