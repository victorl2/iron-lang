/* iron_compress_fast_deflate.h: a deflate encoder for input that is all in
 * memory (#3279). Read by iron_compress.c only, after
 * iron_compress_fast_inflate.h, for Gzip.compress; the writers keep zlib's
 * streaming encoder.
 *
 * The input is planned in parts of 4 KiB:
 *
 *   1. Links. Each position gets one candidate: the last position whose
 *      next bytes hash alike. A position without one gets the byte before
 *      it, which finds the runs.
 *   2. Prices. What each literal, length and distance costs in bits, from
 *      what the parts before used.
 *   3. The plan, from the end of the part to its start: the cheapest way
 *      from each position to the end is a literal, or a match and the way
 *      from where it ends. A match found at a position is carried to the
 *      positions before it for as long as the bytes there agree too, so
 *      one comparison of eight bytes a position finds nearly all of them.
 *      Only a match of eight bytes is measured further, and from level 7
 *      on compared with older candidates.
 *   4. The steps of the plan become tokens, counted as they are written.
 *
 * Tokens are kept until there are many; then neighbouring pieces of 1024
 * tokens are joined, the pair that saves most first, for as long as one
 * Huffman code for both is cheaper than two. What is left are the blocks.
 *
 * Backward planning with adaptive prices is how the strong levels of zstd
 * work (ZSTD_btopt); one link a position and carrying matches backwards is
 * the method of Blood's std.compress.deflate, written anew here. */
#ifndef IRON_COMPRESS_FAST_DEFLATE_H
#define IRON_COMPRESS_FAST_DEFLATE_H

#include <stdlib.h>

#include "runtime/iron_spin.h"

#if defined(CZ_FAST_INFLATE) && (defined(__GNUC__) || defined(__clang__))
#define CZ_FAST_DEFLATE 1

/* A condition as likely as not: a choice of values, never a jump. */
#if defined(__clang__)
#define CZ_EVEN(x) __builtin_unpredictable(x)
#else
#define CZ_EVEN(x) (x)
#endif

#define CZ_PART        4096
#define CZ_COVER       8        /* the most literals a step holds before its match */
#define CZ_HASH_BITS   17       /* of the largest hash table */
#define CZ_WINDOW      32768
#define CZ_MIN_MATCH   3
#define CZ_MAX_MATCH   258
#define CZ_PIECE       1024                 /* tokens between two marks */
#define CZ_MARKS       64
#define CZ_TOKENS      (CZ_PIECE * CZ_MARKS + 2 * CZ_PART)
/* Symbols of both alphabets in one array: 0-285 literals, end and lengths,
 * 288-317 distances. Slot 319 takes what a literal has no distance for. */
#define CZ_SYMBOLS     320
#define CZ_DIST_AT     288

/* ── Tokens and prices ───────────────────────────────────────────────────
 *
 * A token is 32 bits:
 *   bits 0-8    how many bytes it stands for: 1 for a literal, or the length
 *   bits 9-23   the literal, or distance - 1
 *   bits 24-28  0 for a literal, or distance symbol + 1
 * A price is 64 bits: bits times 256 in the high half, and in the low half
 * the token's fields that go with it, so that the sum of the prices of a
 * step ends in its token and the least of two sums brings its own. */
#define CZ_COST_MASK   UINT64_C(0xffffffff00000000)

typedef struct {
    uint8_t key_dear, key_cheap; /* bytes hashed: literals dear or cheap */
    uint8_t depth;               /* older candidates tried for a long match */
} CzEffort;

static const CzEffort k_effort[10] = {
    { 0, 0, 0 },
    { 3, 5, 0 }, { 3, 5, 0 }, { 3, 5, 0 }, { 3, 5, 0 }, { 3, 5, 0 }, { 3, 5, 0 },
    { 3, 5, 4 }, { 3, 5, 16 }, { 3, 5, 64 },
};

typedef struct {
    uint8_t *at;            /* where the next whole byte goes */
    uint64_t acc;
    unsigned cnt;
} CzBits;

typedef struct {
    CzBits   out;
    CzEffort effort;
    unsigned hash_bits;
    size_t   linked;        /* positions before this are in the links */
    bool     dear;          /* the literals take many bits */

    size_t   tokens;        /* waiting */
    size_t   from;          /* the input the first of them stands for */
    unsigned marks;
    size_t   mark_token[CZ_MARKS + 1];
    size_t   mark_from[CZ_MARKS + 1];

    uint32_t seen[CZ_SYMBOLS];                      /* since the start */
    uint32_t learned[CZ_SYMBOLS];                   /* `seen` at the last part */
    uint32_t lately[CZ_SYMBOLS];                    /* weighted: the prices' source */
    uint32_t mark_seen[CZ_MARKS + 1][CZ_SYMBOLS];   /* `seen` at each mark */

    uint64_t lit_price[256];
    /* Both begin one before 0: a length of 0 is priced like the others,
     * and with it the length that is one less. */
    uint64_t len_price[CZ_MAX_MATCH + 2];
    uint64_t dist_price[512];                       /* by cz_dist_slot */
    uint64_t cost[CZ_PART + CZ_MAX_MATCH + 2];
    uint32_t step[CZ_PART];
    uint16_t back[CZ_PART];                         /* distance - 1 */
    uint16_t back_slot[CZ_PART];
    uint32_t token[CZ_TOKENS];
    uint16_t link[65536];   /* by position: the one before that hashes alike */
    uint16_t head[];        /* by hash: the last position */
} CzDeflate;

/* Constant tables, made once per call: they are small. */
typedef struct {
    uint16_t len_sym[CZ_MAX_MATCH + 1];
    uint8_t  dist_sym[512];  /* by cz_dist_slot */
} CzSyms;

static _Atomic int cz_syms_ready;
static CzSyms cz_syms;

static void cz_syms_make(void) {
    /* Threads that race here write the same values. */
    if (atomic_load_explicit(&cz_syms_ready, memory_order_acquire)) return;
    static iron_spin_t lock = IRON_SPIN_INIT;
    iron_spin_lock(&lock);
    if (!atomic_load_explicit(&cz_syms_ready, memory_order_relaxed)) {
        for (unsigned s = 0; s < 29; s++)
            for (unsigned x = 0; x < 1u << k_len_extra[s] && k_len_base[s] + x <= CZ_MAX_MATCH; x++)
                cz_syms.len_sym[k_len_base[s] + x] = (uint16_t)(257 + s);
        for (unsigned s = 0; s < 30; s++) {
            unsigned first = k_dist_base[s] - 1u, last = first + (1u << k_dist_extra[s]) - 1;
            for (unsigned d = first; d <= last && d < 256; d++) cz_syms.dist_sym[d] = (uint8_t)s;
            if (last >= 256)
                for (unsigned d = first >> 7; d <= last >> 7; d++)
                    cz_syms.dist_sym[256 + d] = (uint8_t)s;
        }
        atomic_store_explicit(&cz_syms_ready, 1, memory_order_release);
    }
    iron_spin_unlock(&lock);
}

/* 256 * log2(v), by the exponent of a float and a parabola through its
 * mantissa; 0 for 0. */
CZ_INLINE uint32_t cz_log2(uint32_t v) {
    float f = (float)(int32_t)(v | 1);
    uint32_t bits;
    memcpy(&bits, &f, 4);
    uint32_t line = (bits >> 15) - (127u << 8), part = line & 255;
    return line + (part * (256 - part) * 88 >> 16);
}

static uint32_t cz_sum(const uint32_t *v, unsigned n) {
    uint32_t sum = 0;
    for (unsigned i = 0; i < n; i++) sum += v[i];
    return sum;
}

/* ── Huffman codes ───────────────────────────────────────────────────── */

/* Code lengths of at most `limit` bits for the counts; returns how many
 * symbols have one. A lone symbol gets a second one beside it: some
 * decoders refuse a code of one symbol. */
static void cz_huffman(const uint32_t *count, unsigned n, unsigned limit, uint8_t *lens) {
    uint64_t sorted[288 + 1], other[288];
    unsigned used = 0;
    uint32_t most = 0;
    memset(lens, 0, n);
    for (unsigned i = 0; i < n; i++)
        if (count[i]) {
            sorted[used++] = (uint64_t)count[i] << 16 | i;
            if (count[i] > most) most = count[i];
        }
    if (used < 2) {
        unsigned only = used ? (unsigned)(sorted[0] & 0xffff) : 0;
        lens[only] = 1;
        lens[only ? 0 : 1] = 1;
        return;
    }
    if (used < 24) {
        for (unsigned i = 1; i < used; i++) {
            uint64_t v = sorted[i];
            unsigned j = i;
            for (; j && sorted[j - 1] > v; j--) sorted[j] = sorted[j - 1];
            sorted[j] = v;
        }
    } else {
        uint64_t *a = sorted, *b = other;
        for (unsigned shift = 16; shift < 48 && (uint64_t)most << 16 >> shift; shift += 8) {
            uint16_t at[256] = { 0 };
            for (unsigned i = 0; i < used; i++) at[(a[i] >> shift) & 255]++;
            unsigned sum = 0;
            for (unsigned i = 0; i < 256; i++) {
                unsigned c = at[i];
                at[i] = (uint16_t)sum;
                sum += c;
            }
            for (unsigned i = 0; i < used; i++) b[at[(a[i] >> shift) & 255]++] = a[i];
            uint64_t *t = a;
            a = b;
            b = t;
        }
        if (a != sorted) memcpy(sorted, a, used * sizeof(*a));
    }
    /* Two queues, both in order: the leaves and the nodes made of them. */
    uint32_t node[288];
    uint16_t leaf_up[288], node_up[288];
    unsigned leaf = 0, first = 0, made = 0;
    for (; made < used - 1; made++) {
        uint32_t sum = 0;
        for (int pick = 0; pick < 2; pick++) {
            if (leaf < used && (first == made || (uint32_t)(sorted[leaf] >> 16) <= node[first])) {
                sum += (uint32_t)(sorted[leaf] >> 16);
                leaf_up[leaf++] = (uint16_t)made;
            } else {
                sum += node[first];
                node_up[first++] = (uint16_t)made;
            }
        }
        node[made] = sum;
    }
    /* Depths, from the root down; then how many leaves lie at each. */
    unsigned at_depth[64] = { 0 };
    uint8_t depth[288];
    depth[made - 1] = 0;
    for (unsigned i = made - 1; i-- > 0;) depth[i] = (uint8_t)(depth[node_up[i]] + 1);
    for (unsigned i = 0; i < used; i++) {
        unsigned d = depth[leaf_up[i]] + 1u;
        at_depth[d < limit ? d : limit]++;
    }
    /* Leaves moved up to the limit take more code space than there is:
     * pairs of the longest codes go below a shorter one until it fits. */
    uint32_t space = 0;
    for (unsigned d = 1; d <= limit; d++) space += (uint32_t)at_depth[d] << (limit - d);
    while (space > 1u << limit) {
        unsigned d = limit - 1;
        while (!at_depth[d]) d--;
        at_depth[d]--;
        at_depth[d + 1] += 2;
        at_depth[limit]--;
        space--;
    }
    /* The rarest symbols get the longest codes. */
    unsigned i = 0;
    for (unsigned d = limit; d; d--)
        for (unsigned k = at_depth[d]; k; k--) lens[sorted[i++] & 0xffff] = (uint8_t)d;
}

/* The canonical codes, as they lie in the output. */
static void cz_codes(const uint8_t *lens, unsigned n, uint16_t *codes) {
    unsigned count[16] = { 0 }, next[16];
    for (unsigned i = 0; i < n; i++) count[lens[i]]++;
    unsigned code = 0;
    count[0] = 0;
    for (unsigned len = 1; len <= 15; len++) {
        code = (code + count[len - 1]) << 1;
        next[len] = code;
    }
    for (unsigned i = 0; i < n; i++)
        codes[i] = lens[i] ? (uint16_t)(cz_reverse15(next[lens[i]]++) >> (15 - lens[i])) : 0;
}

/* ── Output ──────────────────────────────────────────────────────────── */

CZ_INLINE void cz_store64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

/* `n` is at most 56. */
CZ_INLINE void cz_put(CzBits *o, uint64_t value, unsigned n) {
    o->acc |= value << o->cnt;
    o->cnt += n;
    cz_store64(o->at, o->acc);
    o->at += o->cnt >> 3;
    o->acc >>= o->cnt & 56;
    o->cnt &= 7;
}

/* The bytes [from, to) as stored blocks. */
static void cz_put_stored(CzBits *o, const uint8_t *data, size_t from, size_t to, bool last) {
    do {
        size_t n = to - from < 65535 ? to - from : 65535;
        cz_put(o, last && from + n == to, 3);
        if (o->cnt) cz_put(o, 0, 8 - o->cnt);
        cz_put(o, (uint64_t)n | (uint64_t)(n ^ 0xffff) << 16, 32);
        if (n) memcpy(o->at, data + from, n);
        o->at += n;
        from += n;
    } while (from < to);
}

typedef struct {
    uint8_t  lens[CZ_SYMBOLS];   /* both alphabets, as in the counts */
    uint8_t  small_lens[19];
    uint16_t small_codes[19];
    uint16_t run[286 + 30];      /* the lengths, run-length coded: symbol | extra << 5 */
    unsigned runs, lits, dists, smalls;
} CzBook;

/* Writes the lengths of both codes as symbols and repeat counts. */
static unsigned cz_run_lengths(const uint8_t *lens, unsigned n, uint16_t *run, uint32_t *count) {
    unsigned runs = 0;
    for (unsigned i = 0; i < n;) {
        unsigned v = lens[i], same = 1;
        while (i + same < n && lens[i + same] == v) same++;
        i += same;
        if (v) {
            run[runs++] = (uint16_t)v;
            count[v]++;
            same--;
        }
        while (same >= 3) {
            unsigned most = v ? 6 : same > 10 ? 138 : 10, take = same < most ? same : most;
            unsigned s = v ? 16 : same > 10 ? 18 : 17;
            run[runs++] = (uint16_t)(s | (take - (s == 18 ? 11 : 3)) << 5);
            count[s]++;
            same -= take;
        }
        for (; same; same--) {
            run[runs++] = (uint16_t)v;
            count[v]++;
        }
    }
    return runs;
}

static const uint8_t k_small_order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2,
                                           14, 1, 15 };

/* The codes of a block with these counts; returns the bits of its header. */
static size_t cz_make_book(CzBook *b, const uint32_t *count) {
    memset(b->lens, 0, sizeof(b->lens));   /* the symbols no code has */
    cz_huffman(count, 286, 15, b->lens);
    cz_huffman(count + CZ_DIST_AT, 30, 15, b->lens + CZ_DIST_AT);
    b->lits = 286;
    while (!b->lens[b->lits - 1]) b->lits--;
    if (b->lits < 257) b->lits = 257;
    b->dists = 30;
    while (b->dists > 1 && !b->lens[CZ_DIST_AT + b->dists - 1]) b->dists--;
    uint8_t all[286 + 30];
    memcpy(all, b->lens, b->lits);
    memcpy(all + b->lits, b->lens + CZ_DIST_AT, b->dists);
    uint32_t small[19] = { 0 };
    b->runs = cz_run_lengths(all, b->lits + b->dists, b->run, small);
    cz_huffman(small, 19, 7, b->small_lens);
    cz_codes(b->small_lens, 19, b->small_codes);
    b->smalls = 19;
    while (b->smalls > 4 && !b->small_lens[k_small_order[b->smalls - 1]]) b->smalls--;
    size_t bits = 3 + 14 + 3 * (size_t)b->smalls + 2 * small[16] + 3 * small[17] + 7 * small[18];
    for (unsigned i = 0; i < 19; i++) bits += (size_t)small[i] * b->small_lens[i];
    return bits;
}

/* Bits of the symbols, with their extra bits. */
static size_t cz_body_bits(const uint8_t *lens, const uint32_t *count) {
    size_t bits = 0;
    for (unsigned i = 0; i < 257; i++) bits += (size_t)count[i] * lens[i];
    for (unsigned i = 0; i < 29; i++)
        bits += (size_t)count[257 + i] * (lens[257 + i] + (unsigned)k_len_extra[i]);
    for (unsigned i = 0; i < 30; i++)
        bits += (size_t)count[CZ_DIST_AT + i] * (lens[CZ_DIST_AT + i] + (unsigned)k_dist_extra[i]);
    return bits;
}

static void cz_put_tokens(CzBits *o, const uint8_t *lens, const uint32_t *token, size_t n) {
    uint16_t codes[CZ_SYMBOLS];
    cz_codes(lens, 288, codes);
    cz_codes(lens + CZ_DIST_AT, 30, codes + CZ_DIST_AT);
    /* A literal, or a length with its extra bits; a distance's code. In
     * both the number of bits is above the bits. */
    uint32_t low[256 + CZ_MAX_MATCH + 1], far[32];
    uint8_t far_len[32];
    uint16_t far_base[32], far_mask[32];
    for (unsigned i = 0; i < 256; i++) low[i] = codes[i] | (uint32_t)lens[i] << 24;
    for (unsigned len = CZ_MIN_MATCH; len <= CZ_MAX_MATCH; len++) {
        unsigned s = cz_syms.len_sym[len], extra = k_len_extra[s - 257];
        low[256 + len] = codes[s] | (uint32_t)(len - k_len_base[s - 257]) << lens[s] |
                                  (uint32_t)(lens[s] + extra) << 24;
    }
    memset(far, 0, sizeof far);
    memset(far_len, 0, sizeof far_len);
    memset(far_base, 0, sizeof far_base);
    memset(far_mask, 0, sizeof far_mask);
    for (unsigned s = 0; s < 30; s++) {
        far[s + 1] = codes[CZ_DIST_AT + s] |
                     (uint32_t)(lens[CZ_DIST_AT + s] + k_dist_extra[s]) << 24;
        far_len[s + 1] = lens[CZ_DIST_AT + s];
        far_mask[s + 1] = 32767;
        far_base[s + 1] = (uint16_t)(k_dist_base[s] - 1);
    }
    uint64_t acc = o->acc;
    unsigned cnt = o->cnt;
    uint8_t *at = o->at;
#define CZ_SPELL(t, value, bits) do { \
        uint32_t s_ = (t) >> 24, byte_ = (t) >> 9, len_ = 256 + ((t) & 511); \
        uint32_t l_ = low[CZ_EVEN(s_) ? len_ : byte_], f_ = far[s_]; \
        unsigned n_ = l_ >> 24; \
        /* (the mask is 0 for a literal, whose byte is no distance) */ \
        uint32_t more_ = ((t) >> 9 & far_mask[s_]) - far_base[s_]; \
        value = (uint64_t)(l_ & 0xffffff) | \
                ((uint64_t)(f_ & 0xffffff) | (uint64_t)more_ << far_len[(t) >> 24]) << n_; \
        bits = n_ + (f_ >> 24); \
    } while (0)
    size_t i = 0;
    for (; i + 2 <= n; i += 2) {
        uint64_t a, b;
        unsigned an, bn;
        CZ_SPELL(token[i], a, an);
        CZ_SPELL(token[i + 1], b, bn);
        if (CZ_UNLIKELY(an + bn > 56)) {
            acc |= a << cnt;
            cnt += an;
            cz_store64(at, acc);
            at += cnt >> 3;
            acc >>= cnt & 56;
            cnt &= 7;
            a = b;
            an = bn;
        } else {
            a |= b << an;
            an += bn;
        }
        acc |= a << cnt;
        cnt += an;
        cz_store64(at, acc);
        at += cnt >> 3;
        /* At most 63 bits: seven bytes. */
        acc >>= cnt & 56;
        cnt &= 7;
    }
    o->acc = acc;
    o->cnt = cnt;
    o->at = at;
    if (i < n) {
        uint64_t a;
        unsigned an;
        CZ_SPELL(token[i], a, an);
        cz_put(o, a, an);
    }
#undef CZ_SPELL
    cz_put(o, codes[256], lens[256]);
}

/* One block: the tokens as the codes that suit them or the fixed codes, or
 * the bytes themselves, whichever is shortest. */
static void cz_put_block(CzDeflate *z, const uint8_t *data, size_t from, size_t to,
                         const uint32_t *token, size_t n, uint32_t *count, bool last) {
    CzBook book;
    uint8_t fixed[CZ_SYMBOLS];
    memset(fixed, 8, 144);
    memset(fixed + 144, 9, 112);
    memset(fixed + 256, 7, 24);
    memset(fixed + 280, 8, 8);
    memset(fixed + CZ_DIST_AT, 5, 32);
    count[256] = 1;
    size_t bits = cz_make_book(&book, count) + cz_body_bits(book.lens, count);
    size_t fixed_bits = 3 + cz_body_bits(fixed, count);
    size_t stored = 8 * (to - from) + 40 * ((to - from) / 65535 + 1);
    if (stored <= bits && stored <= fixed_bits) {
        cz_put_stored(&z->out, data, from, to, last);
        return;
    }
    if (fixed_bits <= bits) {
        cz_put(&z->out, (uint64_t)last | 1 << 1, 3);
        cz_put_tokens(&z->out, fixed, token, n);
        return;
    }
    cz_put(&z->out, (uint64_t)last | 2 << 1 | (uint64_t)(book.lits - 257) << 3 |
                        (uint64_t)(book.dists - 1) << 8 | (uint64_t)(book.smalls - 4) << 13, 17);
    for (unsigned i = 0; i < book.smalls; i++)
        cz_put(&z->out, book.small_lens[k_small_order[i]], 3);
    for (unsigned i = 0; i < book.runs; i++) {
        static const uint8_t extra[4] = { 2, 3, 7, 0 };
        unsigned s = book.run[i] & 31, len = book.small_lens[s];
        cz_put(&z->out, book.small_codes[s] | (uint64_t)(book.run[i] >> 5) << len,
               len + (s >= 16 ? extra[s - 16] : 0));
    }
    cz_put_tokens(&z->out, book.lens, token, n);
}

/* ── Where blocks end ────────────────────────────────────────────────── */

/* About what the symbols between two marks take as one block, in bits
 * times 256: their entropy, and the code itself. */
static uint32_t cz_piece_price(const CzDeflate *z, unsigned from, unsigned to) {
    const uint32_t *a = z->mark_seen[from], *b = z->mark_seen[to];
    uint32_t price = 150 << 8;
    for (int alphabet = 0; alphabet < 2; alphabet++) {
        unsigned first = alphabet ? CZ_DIST_AT : 0, n = alphabet ? 32 : 288;
        uint32_t all = 0, less = 0, kinds = 0;
        for (unsigned i = first; i < first + n; i++) {
            uint32_t c = b[i] - a[i];
            all += c;
            less += c * cz_log2(c);
            kinds += c != 0;
        }
        /* A symbol in the code takes about three and a half bits there. */
        price += all * cz_log2(all) - less + kinds * 870;
    }
    return price;
}

static void cz_mark(CzDeflate *z, size_t at) {
    unsigned m = z->marks++;
    z->mark_token[m] = z->tokens;
    z->mark_from[m] = at;
    memcpy(z->mark_seen[m], z->seen, sizeof(z->seen));
    /* What the literals counted there means nothing. */
    z->mark_seen[m][CZ_SYMBOLS - 1] = 0;
}

/* Writes the blocks of the tokens that wait, which reach the input up to
 * `at`. The last block of them stays, to be joined with what follows,
 * unless the input ends here. */
static void cz_put_blocks(CzDeflate *z, const uint8_t *data, size_t at, bool last) {
    if (z->tokens > z->mark_token[z->marks - 1] || z->marks == 1) {
        if (z->marks > CZ_MARKS) z->marks--;   /* the last piece is a longer one */
        cz_mark(z, at);
    }
    unsigned end = z->marks - 1;
    uint8_t next[CZ_MARKS + 1];
    uint32_t alone[CZ_MARKS + 1], joined[CZ_MARKS + 1];
    for (unsigned m = 0; m < end; m++) {
        next[m] = (uint8_t)(m + 1);
        alone[m] = cz_piece_price(z, m, m + 1);
        if (m + 2 <= end) joined[m] = cz_piece_price(z, m, m + 2);
    }
    for (;;) {
        unsigned best = end, before_best = end, before = end;
        int64_t gain = -1;
        for (unsigned m = 0; next[m] < end; before = m, m = next[m]) {
            int64_t g = (int64_t)alone[m] + alone[next[m]] - joined[m];
            if (g > gain) {
                gain = g;
                best = m;
                before_best = before;
            }
        }
        if (best == end) break;
        next[best] = next[next[best]];
        alone[best] = joined[best];
        if (next[best] < end) joined[best] = cz_piece_price(z, best, next[next[best]]);
        if (before_best < end) joined[before_best] = cz_piece_price(z, before_best, next[best]);
    }
    unsigned m = 0;
    /* A first block that is all there is goes out too, and as many more as
     * it takes: the tokens need the room of two parts. */
    while (m < end && (last || next[m] < end || m == 0 ||
                       z->tokens - z->mark_token[m] > CZ_TOKENS - 2 * CZ_PART)) {
        uint32_t count[CZ_SYMBOLS];
        unsigned to = next[m];
        for (unsigned i = 0; i < CZ_SYMBOLS; i++) count[i] = z->mark_seen[to][i] - z->mark_seen[m][i];
        cz_put_block(z, data, z->mark_from[m], z->mark_from[to], z->token + z->mark_token[m],
                     z->mark_token[to] - z->mark_token[m], count, last && to == end);
        m = to;
    }
    if (last) return;
    size_t done = z->mark_token[m];
    memmove(z->token, z->token + done, (z->tokens - done) * sizeof(*z->token));
    z->tokens -= done;
    for (unsigned k = m; k <= end; k++) {
        z->mark_token[k - m] = z->mark_token[k] - done;
        z->mark_from[k - m] = z->mark_from[k];
        memmove(z->mark_seen[k - m], z->mark_seen[k], sizeof(z->mark_seen[k]));
    }
    z->marks = end - m + 1;
}

/* ── Planning a part ─────────────────────────────────────────────────── */

/* First prices: the literals as the first part has them, lengths and
 * distances as they usually are. */
static void cz_learn_first(CzDeflate *z, const uint8_t *data, size_t len) {
    size_t n = len < CZ_PART ? len : CZ_PART;
    for (size_t i = 0; i < n; i++) z->lately[data[i]] += 2;
    for (unsigned i = 0; i < 29; i++) z->lately[257 + i] = (uint32_t)((n + 1024) / (3 * i + 3));
    for (unsigned i = 0; i < 30; i++) z->lately[CZ_DIST_AT + i] = i + 10;
}

static void cz_learn(CzDeflate *z) {
    for (unsigned i = 0; i < CZ_SYMBOLS; i++) {
        uint32_t fresh = z->seen[i] - z->learned[i];
        z->learned[i] = z->seen[i];
        z->lately[i] = ((z->lately[i] * 3 >> 2) + (fresh << 3)) | 1;
    }
}

CZ_INLINE uint64_t cz_bits_price(uint32_t all, uint32_t count) {
    uint32_t bits = all - cz_log2(count);
    if ((int32_t)bits < 256) bits = 256;
    if (bits > 13 * 256) bits = 13 * 256;
    return (uint64_t)bits << 32;
}

static void cz_make_prices(CzDeflate *z) {
    uint32_t all = cz_log2(cz_sum(z->lately, 286));
    for (unsigned i = 0; i < 256; i++) z->lit_price[i] = cz_bits_price(all, z->lately[i]) | 1 | i << 9;
    for (unsigned s = 0; s < 29; s++) {
        uint64_t price = cz_bits_price(all, z->lately[257 + s]) + ((uint64_t)k_len_extra[s] << 40);
        unsigned n = 1u << k_len_extra[s];
        for (unsigned x = 0; x < n && k_len_base[s] + x <= CZ_MAX_MATCH; x++)
            z->len_price[1 + k_len_base[s] + x] = price | (k_len_base[s] + x);
    }
    /* No match is this short. */
    for (unsigned i = 0; i < 1 + CZ_MIN_MATCH; i++) z->len_price[i] = UINT64_C(1) << 60;
    all = cz_log2(cz_sum(z->lately + CZ_DIST_AT, 30));
    uint64_t dist[30];
    for (unsigned s = 0; s < 30; s++)
        dist[s] = (cz_bits_price(all, z->lately[CZ_DIST_AT + s]) + ((uint64_t)k_dist_extra[s] << 40)) |
                  (uint64_t)(s + 1) << 24;
    for (unsigned i = 0; i < 512; i++) z->dist_price[i] = dist[cz_syms.dist_sym[i]];
}

/* Whether a literal takes more than about six and a half bits. Then a
 * match of three bytes pays, and the links are made by three bytes. */
static bool cz_literals_dear(const CzDeflate *z) {
    uint32_t all = cz_sum(z->lately, 256), less = 0;
    if (all <= 8192) return false;
    for (unsigned i = 0; i < 256; i++) less += z->lately[i] * cz_log2(z->lately[i]);
    return all * cz_log2(all) - less > all * (z->dear ? 1600u : 1664u);
}

typedef struct {
    const uint8_t *data;
    uint64_t       factor;
    unsigned       shift;
    uint16_t      *head, *link;
} CzLinker;

static CzLinker cz_linker(CzDeflate *z, const uint8_t *data) {
    unsigned key = z->dear ? z->effort.key_dear : z->effort.key_cheap;
    return (CzLinker){ data, UINT64_C(0x9E3779B185EBCA87) << (64 - 8 * key), 64 - z->hash_bits,
                       z->head, z->link };
}

/* Links one position. Eight bytes are read there. */
CZ_INLINE void cz_link_one(const CzLinker *l, size_t i) {
    uint16_t *slot = l->head + (cz_load64(l->data + i) * l->factor >> l->shift);
    l->link[i & 65535] = *slot;
    *slot = (uint16_t)i;
}

/* Links [z->linked, to). */
static void cz_link(CzDeflate *z, const uint8_t *data, size_t to) {
    const CzLinker l = cz_linker(z, data);
    for (; z->linked < to; z->linked++) cz_link_one(&l, z->linked);
}

/* The candidates of the part as distances. One that is no distance (none,
 * or older than the window) becomes the byte before. */
static void cz_lay_out(CzDeflate *z, size_t from, size_t n) {
    const uint16_t *link = z->link + (from & 65535);
    uint16_t before = (uint16_t)(from - 1);
    for (size_t i = 0; i < n; i++) {
        uint16_t back = (uint16_t)(before + (uint16_t)i - link[i]);
        back = back < CZ_WINDOW ? back : 0;
        z->back[i] = back;
        z->back_slot[i] = back < 256 ? back : (uint16_t)(256 + (back >> 7));
    }
}

CZ_INLINE unsigned cz_same_ahead(uint64_t diff) { return diff ? (unsigned)__builtin_ctzll(diff) : 64; }
CZ_INLINE unsigned cz_same_behind(uint64_t diff) { return diff ? (unsigned)__builtin_clzll(diff) : 64; }

/* How many bytes at a and b agree, from `n` on, up to `most`. */
CZ_INLINE size_t cz_match_len(const uint8_t *a, const uint8_t *b, size_t n, size_t most) {
    while (n + 8 <= most) {
        uint64_t diff = cz_load64(a + n) ^ cz_load64(b + n);
        if (diff) return n + (cz_same_ahead(diff) >> 3);
        n += 8;
    }
    while (n < most && a[n] == b[n]) n++;
    return n;
}

/* A match of eight bytes or more at `pos`, `back` + 1 away: its real length
 * and how far it goes on before `pos` (at most `most_before`). */
CZ_NOINLINE size_t cz_measure(const CzDeflate *z, const uint8_t *data, size_t pos, size_t most,
                              size_t most_before, size_t *back, size_t *before) {
    const uint8_t *here = data + pos;
    size_t best = *back, len = cz_match_len(here, here - best - 1, 8, most);
    size_t at = pos, last = 0;
    for (unsigned left = z->effort.depth; left && len < most; left--) {
        at = z->link[at & 65535];
        size_t b = (pos - 1 - at) & 65535;
        if (b < last || b >= CZ_WINDOW || b >= pos) break;
        last = b + 1;
        const uint8_t *there = here - b - 1;
        if (there[len] == here[len] && cz_load64(there + len - 7) == cz_load64(here + len - 7)) {
            size_t n = cz_match_len(here, there, 0, most);
            if (n > len) {
                len = n;
                best = b;
            }
        }
    }
    const uint8_t *there = here - best - 1;
    if (most_before > pos - best - 1) most_before = pos - best - 1;
    size_t n = 0;
    while (n + 8 <= most_before) {
        uint64_t diff = cz_load64(here - n - 8) ^ cz_load64(there - n - 8);
        if (diff) {
            n += cz_same_behind(diff) >> 3;
            goto done;
        }
        n += 8;
    }
    while (n < most_before && here[-(ptrdiff_t)n - 1] == there[-(ptrdiff_t)n - 1]) n++;
done:
    *back = best;
    *before = n;
    return len;
}

/* The steps of the part [from, from + n), of which the first `linked`
 * positions have a candidate. `edge` is for parts so near the start that
 * the bytes before a candidate may not exist. */
CZ_INLINE void cz_plan_steps(CzDeflate *z, const uint8_t *data, size_t len, size_t from, size_t n,
                             size_t linked, bool edge) {
    const uint8_t *part = data + from;
    uint64_t *cost = z->cost + 1;
    const uint64_t *len_price = z->len_price + 1;
    memset(cost + n, 0, (CZ_MAX_MATCH + 1) * sizeof(*cost));
    /* The match at hand: bits ahead that agree << 8, | bits behind. */
    uint32_t held = 0;
    uint64_t price = 0, rest = 0;
    size_t i = n;
    while (i > linked) {
        i--;
        uint64_t best = rest + z->lit_price[part[i]];
        z->step[i] = (uint32_t)best;
        cost[i] = rest = best & CZ_COST_MASK;
    }
    while (i > 0) {
        i--;
        size_t back = z->back[i];
        uint64_t here = cz_load64(part + i);
        const uint8_t *there = part + i - back - 1;
        uint32_t found;
        if (edge && CZ_UNLIKELY(from + i < back + 9)) {
            found = from + i < back + 1 ? 0 : cz_same_ahead(here ^ cz_load64(there)) << 8;
        } else {
            found = cz_same_ahead(here ^ cz_load64(there)) << 8 |
                    cz_same_behind(cz_load64(part + i - 8) ^ cz_load64(there - 8));
        }
        uint64_t own = z->dist_price[z->back_slot[i]] + (back << 9);
        /* One byte more ahead, one less behind. */
        held = held & 0xf8 ? held + ((8 << 8) - 8) : 0;
        price = held < found ? own : price;
        held = held < found ? found : held;
        size_t ml = held >> 11;
        if (CZ_UNLIKELY(ml == 8)) {
            size_t before, b = (price >> 9) & 32767, pos = from + i;
            size_t most = len - pos < CZ_MAX_MATCH ? len - pos : CZ_MAX_MATCH;
            ml = cz_measure(z, data, pos, most, i, &b, &before);
            price = z->dist_price[b < 256 ? b : 256 + (b >> 7)] + (b << 9);
            if (before > CZ_COVER || ml + before > CZ_MAX_MATCH) {
                /* One match for all of it, however far from its end a
                 * position is. */
                size_t end = i + ml, first = i - before;
                size_t near = end > first + CZ_MAX_MATCH ? end - CZ_MAX_MATCH : first;
                uint64_t to_end = cost[end] + price;
                for (size_t j = near; j <= i; j++) {
                    uint64_t best = to_end + len_price[end - j];
                    z->step[j] = (uint32_t)best;
                    cost[j] = best & CZ_COST_MASK;
                }
                uint64_t longest = price + len_price[CZ_MAX_MATCH];
                for (size_t j = near; j-- > first;) {
                    z->step[j] = (uint32_t)longest;
                    cost[j] = cost[j + CZ_MAX_MATCH] + (longest & CZ_COST_MASK);
                }
                i = first;
                held = 0;
                rest = cost[i];
                continue;
            }
            held = (uint32_t)(ml << 11 | before << 3);
        }
        uint64_t whole = cost[i + ml] + len_price[ml];
        uint64_t less = z->cost[i + ml] + z->len_price[ml];   /* one less */
        uint64_t match = (whole < less ? whole : less) + price;
        uint64_t lit = rest + z->lit_price[here & 255];
        uint64_t best = match < lit ? match : lit;
        z->step[i] = (uint32_t)best;
        rest = best & CZ_COST_MASK;
        cost[i] = rest;
    }
}

CZ_NOINLINE void cz_plan_edge(CzDeflate *z, const uint8_t *data, size_t len, size_t from, size_t n,
                              size_t linked) {
    cz_plan_steps(z, data, len, from, n, linked, true);
}
CZ_NOINLINE void cz_plan_inner(CzDeflate *z, const uint8_t *data, size_t len, size_t from, size_t n,
                               size_t linked) {
    cz_plan_steps(z, data, len, from, n, linked, false);
}

/* The steps from `at` on become tokens. Returns where the last one ends,
 * which may be past the part.
 *
 * Each step says where the next one is, so the processor mostly waits for
 * the step it reads. The links of the next part, up to `link_to`, are made
 * in that time. */
static size_t cz_follow(CzDeflate *z, const uint8_t *data, size_t at, size_t from, size_t end,
                        size_t link_to) {
    uint32_t *seen = z->seen;
    const CzLinker l = cz_linker(z, data);
    size_t linked = z->linked;
#define CZ_FOLLOW_ONE() do { \
        uint32_t t = z->step[at - from], len = t & 511; \
        uint32_t literal = t >> 9, length = cz_syms.len_sym[len]; \
        *token++ = t; \
        seen[CZ_EVEN(t >> 24) ? length : literal]++; \
        seen[CZ_DIST_AT + ((t >> 24) - 1 & 31)]++; \
        at += len; \
    } while (0)
    while (at < end) {
        if (z->tokens - z->mark_token[z->marks - 1] >= CZ_PIECE && z->marks <= CZ_MARKS) cz_mark(z, at);
        size_t stop = end - at > CZ_PIECE ? at + CZ_PIECE : end;
        uint32_t *token = z->token + z->tokens;
        while (at < stop && linked + 3 <= link_to) {
            CZ_FOLLOW_ONE();
            cz_link_one(&l, linked);
            cz_link_one(&l, linked + 1);
            cz_link_one(&l, linked + 2);
            linked += 3;
        }
        while (at < stop) CZ_FOLLOW_ONE();
        z->tokens = (size_t)(token - z->token);
    }
#undef CZ_FOLLOW_ONE
    z->linked = linked;
    return at;
}

/* The most bytes cz_deflate writes for `len` bytes, room for the eight
 * bytes a store may write ahead included. */
static size_t cz_deflate_bound(size_t len) {
    return len + 5 * (len / (CZ_PIECE / 2) + len / 65535 + 3) + 16;
}

/* The deflate stream of data[0 .. len), at `out`; returns its end, or NULL
 * without memory. */
static uint8_t *cz_deflate(const uint8_t *data, size_t len, int level, uint8_t *out) {
    unsigned bits = 10;
    while (bits < CZ_HASH_BITS && (size_t)1 << bits < len) bits++;
    size_t size = sizeof(CzDeflate) + ((size_t)1 << bits) * sizeof(uint16_t);
    CzDeflate *z = (CzDeflate *)malloc(size);
    if (!z) return NULL;
    cz_syms_make();
    z->out = (CzBits){ out, 0, 0 };
    z->effort = k_effort[level];
    z->hash_bits = bits;
    z->linked = 0;
    z->dear = true;
    z->tokens = 0;
    z->marks = 0;
    memset(z->seen, 0, sizeof(z->seen));
    memset(z->learned, 0, sizeof(z->learned));
    memset(z->lately, 0, sizeof(z->lately));
    memset(z->cost, 0, sizeof(z->cost));
    memset(z->head, 0, ((size_t)1 << bits) * sizeof(uint16_t));
    cz_mark(z, 0);
    cz_learn_first(z, data, len);
    /* A link reads eight bytes: none starts later than this. */
    const size_t links_end = len < 8 ? 0 : len - 8;
    size_t at = 0;
    for (size_t from = 0; from < len; from += CZ_PART) {
        size_t n = len - from < CZ_PART ? len - from : CZ_PART;
        if (from && from % (4 * CZ_PART) == 2 * CZ_PART) {
            bool dear = cz_literals_dear(z);
            if (dear != z->dear) {
                /* The links go by another number of bytes: again for the
                 * window. */
                z->dear = dear;
                z->linked = from > CZ_WINDOW ? from - CZ_WINDOW : 0;
            }
        }
        size_t linked = links_end <= from ? 0 : links_end - from < n ? links_end - from : n;
        if (at < from + n) {
            cz_link(z, data, links_end < from ? links_end : from + linked);
            cz_lay_out(z, from, linked);
            cz_make_prices(z);
            if (from >= CZ_WINDOW + 8) cz_plan_inner(z, data, len, from, n, linked);
            else cz_plan_edge(z, data, len, from, n, linked);
            if (CZ_TOKENS - z->tokens < 2 * CZ_PART) cz_put_blocks(z, data, at, false);
            size_t next = links_end < from + n + CZ_PART ? links_end : from + n + CZ_PART;
            at = cz_follow(z, data, at, from, from + n, next);
            cz_learn(z);
        }
    }
    cz_put_blocks(z, data, at, true);
    if (z->out.cnt) cz_put(&z->out, 0, 8 - z->out.cnt);
    uint8_t *end = z->out.at;
    free(z);
    return end;
}

#endif /* CZ_FAST_DEFLATE */
#endif /* IRON_COMPRESS_FAST_DEFLATE_H */
