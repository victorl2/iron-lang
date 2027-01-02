#ifndef IRON_SIMD_H
#define IRON_SIMD_H

/* GCC bootstrap builds use the portable lane implementation for every
 * bundled kernel. Target-specific vector types use Clang extensions. */
#if defined(__GNUC__) && !defined(__clang__)
#ifndef IRON_SIMD_SCALAR
#define IRON_SIMD_SCALAR
#endif
#ifndef IRON_SIMD_BASELINE
#define IRON_SIMD_BASELINE
#endif
#endif

#if defined(_WIN32) && defined(__x86_64__) && defined(__clang__) && !defined(IRON_SIMD_SCALAR)
#define IRON_SIMD_VECTORCALL __attribute__((vectorcall))
#else
#define IRON_SIMD_VECTORCALL
#endif

/* The processors a clone of a multiversion function is compiled for.
 * `arch=` replaces the processor of the whole build, which is right while
 * that is the plain x86-64: a build for a newer one (--target-cpu) would
 * lose what its helpers were compiled with, and an always_inline helper of
 * the runtime may only go into a function that has at least its features.
 * Named features are added to those of the build instead (#1991). */
#if defined(__x86_64__) && !defined(__SSE3__)
#define IRON_SIMD_TARGET_X86_V2 target("arch=x86-64-v2")
#define IRON_SIMD_TARGET_X86_V3 target("arch=x86-64-v3")
#define IRON_SIMD_TARGET_X86_V3_PCLMUL target("arch=x86-64-v3,pclmul")
#define IRON_SIMD_TARGET_X86_V4 target("arch=x86-64-v4")
#elif defined(__x86_64__)
#define IRON_SIMD_FEATURES_X86_V2 "cx16,popcnt,sahf,sse3,ssse3,sse4.1,sse4.2"
#define IRON_SIMD_FEATURES_X86_V3 IRON_SIMD_FEATURES_X86_V2 ",avx,avx2,bmi,bmi2,f16c,fma,lzcnt,movbe,xsave"
#define IRON_SIMD_TARGET_X86_V2 target(IRON_SIMD_FEATURES_X86_V2)
#define IRON_SIMD_TARGET_X86_V3 target(IRON_SIMD_FEATURES_X86_V3)
#define IRON_SIMD_TARGET_X86_V3_PCLMUL target(IRON_SIMD_FEATURES_X86_V3 ",pclmul")
#define IRON_SIMD_TARGET_X86_V4 target(IRON_SIMD_FEATURES_X86_V3 ",avx512f,avx512bw,avx512cd,avx512dq,avx512vl")
#endif

#if defined(__SSE2__) && !defined(IRON_SIMD_SCALAR)
#define IRON_SIMD_HOST_0 1u
#else
#define IRON_SIMD_HOST_0 0u
#endif
#if defined(__SSSE3__) && !defined(IRON_SIMD_SCALAR)
#define IRON_SIMD_HOST_1 2u
#else
#define IRON_SIMD_HOST_1 0u
#endif
#if defined(__AVX2__) && !defined(IRON_SIMD_SCALAR)
#define IRON_SIMD_HOST_2 4u
#else
#define IRON_SIMD_HOST_2 0u
#endif
#if defined(__AVX512BW__) && !defined(IRON_SIMD_SCALAR)
#define IRON_SIMD_HOST_3 8u
#else
#define IRON_SIMD_HOST_3 0u
#endif
#if defined(__ARM_NEON) && !defined(IRON_SIMD_SCALAR)
#define IRON_SIMD_HOST_4 16u
#else
#define IRON_SIMD_HOST_4 0u
#endif
#if defined(__ARM_FEATURE_AES) && !defined(IRON_SIMD_SCALAR)
#define IRON_SIMD_HOST_5 32u
#else
#define IRON_SIMD_HOST_5 0u
#endif
#if defined(__wasm_simd128__) && !defined(IRON_SIMD_SCALAR)
#define IRON_SIMD_HOST_6 64u
#else
#define IRON_SIMD_HOST_6 0u
#endif
#if defined(__PCLMUL__) && !defined(IRON_SIMD_SCALAR)
#define IRON_SIMD_HOST_7 128u
#else
#define IRON_SIMD_HOST_7 0u
#endif
#define IRON_SIMD_HOST_FEATURES (IRON_SIMD_HOST_0 | IRON_SIMD_HOST_1 | IRON_SIMD_HOST_2 | IRON_SIMD_HOST_3 | IRON_SIMD_HOST_4 | IRON_SIMD_HOST_5 | IRON_SIMD_HOST_6 | IRON_SIMD_HOST_7)
#define IRON_SIMD_LOCAL_FEATURES 0u
#define iron_simd_target_has(bit) (((IRON_SIMD_HOST_FEATURES | IRON_SIMD_LOCAL_FEATURES) & (bit)) != 0)
#define iron_simd_target_width() ((int64_t)(iron_simd_target_has(8) ? 64 : iron_simd_target_has(4) ? 32 : 16))


// Vector builtins expand in generated code with the particular lane type and count.
// Keep all pointer arithmetic after range validation, including for empty views.
#ifdef IRON_SIMD_SCALAR
#define IRON_SIMD_AT(v, i) ((v).data[i])
#define iron_t_simd_splat(T, x) __extension__ ({ T _r; __auto_type _x = (x); \
    for (int _k = 0; _k < IRON_SIMD_LANES(_r); _k++) { _r.data[_k] = _x; } \
    _r; })
#define iron_t_simd_zero(T) ((T){0})
#else
#define IRON_SIMD_AT(v, i) ((v)[i])
/* Initializing from a scalar broadcasts on every Clang target. An explicit
 * vector cast on PowerPC instead puts the scalar in lane zero. */
#define iron_t_simd_splat(T, x) __extension__ ({ T _out; \
    _out = (__typeof__(_out[0]))(x); _out; })
#define iron_t_simd_zero(T) ((T)0)
#endif
#define IRON_SIMD_LANES(v) ((int64_t)(sizeof(v) / sizeof(IRON_SIMD_AT(v, 0))))
#define iron_t_simd_iota(T) __extension__ ({ T _v; for (int _j = 0; _j < IRON_SIMD_LANES(_v); _j++) { IRON_SIMD_AT(_v, _j) = _j; } \
    _v; })
/* A full-vector load or store needs one complete block. The unsigned offset
 * also rejects negative indices and matches bounded unsigned scan loops. */
#define IRON_SIMD_CHECK_FULL(view, index, value) do { \
    int64_t _lanes = IRON_SIMD_LANES(value); \
    if ((view).len < _lanes || (uint64_t)(index) > (uint64_t)((view).len - _lanes)) \
        iron_panic_index_oob(IRON_SITE, (index), (view).len); \
} while (0)
#define iron_t_simd_load(T, view, index) __extension__ ({ \
    __auto_type _b = (view); int64_t _i = (index); T _v; \
    IRON_SIMD_CHECK_FULL(_b, _i, _v); \
    __builtin_memcpy(&_v, _b.ptr + _i, sizeof(_v)); _v; })
#if defined(__clang__) && !defined(IRON_SIMD_SCALAR) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define IRON_SIMD_PARTS 1
/* Reads the first n bytes of a block of `width` (16, 32 or 64) bytes, with
 * 0 < n < width, and no others. There is no call and no copy of a length
 * known only at run time, so a loop that ends in a partial block keeps its
 * vectors in registers. The rest after the whole groups of 16 comes first: */
static inline __attribute__((always_inline)) void iron_simd_part_rest(uint64_t rest[2], const unsigned char *p, size_t n) {
    if (n >= 16) {
        /* The last 16 bytes, moved down past those of the whole groups. */
        unsigned __int128 last;
        __builtin_memcpy(&last, p + n - 16, 16);
        last = (last >> 8) >> (8 * (15 - (n & 15)));
        rest[0] = (uint64_t)last;
        rest[1] = (uint64_t)(last >> 64);
    } else if (n > 8) {
        __builtin_memcpy(&rest[0], p, 8);
        __builtin_memcpy(&rest[1], p + n - 8, 8);
        rest[1] >>= 8 * (16 - n);
    } else if (n >= 4) {
        uint32_t low, high;
        __builtin_memcpy(&low, p, 4);
        __builtin_memcpy(&high, p + n - 4, 4);
        rest[0] = low | (uint64_t)high << (8 * (n - 4));
        rest[1] = 0;
    } else {
        rest[0] = p[0] | (uint64_t)p[n >> 1] << (8 * (n >> 1)) | (uint64_t)p[n - 1] << (8 * (n - 1));
        rest[1] = 0;
    }
}
/* Then the block, with zeros after the n bytes. */
static inline __attribute__((always_inline)) void iron_simd_part_join(
        unsigned char *out, const unsigned char *p, const uint64_t rest[2], size_t n, size_t width) {
    __builtin_memset(out, 0, width);
    if (n < 16) {
        __builtin_memcpy(out, rest, 16);
    } else if (width >= 32 && n < 32) {
        __builtin_memcpy(out, p, 16);
        __builtin_memcpy(out + 16, rest, 16);
    } else if (width >= 64 && n < 48) {
        __builtin_memcpy(out, p, 32);
        __builtin_memcpy(out + 32, rest, 16);
    } else if (width >= 64) {
        __builtin_memcpy(out, p, 32);
        __builtin_memcpy(out + 32, p + 32, 16);
        __builtin_memcpy(out + 48, rest, 16);
    }
}
/* Whether the C compiler sees that x is all zero bits (-0.0 is not). */
#define IRON_SIMD_IS_ZERO(x) __extension__ ({ \
    __typeof__(x) _x = (x); uint64_t _word = 0; \
    __builtin_memcpy(&_word, &_x, sizeof(_x)); __builtin_constant_p(_word) && _word == 0; })
/* The lanes of v from lane n on become `fill`. */
#define IRON_SIMD_FILL_FROM(T, v, n, fill) do { \
    __typeof__((v) < (v)) _order, _count; \
    for (int _k = 0; _k < IRON_SIMD_LANES(_order); _k++) _order[_k] = _k; \
    _count = (__typeof__(_order[0]))(n); \
    (v) = _order < _count ? (v) : iron_t_simd_splat(T, fill); \
} while (0)
#else
#define IRON_SIMD_PARTS 0
#endif
/* The positions where a complete block starts. Compared without a sign, one
 * comparison also refuses a negative position, and in a loop over one view
 * the count is computed once. */
#define IRON_SIMD_BLOCK_STARTS(len, lanes) \
    ((uint64_t)((len) >= (lanes) ? (len) - (lanes) + 1 : 0))
/* Fixed-size memcpy becomes an unaligned vector load on complete blocks.
 * Only a partial block looks at how much is left. Keep the fill expression's
 * evaluation independent of the path. */
#define iron_t_simd_load_or(T, view, index, fill) __extension__ ({ \
    __auto_type _b = (view); int64_t _i = (index); __auto_type _tail_fill = (fill); T _v; \
    if (__builtin_expect((uint64_t)_i < IRON_SIMD_BLOCK_STARTS(_b.len, IRON_SIMD_LANES(_v)), 1)) { \
        __builtin_memcpy(&_v, _b.ptr + _i, sizeof(_v)); \
    } else { \
        if ((uint64_t)_i >= (uint64_t)_b.len) iron_panic_index_oob(IRON_SITE, _i, _b.len); \
        IRON_SIMD_LOAD_TAIL(T, _v, _b.ptr + _i, _b.len - _i, _tail_fill); \
    } _v; })
#if IRON_SIMD_PARTS
#define IRON_SIMD_LOAD_TAIL(T, v, from, n, fill) do { \
    __auto_type _from = (from); int64_t _n = (n); \
    if (sizeof(v) == 16 || sizeof(v) == 32 || sizeof(v) == 64) { \
        unsigned char _bytes[sizeof(v)]; uint64_t _rest[2]; \
        const unsigned char *_start = (const unsigned char *)_from; \
        size_t _part = (size_t)_n * sizeof(*_from); \
        IRON_SIMD_PART_REST(_rest, _start, _part); \
        iron_simd_part_join(_bytes, _start, _rest, _part, sizeof(v)); \
        __builtin_memcpy(&(v), _bytes, sizeof(v)); \
        if (!IRON_SIMD_IS_ZERO(fill)) IRON_SIMD_FILL_FROM(T, v, _n, fill); \
    } else { \
        IRON_SIMD_COPY_TAIL(T, v, _from, _n, fill); \
    } } while (0)
#else
#define IRON_SIMD_LOAD_TAIL(T, v, from, n, fill) IRON_SIMD_COPY_TAIL(T, v, from, n, fill)
#endif
#define IRON_SIMD_COPY_TAIL(T, v, from, n, fill) do { \
    (v) = iron_t_simd_splat(T, fill); \
    __builtin_memcpy(&(v), (from), (size_t)(n) * sizeof(*(from))); } while (0)
#define iron_simd_store(value, view, index) do { \
    __auto_type _v = (value); __auto_type _b = (view); int64_t _i = (index); \
    IRON_SIMD_CHECK_FULL(_b, _i, _v); \
    __builtin_memcpy(_b.ptr + _i, &_v, sizeof(_v)); } while (0)
#define iron_simd_lane(value, index) __extension__ ({ \
    __auto_type _v = (value); int64_t _i = (index); \
    if ((uint64_t)_i >= (uint64_t)IRON_SIMD_LANES(_v)) iron_panic_index_oob(IRON_SITE, _i, IRON_SIMD_LANES(_v)); \
    IRON_SIMD_AT(_v, _i); })
#define iron_simd_with(value, index, x) __extension__ ({ \
    __auto_type _v = (value); int64_t _i = (index); \
    if ((uint64_t)_i >= (uint64_t)IRON_SIMD_LANES(_v)) iron_panic_index_oob(IRON_SITE, _i, IRON_SIMD_LANES(_v)); \
    IRON_SIMD_AT(_v, _i) = (x); _v; })
#define iron_t_simd_lookup_portable(T, table, indices) __extension__ ({ \
    __auto_type _tbl = (table); T _idx = (indices), _out; \
    for (int _j = 0; _j < IRON_SIMD_LANES(_out); _j++) { IRON_SIMD_AT(_out, _j) = IRON_SIMD_AT(_tbl, IRON_SIMD_AT(_idx, _j) & 15); } \
    _out; })
#if !defined(IRON_SIMD_SCALAR) && defined(__clang__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define iron_simd_bits_packed(value) __extension__ ({ \
    __auto_type _v = (value); uint64_t _bits = 0; \
    typedef _Bool _Packed __attribute__((ext_vector_type(IRON_SIMD_LANES(_v)))); \
    _Packed _packed = __builtin_convertvector(_v != 0, _Packed); \
    __builtin_memcpy(&_bits, &_packed, sizeof(_packed)); \
    _bits & (UINT64_MAX >> (64 - IRON_SIMD_LANES(_v))); })
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
/* A true lane has every bit set. Fold the registers before narrowing
 * each pair of bytes to a pair of nibbles. The mask can stay in byte
 * lanes across a branch that asks for the individual bits later. */
static inline __attribute__((always_inline)) bool iron_simd_test_neon(const void *source, size_t n, bool all) {
    uint8x16_t chunks[4];
    __builtin_memcpy(chunks, source, n);
    uint8x16_t v = all ? chunks[0] & chunks[1] : chunks[0] | chunks[1];
    if (n == 64) {
        uint8x16_t w = all ? chunks[2] & chunks[3] : chunks[2] | chunks[3];
        v = all ? v & w : v | w;
    }
    uint64_t marks = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(v), 4)), 0);
    return all ? marks == UINT64_MAX : marks != 0;
}
#define IRON_SIMD_TEST_NEON(value, all, reduce) __extension__ ({ \
    __auto_type _mask = (value); \
    sizeof(_mask) == 32 || sizeof(_mask) == 64 \
        ? iron_simd_test_neon(&_mask, sizeof(_mask), all) : reduce(_mask) != 0; })
/* Give each true byte its bit weight, then reduce across the NEON
 * registers together. This keeps the bits in lane order and needs only
 * one vector-to-scalar move per mask. */
static inline __attribute__((always_inline)) uint64_t iron_simd_bits_neon(const void *source, size_t n) {
    const uint8x16_t weights = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
    uint8x16_t chunks[4];
    __builtin_memcpy(chunks, source, n);
    uint8x16_t pairs_lo = vpaddq_u8(chunks[0] & weights, chunks[1] & weights);
    if (n == 32) {
        uint8x16_t quads = vpaddq_u8(pairs_lo, pairs_lo);
        return vgetq_lane_u32(vreinterpretq_u32_u8(vpaddq_u8(quads, quads)), 0);
    }
    uint8x16_t pairs_hi = vpaddq_u8(chunks[2] & weights, chunks[3] & weights);
    uint8x16_t quads = vpaddq_u8(pairs_lo, pairs_hi);
    return vgetq_lane_u64(vreinterpretq_u64_u8(vpaddq_u8(quads, quads)), 0);
}
#define iron_simd_bits(value) __extension__ ({ \
    __auto_type _source = (value); uint64_t _result; \
    if ((sizeof(_source) == 32 || sizeof(_source) == 64) && IRON_SIMD_LANES(_source) == sizeof(_source)) { \
        __auto_type _mask = _source != 0; _result = iron_simd_bits_neon(&_mask, sizeof(_mask)); \
    } else { _result = iron_simd_bits_packed(_source); } \
    _result; })
#elif defined(__wasm_simd128__)
/* Pack each 128-bit group explicitly. Wide packed _Bool vectors do not
 * retain lane order with the pinned Emscripten wasm32 backend. */
typedef signed char Iron_SimdWasmByteChunk __attribute__((vector_size(16)));
#define iron_simd_bits(value) __extension__ ({ \
    __auto_type _v = (value); uint64_t _bits = 0; \
    typedef signed char _TruthBytes __attribute__((ext_vector_type(IRON_SIMD_LANES(_v)))); \
    _TruthBytes _truth = __builtin_convertvector(_v != 0, _TruthBytes); \
    if (sizeof(_truth) >= 16) { \
        for (size_t _i = 0; _i < sizeof(_truth); _i += 16) { \
            Iron_SimdWasmByteChunk _chunk; \
            __builtin_memcpy(&_chunk, (const char *)&_truth + _i, sizeof(_chunk)); \
            _bits |= (uint64_t)__builtin_wasm_bitmask_i8x16(_chunk) << _i; \
        } \
    } else { \
        for (size_t _i = 0; _i < sizeof(_truth); ++_i) _bits |= (uint64_t)(_truth[_i] != 0) << _i; \
    } \
    _bits; })
#else
#define iron_simd_bits(value) iron_simd_bits_packed(value)
#endif
#else
#define iron_simd_bits(value) __extension__ ({ \
    __auto_type _v = (value); uint64_t _bits = 0; \
    for (int _j = 0; _j < IRON_SIMD_LANES(_v); _j++) { _bits |= (uint64_t)(IRON_SIMD_AT(_v, _j) != 0) << _j; } \
    _bits; })
#endif
/* What a search asks of 16 byte lanes: is one set (the marks are not 0),
 * and which is the first (64 when none is, as trailing_zeros() of the bits
 * says). NEON: the top four bits of each pair of nibbles, a shift and a
 * move, where the bits take a table and three additions. */
#if !defined(IRON_SIMD_SCALAR) && defined(__clang__) && defined(__aarch64__) && defined(__ARM_NEON) && \
    __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define iron_simd_marks(value) __extension__ ({ \
    __auto_type _m16 = (value); \
    vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16((uint16x8_t)(_m16 != 0), 4)), 0); })
static inline __attribute__((always_inline)) int64_t iron_simd_first_mark(uint64_t marks) {
    return marks ? __builtin_ctzll(marks) >> 2 : 64;
}
#else
#define iron_simd_marks(value) iron_simd_bits(value)
#define iron_simd_first_mark(marks) iron_ctz_u64(marks)
#endif
/* Count one bit per lane, including masks shorter than a byte and those
 * wider than a machine word. The order of the packed bits is immaterial.
 * The builtin takes a vector of bits since clang 22; an older one (the
 * system's, which the coverage build uses) counts the lanes. */
#if !defined(IRON_SIMD_SCALAR) && defined(__clang__) && !defined(__apple_build_version__) && __clang_major__ >= 22
#define iron_simd_count(value) __extension__ ({ \
    __auto_type _v = (value); \
    typedef _Bool _Packed __attribute__((ext_vector_type(IRON_SIMD_LANES(_v)))); \
    (int64_t)__builtin_popcountg(__builtin_convertvector(_v != 0, _Packed)); })
#else
#define iron_simd_count(value) __extension__ ({ \
    __auto_type _v = (value); int64_t _count = 0; \
    for (int _j = 0; _j < IRON_SIMD_LANES(_v); _j++) { _count += IRON_SIMD_AT(_v, _j) != 0; } \
    _count; })
#endif
#ifdef IRON_SIMD_SCALAR
#define IRON_SIMD_BINARY(T, a, b, expr) __extension__ ({ \
    __auto_type _a = (a); __auto_type _b = (b); T _r; \
    for (int _j = 0; _j < IRON_SIMD_LANES(_r); _j++) { \
        __auto_type _x = _a.data[_j]; __auto_type _y = _b.data[_j]; _r.data[_j] = (expr); \
    } _r; })
#define iron_simd_any(v) (iron_simd_count(v) != 0)
#define iron_simd_none(v) (!iron_simd_any(v))
#define iron_simd_all(v) (iron_simd_count(v) == IRON_SIMD_LANES(v))
#define iron_simd_neg(a) __extension__ ({ __auto_type _v = (a); \
    for (int _j = 0; _j < IRON_SIMD_LANES(_v); _j++) { _v.data[_j] = -_v.data[_j]; } \
    _v; })
#define iron_simd_not(a) __extension__ ({ __auto_type _v = (a); \
    for (int _j = 0; _j < IRON_SIMD_LANES(_v); _j++) { _v.data[_j] = ~_v.data[_j]; } \
    _v; })
#define iron_simd_select(m, a, b) __extension__ ({ __auto_type _m = (m); __auto_type _v = (a); __auto_type _w = (b); \
    for (int _j = 0; _j < IRON_SIMD_LANES(_v); _j++) { if (!_m.data[_j]) _v.data[_j] = _w.data[_j]; } \
    _v; })
#define iron_simd_add(a, b) IRON_SIMD_BINARY(__typeof__(a), a, b, _x + _y)
#define iron_simd_sub(a, b) IRON_SIMD_BINARY(__typeof__(a), a, b, _x - _y)
#define iron_simd_mul(a, b) IRON_SIMD_BINARY(__typeof__(a), a, b, _x * _y)
#define iron_simd_div(a, b) IRON_SIMD_BINARY(__typeof__(a), a, b, _x / _y)
#define iron_simd_band(a, b) IRON_SIMD_BINARY(__typeof__(a), a, b, _x & _y)
#define iron_simd_bor(a, b) IRON_SIMD_BINARY(__typeof__(a), a, b, _x | _y)
#define iron_simd_bxor(a, b) IRON_SIMD_BINARY(__typeof__(a), a, b, _x ^ _y)
/* GCC bootstrap builds and --simd=off use checked scalar arithmetic.
 * On overflow the sign of the right operand determines the bound. */
#define IRON_SIMD_LANE_MIN(x) _Generic((x), \
    int8_t: INT8_MIN, int16_t: INT16_MIN, int32_t: INT32_MIN, int64_t: INT64_MIN, default: 0)
#define IRON_SIMD_LANE_MAX(x) _Generic((x), \
    int8_t: INT8_MAX, int16_t: INT16_MAX, int32_t: INT32_MAX, int64_t: INT64_MAX, \
    uint8_t: UINT8_MAX, uint16_t: UINT16_MAX, uint32_t: UINT32_MAX, uint64_t: UINT64_MAX)
#define IRON_SIMD_NEGATIVE_LANE(x) (IRON_SIMD_LANE_MIN(x) < 0 && ((uint64_t)(x) >> 63))
#define IRON_SIMD_SATURATE_LANE(overflow, x, y, clamp_low) __extension__ ({ \
    __typeof__(x) _result; \
    if (overflow((x), (y), &_result)) \
        _result = (clamp_low) ? IRON_SIMD_LANE_MIN(x) : IRON_SIMD_LANE_MAX(x); \
    _result; })
#define iron_simd_add_sat(a, b) IRON_SIMD_BINARY(__typeof__(a), a, b, \
    IRON_SIMD_SATURATE_LANE(__builtin_add_overflow, _x, _y, IRON_SIMD_NEGATIVE_LANE(_y)))
#define iron_simd_sub_sat(a, b) IRON_SIMD_BINARY(__typeof__(a), a, b, \
    IRON_SIMD_SATURATE_LANE(__builtin_sub_overflow, _x, _y, !IRON_SIMD_NEGATIVE_LANE(_y)))
#define iron_t_simd_eq(T, a, b) IRON_SIMD_BINARY(T, a, b, -(_x == _y))
#define iron_t_simd_neq(T, a, b) IRON_SIMD_BINARY(T, a, b, -(_x != _y))
#define iron_t_simd_lt(T, a, b) IRON_SIMD_BINARY(T, a, b, -(_x < _y))
#define iron_t_simd_lte(T, a, b) IRON_SIMD_BINARY(T, a, b, -(_x <= _y))
#define iron_t_simd_gt(T, a, b) IRON_SIMD_BINARY(T, a, b, -(_x > _y))
#define iron_t_simd_gte(T, a, b) IRON_SIMD_BINARY(T, a, b, -(_x >= _y))
#else
#define iron_simd_neg(a) (-(a))
#define iron_simd_not(a) (~(a))
#ifdef IRON_SIMD_TEST_NEON
#define iron_simd_any(v) IRON_SIMD_TEST_NEON(v, false, __builtin_reduce_or)
#define iron_simd_all(v) IRON_SIMD_TEST_NEON(v, true, __builtin_reduce_and)
#define iron_simd_none(v) (!iron_simd_any(v))
#else
#define iron_simd_any(v) (__builtin_reduce_or(v) != 0)
#define iron_simd_all(v) (__builtin_reduce_and(v) != 0)
#define iron_simd_none(v) (__builtin_reduce_or(v) == 0)
#endif
#define iron_simd_add(a, b) ((a) + (b))
#define iron_simd_sub(a, b) ((a) - (b))
#define iron_simd_mul(a, b) ((a) * (b))
#define iron_simd_div(a, b) ((a) / (b))
#define iron_t_simd_eq(T, a, b) ((T)((a) == (b)))
#define iron_t_simd_neq(T, a, b) ((T)((a) != (b)))
#define iron_t_simd_lt(T, a, b) ((T)((a) < (b)))
#define iron_t_simd_lte(T, a, b) ((T)((a) <= (b)))
#define iron_t_simd_gt(T, a, b) ((T)((a) > (b)))
#define iron_t_simd_gte(T, a, b) ((T)((a) >= (b)))
#define iron_simd_band(a, b) ((a) & (b))
#define iron_simd_bor(a, b) ((a) | (b))
#define iron_simd_bxor(a, b) ((a) ^ (b))
#define iron_simd_select(mask, a, b) ((mask) ? (a) : (b))
#define iron_simd_add_sat(a, b) __builtin_elementwise_add_sat((a), (b))
#define iron_simd_sub_sat(a, b) __builtin_elementwise_sub_sat((a), (b))

#endif

/* Operands reach these macros after SSA evaluation. Bind each input once so
 * reductions, shuffles and filling loads keep source evaluation order. */
#define IRON_SIMD_MAP(T, value, expr) __extension__ ({ __auto_type _in = (value); T _out; \
    for (int _i = 0; _i < IRON_SIMD_LANES(_out); _i++) { \
        __auto_type _x = IRON_SIMD_AT(_in, _i); IRON_SIMD_AT(_out, _i) = (expr); \
    } _out; })
#define IRON_SIMD_ZIP(a, b, expr) __extension__ ({ __auto_type _av = (a); __auto_type _bv = (b); __typeof__(_av) _out; \
    for (int _i = 0; _i < IRON_SIMD_LANES(_out); _i++) { \
        __auto_type _x = IRON_SIMD_AT(_av, _i); __auto_type _y = IRON_SIMD_AT(_bv, _i); \
        IRON_SIMD_AT(_out, _i) = (expr); \
    } _out; })
#ifdef IRON_SIMD_SCALAR
#define iron_t_simd_from_lanes(T, ...) ((T){.data = {__VA_ARGS__}})
#else
#define iron_t_simd_from_lanes(T, ...) ((T){__VA_ARGS__})
#endif
#define iron_t_simd_from_array(T, ...) __extension__ ({ __auto_type _src = (__VA_ARGS__); T _out; __builtin_memcpy(&_out, _src.data, sizeof(_out)); _out; })
#define iron_t_simd_to_array(T, a) __extension__ ({ __auto_type _src = (a); T _out = {.len = IRON_SIMD_LANES(_src)}; __builtin_memcpy(_out.data, &_src, sizeof(_src)); _out; })
/* A packed Clang boolean vector stores lane zero in the low bit on the
 * little-endian native targets. Keep the two words in lane order when
 * crossing 64 lanes. The scalar and wasm representations below use the
 * explicit lane mapping. */
#if defined(__clang__) && !defined(IRON_SIMD_SCALAR) && !defined(__wasm__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define iron_t_simd_from_bits(T, b) __extension__ ({ \
    uint64_t _bits = (b); T _out; \
    typedef _Bool _Packed __attribute__((ext_vector_type(IRON_SIMD_LANES(_out)))); \
    _Packed _packed; __builtin_memcpy(&_packed, &_bits, sizeof(_packed)); \
    -__builtin_convertvector(_packed, __typeof__(_out)); })
#define iron_t_simd_from_bits_pair(T, ...) __extension__ ({ \
    __auto_type _p = (__VA_ARGS__); uint64_t _words[2] = {_p.v0, _p.v1}; \
    typedef _Bool _Packed __attribute__((ext_vector_type(128))); \
    _Packed _packed; __builtin_memcpy(&_packed, _words, sizeof(_packed)); \
    -__builtin_convertvector(_packed, T); })
#define iron_t_simd_bits_pair(T, a) __extension__ ({ \
    __auto_type _src = (a); \
    typedef __typeof__(IRON_SIMD_AT(_src, 0)) _Half __attribute__((ext_vector_type(64))); \
    _Half _low, _high; \
    __builtin_memcpy(&_low, &_src, sizeof(_low)); \
    __builtin_memcpy(&_high, (const uint8_t *)&_src + sizeof(_low), sizeof(_high)); \
    (T){iron_simd_bits(_low), iron_simd_bits(_high)}; })
#else
#define iron_t_simd_from_bits(T, b) __extension__ ({ uint64_t _bits = (b); T _out; \
    for (int _i = 0; _i < IRON_SIMD_LANES(_out); _i++) IRON_SIMD_AT(_out, _i) = -((_bits >> _i) & 1u); _out; })
#define iron_t_simd_from_bits_pair(T, ...) __extension__ ({ __auto_type _p = (__VA_ARGS__); T _out; \
    for (int _i = 0; _i < 128; _i++) IRON_SIMD_AT(_out, _i) = -(((_i < 64 ? _p.v0 : _p.v1) >> (_i & 63)) & 1u); _out; })
#define iron_t_simd_bits_pair(T, a) __extension__ ({ __auto_type _src = (a); T _out = {0}; \
    for (int _i = 0; _i < 64; _i++) { \
        _out.v0 |= (uint64_t)(IRON_SIMD_AT(_src, _i) != 0) << _i; \
        _out.v1 |= (uint64_t)(IRON_SIMD_AT(_src, _i + 64) != 0) << _i; \
    } _out; })
#endif
#define iron_simd_blend(a, b, m) iron_simd_select(m, a, b)
#define IRON_SIMD_ABS_LANES(a) IRON_SIMD_MAP(__typeof__(a), a, _Generic((_x), float: __builtin_fabsf((float)_x), double: __builtin_fabs((double)_x), default: (_x < 0 ? -_x : _x)))
#ifdef IRON_SIMD_SCALAR
#define iron_simd_min(a, b) IRON_SIMD_ZIP(a, b, __builtin_elementwise_min(_x, _y))
#define iron_simd_max(a, b) IRON_SIMD_ZIP(a, b, __builtin_elementwise_max(_x, _y))
#define iron_simd_abs(a) IRON_SIMD_ABS_LANES(a)
#else
/* clang 21 and later want another name for these on floats, which earlier ones
 * do not have. The rule for NaN is the same. */
#if defined(__clang__) && defined(__has_warning)
#if __has_warning("-Wdeprecated-builtins")
#pragma clang diagnostic ignored "-Wdeprecated-builtins"
#endif
#endif
/* Whole vectors: clang keeps a loop over 32 lanes or more as it is written,
 * and every turn of it went through the stack. */
#define iron_simd_min(a, b) __builtin_elementwise_min((a), (b))
#define iron_simd_max(a, b) __builtin_elementwise_max((a), (b))
#define iron_simd_abs(a) __extension__ ({ __auto_type _signed = (a); \
    if (IRON_SIMD_IS_FLOAT(_signed[0])) _signed = IRON_SIMD_ABS_LANES(_signed); \
    else if (IRON_SIMD_IS_SIGNED(_signed[0])) _signed = (_signed < (__typeof__(_signed))0) ? -_signed : _signed; \
    _signed; })
#endif
#define iron_simd_reverse(a) IRON_SIMD_MAP(__typeof__(a), a, IRON_SIMD_AT(_in, IRON_SIMD_LANES(_in) - 1 - _i))
#define iron_t_simd_low(T, value) __extension__ ({ \
    __auto_type _src = (value); T _out; \
    __builtin_memcpy(&_out, &_src, sizeof(_out)); _out; })
#define iron_t_simd_high(T, value) __extension__ ({ \
    __auto_type _src = (value); T _out; \
    __builtin_memcpy(&_out, (const uint8_t *)&_src + sizeof(_out), sizeof(_out)); _out; })
/* The analyzer checks the constant lane count. Copy the two contiguous
 * pieces so wide vectors lower to native shuffles or extracts. */
#define iron_simd_prev(a, k, before) __extension__ ({ \
    __auto_type _before = (before); __auto_type _now = (a); __typeof__(_now) _out; \
    size_t _bytes = (size_t)(k) * sizeof(IRON_SIMD_AT(_now, 0)); \
    __builtin_memcpy(&_out, (const uint8_t *)&_before + sizeof(_before) - _bytes, _bytes); \
    __builtin_memcpy((uint8_t *)&_out + _bytes, &_now, sizeof(_out) - _bytes); _out; })
#define IRON_SIMD_REDUCE(a, expr) __extension__ ({ __auto_type _r = (a); \
    for (int _width = 1; _width < IRON_SIMD_LANES(_r); _width *= 2) { \
        for (int _i = 0; _i < IRON_SIMD_LANES(_r); _i += 2 * _width) { \
            __auto_type _x = IRON_SIMD_AT(_r, _i); __auto_type _y = IRON_SIMD_AT(_r, _i + _width); IRON_SIMD_AT(_r, _i) = (expr); \
        } \
    } IRON_SIMD_AT(_r, 0); })
#ifdef IRON_SIMD_SCALAR
#define iron_simd_reduce_add(a) IRON_SIMD_REDUCE(a, _x + _y)
#define iron_simd_reduce_min(a) IRON_SIMD_REDUCE(a, __builtin_elementwise_min(_x, _y))
#define iron_simd_reduce_max(a) IRON_SIMD_REDUCE(a, __builtin_elementwise_max(_x, _y))
#define iron_simd_reduce_and(a) IRON_SIMD_REDUCE(a, _x & _y)
#define iron_simd_reduce_or(a) IRON_SIMD_REDUCE(a, _x | _y)
#define iron_simd_reduce_xor(a) IRON_SIMD_REDUCE(a, _x ^ _y)
#else
/* These associative integer reductions can fold whole native registers. */
#define iron_simd_reduce_and(a) __builtin_reduce_and(a)
/* So are the others on integers. On floats the order of the pairs is part of
 * the result. The builtins refuse a vector of floats also in a branch that is
 * not taken, so they get one of integers there. */
#define IRON_SIMD_INTEGERS(v) __builtin_choose_expr(IRON_SIMD_IS_FLOAT((v)[0]), \
    (int32_t __attribute__((ext_vector_type(4)))){0}, (v))
#define IRON_SIMD_REDUCE_WITH(builtin, a, expr) __extension__ ({ __auto_type _all = (a); \
    __typeof__(_all[0]) _one; \
    if (IRON_SIMD_IS_FLOAT(_all[0])) _one = IRON_SIMD_REDUCE(_all, expr); \
    else _one = (__typeof__(_all[0]))builtin(IRON_SIMD_INTEGERS(_all)); \
    _one; })
#define iron_simd_reduce_add(a) IRON_SIMD_REDUCE_WITH(__builtin_reduce_add, a, _x + _y)
#define iron_simd_reduce_min(a) IRON_SIMD_REDUCE_WITH(__builtin_reduce_min, a, __builtin_elementwise_min(_x, _y))
#define iron_simd_reduce_max(a) IRON_SIMD_REDUCE_WITH(__builtin_reduce_max, a, __builtin_elementwise_max(_x, _y))
#define iron_simd_reduce_or(a) __builtin_reduce_or(a)
#define iron_simd_reduce_xor(a) __builtin_reduce_xor(a)
#endif
#define IRON_SIMD_SHL(x, y) ((uint64_t)(y) < sizeof(x) * 8u ? ((uint64_t)(x) << (y)) : 0)
/* Two individually valid shifts give sign fill for a signed lane and zero
 * for an unsigned lane when the requested count reaches its width. */
#define IRON_SIMD_SHR(x, y) ((uint64_t)(y) < sizeof(x) * 8u ? ((x) >> (y)) : (((x) >> (sizeof(x) * 8u - 1)) >> 1))
#ifdef IRON_SIMD_SCALAR
#define iron_simd_shl_scalar(a, k) __extension__ ({ __auto_type _k = (k); IRON_SIMD_MAP(__typeof__(a), a, IRON_SIMD_SHL(_x, _k)); })
#define iron_simd_shr_scalar(a, k) __extension__ ({ __auto_type _k = (k); IRON_SIMD_MAP(__typeof__(a), a, IRON_SIMD_SHR(_x, _k)); })
#else
/* Validate a uniform count once, then let the backend shift the entire
 * vector. Unsigned left shifts preserve the low bits of signed lanes too. */
#define iron_simd_shl_scalar(a, k) __extension__ ({ \
    __auto_type _v = (a); uint64_t _count = (uint64_t)(k); \
    typedef __typeof__(__builtin_choose_expr(sizeof(_v[0]) == 1, (uint8_t)0, \
                       __builtin_choose_expr(sizeof(_v[0]) == 2, (uint16_t)0, \
                       __builtin_choose_expr(sizeof(_v[0]) == 4, (uint32_t)0, (uint64_t)0)))) _Lane; \
    typedef _Lane _Unsigned __attribute__((ext_vector_type(IRON_SIMD_LANES(_v)))); \
    _Unsigned _bits = __builtin_bit_cast(_Unsigned, _v); \
    _bits = _count < 8 * sizeof(_Lane) ? _bits << (_Lane)_count : (_Unsigned)0; \
    __builtin_bit_cast(__typeof__(_v), _bits); })
#define iron_simd_shr_scalar(a, k) __extension__ ({ \
    __auto_type _v = (a); uint64_t _count = (uint64_t)(k); \
    typedef __typeof__(_v[0]) _Lane; \
    __typeof__(_v) _out; \
    if (_count < 8 * sizeof(_Lane)) _out = _v >> (_Lane)_count; \
    else if (IRON_SIMD_IS_SIGNED(_v[0])) _out = _v >> (_Lane)(8 * sizeof(_Lane) - 1); \
    else _out = (__typeof__(_v))0; \
    _out; })
#endif
#define iron_simd_shl_vector(a, b) IRON_SIMD_ZIP(a, b, IRON_SIMD_SHL(_x, _y))
#define iron_simd_shr_vector(a, b) IRON_SIMD_ZIP(a, b, IRON_SIMD_SHR(_x, _y))
#define iron_t_simd_bitcast(T, a) __extension__ ({ __auto_type _src = (a); T _dst; __builtin_memcpy(&_dst, &_src, sizeof(_dst)); _dst; })
#define IRON_SIMD_IS_FLOAT(x) _Generic((x), float: 1, double: 1, default: 0)
#define IRON_SIMD_IS_SIGNED(x) (((__typeof__(x))(-1)) < (__typeof__(x))0)
/* 128-bit bounds represent both UINT64_MAX and INT64_MIN exactly. Test
 * floating inputs against the exclusive upper bound before their C cast. */
#define IRON_SIMD_CAST(dst, x, saturate) __extension__ ({ \
    __typeof__(dst) _converted; \
    if (IRON_SIMD_IS_FLOAT(dst) || (!(saturate) && !IRON_SIMD_IS_FLOAT(x))) { _converted = (x); } \
    else { \
        __int128 _limit = (__int128)1 << (sizeof(dst) * 8 - (IRON_SIMD_IS_SIGNED(dst) ? 1 : 0)); \
        __int128 _min = IRON_SIMD_IS_SIGNED(dst) ? -_limit : 0; \
        if (IRON_SIMD_IS_FLOAT(x)) { \
            double _f = (double)(x); \
            _converted = _f != _f ? 0 : _f >= (double)_limit ? (__typeof__(dst))(_limit - 1) : \
                         _f <= (double)_min ? (__typeof__(dst))_min : (__typeof__(dst))_f; \
        } else { __int128 _v = (__int128)(x); _converted = _v >= _limit ? _limit - 1 : _v < _min ? _min : _v; } \
    } _converted; })
#ifdef IRON_SIMD_SCALAR
#define iron_t_simd_convert(T, a) IRON_SIMD_MAP(T, a, IRON_SIMD_CAST(IRON_SIMD_AT(_out, 0), _x, 0))
#else
/* A float to an integer has a rule of its own for each lane. The others are
 * what C does, and clang has them for whole vectors: written lane by lane,
 * UInt16 to UInt8 was fifteen moves of one byte. */
#define iron_t_simd_convert(T, a) __extension__ ({ __auto_type _whole = (a); T _converted_whole; \
    if (IRON_SIMD_IS_FLOAT(_converted_whole[0]) || !IRON_SIMD_IS_FLOAT(_whole[0])) \
        _converted_whole = __builtin_convertvector(_whole, T); \
    else _converted_whole = IRON_SIMD_MAP(T, _whole, IRON_SIMD_CAST(IRON_SIMD_AT(_out, 0), _x, 0)); \
    _converted_whole; })
#endif
#define IRON_SIMD_NARROW_LANES(T, a) IRON_SIMD_MAP(T, a, IRON_SIMD_CAST(IRON_SIMD_AT(_out, 0), _x, 1))
#ifdef IRON_SIMD_SCALAR
#define iron_t_simd_narrow_sat(T, a) IRON_SIMD_NARROW_LANES(T, a)
#else
/* Between integers the lanes are held to the range that both types have, in
 * the type they come from, and then converted: whole vectors as well. */
#define IRON_SIMD_LOWEST(x) (IRON_SIMD_IS_SIGNED(x) ? -((__int128)1 << (sizeof(x) * 8 - 1)) : (__int128)0)
#define IRON_SIMD_HIGHEST(x) (((__int128)1 << (sizeof(x) * 8 - (IRON_SIMD_IS_SIGNED(x) ? 1 : 0))) - 1)
#define iron_t_simd_narrow_sat(T, a) __extension__ ({ __auto_type _wide = (a); T _narrow; \
    if (IRON_SIMD_IS_FLOAT(_narrow[0]) || IRON_SIMD_IS_FLOAT(_wide[0])) _narrow = IRON_SIMD_NARROW_LANES(T, _wide); \
    else { \
        typedef __typeof__(_wide[0]) _From; \
        __int128 _low = IRON_SIMD_LOWEST(_narrow[0]), _high = IRON_SIMD_HIGHEST(_narrow[0]); \
        if (_low < IRON_SIMD_LOWEST(_wide[0])) _low = IRON_SIMD_LOWEST(_wide[0]); \
        if (_high > IRON_SIMD_HIGHEST(_wide[0])) _high = IRON_SIMD_HIGHEST(_wide[0]); \
        _wide = __builtin_elementwise_max(_wide, (__typeof__(_wide))(_From)_low); \
        _wide = __builtin_elementwise_min(_wide, (__typeof__(_wide))(_From)_high); \
        _narrow = __builtin_convertvector(_wide, T); \
    } \
    _narrow; })
#endif

#define iron_t_simd_concat(T, a, b) __extension__ ({ __auto_type _av = (a); __auto_type _bv = (b); T _out; \
    __builtin_memcpy(&_out, &_av, sizeof(_av)); __builtin_memcpy((char *)&_out + sizeof(_av), &_bv, sizeof(_bv)); _out; })
#define iron_t_simd_shuffle(T, a, b, ...) __extension__ ({ __auto_type _av = (a); __auto_type _bv = (b); __auto_type _idx = (__VA_ARGS__); T _out; \
    int _n = IRON_SIMD_LANES(_av); for (int _i = 0; _i < IRON_SIMD_LANES(_out); _i++) { int _j = _idx.data[_i]; \
        IRON_SIMD_AT(_out, _i) = _j < _n ? IRON_SIMD_AT(_av, _j) : IRON_SIMD_AT(_bv, _j - _n); } _out; })
/* The same with the lanes written in the call, as emit_c.c does when it knows
 * them: Clang unrolls the loop above for few lanes only, and then takes the
 * lanes of a wide vector one at a time through memory. */
#ifdef IRON_SIMD_SCALAR
#define iron_t_simd_shuffle_lanes(T, a, b, ...) __extension__ ({ __auto_type _av = (a); __auto_type _bv = (b); T _out; \
    static const uint8_t _idx[] = {__VA_ARGS__}; \
    int _n = IRON_SIMD_LANES(_av); for (int _i = 0; _i < IRON_SIMD_LANES(_out); _i++) { int _j = _idx[_i]; \
        IRON_SIMD_AT(_out, _i) = _j < _n ? IRON_SIMD_AT(_av, _j) : IRON_SIMD_AT(_bv, _j - _n); } _out; })
#else
#define iron_t_simd_shuffle_lanes(T, a, b, ...) __extension__ ({ __auto_type _av = (a); __auto_type _bv = (b); \
    (T)__builtin_shufflevector(_av, _bv, __VA_ARGS__); })
#endif

typedef struct { uint64_t high, low; } Iron_SimdProduct;
static inline Iron_SimdProduct iron_simd_product_portable(uint64_t a, uint64_t b) {
    Iron_SimdProduct product = {0, (b & 1u) ? a : 0};
    for (unsigned bit = 1; bit < 64; bit++) {
        if ((b >> bit) & 1u) {
            product.low ^= a << bit;
            product.high ^= a >> (64 - bit);
        }
    }
    return product;
}
#if defined(__clang__) && defined(__aarch64__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
__attribute__((target("aes"), unused)) static inline Iron_SimdProduct iron_simd_product_native(uint64_t a, uint64_t b) {
    unsigned __int128 bits = (unsigned __int128)__builtin_neon_vmull_p64(a, b);
    return (Iron_SimdProduct){(uint64_t)(bits >> 64), (uint64_t)bits};
}
#define IRON_SIMD_PRODUCT(a, b) (iron_simd_target_has(32) ? iron_simd_product_native(a, b) : iron_simd_product_portable(a, b))
#elif defined(__clang__) && defined(__x86_64__)
__attribute__((target("pclmul"), unused)) static inline Iron_SimdProduct iron_simd_product_native(uint64_t a, uint64_t b) {
    typedef long long Pair __attribute__((vector_size(16)));
    Pair product = __builtin_ia32_pclmulqdq128(((Pair){(long long)a, 0}), ((Pair){(long long)b, 0}), 0);
    return (Iron_SimdProduct){(uint64_t)product[1], (uint64_t)product[0]};
}
#define IRON_SIMD_PRODUCT(a, b) (iron_simd_target_has(128) ? iron_simd_product_native(a, b) : iron_simd_product_portable(a, b))
#else
#define IRON_SIMD_PRODUCT(a, b) iron_simd_product_portable(a, b)
#endif
#define iron_t_simd_carryless_mul(T, a, b) __extension__ ({ Iron_SimdProduct _p = IRON_SIMD_PRODUCT(a, b); (T){_p.high, _p.low}; })

/* Use one 16-byte lookup per group. Partial groups use local zero-padded
 * storage so their source and result stay inside the logical vector.
 * An index with its top bit set gives zero in iron_simd_table_or_zero. */
#if defined(__clang__) && !defined(IRON_SIMD_SCALAR) && defined(__aarch64__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
typedef signed char Iron_SimdTable __attribute__((vector_size(16)));
static inline Iron_SimdTable iron_simd_table_or_zero(Iron_SimdTable table, Iron_SimdTable indices) {
    return __builtin_neon_vqtbl1q_v(table, indices, 48);
}
static inline Iron_SimdTable iron_simd_table_native(Iron_SimdTable table, Iron_SimdTable indices) {
    return iron_simd_table_or_zero(table, indices & 15);
}
#define IRON_SIMD_FAST_TABLE 1
#elif defined(__clang__) && !defined(IRON_SIMD_SCALAR) && defined(__x86_64__)
typedef char Iron_SimdTable __attribute__((vector_size(16)));
__attribute__((target("ssse3"), unused)) static inline Iron_SimdTable iron_simd_table_or_zero(Iron_SimdTable table, Iron_SimdTable indices) {
    return __builtin_ia32_pshufb128(table, indices);
}
__attribute__((target("ssse3"), unused)) static inline Iron_SimdTable iron_simd_table_native(Iron_SimdTable table, Iron_SimdTable indices) {
    return iron_simd_table_or_zero(table, indices & 15);
}
#define IRON_SIMD_FAST_TABLE iron_simd_target_has(2)
#elif defined(__clang__) && !defined(IRON_SIMD_SCALAR) && defined(__wasm_simd128__)
typedef signed char Iron_SimdTable __attribute__((vector_size(16)));
static inline Iron_SimdTable iron_simd_table_or_zero(Iron_SimdTable table, Iron_SimdTable indices) {
    return __builtin_wasm_swizzle_i8x16(table, indices);
}
static inline Iron_SimdTable iron_simd_table_native(Iron_SimdTable table, Iron_SimdTable indices) {
    return iron_simd_table_or_zero(table, indices & 15);
}
#define IRON_SIMD_FAST_TABLE 1
#endif
/* Sixteen bytes from position 16 - k on move the last k bytes of a group to
 * its start and put zeros after them. */
static const unsigned char iron_simd_part_moves[32] __attribute__((unused)) = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
    128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128};
#ifdef IRON_SIMD_FAST_TABLE
/* iron_simd_part_rest with one table lookup where 16 bytes can be read. */
#define IRON_SIMD_PART_REST(rest, start, n) do { \
    if (IRON_SIMD_FAST_TABLE && (n) >= 16) { \
        Iron_SimdTable _last, _move; \
        __builtin_memcpy(&_last, (start) + (n) - 16, 16); \
        __builtin_memcpy(&_move, iron_simd_part_moves + 16 - ((n) & 15), 16); \
        _last = iron_simd_table_or_zero(_last, _move); \
        __builtin_memcpy((rest), &_last, 16); \
    } else { iron_simd_part_rest((rest), (start), (n)); } } while (0)
#define iron_t_simd_lookup(T, table, indices) __extension__ ({ \
    __auto_type _table = (table); T _indices = (indices), _result; \
    if (IRON_SIMD_FAST_TABLE) { \
        Iron_SimdTable _tab; __builtin_memcpy(&_tab, &_table, 16); \
        for (size_t _pos = 0; _pos < sizeof(T); _pos += 16) { \
            size_t _n = sizeof(T) < 16 ? sizeof(T) : 16; Iron_SimdTable _chunk = {0}; \
            __builtin_memcpy(&_chunk, (const char *)&_indices + _pos, _n); \
            _chunk = iron_simd_table_native(_tab, _chunk); \
            __builtin_memcpy((char *)&_result + _pos, &_chunk, _n); \
        } \
    } else { _result = iron_t_simd_lookup_portable(T, _table, _indices); } _result; })
#else
#define IRON_SIMD_PART_REST(rest, start, n) iron_simd_part_rest((rest), (start), (n))
#define iron_t_simd_lookup(T, table, indices) iron_t_simd_lookup_portable(T, table, indices)
#endif
#define IRON_SIMD_PREFIX_XOR(x, fallback) ((iron_simd_target_has(32) || iron_simd_target_has(128)) ? \
    (__typeof__(x))IRON_SIMD_PRODUCT((uint64_t)(x), UINT64_MAX).low : fallback(x))
#define iron_simd_prefix_xor_u8(x) IRON_SIMD_PREFIX_XOR(x, iron_prefix_xor_u8)
#define iron_simd_prefix_xor_u16(x) IRON_SIMD_PREFIX_XOR(x, iron_prefix_xor_u16)
#define iron_simd_prefix_xor_u32(x) IRON_SIMD_PREFIX_XOR(x, iron_prefix_xor_u32)
#define iron_simd_prefix_xor_u64(x) IRON_SIMD_PREFIX_XOR(x, iron_prefix_xor_u64)
#define iron_simd_prefix_xor_i8(x) IRON_SIMD_PREFIX_XOR(x, iron_prefix_xor_i8)
#define iron_simd_prefix_xor_i16(x) IRON_SIMD_PREFIX_XOR(x, iron_prefix_xor_i16)
#define iron_simd_prefix_xor_i32(x) IRON_SIMD_PREFIX_XOR(x, iron_prefix_xor_i32)
#define iron_simd_prefix_xor_i64(x) IRON_SIMD_PREFIX_XOR(x, iron_prefix_xor_i64)

#endif
