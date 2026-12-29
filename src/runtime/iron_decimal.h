#ifndef IRON_DECIMAL_H
#define IRON_DECIMAL_H

/* iron_decimal.h -- reading a short decimal number: digits, at most one
 * point, no exponent and at most 19 digits in all. That is nearly every
 * number in a file. Whatever else there is, the functions say no and the
 * caller reads the text its general way, so none of them reports an error.
 *
 * Only integer arithmetic is used: the result does not depend on the
 * rounding mode or the flags of the processor. */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "runtime/iron_runtime.h"

/* What a caller of iron_decimal_fixed must be able to read from where the
 * number starts. */
#define IRON_DECIMAL_WINDOW 32

static const uint64_t iron_decimal_pow10[9] = {
    1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000
};

/* Eight bytes with '0' taken off each: a digit is 0 to 9 now. */
static inline uint64_t iron_decimal_load(const uint8_t *p) {
    uint64_t w;
    memcpy(&w, p, 8);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    w = __builtin_bswap64(w);
#endif
    return w ^ UINT64_C(0x3030303030303030);
}

/* The top bit of the first byte that is not a digit. A carry out of such a
 * byte only reaches bytes after it. */
static inline uint64_t iron_decimal_stops(uint64_t w) {
    return (w | (w + UINT64_C(0x7676767676767676))) & UINT64_C(0x8080808080808080);
}

/* The number eight digits make, the first in the lowest byte. */
static inline uint64_t iron_decimal_join(uint64_t w) {
    w = (w * 2561) >> 8;
    w = ((w & UINT64_C(0x00FF00FF00FF00FF)) * 6553601) >> 16;
    return ((w & UINT64_C(0x0000FFFF0000FFFF)) * UINT64_C(42949672960001)) >> 32;
}

/* The first `count` of eight digits (0 to 7), as many zeros in front as are
 * missing. */
static inline uint64_t iron_decimal_join_first(uint64_t w, unsigned count) {
    return iron_decimal_join((w << (56 - 8 * count)) << 8);
}

/* The bits of the Float nearest to value * 10^exponent, without a sign.
 * Zero when this way does not give it: the result is subnormal or out of
 * range. `value` is not 0. Lemire (2021), Mushtak and Lemire (2023); the
 * same steps as json_kernel_decimal_bits in kernels/json.iron. */
static inline uint64_t iron_decimal_bits(uint64_t value, int64_t exponent) {
    if (exponent < -342 || exponent > 308) return 0;
    const uint64_t *scale = iron_pow5_128[exponent + 342];
    unsigned zeros = (unsigned)__builtin_clzll(value);
    uint64_t w = value << zeros;
    uint64_t hi = iron_mul_hi_u64(w, scale[0]), lo = w * scale[0];
    if (__builtin_expect((hi & 511) == 511, 0)) {
        uint64_t sum = lo + iron_mul_hi_u64(w, scale[1]);
        hi += sum < lo;
        lo = sum;
    }
    unsigned upper = (unsigned)(hi >> 63), shift = upper + 9;
    uint64_t mantissa = hi >> shift;
    int64_t power = ((217706 * exponent) >> 16) + 63 + (int64_t)upper - (int64_t)zeros + 1023;
    if (__builtin_expect(power <= 0 || power >= 2046, 0)) return 0;
    /* Exactly between two Floats: round to the even one. */
    if (__builtin_expect(lo <= 1, 0) && exponent >= -4 && exponent <= 23 &&
        (mantissa & 3) == 1 && mantissa << shift == hi)
        mantissa &= ~UINT64_C(1);
    mantissa = (mantissa + (mantissa & 1)) >> 1;
    /* The top bit of the mantissa, 2^52, or 2^53 after a carry, adds the one
     * or two that `power - 1` is short of. */
    return ((uint64_t)(power - 1) << 52) + mantissa;
}

/* A number with a point: digits, '.', digits. `p` is where its first digit
 * is, after any sign. Gives the bits without a sign and where the number
 * ends. False when the text is not one of these, or has an exponent, or
 * more than 19 digits, zeros in front counted. */
static inline bool iron_decimal_fixed(const uint8_t *p, uint64_t *bits, const uint8_t **end) {
    uint64_t w = iron_decimal_load(p);
    uint64_t stops = iron_decimal_stops(w);
    if (__builtin_expect(!stops, 0)) return false;
    unsigned whole = (unsigned)__builtin_ctzll(stops) >> 3;
    if (__builtin_expect(whole == 0 || p[whole] != '.', 0)) return false;
    uint64_t value = iron_decimal_join_first(w, whole);
    p += whole + 1;
    w = iron_decimal_load(p);
    stops = iron_decimal_stops(w);
    unsigned count;
    if (stops) {
        count = (unsigned)__builtin_ctzll(stops) >> 3;
        if (__builtin_expect(count == 0, 0)) return false;
        value = value * iron_decimal_pow10[count] + iron_decimal_join_first(w, count);
    } else {
        value = value * iron_decimal_pow10[8] + iron_decimal_join(w);
        w = iron_decimal_load(p + 8);
        stops = iron_decimal_stops(w);
        if (__builtin_expect(!stops, 0)) return false;
        unsigned more = (unsigned)__builtin_ctzll(stops) >> 3;
        value = value * iron_decimal_pow10[more] + iron_decimal_join_first(w, more);
        count = 8 + more;
    }
    p += count;
    if (__builtin_expect(whole + count > 19 || (*p | 32) == 'e', 0)) return false;
    if (__builtin_expect(value == 0, 0)) {
        *bits = 0;
    } else {
        *bits = iron_decimal_bits(value, -(int64_t)count);
        if (__builtin_expect(!*bits, 0)) return false;
    }
    *end = p;
    return true;
}

/* The Float of a text that is digits, a point and digits from its first byte,
 * a sign or a digit, to its last, with 1 to 7 digits before the point and 1 to
 * 16 after it, 19 at most in all. False for any other text. Only the `len`
 * bytes of the text are read. */
static inline bool iron_decimal_text(const uint8_t *text, size_t len, double *out) {
    const size_t sign = len && *text == '-';
    if (len < 8 + sign) return false;
    const uint8_t *p = text + sign;
    uint64_t w = iron_decimal_load(p);
    uint64_t stops = iron_decimal_stops(w);
    if (__builtin_expect(!stops, 0)) return false;
    size_t whole = (size_t)__builtin_ctzll(stops) >> 3;
    if (__builtin_expect(whole == 0 || p[whole] != '.', 0)) return false;
    size_t count = len - sign - whole - 1;
    if (__builtin_expect(count - 1 >= 16 || whole + count > 19, 0)) return false;
    uint64_t value = iron_decimal_join_first(w, (unsigned)whole);
    /* The last digits: the end of the text's last eight bytes. */
    uint64_t last = iron_decimal_load(text + len - 8);
    size_t rest = count;
    if (count >= 8) {
        w = iron_decimal_load(p + whole + 1);
        if (__builtin_expect((iron_decimal_stops(w) | iron_decimal_stops(last)) != 0, 0)) return false;
        value = value * iron_decimal_pow10[8] + iron_decimal_join(w);
        rest = count - 8;
        last &= rest ? ~UINT64_C(0) << (64 - 8 * rest) : 0;
    } else {
        last &= ~UINT64_C(0) << (64 - 8 * rest);
        if (__builtin_expect(iron_decimal_stops(last) != 0, 0)) return false;
    }
    value = value * iron_decimal_pow10[rest] + iron_decimal_join(last);
    uint64_t bits = value ? iron_decimal_bits(value, -(int64_t)count) : 0;
    bits |= (uint64_t)sign << 63;
    memcpy(out, &bits, sizeof bits);
    return true;
}

#endif /* IRON_DECIMAL_H */
