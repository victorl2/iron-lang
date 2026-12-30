/* src/runtime/iron_fmt.c — Phase 78 FMT: Int/Int32/Float → String conversion.
 *
 * Three runtime shims consumed by Iron's stdlib stubs in src/stdlib/int.iron
 * and src/stdlib/float.iron (landed in Plan 78-02). Each shim formats its
 * numeric argument into a stack buffer, then wraps the result
 * in an Iron_String via iron_string_from_cstr.
 *
 * Semantics (per Phase 78 CONTEXT.md):
 *   Int   — signed 64-bit decimal; INT64_MIN → "-9223372036854775808" (20 chars)
 *   Int32 — signed 32-bit decimal; INT32_MIN → "-2147483648"          (11 chars)
 *   Float — shortest round-trip digits (see iron_fmt_float);
 *           special values: NaN → "NaN", +inf → "inf", -inf → "-inf",
 *           -0.0 → "-0" (the sign is part of the value: 1 / x and atan2
 *           tell the two zeros apart, so the text keeps it, #1820).
 *
 * Buffer sizes:
 *   Int   — 24 bytes (INT64_MIN needs 21 incl sign + nul; round up for margin)
 *   Int32 — 16 bytes (INT32_MIN needs 12 incl sign + nul)
 *   Float — IRON_FMT_FLOAT_BUF bytes (worst case "-0.0000001234567890123456"
 *           or "-1.2345678901234567e-308", under 32 chars)
 */

#include <stdarg.h>
#include <stdio.h>
#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "iron_runtime.h"
#include "iron_ryu.h"
#include "ryu.generated.h"

Iron_String Iron_int_to_string(int64_t n) {
    char buf[24];
    /* PRId64 would be cleaner but requires <inttypes.h> + ensuring
     * the runtime builds against that header; %lld is universally
     * supported and matches int64_t on every platform we target
     * (macOS arm64/x86_64, Linux x86_64, Windows — verified against
     * gsd-tools emit_type_to_c mapping where IRON_TYPE_INT = int64_t). */
    int len = snprintf(buf, sizeof(buf), "%lld", (long long)n);
    if (len < 0 || len >= (int)sizeof(buf)) {
        /* Unreachable: INT64_MIN fits in 20 chars + sign + nul = 21 < 24.
         * Fall back to empty string rather than risk undefined behavior. */
        return iron_string_from_cstr("", 0);
    }
    return iron_string_from_cstr(buf, (size_t)len);
}

Iron_String Iron_int32_to_string(int32_t n) {
    char buf[16];
    int len = snprintf(buf, sizeof(buf), "%d", (int)n);
    if (len < 0 || len >= (int)sizeof(buf)) {
        return iron_string_from_cstr("", 0);
    }
    return iron_string_from_cstr(buf, (size_t)len);
}

const char *iron_fmt_int(int64_t v, char *out) {
    snprintf(out, IRON_FMT_INT_BUF, "%lld", (long long)v);
    return out;
}

const char *iron_fmt_uint(uint64_t v, char *out) {
    snprintf(out, IRON_FMT_INT_BUF, "%llu", (unsigned long long)v);
    return out;
}

/* Ryu (Ulf Adams, PLDI 2018). Use the same integer kernel and split
 * powers for binary32 and binary64. JSON also uses this path after its
 * small-integer and short-interval cases. */
uint64_t iron_ryu_digits(uint64_t mantissa, int exponent, bool is_f32, bool nearest, int *decimal) {
    int bits = is_f32 ? 23 : 52;
    int e2 = (exponent ? exponent : 1) - (is_f32 ? 127 : 1023) - bits - 2;
    uint64_t m = exponent ? mantissa | (UINT64_C(1) << bits) : mantissa;
    int64_t e10, shift;
    int64_t index = Iron_ryu_scale(e2, &e10, &shift);
    const uint64_t *scale = index < 0 ? ryu_pow5_inv_split[~index] : ryu_pow5_split[index];
    uint64_t sig = Iron_ryu_digits(m, e2, mantissa != 0 || exponent <= 1,
                                   scale[0], scale[1], shift,
                                   nearest && !mantissa && exponent > 1, &e10);
    *decimal = (int)e10;
    return sig;
}

/* The least precision at which rounding v to the nearest decimal reads
 * back as v, or as (float)v for binary32. At some exact powers of two a
 * slightly more distant decimal also works with one fewer digit. Layout
 * follows JavaScript: plain decimal for exponents -6..20 with no trailing
 * ".0" on whole values, scientific ("1e+21", "1.5e-7") outside that range.
 * NaN -> "NaN", infinities -> "inf" / "-inf", zero -> "0" and negative
 * zero -> "-0". String.to_float() reads every one of these forms back to
 * the same value (#1820).
 * out must hold IRON_FMT_FLOAT_BUF bytes; returns out. */
const char *iron_fmt_float(double v, bool is_f32, char *out) {
    if (is_f32) v = (float)v;
    if (isnan(v))            { strcpy(out, "NaN");  return out; }
    if (isinf(v) && v > 0)   { strcpy(out, "inf");  return out; }
    if (isinf(v))            { strcpy(out, "-inf"); return out; }
    if (v == 0.0)            { strcpy(out, signbit(v) ? "-0" : "0"); return out; }

    bool neg = signbit(v);
    uint64_t fraction;
    int exponent;
    if (is_f32) {
        float single = (float)v;
        uint32_t u;
        memcpy(&u, &single, sizeof u);
        fraction = u & 0x7fffff;
        exponent = (u >> 23) & 0xff;
    } else {
        uint64_t u;
        memcpy(&u, &v, sizeof u);
        fraction = u & ((UINT64_C(1) << 52) - 1);
        exponent = (int)((u >> 52) & 0x7ff);
    }
    int decimal;
    uint64_t sig = iron_ryu_digits(fraction, exponent, is_f32, true, &decimal);
    char buf[24];
    char *end = buf + sizeof buf, *digits = end;
    do {
        *--digits = (char)('0' + sig % 10);
        sig /= 10;
    } while (sig);
    int n = (int)(end - digits);
    int e = decimal + n - 1;
    while (n > 1 && digits[n - 1] == '0') n--;

    char *o = out;
    if (neg) *o++ = '-';
    if (e >= -6 && e < 21) {
        if (e >= 0) {
            for (int i = 0; i <= e; i++) *o++ = (i < n) ? digits[i] : '0';
            if (n > e + 1) {
                *o++ = '.';
                for (int i = e + 1; i < n; i++) *o++ = digits[i];
            }
        } else {
            *o++ = '0';
            *o++ = '.';
            for (int i = 0; i < -e - 1; i++) *o++ = '0';
            for (int i = 0; i < n; i++) *o++ = digits[i];
        }
        *o = '\0';
    } else {
        *o++ = digits[0];
        if (n > 1) {
            *o++ = '.';
            for (int i = 1; i < n; i++) *o++ = digits[i];
        }
        snprintf(o, 8, "e%c%d", e < 0 ? '-' : '+', e < 0 ? -e : e);
    }
    return out;
}

Iron_String Iron_float_to_string(double f) {
    char buf[IRON_FMT_FLOAT_BUF];
    iron_fmt_float(f, false, buf);
    return iron_string_from_cstr(buf, strlen(buf));
}

bool Iron_float_is_nan(double f)    { return isnan(f) != 0; }
bool Iron_float_is_finite(double f) { return isfinite(f) != 0; }

/* ── Float.to_fixed (#1820) ──────────────────────────────────────────────
 *
 * The value with exactly `decimals` digits after the point, rounded
 * correctly: the result is the decimal nearest to the exact binary value
 * of the Float, and a value exactly half way between two decimals goes to
 * the even one (what C's "%.Nf" specifies under the default rounding
 * mode). The C library is not used: its printf differs between platforms
 * for ties and past 17 significant digits, and a report must print the
 * same text everywhere. The arithmetic is exact, on an integer wide enough
 * for the largest case.
 *
 * A Float is m * 2^e with m < 2^53 and -1074 <= e <= 971. For e < 0 its
 * decimal expansion ends after -e digits, so with n = min(decimals, -e)
 *     value * 10^n = m * 5^n * 2^(e + n),   e + n <= 0
 * is rounded to an integer by a right shift, and the digits past n are
 * zeros. For e >= 0 the value is the integer m << e. */

#define IRON_FIXED_LIMBS 88   /* 2^53 * 5^1074 is under 2548 bits */

/* a[0..n) *= f; returns the new limb count. */
static int iron_fixed_mul(uint32_t *a, int n, uint32_t f) {
    uint64_t carry = 0;
    for (int i = 0; i < n; i++) {
        uint64_t t = (uint64_t)a[i] * f + carry;
        a[i] = (uint32_t)t;
        carry = t >> 32;
    }
    if (carry) a[n++] = (uint32_t)carry;
    return n;
}

/* a[0..n) /= 10^9; returns the remainder and updates the limb count. */
static uint32_t iron_fixed_div1e9(uint32_t *a, int *n) {
    uint64_t rem = 0;
    for (int i = *n - 1; i >= 0; i--) {
        uint64_t t = (rem << 32) | a[i];
        a[i] = (uint32_t)(t / 1000000000u);
        rem = t % 1000000000u;
    }
    while (*n > 0 && a[*n - 1] == 0) (*n)--;
    return (uint32_t)rem;
}

Iron_String (Iron_float_to_fixed)(double v, int64_t decimals,
                                  const char *site_file, int site_line) {
    if (decimals < 0) iron_panic_to_fixed_decimals(site_file, site_line, decimals);
    if (isnan(v)) return iron_string_from_cstr("NaN", 3);
    if (isinf(v)) return v > 0 ? iron_string_from_cstr("inf", 3)
                               : iron_string_from_cstr("-inf", 4);

    uint64_t bits;
    memcpy(&bits, &v, sizeof bits);
    bool neg = (bits >> 63) != 0;
    int field = (int)((bits >> 52) & 0x7ff);
    uint64_t m = bits & UINT64_C(0x000fffffffffffff);
    int e = -1074;
    if (field != 0) { m |= UINT64_C(1) << 52; e = field - 1075; }
    while (m != 0 && (m & 1) == 0 && e < 0) { m >>= 1; e++; }

    /* n: the decimals that can be other than zero. */
    int n = 0;
    if (m != 0 && e < 0) n = decimals < (int64_t)-e ? (int)decimals : -e;

    uint32_t a[IRON_FIXED_LIMBS] = {0};
    int len = 0;
    a[0] = (uint32_t)m;
    a[1] = (uint32_t)(m >> 32);
    len = a[1] ? 2 : (a[0] ? 1 : 0);
    for (int left = n; left > 0 && len > 0; ) {
        int step = left < 13 ? left : 13;          /* 5^13 < 2^32 */
        uint32_t f = 1;
        for (int i = 0; i < step; i++) f *= 5;
        len = iron_fixed_mul(a, len, f);
        left -= step;
    }

    int shift = e + n;
    if (len > 0 && shift > 0) {
        int limbs = shift / 32, bitsl = shift % 32;
        for (int i = len - 1; i >= 0; i--) a[i + limbs] = a[i];
        for (int i = 0; i < limbs; i++) a[i] = 0;
        len += limbs;
        if (bitsl) {
            uint32_t carry = 0;
            for (int i = limbs; i < len; i++) {
                uint32_t t = a[i];
                a[i] = (t << bitsl) | carry;
                carry = t >> (32 - bitsl);
            }
            if (carry) a[len++] = carry;
        }
    } else if (len > 0 && shift < 0) {
        int k = -shift;
        /* The bit just below the cut, and whether anything is below it. */
        int hl = (k - 1) / 32, hb = (k - 1) % 32;
        bool half = hl < len && ((a[hl] >> hb) & 1);
        bool sticky = false;
        if (hl < len) {
            if (a[hl] & ((UINT32_C(1) << hb) - 1)) sticky = true;
            for (int i = 0; i < hl && !sticky; i++) if (a[i]) sticky = true;
        } else {
            sticky = true;   /* the whole number is below the half bit */
        }
        int limbs = k / 32, bitsl = k % 32;
        if (limbs >= len) {
            memset(a, 0, sizeof a);
            len = 0;
        } else {
            for (int i = 0; i + limbs < len; i++) a[i] = a[i + limbs];
            for (int i = len - limbs; i < len; i++) a[i] = 0;
            len -= limbs;
            if (bitsl) {
                for (int i = 0; i < len; i++) {
                    uint32_t hi = i + 1 < len ? a[i + 1] : 0;
                    a[i] = (a[i] >> bitsl) | (hi << (32 - bitsl));
                }
            }
            while (len > 0 && a[len - 1] == 0) len--;
        }
        if (half && (sticky || (len > 0 && (a[0] & 1)))) {
            int i = 0;
            for (; i < len; i++) if (++a[i] != 0) break;
            if (i == len) a[len++] = 1;
        }
    }

    /* The integer value * 10^n as decimal digits, most significant first,
     * with at least n + 1 of them so that one stands before the point. */
    char digits[1232];
    char *end = digits + sizeof digits;
    char *d = end;
    while (len > 0) {
        uint32_t chunk = iron_fixed_div1e9(a, &len);
        for (int i = 0; i < 9; i++) { *--d = (char)('0' + chunk % 10); chunk /= 10; }
    }
    while (d < end && *d == '0') d++;
    while (end - d < n + 1) *--d = '0';
    size_t count = (size_t)(end - d);
    size_t whole = count - (size_t)n;

    uint64_t pad = (uint64_t)decimals - (uint64_t)n;
    if (pad > (uint64_t)(SIZE_MAX - count - 4))
        iron_oom_abort("iron_fmt.c:Iron_float_to_fixed");
    size_t total = (neg ? 1 : 0) + count + (decimals > 0 ? 1 : 0) + (size_t)pad;
    char stack[160];
    char *buf = total < sizeof stack ? stack : (char *)malloc(total + 1);
    if (!buf) iron_oom_abort("iron_fmt.c:Iron_float_to_fixed");
    char *o = buf;
    if (neg) *o++ = '-';
    memcpy(o, d, whole); o += whole;
    if (decimals > 0) {
        *o++ = '.';
        memcpy(o, d + whole, (size_t)n); o += n;
        memset(o, '0', (size_t)pad); o += pad;
    }
    *o = '\0';
    Iron_String result = iron_string_from_cstr(buf, total);
    if (buf != stack) free(buf);
    return result;
}

/* ── printf-style formatting for generated code ─────────────────────────── */

char *iron_cstr_format(const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    char *buf = (char *)malloc((size_t)n + 1);
    if (!buf) iron_oom_abort("iron_cstr_format");
    vsnprintf(buf, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    return buf;
}

Iron_String iron_string_format(const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    char *buf = (char *)malloc((size_t)n + 1);
    if (!buf) iron_oom_abort("iron_string_format");
    vsnprintf(buf, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    Iron_String s = iron_string_from_cstr(buf, (size_t)n);
    free(buf);
    return s;
}

/* The interpolation formatter (see iron_runtime.h): two passes over the
 * same conversions, the first measuring. %S copies the bytes of an
 * Iron_String, so a string holding a zero byte is interpolated whole. */
static size_t iron_interp_pass(char *out, const char *fmt, va_list ap) {
    size_t n = 0;
    char num[32];
    for (const char *f = fmt; *f; f++) {
        const char *piece = NULL;
        size_t plen = 0;
        if (f[0] != '%') {
            piece = f; plen = 1;
        } else if (f[1] == '%') {
            piece = f + 1; plen = 1; f += 1;
        } else if (f[1] == 'S') {
            const Iron_String *s = va_arg(ap, const Iron_String *);
            piece = iron_string_cstr(s); plen = iron_string_byte_len(s); f += 1;
        } else if (f[1] == 's') {
            piece = va_arg(ap, const char *);
            if (!piece) piece = "(null)";
            plen = strlen(piece); f += 1;
        } else if (f[1] == 'l' && f[2] == 'l' && (f[3] == 'd' || f[3] == 'u')) {
            int k = f[3] == 'd'
                ? snprintf(num, sizeof num, "%lld", va_arg(ap, long long))
                : snprintf(num, sizeof num, "%llu", va_arg(ap, unsigned long long));
            piece = num; plen = k > 0 ? (size_t)k : 0; f += 3;
        } else {
            piece = f; plen = 1;   /* not produced by the emitter: kept as text */
        }
        if (out) memcpy(out + n, piece, plen);
        n += plen;
    }
    return n;
}

Iron_String iron_string_interp(const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    size_t n = iron_interp_pass(NULL, fmt, ap);
    va_end(ap);
    char *buf = (char *)malloc(n + 1);
    if (!buf) iron_oom_abort("iron_string_interp");
    iron_interp_pass(buf, fmt, ap2);
    va_end(ap2);
    buf[n] = '\0';
    Iron_String s = iron_string_from_cstr(buf, n);
    free(buf);
    return s;
}
