/* iron_compress_lz4.c: the lz4 library with its frame format and the
 * xxHash it checks frames with (src/vendor/lz4), compiled into a program
 * that imports compress. See iron_compress_config.h. */
#include "iron_compress_config.h"
#include "lz4/xxhash.c"
#include "lz4/lz4.c"
#include "lz4/lz4hc.c"
#include "lz4/lz4frame.c"
