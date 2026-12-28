/* iron_compress_crc.h: zlib's crc32 with the processor's carry-less
 * multiplication (#3278). Read by iron_compress_zlib.c only, which compiles
 * zlib's own two functions under the names z_table_crc32 and
 * z_table_crc32_z; this file defines the two that zlib and iron_compress.c
 * call.
 *
 * The method is Gopal et al., "Fast CRC Computation for Generic Polynomials
 * Using PCLMULQDQ Instruction" (Intel, 2009). A message is a polynomial, and
 * its first 16 bytes can be replaced by their product with x^n mod P, added
 * n bits further on, without changing the remainder. Four blocks of 16 bytes
 * go forward side by side, 64 bytes a step, until 16 bytes are left; zlib's
 * tables give the remainder of those and of the bytes after the last block.
 *
 * The constants are x^n mod P for the bit-reversed CRC-32, for the low and
 * the high half of a block that goes 64 or 16 bytes forward. */
#ifndef IRON_COMPRESS_CRC_H
#define IRON_COMPRESS_CRC_H

#include "runtime/iron_runtime.h"

#define CZ_FOLD64_LO UINT64_C(0x0154442bd4)
#define CZ_FOLD64_HI UINT64_C(0x01c6e41596)
#define CZ_FOLD16_LO UINT64_C(0x01751997d0)
#define CZ_FOLD16_HI UINT64_C(0x00ccaa009e)

#if (defined(__GNUC__) || defined(__clang__)) && defined(__x86_64__)
#include <immintrin.h>
#define CZ_CRC_FOLD 1
/* PCLMULQDQ, bit 16 of iron_simd_cpu_features. */
#define CZ_CRC_CPU 16u
#define CZ_CRC_TARGET __attribute__((target("pclmul,sse2")))
typedef __m128i CzBlock;
#define CZ_LOAD(p) _mm_loadu_si128((const __m128i *)(const void *)(p))
#define CZ_STORE(p, v) _mm_storeu_si128((__m128i *)(void *)(p), (v))
#define CZ_PAIR(lo, hi) _mm_set_epi64x((long long)(hi), (long long)(lo))
#define CZ_XOR(a, b) _mm_xor_si128((a), (b))
#define CZ_MUL_LO(a, k) _mm_clmulepi64_si128((a), (k), 0x00)
#define CZ_MUL_HI(a, k) _mm_clmulepi64_si128((a), (k), 0x11)
#elif defined(__clang__) && defined(__aarch64__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#include <arm_neon.h>
#define CZ_CRC_FOLD 1
/* PMULL, bit 8 of iron_simd_cpu_features. */
#define CZ_CRC_CPU 8u
#define CZ_CRC_TARGET __attribute__((target("aes")))
typedef uint8x16_t CzBlock;
#define CZ_LOAD(p) vld1q_u8(p)
#define CZ_STORE(p, v) vst1q_u8((p), (v))
#define CZ_PAIR(lo, hi) vreinterpretq_u8_u64(vcombine_u64(vcreate_u64(lo), vcreate_u64(hi)))
#define CZ_XOR(a, b) veorq_u8((a), (b))
#define CZ_MUL_LO(a, k) vreinterpretq_u8_p128(vmull_p64( \
    vgetq_lane_p64(vreinterpretq_p64_u8(a), 0), vgetq_lane_p64(vreinterpretq_p64_u8(k), 0)))
#define CZ_MUL_HI(a, k) vreinterpretq_u8_p128(vmull_high_p64( \
    vreinterpretq_p64_u8(a), vreinterpretq_p64_u8(k)))
#endif

#ifdef CZ_CRC_FOLD

/* `block` moved forward by the distance of `k`, onto `next`. */
#define CZ_FOLD(block, k, next) CZ_XOR(CZ_XOR(CZ_MUL_LO(block, k), CZ_MUL_HI(block, k)), next)

/* `len` is at least 64. */
CZ_CRC_TARGET static uLong cz_crc32_fold(uLong crc, const unsigned char *buf, z_size_t len) {
    const CzBlock far = CZ_PAIR(CZ_FOLD64_LO, CZ_FOLD64_HI);
    const CzBlock near = CZ_PAIR(CZ_FOLD16_LO, CZ_FOLD16_HI);
    /* The sum so far belongs to the first four bytes. */
    CzBlock a = CZ_XOR(CZ_LOAD(buf), CZ_PAIR(~crc & 0xffffffffu, 0));
    CzBlock b = CZ_LOAD(buf + 16), c = CZ_LOAD(buf + 32), d = CZ_LOAD(buf + 48);
    for (buf += 64, len -= 64; len >= 64; buf += 64, len -= 64) {
        a = CZ_FOLD(a, far, CZ_LOAD(buf));
        b = CZ_FOLD(b, far, CZ_LOAD(buf + 16));
        c = CZ_FOLD(c, far, CZ_LOAD(buf + 32));
        d = CZ_FOLD(d, far, CZ_LOAD(buf + 48));
    }
    a = CZ_FOLD(a, near, b);
    a = CZ_FOLD(a, near, c);
    a = CZ_FOLD(a, near, d);
    for (; len >= 16; buf += 16, len -= 16) a = CZ_FOLD(a, near, CZ_LOAD(buf));
    unsigned char rest[16];
    CZ_STORE(rest, a);
    /* The sum is in the block already: start from a register of zero, which
     * is written ~0 as an argument. */
    return z_table_crc32_z(z_table_crc32_z(0xffffffffu, rest, sizeof rest), buf, len);
}

/* 1 when the processor has the instruction, 2 when not, 0 before the first
 * call. Threads that ask at the same time find the same answer. */
static _Atomic unsigned char cz_crc_cpu;

static int cz_crc_folds(void) {
    unsigned char known = atomic_load_explicit(&cz_crc_cpu, memory_order_relaxed);
    if (!known) {
        known = iron_simd_cpu_features() & CZ_CRC_CPU ? 1 : 2;
        atomic_store_explicit(&cz_crc_cpu, known, memory_order_relaxed);
    }
    return known == 1;
}
#endif

uLong ZEXPORT crc32_z(uLong crc, const unsigned char FAR *buf, z_size_t len) {
#ifdef CZ_CRC_FOLD
    if (buf != Z_NULL && len >= 64 && cz_crc_folds()) return cz_crc32_fold(crc, buf, len);
#endif
    return z_table_crc32_z(crc, buf, len);
}

uLong ZEXPORT crc32(uLong crc, const unsigned char FAR *buf, uInt len) {
    return crc32_z(crc, buf, len);
}

#endif /* IRON_COMPRESS_CRC_H */
