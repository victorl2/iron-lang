#ifndef IRON_SIMD_H
#define IRON_SIMD_H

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
#define iron_t_simd_splat(T, x) ({ T _r; __auto_type _x = (x); \
    for (int _k = 0; _k < IRON_SIMD_LANES(_r); _k++) _r.data[_k] = _x; _r; })
#define iron_t_simd_zero(T) ((T){0})
#else
#define IRON_SIMD_AT(v, i) ((v)[i])
#define iron_t_simd_splat(T, x) ((T)(x))
#define iron_t_simd_zero(T) ((T)0)
#endif
#define IRON_SIMD_LANES(v) ((int64_t)(sizeof(v) / sizeof(IRON_SIMD_AT(v, 0))))
#define iron_t_simd_iota(T) ({ T _v; for (int _j = 0; _j < IRON_SIMD_LANES(_v); _j++) IRON_SIMD_AT(_v, _j) = _j; _v; })
#define iron_t_simd_load(T, view, index) ({ \
    __auto_type _b = (view); int64_t _i = (index); T _v; \
    if (_i < 0 || _i > _b.len - IRON_SIMD_LANES(_v)) iron_panic_index_oob(IRON_SITE, _i, _b.len); \
    __builtin_memcpy(&_v, _b.ptr + _i, sizeof(_v)); _v; })
/* Fixed-size memcpy becomes an unaligned vector load on complete blocks.
 * Only a partial block needs to materialize the fill and copy a runtime
 * length. Keep the fill expression's evaluation independent of the path. */
#define iron_t_simd_load_or(T, view, index, fill) ({ \
    __auto_type _b = (view); int64_t _i = (index); __auto_type _tail_fill = (fill); T _v; \
    if ((uint64_t)_i >= (uint64_t)_b.len) iron_panic_index_oob(IRON_SITE, _i, _b.len); \
    int64_t _n = _b.len - _i; \
    if (_n >= IRON_SIMD_LANES(_v)) { \
        __builtin_memcpy(&_v, _b.ptr + _i, sizeof(_v)); \
    } else { \
        _v = iron_t_simd_splat(T, _tail_fill); \
        __builtin_memcpy(&_v, _b.ptr + _i, (size_t)_n * sizeof(*_b.ptr)); \
    } _v; })
#define iron_simd_store(value, view, index) do { \
    __auto_type _v = (value); __auto_type _b = (view); int64_t _i = (index); \
    if (_i < 0 || _i > _b.len - IRON_SIMD_LANES(_v)) iron_panic_index_oob(IRON_SITE, _i, _b.len); \
    __builtin_memcpy(_b.ptr + _i, &_v, sizeof(_v)); } while (0)
#define iron_simd_lane(value, index) ({ \
    __auto_type _v = (value); int64_t _i = (index); \
    if ((uint64_t)_i >= (uint64_t)IRON_SIMD_LANES(_v)) iron_panic_index_oob(IRON_SITE, _i, IRON_SIMD_LANES(_v)); \
    IRON_SIMD_AT(_v, _i); })
#define iron_simd_with(value, index, x) ({ \
    __auto_type _v = (value); int64_t _i = (index); \
    if ((uint64_t)_i >= (uint64_t)IRON_SIMD_LANES(_v)) iron_panic_index_oob(IRON_SITE, _i, IRON_SIMD_LANES(_v)); \
    IRON_SIMD_AT(_v, _i) = (x); _v; })
#define iron_t_simd_lookup(T, table, indices) ({ \
    __auto_type _tbl = (table); T _idx = (indices), _out; \
    for (int _j = 0; _j < IRON_SIMD_LANES(_out); _j++) IRON_SIMD_AT(_out, _j) = IRON_SIMD_AT(_tbl, IRON_SIMD_AT(_idx, _j) & 15); _out; })
#if !defined(IRON_SIMD_SCALAR) && defined(__clang__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define iron_simd_bits(value) ({ \
    __auto_type _v = (value); uint64_t _bits = 0; \
    typedef _Bool _Packed __attribute__((ext_vector_type(IRON_SIMD_LANES(_v)))); \
    _Packed _packed = __builtin_convertvector(_v != 0, _Packed); \
    __builtin_memcpy(&_bits, &_packed, sizeof(_packed)); \
    _bits & (UINT64_MAX >> (64 - IRON_SIMD_LANES(_v))); })
#else
#define iron_simd_bits(value) ({ \
    __auto_type _v = (value); uint64_t _bits = 0; \
    for (int _j = 0; _j < IRON_SIMD_LANES(_v); _j++) _bits |= (uint64_t)(IRON_SIMD_AT(_v, _j) != 0) << _j; _bits; })
#endif
#define iron_simd_count(value) ({ \
    __auto_type _v = (value); int64_t _count = 0; \
    for (int _j = 0; _j < IRON_SIMD_LANES(_v); _j++) _count += IRON_SIMD_AT(_v, _j) != 0; _count; })
#ifdef IRON_SIMD_SCALAR
#define IRON_SIMD_BINARY(T, a, b, expr) ({ \
    __auto_type _a = (a); __auto_type _b = (b); T _r; \
    for (int _j = 0; _j < IRON_SIMD_LANES(_r); _j++) { \
        __auto_type _x = _a.data[_j]; __auto_type _y = _b.data[_j]; _r.data[_j] = (expr); \
    } _r; })
#define iron_simd_any(v) (iron_simd_count(v) != 0)
#define iron_simd_none(v) (!iron_simd_any(v))
#define iron_simd_all(v) (iron_simd_count(v) == IRON_SIMD_LANES(v))
#define iron_simd_neg(a) ({ __auto_type _v = (a); \
    for (int _j = 0; _j < IRON_SIMD_LANES(_v); _j++) _v.data[_j] = -_v.data[_j]; _v; })
#define iron_simd_not(a) ({ __auto_type _v = (a); \
    for (int _j = 0; _j < IRON_SIMD_LANES(_v); _j++) _v.data[_j] = ~_v.data[_j]; _v; })
#define iron_simd_select(m, a, b) ({ __auto_type _m = (m); __auto_type _v = (a); __auto_type _w = (b); \
    for (int _j = 0; _j < IRON_SIMD_LANES(_v); _j++) if (!_m.data[_j]) _v.data[_j] = _w.data[_j]; _v; })
#define iron_simd_add(a, b) IRON_SIMD_BINARY(__typeof__(a), a, b, _x + _y)
#define iron_simd_sub(a, b) IRON_SIMD_BINARY(__typeof__(a), a, b, _x - _y)
#define iron_simd_mul(a, b) IRON_SIMD_BINARY(__typeof__(a), a, b, _x * _y)
#define iron_simd_div(a, b) IRON_SIMD_BINARY(__typeof__(a), a, b, _x / _y)
#define iron_simd_band(a, b) IRON_SIMD_BINARY(__typeof__(a), a, b, _x & _y)
#define iron_simd_bor(a, b) IRON_SIMD_BINARY(__typeof__(a), a, b, _x | _y)
#define iron_simd_bxor(a, b) IRON_SIMD_BINARY(__typeof__(a), a, b, _x ^ _y)
#define iron_simd_add_sat(a, b) IRON_SIMD_BINARY(__typeof__(a), a, b, __builtin_elementwise_add_sat(_x, _y))
#define iron_simd_sub_sat(a, b) IRON_SIMD_BINARY(__typeof__(a), a, b, __builtin_elementwise_sub_sat(_x, _y))
#define iron_t_simd_eq(T, a, b) IRON_SIMD_BINARY(T, a, b, -(_x == _y))
#define iron_t_simd_neq(T, a, b) IRON_SIMD_BINARY(T, a, b, -(_x != _y))
#define iron_t_simd_lt(T, a, b) IRON_SIMD_BINARY(T, a, b, -(_x < _y))
#define iron_t_simd_lte(T, a, b) IRON_SIMD_BINARY(T, a, b, -(_x <= _y))
#define iron_t_simd_gt(T, a, b) IRON_SIMD_BINARY(T, a, b, -(_x > _y))
#define iron_t_simd_gte(T, a, b) IRON_SIMD_BINARY(T, a, b, -(_x >= _y))
#else
#define iron_simd_neg(a) (-(a))
#define iron_simd_not(a) (~(a))
#define iron_simd_any(v) (__builtin_reduce_or(v) != 0)
#define iron_simd_all(v) (__builtin_reduce_and(v) != 0)
#define iron_simd_none(v) (__builtin_reduce_or(v) == 0)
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

#endif
