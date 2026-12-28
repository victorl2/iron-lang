/* iron_compress.h: zstd, gzip and lz4 for src/stdlib/compress.iron.
 *
 * The functions compress.iron declares without a body (CompressNative).
 * Compiled, with the libraries of src/vendor (iron_compress_zstd.c,
 * iron_compress_lz4.c, iron_compress_zlib.c and the three inflate units),
 * only into a program that imports compress.
 *
 * `format` is 0 zstd, 1 gzip, 2 lz4 everywhere.
 *
 * Every function that can fail records why on the calling thread, and the
 * Iron side reads it at once with Iron_compressnative_status():
 *
 *   0  nothing failed
 *   1  the input ends inside an archive (an empty input too)
 *   2  the bytes are not what the format allows
 *   3  a checksum does not match
 *   4  the input does not start as this format does
 *   5  a valid archive this build does not read (..._detail() says which)
 *   6  the result is more than a String holds (..._limit() is the limit)
 *   7  no memory
 *   8  the file operation failed: the thread's last file error says how
 *   9  the reader or writer was closed (or the writer finished)
 *  10  read_line only: there is no line left
 *
 * Bad data is never a panic. A level outside the format's range and a
 * negative max_bytes are (iron_panic_compress_argument). */
#ifndef IRON_COMPRESS_H
#define IRON_COMPRESS_H

#include "runtime/iron_runtime.h"

#define IRON_COMPRESS_OK              0
#define IRON_COMPRESS_TRUNCATED       1
#define IRON_COMPRESS_CORRUPT         2
#define IRON_COMPRESS_BAD_CHECKSUM    3
#define IRON_COMPRESS_NOT_THIS_FORMAT 4
#define IRON_COMPRESS_UNSUPPORTED     5
#define IRON_COMPRESS_TOO_LARGE       6
#define IRON_COMPRESS_NO_MEMORY       7
#define IRON_COMPRESS_IO              8
#define IRON_COMPRESS_CLOSED          9
#define IRON_COMPRESS_NO_LINE         10

#define IRON_COMPRESS_ZSTD 0
#define IRON_COMPRESS_GZIP 1
#define IRON_COMPRESS_LZ4  2
#define IRON_COMPRESS_ZLIB 3

/* The most bytes a String holds, and so the most a whole-buffer result or
 * a line can be. */
#define IRON_COMPRESS_STRING_MAX ((size_t)4294967294u)

int64_t     Iron_compressnative_status(void);
Iron_String Iron_compressnative_detail(void);
int64_t     Iron_compressnative_limit(void);

/* Whole buffers. "" with a status on failure. */
Iron_String Iron_compressnative_compress(int64_t format, Iron_String data, int64_t level);
Iron_String Iron_compressnative_decompress(int64_t format, Iron_String data);

/* A reader over the open file (descriptor, stamp) of a FileHandle, from
 * its position on. The handle is never 0 for a reader that exists; with
 * no memory for one it is 0, and every operation on 0 reports status 7. */
int64_t     Iron_compressnative_reader_open(int64_t format, int64_t fd, int64_t stamp);
/* The next decoded bytes: `max_bytes` of them unless the data ends
 * first, "" at the end. A failure is reported by the call that meets it
 * when it has no byte to give, by the next call otherwise. */
Iron_String Iron_compressnative_reader_read(int64_t handle, int64_t max_bytes);
/* The next line without its ending ("\n" or "\r\n"); status 10 after the
 * last one. */
Iron_String Iron_compressnative_reader_line(int64_t handle);

/* A writer to the open file of a FileHandle. write and finish return a
 * status. finish ends the archive; after it (or close) the writer
 * reports status 9. */
int64_t     Iron_compressnative_writer_open(int64_t format, int64_t fd, int64_t stamp,
                                            int64_t level);
int64_t     Iron_compressnative_writer_write(int64_t handle, Iron_String data);
int64_t     Iron_compressnative_writer_finish(int64_t handle);

/* close: the reader or writer stops (status 9 from then on) and gives its
 * memory back; the handle stays valid to ask. free: the handle is gone
 * (the drop of the Iron object). Both do nothing for a handle that is
 * already gone. */
void        Iron_compressnative_close(int64_t handle);
void        Iron_compressnative_free(int64_t handle);
void Iron_compressnative_check_level(int64_t format, int64_t level);

#endif /* IRON_COMPRESS_H */
