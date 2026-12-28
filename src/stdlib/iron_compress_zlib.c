/* iron_compress_zlib.c: zlib's checksums and its deflate compressor
 * (src/vendor/zlib), compiled into a program that imports compress. The
 * decompressor is three more units (iron_compress_inflate.c, _inftrees.c,
 * _inffast.c): its sources each read a header that can be read once per
 * unit. See iron_compress_config.h. */
#include "iron_compress_config.h"
#include "zlib/adler32.c"
/* zlib's crc32 under names of its own: iron_compress_crc.h defines the
 * functions that are called, and gives them what it does not do itself. */
#include "zlib/zutil.h"
uLong ZEXPORT z_table_crc32_z(uLong crc, const unsigned char FAR *buf, z_size_t len);
uLong ZEXPORT z_table_crc32(uLong crc, const unsigned char FAR *buf, uInt len);
#undef crc32
#undef crc32_z
#define crc32 z_table_crc32
#define crc32_z z_table_crc32_z
#include "zlib/crc32.c"
#undef crc32
#undef crc32_z
#define crc32 z_crc32
#define crc32_z z_crc32_z
#include "iron_compress_crc.h"
#include "zlib/zutil.c"
#include "zlib/trees.c"
#include "zlib/deflate.c"
