/* iron_compress.c: zstd, gzip and lz4 for src/stdlib/compress.iron.
 *
 * Three layers:
 *
 *   Dec   a decoder that pulls compressed bytes from memory or from an
 *         open file and gives decoded bytes on demand. It knows where one
 *         frame ends and the next begins, so concatenated frames and
 *         multi-member gzip are one stream, and it turns each library's
 *         failures into the statuses of iron_compress.h.
 *   Enc   the same for the other direction, to memory or to a file.
 *   slots readers and writers behind the handles compress.iron holds.
 *
 * Gzip on whole buffers goes around zlib for speed (#3279):
 * iron_compress_fast_inflate.h decodes what it can vouch for and leaves
 * everything else, every error included, to Dec;
 * iron_compress_fast_deflate.h encodes, with Enc for the case that there
 * is no memory for its tables.
 *
 * The libraries are those of src/vendor (see iron_compress_config.h). No
 * decoded byte is trusted to be in bounds by this file: every length the
 * libraries report is used as they report it, and they are the fuzzed
 * part (tests/fuzz/compress). What this file adds on top is bounded by
 * the buffer sizes it passes. */

#include "iron_compress_config.h"

#include "zstd/zstd.h"
#include "zstd/zstd_errors.h"
/* The error codes of lz4frame (LZ4F_getErrorCode) are in the part of its
 * header for programs that build it in. */
#define LZ4F_STATIC_LINKING_ONLY
#include "lz4/lz4frame.h"
#include "zlib/zlib.h"

/* Only the three libraries are hidden: the runtime and the functions of
 * this file keep the visibility every other part of the runtime has. */
#if defined(__GNUC__) && !defined(_WIN32)
#pragma GCC visibility pop
#endif

#include "iron_compress.h"
#include "runtime/iron_spin.h"

#include <limits.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "iron_compress_fast_inflate.h"
#include "iron_compress_fast_deflate.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
typedef SRWLOCK CzLock;
static void cz_lock_init(CzLock *l) { InitializeSRWLock(l); }
static void cz_lock_destroy(CzLock *l) { (void)l; }
static void cz_lock(CzLock *l) { AcquireSRWLockExclusive(l); }
static void cz_unlock(CzLock *l) { ReleaseSRWLockExclusive(l); }
#else
#include <pthread.h>
typedef pthread_mutex_t CzLock;
static void cz_lock_init(CzLock *l) { pthread_mutex_init(l, NULL); }
static void cz_lock_destroy(CzLock *l) { pthread_mutex_destroy(l); }
static void cz_lock(CzLock *l) { pthread_mutex_lock(l); }
static void cz_unlock(CzLock *l) { pthread_mutex_unlock(l); }
#endif

/* ── What the last call on this thread reported ─────────────────────────── */

#ifdef IRON_TASKS_VIRTUAL
typedef struct {
    int64_t     status;
    const char *detail;   /* IRON_COMPRESS_UNSUPPORTED: what is not read */
    int64_t     limit;    /* IRON_COMPRESS_TOO_LARGE */
} CzLast;
static IronTaskSlot cz_last_slot;
#define cz_last (*(CzLast *)iron_task_slot(&cz_last_slot, sizeof(CzLast)))
#else
static _Thread_local struct {
    int64_t     status;
    const char *detail;   /* IRON_COMPRESS_UNSUPPORTED: what is not read */
    int64_t     limit;    /* IRON_COMPRESS_TOO_LARGE */
} cz_last;
#endif

static void cz_report(int status, const char *detail) {
    cz_last.status = status;
    cz_last.detail = detail;
    cz_last.limit = status == IRON_COMPRESS_TOO_LARGE ? (int64_t)IRON_COMPRESS_STRING_MAX : 0;
}

int64_t Iron_compressnative_status(void) { return cz_last.status; }
int64_t Iron_compressnative_limit(void) { return cz_last.limit; }
Iron_String Iron_compressnative_detail(void) {
    const char *text = cz_last.detail ? cz_last.detail : "";
    return iron_string_from_cstr(text, strlen(text));
}

static Iron_String cz_empty(void) { return iron_string_from_cstr("", 0); }

/* The bytes as a String (binary: any byte, zero included). */
static Iron_String cz_string(const uint8_t *bytes, size_t len) {
    Iron_String out;
    char *p;
    iron_string_alloc_bytes(&out, len, &p);
    if (len) memcpy(p, bytes, len);
    iron_string_seal_bytes(&out, len);
    return out;
}

static const char *const k_format_type[] = { "Zstd", "Gzip", "Lz4", "Zlib" };

/* The levels each format takes, as the reference tools number them. */
static void cz_check_level(int64_t format, const char *operation, int64_t level) {
    static const int64_t high[] = { 22, 9, 12, 9 };
    if (level < 1 || level > high[format])
        iron_panic_compress_argument(k_format_type[format], operation, "level", level, 1,
                                     high[format]);
}

static bool cz_format_ok(int64_t format) {
    return format >= IRON_COMPRESS_ZSTD && format <= IRON_COMPRESS_ZLIB;
}

/* zlib is built without an allocator of its own (Z_SOLO). */
static voidpf cz_zalloc(voidpf opaque, uInt items, uInt size) {
    (void)opaque;
    return malloc((size_t)items * (size_t)size);
}
static void cz_zfree(voidpf opaque, voidpf address) {
    (void)opaque;
    free(address);
}

/* ── The file under a reader or a writer ─────────────────────────────────
 *
 * A file failure is kept as the runtime recorded it (kind, system error,
 * count), so that a later call on the same reader or writer reports the
 * same IOError: the Iron side builds it from the thread's last file error,
 * which cz_io_restore puts back. */
typedef struct {
    int64_t fd, stamp;
    int64_t code;
    int     sys_errno;
    int64_t count;
} CzFile;

static void cz_io_keep(CzFile *f) {
    f->code = Iron_filehandle__error_code();
    f->sys_errno = (int)Iron_filehandle__error_errno();
    f->count = Iron_filehandle__error_count();
}

static void cz_io_restore(const CzFile *f) {
    iron_io_error_set(f->code, f->sys_errno, f->count);
}

/* ── Dec ─────────────────────────────────────────────────────────────── */

#define CZ_IN_SIZE ((size_t)256 * 1024)

typedef struct {
    int      format;
    /* Compressed bytes not decoded yet: in[in_pos .. in_len). From memory
     * (`in` is the caller's, in_eof from the start) or read from `file`
     * into a buffer of CZ_IN_SIZE. */
    const uint8_t *in;
    uint8_t *in_buf;
    size_t   in_pos, in_len;
    bool     in_eof;
    bool     from_file;
    CzFile   file;
    /* A reader that waits on a pipe gives what it has instead of reading
     * on for a full piece (read_line). */
    bool     lazy;
    bool     in_frame;    /* the library is inside a frame */
    bool     seen_frame;  /* a frame was begun since the start */
    bool     padding;     /* gzip: zero bytes after the last member were passed */
    int      status;      /* sticky: IRON_COMPRESS_OK while there is more,
                             then CZ_END or the failure */
    const char *detail;
    ZSTD_DCtx *zd;
    LZ4F_dctx *ld;
    z_stream   zs;
    bool       zs_ready;
} Dec;

/* Internal: every frame is decoded and the input is at its end. */
#define CZ_END (-1)

static void dec_init_memory(Dec *d, int format, const uint8_t *data, size_t len) {
    memset(d, 0, sizeof(*d));
    d->format = format;
    d->in = data;
    d->in_len = len;
    d->in_eof = true;
}

static void dec_init_file(Dec *d, int format, int64_t fd, int64_t stamp) {
    memset(d, 0, sizeof(*d));
    d->format = format;
    d->from_file = true;
    d->file.fd = fd;
    d->file.stamp = stamp;
}

static void dec_release(Dec *d) {
    if (d->zd) ZSTD_freeDCtx(d->zd);
    if (d->ld) LZ4F_freeDecompressionContext(d->ld);
    if (d->zs_ready) inflateEnd(&d->zs);
    free(d->in_buf);
    d->zd = NULL;
    d->ld = NULL;
    d->zs_ready = false;
    d->in_buf = NULL;
    d->in = NULL;
    d->in_pos = d->in_len = 0;
}

static int dec_fail(Dec *d, int status, const char *detail) {
    d->status = status;
    d->detail = detail;
    return status;
}

/* Reads more of the file behind what is left of the input. */
static int dec_fill(Dec *d) {
    if (!d->in_buf) {
        d->in_buf = (uint8_t *)malloc(CZ_IN_SIZE);
        if (!d->in_buf) return dec_fail(d, IRON_COMPRESS_NO_MEMORY, NULL);
        d->in = d->in_buf;
    }
    size_t left = d->in_len - d->in_pos;
    if (d->in_pos > 0) {
        if (left) memmove(d->in_buf, d->in_buf + d->in_pos, left);
        d->in_pos = 0;
        d->in_len = left;
    }
    size_t room = CZ_IN_SIZE - d->in_len;
    if (room == 0) return IRON_COMPRESS_OK;
    Iron_String piece = Iron_filehandle__read(d->file.fd, d->file.stamp, (int64_t)room);
    if (Iron_filehandle__error_code() != 0) {
        cz_io_keep(&d->file);
        iron_string_release(&piece);
        return dec_fail(d, IRON_COMPRESS_IO, NULL);
    }
    size_t got = iron_string_byte_len(&piece);
    if (got > room) got = room;   /* cannot happen: the read was asked for `room` */
    if (got == 0) {
        d->in_eof = true;
    } else {
        memcpy(d->in_buf + d->in_len, iron_string_cstr(&piece), got);
        d->in_len += got;
    }
    iron_string_release(&piece);
    return IRON_COMPRESS_OK;
}

/* What the bytes at a frame boundary start: 1 a frame of the format (or a
 * skippable frame, which zstd and lz4 share), 0 something else, -1 too
 * few bytes to tell and those there are could start one. */
static int dec_magic(int format, const uint8_t *p, size_t n) {
    static const uint8_t zstd_magic[4] = { 0x28, 0xB5, 0x2F, 0xFD };
    static const uint8_t lz4_magic[4]  = { 0x04, 0x22, 0x4D, 0x18 };
    static const uint8_t skip_tail[3]  = { 0x2A, 0x4D, 0x18 };
    static const uint8_t gzip_magic[2] = { 0x1F, 0x8B };
    if (format == IRON_COMPRESS_GZIP) {
        size_t have = n < 2 ? n : 2;
        if (memcmp(p, gzip_magic, have) != 0) return 0;
        return have == 2 ? 1 : -1;
    }
    if (format == IRON_COMPRESS_ZLIB) {
        /* Deflate, a window of at most 32 KiB, and the two bytes as one
         * number a multiple of 31 (RFC 1950). */
        if ((p[0] & 0x0F) != Z_DEFLATED || p[0] >> 4 > MAX_WBITS - 8) return 0;
        if (n < 2) return -1;
        return (((unsigned)p[0] << 8) | p[1]) % 31 == 0 ? 1 : 0;
    }
    const uint8_t *magic = format == IRON_COMPRESS_ZSTD ? zstd_magic : lz4_magic;
    size_t have = n < 4 ? n : 4;
    bool frame = memcmp(p, magic, have) == 0;
    bool skippable = (p[0] & 0xF0) == 0x50 && (have < 2 || memcmp(p + 1, skip_tail, have - 1) == 0);
    if (!frame && !skippable) return 0;
    return have == 4 ? 1 : -1;
}

static int dec_zstd_error(Dec *d, size_t result) {
    /* (as an int: the libraries' other codes are all the default) */
    switch ((int)ZSTD_getErrorCode(result)) {
    case ZSTD_error_checksum_wrong:
        return dec_fail(d, IRON_COMPRESS_BAD_CHECKSUM, NULL);
    case ZSTD_error_memory_allocation:
        return dec_fail(d, IRON_COMPRESS_NO_MEMORY, NULL);
    case ZSTD_error_frameParameter_windowTooLarge:
        return dec_fail(d, IRON_COMPRESS_UNSUPPORTED, "a zstd window larger than 128 MiB");
    case ZSTD_error_dictionary_wrong:
        return dec_fail(d, IRON_COMPRESS_UNSUPPORTED, "a zstd frame that needs a dictionary");
    case ZSTD_error_version_unsupported:
    case ZSTD_error_frameParameter_unsupported:
        return dec_fail(d, IRON_COMPRESS_UNSUPPORTED, "a zstd frame of an unsupported version");
    default:
        return dec_fail(d, IRON_COMPRESS_CORRUPT, NULL);
    }
}

static int dec_lz4_error(Dec *d, size_t result) {
    switch ((int)LZ4F_getErrorCode(result)) {
    case LZ4F_ERROR_blockChecksum_invalid:
    case LZ4F_ERROR_headerChecksum_invalid:
    case LZ4F_ERROR_contentChecksum_invalid:
        return dec_fail(d, IRON_COMPRESS_BAD_CHECKSUM, NULL);
    case LZ4F_ERROR_allocation_failed:
        return dec_fail(d, IRON_COMPRESS_NO_MEMORY, NULL);
    case LZ4F_ERROR_headerVersion_wrong:
        return dec_fail(d, IRON_COMPRESS_UNSUPPORTED, "an lz4 frame of an unsupported version");
    default:
        return dec_fail(d, IRON_COMPRESS_CORRUPT, NULL);
    }
}

static int dec_gzip_error(Dec *d, int result) {
    if (result == Z_MEM_ERROR) return dec_fail(d, IRON_COMPRESS_NO_MEMORY, NULL);
    if (result == Z_NEED_DICT)
        return dec_fail(d, IRON_COMPRESS_UNSUPPORTED, "a zlib stream that needs a dictionary");
    /* zlib tells a wrong checksum from other bad data only by its text.
     * The two texts are pinned by tests/integration/compress (a member
     * with a changed CRC, one with a changed length). */
    const char *msg = d->zs.msg;
    if (result == Z_DATA_ERROR && msg &&
        (strcmp(msg, "incorrect data check") == 0 || strcmp(msg, "incorrect length check") == 0 ||
         strcmp(msg, "header crc mismatch") == 0))
        return dec_fail(d, IRON_COMPRESS_BAD_CHECKSUM, NULL);
    return dec_fail(d, IRON_COMPRESS_CORRUPT, NULL);
}

/* The decoder of the format, made at the first frame. */
static int dec_ready(Dec *d) {
    switch (d->format) {
    case IRON_COMPRESS_ZSTD:
        if (!d->zd) {
            d->zd = ZSTD_createDCtx();
            if (!d->zd) return dec_fail(d, IRON_COMPRESS_NO_MEMORY, NULL);
        }
        return IRON_COMPRESS_OK;
    case IRON_COMPRESS_LZ4:
        if (!d->ld) {
            if (LZ4F_isError(LZ4F_createDecompressionContext(&d->ld, LZ4F_VERSION))) {
                d->ld = NULL;
                return dec_fail(d, IRON_COMPRESS_NO_MEMORY, NULL);
            }
        }
        return IRON_COMPRESS_OK;
    default:
        if (!d->zs_ready) {
            memset(&d->zs, 0, sizeof(d->zs));
            d->zs.zalloc = cz_zalloc;
            d->zs.zfree = cz_zfree;
            /* 16: a gzip wrapper and nothing else; without it a zlib one. */
            int wrapper = d->format == IRON_COMPRESS_GZIP ? 16 : 0;
            if (inflateInit2(&d->zs, wrapper + MAX_WBITS) != Z_OK)
                return dec_fail(d, IRON_COMPRESS_NO_MEMORY, NULL);
            d->zs_ready = true;
        } else if (inflateReset(&d->zs) != Z_OK) {
            return dec_fail(d, IRON_COMPRESS_CORRUPT, NULL);
        }
        return IRON_COMPRESS_OK;
    }
}

/* One call of the library: `used` input bytes became `made` output bytes,
 * and `done` when the frame ended with them. */
static int dec_call(Dec *d, const uint8_t *src, size_t avail, uint8_t *dst, size_t cap,
                    size_t *used, size_t *made, bool *done) {
    *used = *made = 0;
    *done = false;
    switch (d->format) {
    case IRON_COMPRESS_ZSTD: {
        ZSTD_inBuffer in = { src, avail, 0 };
        ZSTD_outBuffer out = { dst, cap, 0 };
        size_t result = ZSTD_decompressStream(d->zd, &out, &in);
        if (ZSTD_isError(result)) return dec_zstd_error(d, result);
        *used = in.pos;
        *made = out.pos;
        *done = result == 0;
        return IRON_COMPRESS_OK;
    }
    case IRON_COMPRESS_LZ4: {
        size_t src_size = avail, dst_size = cap;
        size_t result = LZ4F_decompress(d->ld, dst, &dst_size, src, &src_size, NULL);
        if (LZ4F_isError(result)) return dec_lz4_error(d, result);
        *used = src_size;
        *made = dst_size;
        *done = result == 0;
        return IRON_COMPRESS_OK;
    }
    default: {
        uInt give = avail > (size_t)UINT_MAX ? UINT_MAX : (uInt)avail;
        uInt room = cap > (size_t)UINT_MAX ? UINT_MAX : (uInt)cap;
        d->zs.next_in = (z_const Bytef *)src;
        d->zs.avail_in = give;
        d->zs.next_out = dst;
        d->zs.avail_out = room;
        int result = inflate(&d->zs, Z_NO_FLUSH);
        *used = (size_t)(give - d->zs.avail_in);
        *made = (size_t)(room - d->zs.avail_out);
        d->zs.next_in = NULL;
        d->zs.next_out = NULL;
        if (result == Z_STREAM_END) {
            *done = true;
            return IRON_COMPRESS_OK;
        }
        /* Z_BUF_ERROR: nothing could be done with what was given. */
        if (result == Z_OK || result == Z_BUF_ERROR) return IRON_COMPRESS_OK;
        return dec_gzip_error(d, result);
    }
    }
}

/* Decodes into dst[0 .. cap): `*produced` bytes, which is `cap` unless the
 * data ends or fails first (or, for a lazy decoder, the file must be read
 * again). Returns IRON_COMPRESS_OK while there may be more, CZ_END once
 * every frame is decoded, or the failure. With bytes produced the return
 * is still the state reached, which is kept: the caller gives the bytes
 * first and the next call returns the state again. */
static int dec_decode(Dec *d, uint8_t *dst, size_t cap, size_t *produced) {
    *produced = 0;
    if (d->status) return d->status;
    while (*produced < cap) {
        size_t avail = d->in_len - d->in_pos;
        if (!d->in_frame) {
            if (avail < 4 && !d->in_eof) {
                if (d->lazy && *produced > 0) return IRON_COMPRESS_OK;
                if (dec_fill(d)) return d->status;
                continue;
            }
            if (avail == 0)
                return dec_fail(d, d->seen_frame ? CZ_END : IRON_COMPRESS_TRUNCATED, NULL);
            if (d->format == IRON_COMPRESS_GZIP && d->seen_frame && d->in[d->in_pos] == 0) {
                /* Zero bytes after the last member, to the end of the
                 * input: the padding of a file written in blocks, which
                 * the gzip tool reads past without a word. Anything else
                 * after a zero is not gzip. */
                while (d->in_pos < d->in_len && d->in[d->in_pos] == 0) d->in_pos++;
                if (d->in_pos < d->in_len) return dec_fail(d, IRON_COMPRESS_CORRUPT, NULL);
                if (d->in_eof) return dec_fail(d, CZ_END, NULL);
                if (d->lazy && *produced > 0) return IRON_COMPRESS_OK;
                if (dec_fill(d)) return d->status;
                if (d->in_pos == d->in_len && d->in_eof) return dec_fail(d, CZ_END, NULL);
                d->padding = true;
                continue;
            }
            /* A zlib stream has no successor: its users keep one value in it. */
            if (d->padding || (d->format == IRON_COMPRESS_ZLIB && d->seen_frame))
                return dec_fail(d, IRON_COMPRESS_CORRUPT, NULL);
            int starts = dec_magic(d->format, d->in + d->in_pos, avail);
            if (starts < 0) return dec_fail(d, IRON_COMPRESS_TRUNCATED, NULL);
            if (starts == 0)
                return dec_fail(d, d->seen_frame ? IRON_COMPRESS_CORRUPT
                                                 : IRON_COMPRESS_NOT_THIS_FORMAT, NULL);
            if (dec_ready(d)) return d->status;
            d->in_frame = true;
            d->seen_frame = true;
        }
        size_t used, made;
        bool done;
        if (dec_call(d, d->in + d->in_pos, avail, dst + *produced, cap - *produced, &used, &made,
                     &done))
            return d->status;
        /* The libraries report within what they were given; a count
         * outside it would be their bug, and is not followed. */
        if (used > avail || made > cap - *produced) return dec_fail(d, IRON_COMPRESS_CORRUPT, NULL);
        d->in_pos += used;
        *produced += made;
        if (done) {
            d->in_frame = false;
            continue;
        }
        if (used == 0 && made == 0) {
            /* The library has nothing to do with what it holds. */
            if (avail > 0) return dec_fail(d, IRON_COMPRESS_CORRUPT, NULL);
            if (d->in_eof) return dec_fail(d, IRON_COMPRESS_TRUNCATED, NULL);
            if (d->lazy && *produced > 0) return IRON_COMPRESS_OK;
            if (dec_fill(d)) return d->status;
            if (d->in_eof && d->in_len == d->in_pos)
                return dec_fail(d, IRON_COMPRESS_TRUNCATED, NULL);
        } else if (d->in_pos == d->in_len && !d->in_eof && made == 0) {
            if (d->lazy && *produced > 0) return IRON_COMPRESS_OK;
            if (dec_fill(d)) return d->status;
        }
    }
    return IRON_COMPRESS_OK;
}

/* Reports a decoder's failure to the Iron side. */
static void dec_report(const Dec *d) {
    if (d->status == IRON_COMPRESS_IO) cz_io_restore(&d->file);
    cz_report(d->status, d->detail);
}

/* ── A buffer that grows ─────────────────────────────────────────────── */

typedef struct {
    uint8_t *data;
    size_t   len, cap;
} CzBuf;

/* Room for `more` bytes behind the content. IRON_COMPRESS_TOO_LARGE when
 * that is more than a String holds. */
static int buf_reserve(CzBuf *b, size_t more) {
    if (more > IRON_COMPRESS_STRING_MAX - b->len) return IRON_COMPRESS_TOO_LARGE;
    size_t need = b->len + more;
    if (need <= b->cap) return IRON_COMPRESS_OK;
    size_t cap = b->cap ? b->cap : 65536;
    while (cap < need) cap = cap > IRON_COMPRESS_STRING_MAX / 2 ? IRON_COMPRESS_STRING_MAX : cap * 2;
    uint8_t *grown = (uint8_t *)realloc(b->data, cap);
    if (!grown) return IRON_COMPRESS_NO_MEMORY;
    b->data = grown;
    b->cap = cap;
    return IRON_COMPRESS_OK;
}

/* ── Enc ─────────────────────────────────────────────────────────────── */

/* Input is handed to lz4 in pieces of this size, so that the room its
 * output needs is known when the writer is made. */
#define CZ_LZ4_PIECE ((size_t)256 * 1024)

typedef struct {
    int      format;
    int      level;
    bool     to_file;
    CzFile   file;
    CzBuf    result;       /* to memory */
    uint8_t *work;         /* compressed bytes on their way out */
    size_t   work_cap;
    int      status;       /* sticky */
    bool     begun;        /* lz4: the frame header is out */
    ZSTD_CCtx *zc;
    LZ4F_cctx *lc;
    LZ4F_preferences_t lz4_prefs;
    z_stream   zs;
    bool       zs_ready;
    gz_header  gz_head;
} Enc;

static void enc_release(Enc *e) {
    if (e->zc) ZSTD_freeCCtx(e->zc);
    if (e->lc) LZ4F_freeCompressionContext(e->lc);
    if (e->zs_ready) deflateEnd(&e->zs);
    free(e->work);
    free(e->result.data);
    e->zc = NULL;
    e->lc = NULL;
    e->zs_ready = false;
    e->work = NULL;
    e->result.data = NULL;
    e->result.len = e->result.cap = 0;
}

/* Makes the compressor. `pledged` is the whole input's size when it is
 * known (a whole buffer), which zstd writes in the frame header as the
 * zstd tool does for a file; -1 otherwise. */
static int enc_init(Enc *e, int format, int level, int64_t pledged) {
    memset(e, 0, sizeof(*e));
    e->format = format;
    e->level = level;
    switch (format) {
    case IRON_COMPRESS_ZSTD:
        e->zc = ZSTD_createCCtx();
        if (!e->zc) return e->status = IRON_COMPRESS_NO_MEMORY;
        if (ZSTD_isError(ZSTD_CCtx_setParameter(e->zc, ZSTD_c_compressionLevel, level)) ||
            ZSTD_isError(ZSTD_CCtx_setParameter(e->zc, ZSTD_c_checksumFlag, 1)) ||
            (pledged >= 0 &&
             ZSTD_isError(ZSTD_CCtx_setPledgedSrcSize(e->zc, (unsigned long long)pledged))))
            return e->status = IRON_COMPRESS_NO_MEMORY;
        e->work_cap = ZSTD_CStreamOutSize();
        break;
    case IRON_COMPRESS_LZ4: {
        if (LZ4F_isError(LZ4F_createCompressionContext(&e->lc, LZ4F_VERSION))) {
            e->lc = NULL;
            return e->status = IRON_COMPRESS_NO_MEMORY;
        }
        memset(&e->lz4_prefs, 0, sizeof(e->lz4_prefs));
        e->lz4_prefs.frameInfo.blockSizeID = LZ4F_max4MB;
        e->lz4_prefs.frameInfo.blockMode = LZ4F_blockLinked;
        e->lz4_prefs.frameInfo.contentChecksumFlag = LZ4F_contentChecksumEnabled;
        e->lz4_prefs.compressionLevel = level;
        e->work_cap = LZ4F_compressBound(CZ_LZ4_PIECE, &e->lz4_prefs);
        if (e->work_cap < LZ4F_HEADER_SIZE_MAX) e->work_cap = LZ4F_HEADER_SIZE_MAX;
        break;
    }
    default:
        e->zs.zalloc = cz_zalloc;
        e->zs.zfree = cz_zfree;
        /* 16: a gzip wrapper; without it a zlib one. */
        if (deflateInit2(&e->zs, level, Z_DEFLATED,
                         (format == IRON_COMPRESS_GZIP ? 16 : 0) + MAX_WBITS, 8,
                         Z_DEFAULT_STRATEGY) != Z_OK)
            return e->status = IRON_COMPRESS_NO_MEMORY;
        e->zs_ready = true;
        e->work_cap = 65536;
        if (format == IRON_COMPRESS_ZLIB) break;
        /* No name, no time, and "unknown" as the system: the same input
         * gives the same bytes on every platform. */
        memset(&e->gz_head, 0, sizeof(e->gz_head));
        e->gz_head.os = 255;
        if (deflateSetHeader(&e->zs, &e->gz_head) != Z_OK)
            return e->status = IRON_COMPRESS_NO_MEMORY;
        break;
    }
    e->work = (uint8_t *)malloc(e->work_cap);
    if (!e->work) return e->status = IRON_COMPRESS_NO_MEMORY;
    return IRON_COMPRESS_OK;
}

/* The first `n` bytes of the work buffer leave: to the result or to the
 * file. */
static int enc_emit(Enc *e, size_t n) {
    if (n == 0) return IRON_COMPRESS_OK;
    if (!e->to_file) {
        int grown = buf_reserve(&e->result, n);
        if (grown) return e->status = grown;
        memcpy(e->result.data + e->result.len, e->work, n);
        e->result.len += n;
        return IRON_COMPRESS_OK;
    }
    Iron_String piece = cz_string(e->work, n);
    int64_t failed = Iron_filehandle__write(e->file.fd, e->file.stamp, piece);
    if (failed != 0) cz_io_keep(&e->file);
    iron_string_release(&piece);
    return failed != 0 ? (e->status = IRON_COMPRESS_IO) : IRON_COMPRESS_OK;
}

static int enc_lz4_begin(Enc *e) {
    if (e->begun) return IRON_COMPRESS_OK;
    size_t n = LZ4F_compressBegin(e->lc, e->work, e->work_cap, &e->lz4_prefs);
    if (LZ4F_isError(n)) return e->status = IRON_COMPRESS_NO_MEMORY;
    e->begun = true;
    return enc_emit(e, n);
}

/* A compressor that fails on valid input has no memory or is broken:
 * there is no input it may refuse. */
static int enc_write(Enc *e, const uint8_t *data, size_t len) {
    if (e->status) return e->status;
    switch (e->format) {
    case IRON_COMPRESS_ZSTD: {
        ZSTD_inBuffer in = { data, len, 0 };
        while (in.pos < in.size) {
            ZSTD_outBuffer out = { e->work, e->work_cap, 0 };
            size_t result = ZSTD_compressStream2(e->zc, &out, &in, ZSTD_e_continue);
            if (ZSTD_isError(result)) return e->status = IRON_COMPRESS_NO_MEMORY;
            if (enc_emit(e, out.pos)) return e->status;
        }
        return IRON_COMPRESS_OK;
    }
    case IRON_COMPRESS_LZ4: {
        if (enc_lz4_begin(e)) return e->status;
        size_t at = 0;
        while (at < len) {
            size_t piece = len - at < CZ_LZ4_PIECE ? len - at : CZ_LZ4_PIECE;
            size_t n = LZ4F_compressUpdate(e->lc, e->work, e->work_cap, data + at, piece, NULL);
            if (LZ4F_isError(n)) return e->status = IRON_COMPRESS_NO_MEMORY;
            if (enc_emit(e, n)) return e->status;
            at += piece;
        }
        return IRON_COMPRESS_OK;
    }
    default: {
        size_t at = 0;
        while (at < len) {
            size_t piece = len - at < ((size_t)1 << 30) ? len - at : ((size_t)1 << 30);
            e->zs.next_in = (z_const Bytef *)(data + at);
            e->zs.avail_in = (uInt)piece;
            do {
                e->zs.next_out = e->work;
                e->zs.avail_out = (uInt)e->work_cap;
                int result = deflate(&e->zs, Z_NO_FLUSH);
                if (result != Z_OK && result != Z_BUF_ERROR) {
                    e->zs.next_in = NULL;
                    return e->status = IRON_COMPRESS_NO_MEMORY;
                }
                if (enc_emit(e, e->work_cap - e->zs.avail_out)) {
                    e->zs.next_in = NULL;
                    return e->status;
                }
            } while (e->zs.avail_out == 0 || e->zs.avail_in > 0);
            e->zs.next_in = NULL;
            at += piece;
        }
        return IRON_COMPRESS_OK;
    }
    }
}

/* Ends the frame: everything given so far is out, with the end mark and
 * the checksum. */
static int enc_finish(Enc *e) {
    if (e->status) return e->status;
    switch (e->format) {
    case IRON_COMPRESS_ZSTD: {
        ZSTD_inBuffer in = { NULL, 0, 0 };
        for (;;) {
            ZSTD_outBuffer out = { e->work, e->work_cap, 0 };
            size_t left = ZSTD_compressStream2(e->zc, &out, &in, ZSTD_e_end);
            if (ZSTD_isError(left)) return e->status = IRON_COMPRESS_NO_MEMORY;
            if (enc_emit(e, out.pos)) return e->status;
            if (left == 0) return IRON_COMPRESS_OK;
        }
    }
    case IRON_COMPRESS_LZ4: {
        if (enc_lz4_begin(e)) return e->status;
        size_t n = LZ4F_compressEnd(e->lc, e->work, e->work_cap, NULL);
        if (LZ4F_isError(n)) return e->status = IRON_COMPRESS_NO_MEMORY;
        return enc_emit(e, n);
    }
    default:
        e->zs.next_in = NULL;
        e->zs.avail_in = 0;
        for (;;) {
            e->zs.next_out = e->work;
            e->zs.avail_out = (uInt)e->work_cap;
            int result = deflate(&e->zs, Z_FINISH);
            if (result != Z_OK && result != Z_BUF_ERROR && result != Z_STREAM_END)
                return e->status = IRON_COMPRESS_NO_MEMORY;
            if (enc_emit(e, e->work_cap - e->zs.avail_out)) return e->status;
            if (result == Z_STREAM_END) return IRON_COMPRESS_OK;
        }
    }
}

static void enc_report(const Enc *e) {
    if (e->status == IRON_COMPRESS_IO) cz_io_restore(&e->file);
    cz_report(e->status, NULL);
}

/* ── Whole buffers ───────────────────────────────────────────────────── */

void Iron_compressnative_check_level(int64_t format, int64_t level) {
    if (cz_format_ok(format)) cz_check_level(format, "compress_into", level);
}

#ifdef CZ_FAST_DEFLATE
/* The whole of `in` as one gzip member or zlib stream. False without memory:
 * Enc then tries with less, and reports it if there is not enough either. */
static bool cz_deflate_whole(int64_t format, const uint8_t *in, size_t len, int level,
                             Iron_String *out) {
    /* The headers zlib writes for enc_init's settings. gzip: no name, no
     * time, an unknown system, and whether the level is the fastest or the
     * best. zlib: a window of 32 KiB and the level in four steps. */
    const uint8_t gzip_head[10] = { 0x1F, 0x8B, Z_DEFLATED, 0, 0, 0, 0, 0,
                                    level == 9 ? 2 : level == 1 ? 4 : 0, 255 };
    const uint8_t zlib_head[2] = { 0x78, level < 2 ? 0x01 : level < 6 ? 0x5E
                                         : level == 6 ? 0x9C : 0xDA };
    bool gzip = format == IRON_COMPRESS_GZIP;
    size_t head = gzip ? sizeof(gzip_head) : sizeof(zlib_head);
    uint8_t *work = (uint8_t *)malloc(head + cz_deflate_bound(len) + 8);
    if (!work) return false;
    memcpy(work, gzip ? gzip_head : zlib_head, head);
    uint8_t *end = cz_deflate(in, len, level, work + head);
    if (!end) {
        free(work);
        return false;
    }
    if (gzip) {
        uint32_t tail[2] = { (uint32_t)crc32_z(crc32_z(0, NULL, 0), in, len), (uint32_t)len };
        memcpy(end, tail, 8);
        end += 8;
    } else {
        uint32_t sum = (uint32_t)adler32_z(adler32_z(0, NULL, 0), in, len);
        for (int shift = 24; shift >= 0; shift -= 8) *end++ = (uint8_t)(sum >> shift);
    }
    size_t size = (size_t)(end - work);
    if (size > IRON_COMPRESS_STRING_MAX) {
        cz_report(IRON_COMPRESS_TOO_LARGE, NULL);
        *out = cz_empty();
    } else {
        cz_report(IRON_COMPRESS_OK, NULL);
        *out = cz_string(work, size);
    }
    free(work);
    return true;
}
#endif /* CZ_FAST_DEFLATE */

Iron_String Iron_compressnative_compress(int64_t format, Iron_String data, int64_t level) {
    if (!cz_format_ok(format)) {
        cz_report(IRON_COMPRESS_UNSUPPORTED, "an unknown format");
        return cz_empty();
    }
    cz_check_level(format, "compress", level);
    const uint8_t *bytes = (const uint8_t *)iron_string_cstr(&data);
    size_t len = iron_string_byte_len(&data);
#ifdef CZ_FAST_DEFLATE
    if (format == IRON_COMPRESS_GZIP || format == IRON_COMPRESS_ZLIB) {
        Iron_String whole;
        if (cz_deflate_whole(format, bytes, len, (int)level, &whole)) return whole;
    }
#endif
    Enc e;
    if (enc_init(&e, (int)format, (int)level, (int64_t)len) || enc_write(&e, bytes, len) ||
        enc_finish(&e)) {
        enc_report(&e);
        enc_release(&e);
        return cz_empty();
    }
    Iron_String out = cz_string(e.result.data, e.result.len);
    enc_release(&e);
    cz_report(IRON_COMPRESS_OK, NULL);
    return out;
}

#ifdef CZ_FAST_INFLATE
/* The length of the gzip header at p, or 0 for one that is left to zlib:
 * cut short, of another method, with a checksum of its own or flags
 * nobody defined. */
static size_t cz_gzip_header(const uint8_t *p, size_t len) {
    enum { FHCRC = 2, FEXTRA = 4, FNAME = 8, FCOMMENT = 16 };
    if (len < 10 || p[0] != 0x1F || p[1] != 0x8B || p[2] != Z_DEFLATED) return 0;
    unsigned flags = p[3];
    if (flags & (0xE0 | FHCRC)) return 0;
    size_t at = 10;
    if (flags & FEXTRA) {
        if (len - at < 2) return 0;
        size_t extra = (size_t)p[at] | (size_t)p[at + 1] << 8;
        at += 2;
        if (len - at < extra) return 0;
        at += extra;
    }
    for (unsigned text = (flags & FNAME ? 1 : 0) + (flags & FCOMMENT ? 1 : 0); text; text--) {
        const uint8_t *zero = (const uint8_t *)memchr(p + at, 0, len - at);
        if (!zero) return 0;
        at = (size_t)(zero - p) + 1;
    }
    return at;
}

static uint32_t cz_le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint32_t cz_be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

/* The length of the zlib header at p, or 0 for one that is left to zlib. */
static size_t cz_zlib_header(const uint8_t *p) {
    bool plain = dec_magic(IRON_COMPRESS_ZLIB, p, 2) == 1 && !(p[1] & 0x20);
    return plain ? 2 : 0;
}

/* Every member of the archive with the decoder for whole buffers. False,
 * with nothing in `*out`, when it does not take the archive for good to
 * the last byte: Dec then reads it from the start and says what is wrong,
 * if anything is. */
static bool cz_inflate_whole(int64_t format, const uint8_t *in, size_t len, Iron_String *out) {
    bool gzip = format == IRON_COMPRESS_GZIP;
    if (len < (gzip ? 18 : 8)) return false;
    /* An archive of one member ends with the length of its data, and then
     * the result is decoded in place. A length that would take much memory
     * is believed only of an archive that is large itself. */
    size_t likely = len > ((size_t)16 << 20) ? (size_t)64 << 20 : len * 4;
    size_t cap = gzip ? cz_le32(in + len - 4) : likely;
    if (cap > IRON_COMPRESS_STRING_MAX || (cap >> 5 > len && cap > ((size_t)16 << 20))) cap = likely;
    CzInflate *z = (CzInflate *)malloc(sizeof(*z));
    if (!z) return false;
    Iron_String result;
    char *bytes;
    iron_string_alloc_bytes(&result, cap, &bytes);
    size_t at = 0, made = 0;
    bool good = false;
    while (at < len) {
        if (at > 0 && in[at] == 0) {
            /* Padding, to the end of the input. */
            while (at < len && in[at] == 0) at++;
            good = at == len;
            goto end;
        }
        size_t head = gzip ? cz_gzip_header(in + at, len - at) : cz_zlib_header(in);
        if (!head) goto end;
        size_t member = made;
        cz_inflate_start(z, in + at + head, len - at - head, (uint8_t *)bytes + made,
                         gzip ? crc32_z : adler32_z);
        for (;;) {
            uint8_t *base = (uint8_t *)bytes, *dst = base + made;
            CzFast state = cz_inflate_run(z, base + member, &dst, base + cap);
            made = (size_t)(dst - base);
            if (state == CZ_FAST_DONE) break;
            if (state == CZ_FAST_REFUSED || cap == IRON_COMPRESS_STRING_MAX) goto end;
            cap = cap > IRON_COMPRESS_STRING_MAX / 2 ? IRON_COMPRESS_STRING_MAX : cap * 2;
            if (cap < likely) cap = likely;
            size_t summed = (size_t)(z->summed - base);
            Iron_String wider;
            iron_string_alloc_bytes(&wider, cap, &bytes);
            memcpy(bytes, base, made);
            iron_string_release(&result);
            result = wider;
            z->summed = (const uint8_t *)bytes + summed;
        }
        const uint8_t *tail = cz_inflate_end(z);
        if (!gzip) {
            /* One stream, to the last byte of the input. */
            good = in + len - tail == 4 && cz_be32(tail) == (uint32_t)z->check;
            goto end;
        }
        if (in + len - tail < 8 || cz_le32(tail) != (uint32_t)z->check ||
            cz_le32(tail + 4) != (uint32_t)(made - member))
            goto end;
        at = (size_t)(tail - in) + 8;
    }
    good = true;
end:
    free(z);
    if (!good) {
        iron_string_release(&result);
        return false;
    }
    if (made == cap) {
        iron_string_seal_bytes(&result, made);
        *out = result;
    } else {
        /* No spare memory in a String that may live long. */
        *out = cz_string((const uint8_t *)bytes, made);
        iron_string_release(&result);
    }
    return true;
}
#endif /* CZ_FAST_INFLATE */

Iron_String Iron_compressnative_decompress(int64_t format, Iron_String data) {
    if (!cz_format_ok(format)) {
        cz_report(IRON_COMPRESS_UNSUPPORTED, "an unknown format");
        return cz_empty();
    }
#ifdef CZ_FAST_INFLATE
    if (format == IRON_COMPRESS_GZIP || format == IRON_COMPRESS_ZLIB) {
        Iron_String whole;
        if (cz_inflate_whole(format, (const uint8_t *)iron_string_cstr(&data),
                             iron_string_byte_len(&data), &whole)) {
            cz_report(IRON_COMPRESS_OK, NULL);
            return whole;
        }
    }
#endif
    Dec d;
    dec_init_memory(&d, (int)format, (const uint8_t *)iron_string_cstr(&data),
                    iron_string_byte_len(&data));
    CzBuf out = { NULL, 0, 0 };
    int state = IRON_COMPRESS_OK;
    /* The first room is a guess from the input's size; the buffer doubles
     * from there. */
    size_t first = iron_string_byte_len(&data);
    first = first > ((size_t)16 << 20) ? (size_t)64 << 20 : first * 4;
    if (first < 65536) first = 65536;
    while (state == IRON_COMPRESS_OK) {
        /* Room for one more byte than a String holds is never asked for:
         * a result that long ends as TOO_LARGE here. */
        size_t more = out.cap > out.len ? out.cap - out.len : out.cap ? out.cap : first;
        if (out.len == IRON_COMPRESS_STRING_MAX) {
            /* Full to the limit: only the end of the data is still fine. */
            uint8_t probe;
            size_t made;
            state = dec_decode(&d, &probe, 1, &made);
            if (made > 0) state = IRON_COMPRESS_TOO_LARGE;
            break;
        }
        int grown = buf_reserve(&out, more);
        if (grown == IRON_COMPRESS_TOO_LARGE) {
            more = IRON_COMPRESS_STRING_MAX - out.len;
            grown = buf_reserve(&out, more);
        }
        if (grown) {
            state = grown;
            break;
        }
        size_t made;
        state = dec_decode(&d, out.data + out.len, out.cap - out.len, &made);
        out.len += made;
    }
    Iron_String result;
    if (state == CZ_END) {
        result = cz_string(out.data, out.len);
        cz_report(IRON_COMPRESS_OK, NULL);
    } else {
        result = cz_empty();
        if (state == d.status) dec_report(&d);
        else cz_report(state, NULL);
    }
    free(out.data);
    dec_release(&d);
    return result;
}

/* ── Readers and writers ─────────────────────────────────────────────────
 *
 * The Iron object holds a handle: the slot's index in the table and the
 * serial number of the reader or writer made there. Generated code may
 * copy the small Iron object (a match subject, a payload binding), so a
 * close, a drop or an operation may arrive through a copy after the slot
 * was freed and given to another reader: the serial number makes such a
 * call find nothing. A `shared` reader may also be held by two tasks, so
 * an operation pins the slot it works on (a free that arrives meanwhile
 * takes effect when the operation ends) and holds the slot's lock, which
 * makes each read, line and write one step for the other task. */

typedef struct {
    CzLock lock;
    bool   writer;
    bool   closed;      /* close(), or a writer that finished */
    int    pins;        /* operations inside; guarded by the table lock */
    bool   dead;        /* freed while pinned; guarded by the table lock */
    Dec    dec;
    Enc    enc;
    /* A reader: decoded bytes not given yet, pending[pending_pos ..
     * pending_len), for read_line to look for a line end in. */
    uint8_t *pending;
    size_t   pending_pos, pending_len, pending_cap;
    size_t   scanned;   /* bytes from pending_pos already known to hold no "\n" */
} Slot;

typedef struct {
    Slot   *slot;
    int64_t handle;
} SlotEntry;

#define CZ_INDEX_BITS 20
#define CZ_INDEX_MASK (((int64_t)1 << CZ_INDEX_BITS) - 1)

static iron_spin_t g_slots_lock = IRON_SPIN_INIT;
static SlotEntry  *g_slots;
static size_t      g_slots_cap;
static int64_t     g_slots_serial;

static void slots_lock(void) {
    iron_spin_lock(&g_slots_lock);
}
static void slots_unlock(void) {
    iron_spin_unlock(&g_slots_lock);
}

static void slot_destroy(Slot *s) {
    dec_release(&s->dec);
    enc_release(&s->enc);
    free(s->pending);
    cz_lock_destroy(&s->lock);
    free(s);
}

/* Registers the slot: its handle, or 0 with the slot destroyed when the
 * table cannot grow. */
static int64_t slot_register(Slot *s) {
    int64_t handle = 0;
    slots_lock();
    size_t at = 0;
    while (at < g_slots_cap && g_slots[at].slot) at++;
    if (at == g_slots_cap && g_slots_cap < (size_t)CZ_INDEX_MASK) {
        size_t cap = g_slots_cap ? g_slots_cap * 2 : 16;
        if (cap > (size_t)CZ_INDEX_MASK) cap = (size_t)CZ_INDEX_MASK;
        SlotEntry *grown = (SlotEntry *)realloc(g_slots, cap * sizeof(*grown));
        if (grown) {
            memset(grown + g_slots_cap, 0, (cap - g_slots_cap) * sizeof(*grown));
            g_slots = grown;
            g_slots_cap = cap;
        }
    }
    if (at < g_slots_cap) {
        g_slots_serial++;
        handle = (g_slots_serial << CZ_INDEX_BITS) | (int64_t)at;
        g_slots[at].slot = s;
        g_slots[at].handle = handle;
    }
    slots_unlock();
    if (handle == 0) slot_destroy(s);
    return handle;
}

/* The slot of the handle, pinned and locked; NULL when it is gone. */
static Slot *slot_enter(int64_t handle) {
    Slot *s = NULL;
    slots_lock();
    size_t at = (size_t)(handle & CZ_INDEX_MASK);
    if (handle > 0 && at < g_slots_cap && g_slots[at].handle == handle && g_slots[at].slot) {
        s = g_slots[at].slot;
        s->pins++;
    }
    slots_unlock();
    if (s) cz_lock(&s->lock);
    return s;
}

static void slot_leave(Slot *s) {
    cz_unlock(&s->lock);
    slots_lock();
    bool destroy = --s->pins == 0 && s->dead;
    slots_unlock();
    if (destroy) slot_destroy(s);
}

/* What an operation on a handle with no slot reports: 0 is the handle of
 * a reader that could not be made. */
static void slot_missing(int64_t handle) {
    cz_report(handle == 0 ? IRON_COMPRESS_NO_MEMORY : IRON_COMPRESS_CLOSED, NULL);
}

void Iron_compressnative_free(int64_t handle) {
    Slot *s = NULL;
    bool destroy = false;
    slots_lock();
    size_t at = (size_t)(handle & CZ_INDEX_MASK);
    if (handle > 0 && at < g_slots_cap && g_slots[at].handle == handle && g_slots[at].slot) {
        s = g_slots[at].slot;
        g_slots[at].slot = NULL;
        g_slots[at].handle = 0;
        if (s->pins == 0) destroy = true;
        else s->dead = true;
    }
    slots_unlock();
    if (destroy) slot_destroy(s);
}

void Iron_compressnative_close(int64_t handle) {
    Slot *s = slot_enter(handle);
    if (!s) return;
    s->closed = true;
    dec_release(&s->dec);
    enc_release(&s->enc);
    free(s->pending);
    s->pending = NULL;
    s->pending_pos = s->pending_len = s->pending_cap = s->scanned = 0;
    slot_leave(s);
}

int64_t Iron_compressnative_reader_open(int64_t format, int64_t fd, int64_t stamp) {
    if (!cz_format_ok(format)) return 0;
    Slot *s = (Slot *)calloc(1, sizeof(*s));
    if (!s) return 0;
    cz_lock_init(&s->lock);
    dec_init_file(&s->dec, (int)format, fd, stamp);
    return slot_register(s);
}

/* The state a reader's call ends in, once it has no byte to give. */
static void reader_report(Slot *s, int state) {
    if (state == IRON_COMPRESS_OK || state == CZ_END) cz_report(IRON_COMPRESS_OK, NULL);
    else if (state == s->dec.status) dec_report(&s->dec);
    else cz_report(state, NULL);
}

/* A piece up to this size is decoded straight into its String. */
#define CZ_DIRECT_MAX ((size_t)1 << 20)

Iron_String Iron_compressnative_reader_read(int64_t handle, int64_t max_bytes) {
    if (max_bytes < 0)
        iron_panic_compress_argument("CompressReader", "read", "max_bytes", max_bytes, 0, -1);
    Slot *s = slot_enter(handle);
    if (!s) {
        slot_missing(handle);
        return cz_empty();
    }
    if (s->closed || s->writer) {
        cz_report(IRON_COMPRESS_CLOSED, NULL);
        slot_leave(s);
        return cz_empty();
    }
    size_t want = (uint64_t)max_bytes > (uint64_t)IRON_COMPRESS_STRING_MAX
                      ? IRON_COMPRESS_STRING_MAX : (size_t)max_bytes;
    if (want == 0) {
        cz_report(IRON_COMPRESS_OK, NULL);
        slot_leave(s);
        return cz_empty();
    }
    s->dec.lazy = false;
    Iron_String out;
    int state = IRON_COMPRESS_OK;
    size_t got = 0;
    size_t held = s->pending_len - s->pending_pos;
    if (want <= CZ_DIRECT_MAX) {
        char *p;
        iron_string_alloc_bytes(&out, want, &p);
        if (held) {
            got = held < want ? held : want;
            memcpy(p, s->pending + s->pending_pos, got);
            s->pending_pos += got;
        }
        if (got < want) {
            size_t made;
            state = dec_decode(&s->dec, (uint8_t *)p + got, want - got, &made);
            got += made;
        }
        iron_string_seal_bytes(&out, got);
    } else {
        /* A large piece is gathered in a buffer that grows as the data
         * comes: asking for 4 GiB of a small archive allocates little. */
        CzBuf gather = { NULL, 0, 0 };
        while (state == IRON_COMPRESS_OK && gather.len < want) {
            size_t step = gather.len ? gather.len : CZ_DIRECT_MAX;
            if (step > want - gather.len) step = want - gather.len;
            int grown = buf_reserve(&gather, step);
            if (grown) {
                /* The bytes gathered so far are given; the reader stops
                 * here, so that none is ever skipped. */
                state = dec_fail(&s->dec, grown, NULL);
                break;
            }
            if (held) {
                size_t take = held < step ? held : step;
                memcpy(gather.data + gather.len, s->pending + s->pending_pos, take);
                s->pending_pos += take;
                gather.len += take;
                held -= take;
                continue;
            }
            size_t made;
            state = dec_decode(&s->dec, gather.data + gather.len, step, &made);
            gather.len += made;
        }
        got = gather.len;
        out = cz_string(gather.data, got);
        free(gather.data);
    }
    if (s->pending_pos == s->pending_len) s->pending_pos = s->pending_len = s->scanned = 0;
    else s->scanned = 0;
    if (got > 0) {
        cz_report(IRON_COMPRESS_OK, NULL);
    } else {
        reader_report(s, state);
        if (cz_last.status != IRON_COMPRESS_OK) {
            iron_string_release(&out);
            out = cz_empty();
        }
    }
    slot_leave(s);
    return out;
}

Iron_String Iron_compressnative_reader_line(int64_t handle) {
    Slot *s = slot_enter(handle);
    if (!s) {
        slot_missing(handle);
        return cz_empty();
    }
    if (s->closed || s->writer) {
        cz_report(IRON_COMPRESS_CLOSED, NULL);
        slot_leave(s);
        return cz_empty();
    }
    s->dec.lazy = true;
    Iron_String line = cz_empty();
    for (;;) {
        size_t held = s->pending_len - s->pending_pos;
        const uint8_t *start = s->pending + s->pending_pos;
        const uint8_t *nl = held > s->scanned
            ? (const uint8_t *)memchr(start + s->scanned, '\n', held - s->scanned) : NULL;
        if (nl) {
            size_t len = (size_t)(nl - start);
            size_t text = len > 0 && start[len - 1] == '\r' ? len - 1 : len;
            line = cz_string(start, text);
            s->pending_pos += len + 1;
            s->scanned = 0;
            cz_report(IRON_COMPRESS_OK, NULL);
            break;
        }
        s->scanned = held;
        if (s->dec.status) {
            if (s->dec.status != CZ_END) {
                /* The bytes held are the start of a line the failure
                 * cut: they are not a line, and once the failure is
                 * reported no later call gives them either. */
                s->pending_pos = s->pending_len = s->scanned = 0;
                dec_report(&s->dec);
            } else if (held > 0) {
                /* The last line has no line ending. */
                line = cz_string(start, held);
                s->pending_pos = s->pending_len = s->scanned = 0;
                cz_report(IRON_COMPRESS_OK, NULL);
            } else {
                cz_report(IRON_COMPRESS_NO_LINE, NULL);
            }
            break;
        }
        /* No line ends in what is held: decode more behind it. */
        if (s->pending_pos > 0) {
            if (held) memmove(s->pending, start, held);
            s->pending_pos = 0;
            s->pending_len = held;
        }
        if (s->pending_len == s->pending_cap) {
            if (s->pending_cap >= IRON_COMPRESS_STRING_MAX) {
                cz_report(IRON_COMPRESS_TOO_LARGE, NULL);
                break;
            }
            size_t cap = s->pending_cap ? s->pending_cap * 2 : 65536;
            if (cap > IRON_COMPRESS_STRING_MAX || cap < s->pending_cap) cap = IRON_COMPRESS_STRING_MAX;
            uint8_t *grown = (uint8_t *)realloc(s->pending, cap);
            if (!grown) {
                cz_report(IRON_COMPRESS_NO_MEMORY, NULL);
                break;
            }
            s->pending = grown;
            s->pending_cap = cap;
        }
        size_t made;
        dec_decode(&s->dec, s->pending + s->pending_len, s->pending_cap - s->pending_len, &made);
        s->pending_len += made;
    }
    slot_leave(s);
    return line;
}

int64_t Iron_compressnative_writer_open(int64_t format, int64_t fd, int64_t stamp,
                                        int64_t level) {
    if (!cz_format_ok(format)) return 0;
    cz_check_level(format, "writer", level);
    Slot *s = (Slot *)calloc(1, sizeof(*s));
    if (!s) return 0;
    cz_lock_init(&s->lock);
    s->writer = true;
    /* A compressor that cannot be made is reported by the first write. */
    enc_init(&s->enc, (int)format, (int)level, -1);
    s->enc.to_file = true;
    s->enc.file.fd = fd;
    s->enc.file.stamp = stamp;
    return slot_register(s);
}

int64_t Iron_compressnative_writer_write(int64_t handle, Iron_String data) {
    Slot *s = slot_enter(handle);
    if (!s) {
        slot_missing(handle);
        return cz_last.status;
    }
    if (s->closed || !s->writer) {
        cz_report(IRON_COMPRESS_CLOSED, NULL);
    } else {
        enc_write(&s->enc, (const uint8_t *)iron_string_cstr(&data), iron_string_byte_len(&data));
        enc_report(&s->enc);
    }
    slot_leave(s);
    return cz_last.status;
}

int64_t Iron_compressnative_writer_finish(int64_t handle) {
    Slot *s = slot_enter(handle);
    if (!s) {
        slot_missing(handle);
        return cz_last.status;
    }
    if (s->closed || !s->writer) {
        cz_report(IRON_COMPRESS_CLOSED, NULL);
    } else {
        enc_finish(&s->enc);
        enc_report(&s->enc);
        if (s->enc.status == IRON_COMPRESS_OK) {
            /* Finished: nothing more goes into this archive. */
            s->closed = true;
            enc_release(&s->enc);
        }
    }
    slot_leave(s);
    return cz_last.status;
}
