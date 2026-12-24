/* iron_compress_config.h: how the vendored compression libraries are built
 * into a program that imports compress (src/vendor/zstd, lz4, zlib).
 *
 * Included first by each of the three library units and by iron_compress.c,
 * so that the headers are read with the same settings everywhere.
 *
 * The libraries are private to the Iron runtime. A program may also link a
 * zlib, zstd or lz4 of its own, or a shared library that uses the system's
 * (a foreign library given with -l): the system's must keep serving that
 * library. So zlib is built with its z_ prefix on every name, and on ELF
 * and Mach-O every symbol of the three is hidden, which keeps the dynamic
 * linker from resolving another library's calls to the copies here. */
#ifndef IRON_COMPRESS_CONFIG_H
#define IRON_COMPRESS_CONFIG_H

/* zlib: z_ in front of every public name, and without its file layer
 * (gz*) and its own allocator: iron_compress.c gives each stream the
 * allocation functions. */
#define Z_PREFIX 1
#define Z_SOLO 1

/* lz4 checks its frames with xxHash32; its copy has names of its own
 * (zstd carries another copy, under ZSTD_). */
#define XXH_NAMESPACE IRON_LZ4_

/* No exported symbol: nothing outside the program calls these. */
#define ZSTDLIB_VISIBLE
#define ZSTDLIB_HIDDEN
#define ZSTDERRORLIB_VISIBLE
#define ZSTDERRORLIB_HIDDEN
#define ZDICTLIB_VISIBLE
#define ZDICTLIB_HIDDEN
#define LZ4LIB_VISIBILITY
#define LZ4FLIB_VISIBILITY
#if defined(__GNUC__) && !defined(_WIN32)
/* The pragma hides what is declared after it, the functions of the C
 * library included: a hidden `malloc` does not link. So every system
 * header the three libraries read is read here first, with its usual
 * visibility (the include guards make the libraries' own includes of
 * them empty). A header missing from this list shows as a link error of
 * every program that imports compress, not as a wrong program. The
 * headers of compiler intrinsics declare no function of a library and
 * are not listed. zstd asks for _GNU_SOURCE before its first system
 * header (qsort_r), so it is asked for here. */
#if !defined(_GNU_SOURCE) && !defined(__ANDROID__)
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/times.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#pragma GCC visibility push(hidden)
#endif

#endif /* IRON_COMPRESS_CONFIG_H */
