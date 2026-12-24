/* iron_compress_zlib.c: zlib's checksums and its deflate compressor
 * (src/vendor/zlib), compiled into a program that imports compress. The
 * decompressor is three more units (iron_compress_inflate.c, _inftrees.c,
 * _inffast.c): its sources each read a header that can be read once per
 * unit. See iron_compress_config.h. */
#include "iron_compress_config.h"
#include "zlib/adler32.c"
#include "zlib/crc32.c"
#include "zlib/zutil.c"
#include "zlib/trees.c"
#include "zlib/deflate.c"
