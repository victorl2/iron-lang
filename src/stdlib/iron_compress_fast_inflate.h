/* iron_compress_fast_inflate.h: a deflate decoder for input that is all in
 * memory (#3279). Read by iron_compress.c only, after zlib.h, for
 * Gzip.decompress; the readers keep zlib's streaming decoder.
 *
 * It only ever says "decoded" or "not by me". Anything it does not decode,
 * bad data above all, goes to zlib from the start of the member, so that
 * zlib alone decides what is an error and which one. A result is used only
 * once its length and checksum match the member's trailer.
 *
 * How it is fast:
 *
 *   - Eight bytes of input are read at once, and two steps are decoded from
 *     them.
 *   - One entry of the main table is one step: one literal, two literals,
 *     or a whole match (length, extra bits, distance code) whose codes fit
 *     in the bits the table is indexed by. All three do the same work
 *     without a branch: store two bytes, then copy 32 bytes from `distance`
 *     back. For literals the copy is of bytes nobody looks at.
 *   - A match that does not fit is a length entry and a distance entry.
 *   - Copies go in blocks of 32 bytes and may write past the match, so the
 *     fast loop stops CZ_FAST_ROOM bytes before the end of the output. A
 *     careful loop, which writes no byte outside the result, does the rest.
 */
#ifndef IRON_COMPRESS_FAST_INFLATE_H
#define IRON_COMPRESS_FAST_INFLATE_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#if defined(__GNUC__) || defined(__clang__)
#define CZ_LIKELY(x) __builtin_expect(!!(x), 1)
#define CZ_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define CZ_INLINE static inline __attribute__((always_inline))
#define CZ_NOINLINE static __attribute__((noinline))
#else
#define CZ_LIKELY(x) (x)
#define CZ_UNLIKELY(x) (x)
#define CZ_INLINE static inline
#define CZ_NOINLINE static
#endif

/* The bit buffer and the literal pairs rely on the byte order; elsewhere
 * zlib does all the work. */
#if defined(_WIN32) || (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
#define CZ_FAST_INFLATE 1
#endif

#ifdef CZ_FAST_INFLATE

CZ_INLINE uint64_t cz_load64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}
CZ_INLINE void cz_store16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
/* All of a block is read before any of it is written. */
#if defined(__GNUC__) || defined(__clang__)
typedef uint8_t CzBlock16 __attribute__((vector_size(16)));
#else
typedef struct { uint64_t half[2]; } CzBlock16;
#endif
CZ_INLINE void cz_copy16(uint8_t *dst, const uint8_t *src) {
    CzBlock16 block;
    memcpy(&block, src, 16);
    memcpy(dst, &block, 16);
}
CZ_INLINE void cz_copy32(uint8_t *dst, const uint8_t *src) {
    CzBlock16 a, b;
    memcpy(&a, src, 16);
    memcpy(&b, src + 16, 16);
    memcpy(dst, &a, 16);
    memcpy(dst + 16, &b, 16);
}

/* ── Table entries ───────────────────────────────────────────────────────
 *
 *   bits  0-5   input bits the step takes, extra bits included
 *   bit   6     a step is not all here: a length (its distance follows)
 *   bit   7     nothing: the end of the block, a code longer than the
 *               index, or a code that is not assigned (bit 6 is set too)
 *   bits  8-13  where the extra bits start
 *   bits 16-23  bytes the copy adds (a whole match), 0 for literals
 *   bits 24-25  literals, 0 for a match
 *   bits 32-47  distance, or for a length entry the length, without extra
 *   bits 48-63  mask of the extra bits; for literals, the bytes themselves
 *
 * A literal's extra bits start at 63, so that its bytes, used as a mask,
 * add 0 or 1 to a distance that means nothing. */
#define CZ_E_LENGTH UINT64_C(0x40)
#define CZ_E_NONE   UINT64_C(0xc0)
#define CZ_E(total, before, run, lits, base, low) \
    ((uint64_t)(total) | (uint64_t)(before) << 8 | (uint64_t)(run) << 16 | \
     (uint64_t)(lits) << 24 | (uint64_t)(base) << 32 | (uint64_t)(low) << 48)
/* Where the idle copy of a literal step reads: far enough back not to wait
 * for the bytes just written. */
#define CZ_E_AWAY 128
#define CZ_E_LIT(total, lits, bytes) CZ_E(total, 63, 0, lits, CZ_E_AWAY, bytes)

#define CZ_MAIN_BITS 12
#define CZ_DIST_BITS 10
#define CZ_FAST_ROOM (258 + 64 + 64)

typedef struct {
    /* Codes by length, and in each length by symbol: the canonical order. */
    uint16_t first[17];    /* where the symbols of a length start */
    uint16_t sorted[288];
    uint16_t reversed[288];/* the code of each, as it lies in the input */
    uint16_t limit[17];    /* 15-bit code space used by lengths up to this */
    unsigned longest;
} CzCode;

typedef struct {
    const uint8_t *in, *in_end;
    uint64_t       buf;
    uint32_t       cnt;       /* valid bits of buf */
    bool           last;      /* the block being decoded is the last one */
    enum { CZ_AT_HEADER, CZ_IN_STORED, CZ_IN_CODES } state;
    size_t         stored;    /* what is left of a stored block */
    /* The checksum of the output before `summed`, taken block by block
     * while the bytes are still in the cache. */
    uLong        (*sum)(uLong, const Bytef *, z_size_t);
    uLong          check;
    const uint8_t *summed;
    unsigned       main_bits;
    unsigned       dist_bits;
    uint64_t       main[(size_t)1 << CZ_MAIN_BITS];
    uint64_t       dist[(size_t)1 << CZ_DIST_BITS];
    CzCode         lit_code, dist_code;
} CzInflate;

static const uint16_t k_len_base[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115,
    131, 163, 195, 227, 258 };
static const uint8_t k_len_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t k_dist_base[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537,
    2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
static const uint8_t k_dist_extra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12,
    13, 13 };

static unsigned cz_reverse15(unsigned v) {
    v = (v & 0x5555) << 1 | ((v >> 1) & 0x5555);
    v = (v & 0x3333) << 2 | ((v >> 2) & 0x3333);
    v = (v & 0x0f0f) << 4 | ((v >> 4) & 0x0f0f);
    v = (v & 0x00ff) << 8 | ((v >> 8) & 0x00ff);
    return v >> 1;
}

/* Sorts the symbols of a code. False when the lengths are not a complete
 * code, except for the two forms real encoders write for distances: none
 * at all, and one code of one bit. */
static bool cz_code_make(CzCode *c, const uint8_t *lens, unsigned n, bool distances) {
    uint16_t count[16] = { 0 }, at[16];
    for (unsigned i = 0; i < n; i++) count[lens[i]]++;
    unsigned used = 0, sum = 0;
    c->first[0] = c->first[1] = 0;
    c->limit[0] = 0;
    c->longest = 0;
    for (unsigned len = 1; len <= 15; len++) {
        at[len] = (uint16_t)sum;
        sum += count[len];
        c->first[len + 1] = (uint16_t)sum;
        used += (unsigned)count[len] << (15 - len);
        if (used > 32768) return false;
        c->limit[len] = (uint16_t)used;
        if (count[len]) c->longest = len;
    }
    if (used != 32768 && !(distances && (sum == 0 || (sum == 1 && count[1] == 1)))) return false;
    for (unsigned i = 0; i < n; i++)
        if (lens[i]) c->sorted[at[lens[i]]++] = (uint16_t)i;
    unsigned code = 0;
    for (unsigned len = 1; len <= c->longest; len++)
        for (unsigned k = c->first[len]; k < c->first[len + 1]; k++) {
            c->reversed[k] = (uint16_t)cz_reverse15(code);
            code += 1u << (15 - len);
        }
    return true;
}

/* The symbol of any code, looked up a length at a time: symbol << 4 | length,
 * or 0 when `bits` start no code. */
CZ_NOINLINE unsigned cz_code_find(const CzCode *c, uint64_t bits) {
    unsigned code = cz_reverse15((unsigned)bits & 0x7fff);
    for (unsigned len = 1; len <= c->longest; len++)
        if (code < c->limit[len])
            return (unsigned)c->sorted[c->first[len] + ((code - c->limit[len - 1]) >> (15 - len))]
                   << 4 | len;
    return 0;
}

CZ_INLINE void cz_table_double(uint64_t *t, size_t size) {
    memcpy(t + size, t, size * sizeof(*t));
}

static void cz_make_dist(CzInflate *z) {
    const CzCode *c = &z->dist_code;
    unsigned bits = c->longest < CZ_DIST_BITS ? c->longest : CZ_DIST_BITS;
    z->dist_bits = bits;
    uint64_t *t = z->dist;
    t[0] = CZ_E_NONE;
    for (unsigned len = 1; len <= bits; len++) {
        cz_table_double(t, (size_t)1 << (len - 1));
        for (unsigned k = c->first[len]; k < c->first[len + 1]; k++) {
            unsigned s = c->sorted[k];
            if (s < 30)
                t[c->reversed[k]] = CZ_E(len + k_dist_extra[s], len, 0, 0, k_dist_base[s],
                                         (1u << k_dist_extra[s]) - 1);
            else
                t[c->reversed[k]] = CZ_E_NONE;
        }
    }
}

/* The main table, by doubling: the table for n bits is two copies of the
 * one for n - 1, with the steps that take exactly n index bits written over
 * them. A longer step replaces the start of itself: two literals the first
 * of them, a whole match its length. */
static void cz_make_main(CzInflate *z, unsigned bits) {
    const CzCode *lc = &z->lit_code, *dc = &z->dist_code;
    uint64_t *t = z->main;
    /* In each length of code the literals come before the lengths. */
    uint16_t lits_end[16];
    unsigned shortest_lit = 16;
    for (unsigned len = 1; len <= 15; len++) {
        unsigned k = lc->first[len];
        while (k < lc->first[len + 1] && lc->sorted[k] < 256) k++;
        lits_end[len] = (uint16_t)k;
        if (k > lc->first[len] && shortest_lit == 16) shortest_lit = len;
    }
    /* Length symbols with room for a distance code behind them. */
    struct { uint16_t code, base; uint8_t len, extra; } match[29];
    unsigned matches = 0;
    z->main_bits = bits;
    t[0] = CZ_E_NONE;
    for (unsigned len = 1; len <= bits; len++) {
        cz_table_double(t, (size_t)1 << (len - 1));
        for (unsigned k = lc->first[len]; k < lits_end[len]; k++)
            t[lc->reversed[k]] = CZ_E_LIT(len, 1, lc->sorted[k]);
        for (unsigned k = lits_end[len]; k < lc->first[len + 1]; k++) {
            unsigned s = lc->sorted[k];
            if (s < 257 || s > 285) {
                t[lc->reversed[k]] = CZ_E_NONE;
                continue;
            }
            unsigned extra = k_len_extra[s - 257], base = k_len_base[s - 257];
            t[lc->reversed[k]] = CZ_E(len + extra, len, 0, 0, base, (1u << extra) - 1) | CZ_E_LENGTH;
            if (len + extra < bits && base <= 32 && dc->longest) {
                match[matches].code = lc->reversed[k];
                match[matches].base = (uint16_t)base;
                match[matches].len = (uint8_t)len;
                match[matches].extra = (uint8_t)extra;
                matches++;
            }
        }
        /* Two literals that take `len` bits together. */
        for (unsigned a = shortest_lit; a + shortest_lit <= len; a++) {
            unsigned b = len - a;
            unsigned b0 = lc->first[b], b1 = lits_end[b];
            if (b0 == b1) continue;
            for (unsigned i = lc->first[a]; i < lits_end[a]; i++) {
                uint64_t e = CZ_E_LIT(len, 2, lc->sorted[i]);
                unsigned low = lc->reversed[i];
                for (unsigned j = b0; j < b1; j++)
                    t[low | (unsigned)lc->reversed[j] << a] = e | (uint64_t)lc->sorted[j] << 56;
            }
        }
        /* Whole matches that take `len` index bits: what is left for the
         * distance's code picks its length. */
        for (unsigned m = 0; m < matches; m++) {
            unsigned head = match[m].len + match[m].extra;
            if (head >= len) continue;
            unsigned d = len - head;
            for (unsigned k = dc->first[d]; k < dc->first[d + 1]; k++) {
                unsigned s = dc->sorted[k];
                if (s >= 30) continue;
                unsigned low = match[m].code | (unsigned)dc->reversed[k] << head;
                for (unsigned x = 0; x < 1u << match[m].extra; x++) {
                    unsigned run = match[m].base + x;
                    /* 32 bytes are read before any is written, so a copy
                     * must not reach into itself. */
                    if (run > 32 || run > k_dist_base[s]) break;
                    t[low | x << match[m].len] =
                        CZ_E(len + k_dist_extra[s], len, run, 0, k_dist_base[s],
                             (1u << k_dist_extra[s]) - 1);
                }
            }
        }
    }
}

/* ── The fast loop ───────────────────────────────────────────────────── */

#define CZ_DISTANCE(e, bits) \
    ((size_t)((uint16_t)((e) >> 32)) + (size_t)(((bits) >> (((e) >> 8) & 63)) & ((e) >> 48)))

/* A match of any length and distance, with room behind it for 64 bytes. */
CZ_INLINE void cz_copy_match(uint8_t *dst, size_t distance, size_t len) {
    const uint8_t *src = dst - distance;
    uint8_t *end = dst + len;
    if (CZ_LIKELY(distance >= 32)) {
        do {
            cz_copy32(dst, src);
            cz_copy32(dst + 32, src + 32);
            dst += 64;
            src += 64;
        } while (CZ_UNLIKELY(dst < end));
    } else if (distance == 1) {
        uint8_t block[32];
        memset(block, *src, 32);
        do {
            memcpy(dst, block, 32);
            dst += 32;
        } while (dst < end);
    } else {
        /* The bytes from src to dst repeat. Copying them behind themselves
         * doubles the period until a block of 16 does not reach into
         * itself; what a block writes past the period is written again. */
        uint8_t block[16];
        while (distance < 16) {
            memcpy(block, src, 16);
            memcpy(dst, block, 16);
            dst += distance;
            distance *= 2;
        }
        src = dst - distance;
        while (dst < end) {
            memcpy(block, src, 16);
            memcpy(dst, block, 16);
            dst += 16;
            src += 16;
        }
    }
}

/* Decodes while eight bytes of input and CZ_FAST_ROOM bytes of output are
 * left. Stops before a step it does not do: the end of the block, a code
 * longer than the index, bad data. `checked` is for the first 32 KiB of
 * output, where a distance can reach before its start; past them no
 * distance can. */
CZ_INLINE uint8_t *cz_fast_steps(CzInflate *z, const uint8_t *start, uint8_t *dst,
                                 const uint8_t *dst_safe, bool checked) {
    const uint64_t *const table = z->main, *const dist = z->dist;
    const uint64_t mask = ((uint64_t)1 << z->main_bits) - 1;
    const uint64_t dist_mask = ((uint64_t)1 << z->dist_bits) - 1;
    const uint8_t *in = z->in, *const in_safe = z->in_end - 8;
    uint64_t buf = z->buf;
    /* Only the low six bits of cnt count: a whole entry is subtracted. */
    uint64_t cnt = z->cnt;
    uint64_t e = table[buf & mask];
    while (CZ_LIKELY(dst <= dst_safe && in <= in_safe)) {
        uint64_t had = cnt & 63;
        uint64_t word = buf | cz_load64(in) << had;
        in += (63 - had) >> 3;
        cnt |= 56;
        /* The entry was looked up with the bits there were before. */
        if (CZ_UNLIKELY(had < CZ_MAIN_BITS)) e = table[word & mask];
        if (CZ_LIKELY(!(e & CZ_E_LENGTH))) {
            uint64_t next = word >> (e & 63);
            uint64_t f = table[next & mask];
            size_t distance = CZ_DISTANCE(e, word);
            uint8_t *to = dst + ((e >> 24) & 3);
            if (checked && CZ_UNLIKELY(distance > (size_t)(to - start))) {
                buf = word;
                break;
            }
            cz_store16(dst, (uint16_t)(e >> 48));
            cz_copy32(to, to - distance);
            dst = to + ((e >> 16) & 63);
            cnt -= e;
            buf = next;
            e = f;
            if (CZ_LIKELY(!(f & CZ_E_LENGTH))) {
                next = buf >> (f & 63);
                e = table[next & mask];
                distance = CZ_DISTANCE(f, buf);
                to = dst + ((f >> 24) & 3);
                if (checked && CZ_UNLIKELY(distance > (size_t)(to - start))) break;
                cz_store16(dst, (uint16_t)(f >> 48));
                cz_copy32(to, to - distance);
                dst = to + ((f >> 16) & 63);
                cnt -= f;
                buf = next;
            }
            continue;
        }
        buf = word;
        if (CZ_UNLIKELY(e & (CZ_E_NONE ^ CZ_E_LENGTH))) break;
        uint64_t rest = word >> (e & 63);
        uint64_t d = dist[rest & dist_mask];
        if (CZ_UNLIKELY(d & CZ_E_LENGTH)) break;
        size_t len = CZ_DISTANCE(e, word), distance = CZ_DISTANCE(d, rest);
        if (checked && CZ_UNLIKELY(distance > (size_t)(dst - start))) break;
        buf = rest >> (d & 63);
        cnt -= (e & 63) + (d & 63);
        e = table[buf & mask];
        cz_copy_match(dst, distance, len);
        dst += len;
    }
    z->in = in;
    z->buf = buf;
    z->cnt = (uint32_t)(cnt & 63);
    return dst;
}

CZ_NOINLINE uint8_t *cz_fast_first(CzInflate *z, const uint8_t *start, uint8_t *dst,
                                   const uint8_t *dst_safe) {
    return cz_fast_steps(z, start, dst, dst_safe, true);
}
CZ_NOINLINE uint8_t *cz_fast_rest(CzInflate *z, uint8_t *dst, const uint8_t *dst_safe) {
    return cz_fast_steps(z, NULL, dst, dst_safe, false);
}

/* ── The careful loop and the block headers ──────────────────────────── */

/* More input, up to 63 bits. The bits past the end of it are zero and not
 * counted. */
CZ_INLINE void cz_refill(CzInflate *z) {
    if (CZ_LIKELY(z->in_end - z->in >= 8)) {
        z->buf |= cz_load64(z->in) << z->cnt;
        z->in += (63 - z->cnt) >> 3;
        z->cnt |= 56;
    } else {
        /* The fast loop leaves a part of the next byte above cnt. */
        z->buf &= ((uint64_t)1 << z->cnt) - 1;
        while (z->cnt < 56 && z->in < z->in_end) {
            z->buf |= (uint64_t)*z->in++ << z->cnt;
            z->cnt += 8;
        }
    }
}

CZ_INLINE bool cz_take(CzInflate *z, unsigned n, unsigned *value) {
    if (z->cnt < n) {
        cz_refill(z);
        if (z->cnt < n) return false;
    }
    *value = (unsigned)(z->buf & (((uint64_t)1 << n) - 1));
    z->buf >>= n;
    z->cnt -= n;
    return true;
}

typedef enum {
    CZ_FAST_DONE,      /* the stream ended */
    CZ_FAST_NO_ROOM,   /* the output is full: call again with more of it */
    CZ_FAST_REFUSED    /* zlib decides */
} CzFast;

/* One symbol or one match at a time, to the end of the block or until the
 * fast loop can go on. */
static CzFast cz_careful(CzInflate *z, const uint8_t *start, uint8_t **at, uint8_t *end,
                         bool *block_done) {
    uint8_t *dst = *at;
    CzFast result = CZ_FAST_DONE;
    const uint64_t mask = ((uint64_t)1 << z->main_bits) - 1;
    const uint64_t dist_mask = ((uint64_t)1 << z->dist_bits) - 1;
    /* How many before the fast loop is tried again. */
    for (unsigned steps = 0;; steps++) {
        if (steps >= 1 && end - dst > CZ_FAST_ROOM && dst - start > CZ_E_AWAY &&
            z->in_end - z->in >= 8)
            break;
        cz_refill(z);
        uint64_t e = z->main[z->buf & mask], buf = z->buf;
        unsigned took;
        size_t len, distance;
        if (!(e & CZ_E_LENGTH)) {
            took = (unsigned)(e & 63);
            unsigned lits = (unsigned)(e >> 24) & 3;
            if (took > z->cnt) goto refuse;
            if (lits) {
                if ((size_t)(end - dst) < lits) goto full;
                *dst++ = (uint8_t)(e >> 48);
                if (lits == 2) *dst++ = (uint8_t)(e >> 56);
                z->buf >>= took;
                z->cnt -= took;
                continue;
            }
            len = (size_t)(e >> 16) & 63;
            distance = CZ_DISTANCE(e, buf);
        } else {
            if (e & (CZ_E_NONE ^ CZ_E_LENGTH)) {
                unsigned found = cz_code_find(&z->lit_code, buf);
                unsigned s = found >> 4;
                took = found & 15;
                if (!found || took > z->cnt || s > 285) goto refuse;
                if (s <= 256) {
                    if (s < 256 && dst == end) goto full;
                    z->buf >>= took;
                    z->cnt -= took;
                    if (s == 256) {
                        *block_done = true;
                        break;
                    }
                    *dst++ = (uint8_t)s;
                    continue;
                }
                buf >>= took;
                len = k_len_base[s - 257] + (size_t)(buf & ((1u << k_len_extra[s - 257]) - 1));
                buf >>= k_len_extra[s - 257];
                took += k_len_extra[s - 257];
            } else {
                len = CZ_DISTANCE(e, buf);
                took = (unsigned)(e & 63);
                buf >>= took;
            }
            uint64_t d = z->dist[buf & dist_mask];
            if (d & CZ_E_LENGTH) {
                unsigned found = cz_code_find(&z->dist_code, buf);
                unsigned s = found >> 4;
                if (!found || s >= 30) goto refuse;
                buf >>= found & 15;
                distance = k_dist_base[s] + (size_t)(buf & ((1u << k_dist_extra[s]) - 1));
                took += (found & 15) + k_dist_extra[s];
            } else {
                distance = CZ_DISTANCE(d, buf);
                took += (unsigned)(d & 63);
            }
            if (took > z->cnt) goto refuse;
        }
        if (distance > (size_t)(dst - start)) goto refuse;
        if ((size_t)(end - dst) < len) goto full;
        z->buf >>= took;
        z->cnt -= took;
        if (distance >= len) {
            memcpy(dst, dst - distance, len);
            dst += len;
        } else {
            for (; len; len--, dst++) *dst = dst[-(ptrdiff_t)distance];
        }
    }
    *at = dst;
    return result;
full:
    *at = dst;
    return CZ_FAST_NO_ROOM;
refuse:
    *at = dst;
    return CZ_FAST_REFUSED;
}

/* The code lengths of a dynamic block, checked as zlib checks them. */
static bool cz_read_codes(CzInflate *z) {
    static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2,
                                       14, 1, 15 };
    unsigned nlit, ndist, nlen, v;
    if (!cz_take(z, 5, &nlit) || !cz_take(z, 5, &ndist) || !cz_take(z, 4, &nlen)) return false;
    nlit += 257;
    ndist += 1;
    nlen += 4;
    if (nlit > 286 || ndist > 30) return false;
    uint8_t lens[286 + 30 + 138] = { 0 };
    for (unsigned i = 0; i < nlen; i++) {
        if (!cz_take(z, 3, &v)) return false;
        lens[order[i]] = (uint8_t)v;
    }
    CzCode *c = &z->lit_code;
    if (!cz_code_make(c, lens, 19, false)) return false;
    /* symbol << 4 | length of each code of at most 7 bits */
    uint16_t small[128];
    for (unsigned len = 1; len <= c->longest; len++)
        for (unsigned k = c->first[len]; k < c->first[len + 1]; k++)
            for (unsigned i = c->reversed[k]; i < 128; i += 1u << len)
                small[i] = (uint16_t)(c->sorted[k] << 4 | len);
    unsigned n = 0, total = nlit + ndist;
    while (n < total) {
        if (z->cnt < 14) cz_refill(z);
        unsigned e = small[z->buf & 127], len = e & 15, s = e >> 4;
        if (len > z->cnt) return false;
        z->buf >>= len;
        z->cnt -= len;
        if (s < 16) {
            lens[n++] = (uint8_t)s;
            continue;
        }
        unsigned repeat, value = 0;
        if (s == 16) {
            if (n == 0 || !cz_take(z, 2, &repeat)) return false;
            repeat += 3;
            value = lens[n - 1];
        } else if (s == 17) {
            if (!cz_take(z, 3, &repeat)) return false;
            repeat += 3;
        } else {
            if (!cz_take(z, 7, &repeat)) return false;
            repeat += 11;
        }
        if (repeat > total - n) return false;
        memset(lens + n, (int)value, repeat);
        n += repeat;
    }
    if (lens[256] == 0) return false;
    if (!cz_code_make(&z->dist_code, lens + nlit, ndist, true) ||
        !cz_code_make(&z->lit_code, lens, nlit, false))
        return false;
    return true;
}

static void cz_fixed_codes(CzInflate *z) {
    uint8_t lens[288];
    memset(lens, 8, 144);
    memset(lens + 144, 9, 112);
    memset(lens + 256, 7, 24);
    memset(lens + 280, 8, 8);
    cz_code_make(&z->lit_code, lens, 288, false);
    memset(lens, 5, 32);
    cz_code_make(&z->dist_code, lens, 32, false);
}

static void cz_inflate_start(CzInflate *z, const uint8_t *in, size_t len, const uint8_t *out,
                             uLong (*sum)(uLong, const Bytef *, z_size_t)) {
    z->in = in;
    z->in_end = in + len;
    z->buf = 0;
    z->cnt = 0;
    z->last = false;
    z->state = CZ_AT_HEADER;
    z->sum = sum;
    z->check = sum(0, NULL, 0);
    z->summed = out;
}

/* The first input byte after the stream, once it ended. */
static const uint8_t *cz_inflate_end(const CzInflate *z) {
    return z->in - (z->cnt >> 3);
}

/* Goes on at `*at`, in the output that began at `start`. Returns at the end
 * of the stream, or when the output is full. */
static CzFast cz_inflate_run(CzInflate *z, const uint8_t *start, uint8_t **at, uint8_t *end) {
    for (;;) {
        if (z->state == CZ_AT_HEADER) {
            unsigned head;
            z->check = z->sum(z->check, z->summed, (size_t)(*at - z->summed));
            z->summed = *at;
            if (z->last) return CZ_FAST_DONE;
            if (!cz_take(z, 3, &head)) return CZ_FAST_REFUSED;
            z->last = head & 1;
            switch (head >> 1) {
            case 0: {
                unsigned len, not_len, drop = z->cnt & 7;
                z->buf >>= drop;
                z->cnt -= drop;
                if (!cz_take(z, 16, &len) || !cz_take(z, 16, &not_len) || (len ^ not_len) != 0xffff)
                    return CZ_FAST_REFUSED;
                /* Whole bytes that were read ahead go back. */
                z->in -= z->cnt >> 3;
                z->buf = 0;
                z->cnt = 0;
                z->stored = len;
                z->state = CZ_IN_STORED;
                break;
            }
            case 1:
            case 2: {
                if (head >> 1 == 1) cz_fixed_codes(z);
                else if (!cz_read_codes(z)) return CZ_FAST_REFUSED;
                cz_make_dist(z);
                cz_make_main(z, CZ_MAIN_BITS);
                z->state = CZ_IN_CODES;
                break;
            }
            default:
                return CZ_FAST_REFUSED;
            }
        } else if (z->state == CZ_IN_STORED) {
            size_t n = z->stored;
            if ((size_t)(z->in_end - z->in) < n) return CZ_FAST_REFUSED;
            if ((size_t)(end - *at) < n) return CZ_FAST_NO_ROOM;
            if (n) memcpy(*at, z->in, n);
            *at += n;
            z->in += n;
            z->state = CZ_AT_HEADER;
        } else {
            if (end - *at > CZ_FAST_ROOM && z->in_end - z->in >= 8) {
                size_t have = (size_t)(*at - start);
                if (have >= 32768) {
                    *at = cz_fast_rest(z, *at, end - CZ_FAST_ROOM);
                } else if (have > CZ_E_AWAY) {
                    uint8_t *stop = end - CZ_FAST_ROOM;
                    if (stop - start > 32768) stop = (uint8_t *)start + 32768;
                    *at = cz_fast_first(z, start, *at, stop);
                }
            }
            bool block_done = false;
            CzFast result = cz_careful(z, start, at, end, &block_done);
            if (result != CZ_FAST_DONE) return result;
            if (block_done) z->state = CZ_AT_HEADER;
        }
    }
}

#endif /* CZ_FAST_INFLATE */
#endif /* IRON_COMPRESS_FAST_INFLATE_H */
