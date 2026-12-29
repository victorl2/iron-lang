/* Single translation unit that provides the stb_ds implementation.
 * STB_DS_IMPLEMENTATION must be defined in exactly ONE .c file.
 * All other files that include stb_ds.h get only declarations.
 */
#include "runtime/iron_alloc_count.h"   /* what the runtime's tables take */
#define STB_DS_IMPLEMENTATION
#include "stb_ds.h"
