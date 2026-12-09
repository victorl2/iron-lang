#ifndef IRON_CLI_DEBUG_LOCATIONS_H
#define IRON_CLI_DEBUG_LOCATIONS_H

#include <stddef.h>

/* Prepare Clang IR with indirect locations for the generated var bindings.
 * The caller owns the returned temporary file and its name. */
char *iron_debug_var_ir(const char *const *cc, size_t cc_count, const char *source);

#endif
