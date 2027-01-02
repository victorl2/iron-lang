#ifndef IRON_INTRINSICS_H
#define IRON_INTRINSICS_H

/* Inline helpers behind the compiler intrinsics (src/analyzer/intrinsics.h):
 * integer bit operations, wide and overflow-aware arithmetic, bit casts,
 * branch hints, byte views and the StringBuilder fast paths.
 *
 * Included at the end of iron_runtime.h. Freestanding like it: only clang
 * builtins, no platform headers. Every helper is `static inline` (or a
 * macro where the builtin must see the caller's expression, as
 * __builtin_expect does), so clang sees through them and a call costs
 * nothing: x.trailing_zeros() is one `tzcnt`/`rbit+clz`, a.mul_wide(b) one
 * `mul`/`umulh`. The suffixes name the C type: i8 i16 i32 i64 u8 u16 u32
 * u64 (Int is i64, UInt is u64). */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define IRON_INTR_FN static inline __attribute__((always_inline, unused))

/* Rotates as the shift idiom every compiler turns into one rotate
 * instruction (__builtin_rotateleft* is clang only). */
#define IRON_INTR_ROT(S, T, W)                                                  \
    IRON_INTR_FN T iron_rotl_raw_##S(T x, unsigned n) {                         \
        n &= (W) - 1u;                                                          \
        return (T)((T)(x << n) | (T)(x >> ((-n) & ((W) - 1u))));                \
    }                                                                           \
    IRON_INTR_FN T iron_rotr_raw_##S(T x, unsigned n) {                         \
        n &= (W) - 1u;                                                          \
        return (T)((T)(x >> n) | (T)(x << ((-n) & ((W) - 1u))));                \
    }
IRON_INTR_ROT(8,  uint8_t,  8)
IRON_INTR_ROT(16, uint16_t, 16)
IRON_INTR_ROT(32, uint32_t, 32)
IRON_INTR_ROT(64, uint64_t, 64)
#undef IRON_INTR_ROT

/* Bit casts through memcpy (__builtin_bit_cast is clang only). */
#define IRON_INTR_BITCAST(NAME, TO, FROM)                                       \
    IRON_INTR_FN TO NAME(FROM v) { TO out; __builtin_memcpy(&out, &v, sizeof(out)); return out; }

/* 128-bit integers are a GNU extension: __extension__ keeps -Wpedantic quiet. */
__extension__ typedef __int128 iron_i128_t;
__extension__ typedef unsigned __int128 iron_u128_t;

/* ── Bit operations ──────────────────────────────────────────────────────────
 * leading_zeros / trailing_zeros are defined for 0 (the bit width), which
 * clang folds to lzcnt/tzcnt where available and to bsr/bsf with a preset
 * result on x86-64 baseline; rotations take the count modulo the width
 * (a negative count rotates the other way); prefix_xor sets bit i to the
 * xor of bits 0..i (clmul by all ones, done with log2(width) shift/xor
 * steps here; stage C adds the pclmul / pmull lowering). */
#define IRON_INTR_BITS(S, T, U, W, CLZ, CTZ, POP, ROTL, ROTR)                    \
    IRON_INTR_FN int64_t iron_clz_##S(T x) {                                    \
        U u = (U)x;                                                             \
        return u ? (int64_t)(CLZ) : (int64_t)(W);                               \
    }                                                                           \
    IRON_INTR_FN int64_t iron_ctz_##S(T x) {                                    \
        U u = (U)x;                                                             \
        return u ? (int64_t)(CTZ) : (int64_t)(W);                               \
    }                                                                           \
    IRON_INTR_FN int64_t iron_popcount_##S(T x) {                               \
        U u = (U)x;                                                             \
        return (int64_t)(POP);                                                  \
    }                                                                           \
    IRON_INTR_FN T iron_clear_lowest_##S(T x) {                                 \
        U u = (U)x;                                                             \
        return (T)(U)(u & (U)(u - 1u));                                         \
    }                                                                           \
    IRON_INTR_FN T iron_lowest_bit_##S(T x) {                                   \
        U u = (U)x;                                                             \
        return (T)(U)(u & (U)(0u - u));                                         \
    }                                                                           \
    IRON_INTR_FN T iron_rotl_##S(T x, int64_t k) {                              \
        U u = (U)x;                                                             \
        unsigned r = (unsigned)((uint64_t)k & (uint64_t)((W) - 1));             \
        return (T)(U)(ROTL);                                                    \
    }                                                                           \
    IRON_INTR_FN T iron_rotr_##S(T x, int64_t k) {                              \
        U u = (U)x;                                                             \
        unsigned r = (unsigned)((uint64_t)k & (uint64_t)((W) - 1));             \
        return (T)(U)(ROTR);                                                    \
    }                                                                           \
    IRON_INTR_FN T iron_prefix_xor_##S(T x) {                                   \
        U u = (U)x;                                                             \
        for (unsigned s = 1; s < (W); s <<= 1) u ^= (U)(u << s);                \
        return (T)u;                                                            \
    }

IRON_INTR_BITS(u8,  uint8_t,  uint8_t,  8,
               __builtin_clz((unsigned)u) - 24, __builtin_ctz((unsigned)u),
               __builtin_popcount((unsigned)u),
               iron_rotl_raw_8(u, (uint8_t)r), iron_rotr_raw_8(u, (uint8_t)r))
IRON_INTR_BITS(i8,  int8_t,   uint8_t,  8,
               __builtin_clz((unsigned)u) - 24, __builtin_ctz((unsigned)u),
               __builtin_popcount((unsigned)u),
               iron_rotl_raw_8(u, (uint8_t)r), iron_rotr_raw_8(u, (uint8_t)r))
IRON_INTR_BITS(u16, uint16_t, uint16_t, 16,
               __builtin_clz((unsigned)u) - 16, __builtin_ctz((unsigned)u),
               __builtin_popcount((unsigned)u),
               iron_rotl_raw_16(u, (uint16_t)r), iron_rotr_raw_16(u, (uint16_t)r))
IRON_INTR_BITS(i16, int16_t,  uint16_t, 16,
               __builtin_clz((unsigned)u) - 16, __builtin_ctz((unsigned)u),
               __builtin_popcount((unsigned)u),
               iron_rotl_raw_16(u, (uint16_t)r), iron_rotr_raw_16(u, (uint16_t)r))
IRON_INTR_BITS(u32, uint32_t, uint32_t, 32,
               __builtin_clz(u), __builtin_ctz(u), __builtin_popcount(u),
               iron_rotl_raw_32(u, r), iron_rotr_raw_32(u, r))
IRON_INTR_BITS(i32, int32_t,  uint32_t, 32,
               __builtin_clz(u), __builtin_ctz(u), __builtin_popcount(u),
               iron_rotl_raw_32(u, r), iron_rotr_raw_32(u, r))
IRON_INTR_BITS(u64, uint64_t, uint64_t, 64,
               __builtin_clzll(u), __builtin_ctzll(u), __builtin_popcountll(u),
               iron_rotl_raw_64(u, r), iron_rotr_raw_64(u, r))
IRON_INTR_BITS(i64, int64_t,  uint64_t, 64,
               __builtin_clzll(u), __builtin_ctzll(u), __builtin_popcountll(u),
               iron_rotl_raw_64(u, r), iron_rotr_raw_64(u, r))
#undef IRON_INTR_BITS

IRON_INTR_FN uint8_t  iron_bswap_u8(uint8_t x)   { return x; }
IRON_INTR_FN int8_t   iron_bswap_i8(int8_t x)    { return x; }
IRON_INTR_FN uint16_t iron_bswap_u16(uint16_t x) { return __builtin_bswap16(x); }
IRON_INTR_FN int16_t  iron_bswap_i16(int16_t x)  { return (int16_t)__builtin_bswap16((uint16_t)x); }
IRON_INTR_FN uint32_t iron_bswap_u32(uint32_t x) { return __builtin_bswap32(x); }
IRON_INTR_FN int32_t  iron_bswap_i32(int32_t x)  { return (int32_t)__builtin_bswap32((uint32_t)x); }
IRON_INTR_FN uint64_t iron_bswap_u64(uint64_t x) { return __builtin_bswap64(x); }
IRON_INTR_FN int64_t  iron_bswap_i64(int64_t x)  { return (int64_t)__builtin_bswap64((uint64_t)x); }

/* ── Wide multiply ───────────────────────────────────────────────────────────
 * a.mul_wide(b) is (iron_mul_hi(a, b), iron_mul_lo(a, b)): the high half
 * has the receiver's type (signed high half for a signed type), the low
 * half is the unsigned type of the same width. 64-bit types use the
 * 128-bit product (`mul`/`umulh`/`smulh` on arm64, one `mulq`/`imulq` on
 * x86-64, including x86_64-pc-windows-msvc where clang supports __int128
 * without a runtime library call); targets without __int128 use the
 * schoolbook 32x32 split. Narrower types multiply in 64 bits. */
#if defined(__SIZEOF_INT128__)
IRON_INTR_FN uint64_t iron_mul_hi_u64(uint64_t a, uint64_t b) {
    return (uint64_t)(((iron_u128_t)a * b) >> 64);
}
IRON_INTR_FN int64_t iron_mul_hi_i64(int64_t a, int64_t b) {
    return (int64_t)(((iron_i128_t)a * b) >> 64);
}
#else
IRON_INTR_FN uint64_t iron_mul_hi_u64(uint64_t a, uint64_t b) {
    uint64_t a_lo = a & 0xffffffffu, a_hi = a >> 32;
    uint64_t b_lo = b & 0xffffffffu, b_hi = b >> 32;
    uint64_t p0 = a_lo * b_lo, p1 = a_lo * b_hi, p2 = a_hi * b_lo, p3 = a_hi * b_hi;
    uint64_t mid = (p0 >> 32) + (p1 & 0xffffffffu) + (p2 & 0xffffffffu);
    return p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
}
IRON_INTR_FN int64_t iron_mul_hi_i64(int64_t a, int64_t b) {
    uint64_t hi = iron_mul_hi_u64((uint64_t)a, (uint64_t)b);
    if (a < 0) hi -= (uint64_t)b;
    if (b < 0) hi -= (uint64_t)a;
    return (int64_t)hi;
}
#endif
IRON_INTR_FN uint64_t iron_mul_lo_u64(uint64_t a, uint64_t b) { return a * b; }
IRON_INTR_FN uint64_t iron_mul_lo_i64(int64_t a, int64_t b)  { return (uint64_t)a * (uint64_t)b; }

#define IRON_INTR_MULW(S, T, U, W, WT)                                          \
    IRON_INTR_FN T iron_mul_hi_##S(T a, T b) {                                  \
        return (T)(((WT)a * (WT)b) >> (W));                                     \
    }                                                                           \
    IRON_INTR_FN U iron_mul_lo_##S(T a, T b) {                                  \
        return (U)((uint64_t)(WT)a * (uint64_t)(WT)b);                          \
    }
IRON_INTR_MULW(u8,  uint8_t,  uint8_t,  8,  uint64_t)
IRON_INTR_MULW(i8,  int8_t,   uint8_t,  8,  int64_t)
IRON_INTR_MULW(u16, uint16_t, uint16_t, 16, uint64_t)
IRON_INTR_MULW(i16, int16_t,  uint16_t, 16, int64_t)
IRON_INTR_MULW(u32, uint32_t, uint32_t, 32, uint64_t)
IRON_INTR_MULW(i32, int32_t,  uint32_t, 32, int64_t)
#undef IRON_INTR_MULW

/* ── Overflow-aware arithmetic ───────────────────────────────────────────────
 * a.add_overflow(b) is (iron_add_wrap(a, b), iron_add_ovf(a, b)); after
 * inlining clang merges the two into one add and a flag read (`adds` +
 * `cset`, `add` + `seto`/`setb`). add_carry adds a carry in and reports
 * whether the exact a + b + carry fits: for unsigned types that is the
 * carry out of an `adc` chain. */
#define IRON_INTR_OVF(S, T, U)                                                  \
    IRON_INTR_FN T iron_add_wrap_##S(T a, T b) {                                \
        return (T)(U)((uint64_t)(U)a + (uint64_t)(U)b);                         \
    }                                                                           \
    IRON_INTR_FN bool iron_add_ovf_##S(T a, T b) {                              \
        T r; return __builtin_add_overflow(a, b, &r);                           \
    }                                                                           \
    IRON_INTR_FN T iron_sub_wrap_##S(T a, T b) {                                \
        return (T)(U)((uint64_t)(U)a - (uint64_t)(U)b);                         \
    }                                                                           \
    IRON_INTR_FN bool iron_sub_ovf_##S(T a, T b) {                              \
        T r; return __builtin_sub_overflow(a, b, &r);                           \
    }                                                                           \
    IRON_INTR_FN T iron_mul_wrap_##S(T a, T b) {                                \
        return (T)(U)((uint64_t)(U)a * (uint64_t)(U)b);                         \
    }                                                                           \
    IRON_INTR_FN bool iron_mul_ovf_##S(T a, T b) {                              \
        T r; return __builtin_mul_overflow(a, b, &r);                           \
    }                                                                           \
    IRON_INTR_FN T iron_add_carry_wrap_##S(T a, T b, bool c) {                  \
        return (T)(U)((uint64_t)(U)a + (uint64_t)(U)b + (uint64_t)(c ? 1 : 0)); \
    }
IRON_INTR_OVF(u8,  uint8_t,  uint8_t)
IRON_INTR_OVF(i8,  int8_t,   uint8_t)
IRON_INTR_OVF(u16, uint16_t, uint16_t)
IRON_INTR_OVF(i16, int16_t,  uint16_t)
IRON_INTR_OVF(u32, uint32_t, uint32_t)
IRON_INTR_OVF(i32, int32_t,  uint32_t)
IRON_INTR_OVF(u64, uint64_t, uint64_t)
IRON_INTR_OVF(i64, int64_t,  uint64_t)
#undef IRON_INTR_OVF

/* Carry out of a + b + c: for unsigned types either partial sum wraps; for
 * signed types the exact sum is checked in a wider type (the 128-bit one
 * for 64-bit operands), since a + b may overflow and + c bring it back
 * (-128 + -1 + 1 fits Int8). */
#define IRON_INTR_CARRY_U(S, T)                                                 \
    IRON_INTR_FN bool iron_add_carry_ovf_##S(T a, T b, bool c) {                \
        T t, r;                                                                 \
        bool o1 = __builtin_add_overflow(a, b, &t);                             \
        bool o2 = __builtin_add_overflow(t, (T)(c ? 1 : 0), &r);                \
        return o1 | o2;                                                         \
    }
#define IRON_INTR_CARRY_S(S, T, LO, HI)                                         \
    IRON_INTR_FN bool iron_add_carry_ovf_##S(T a, T b, bool c) {                \
        int64_t s = (int64_t)a + (int64_t)b + (c ? 1 : 0);                      \
        return s < (LO) || s > (HI);                                            \
    }
IRON_INTR_CARRY_U(u8,  uint8_t)
IRON_INTR_CARRY_U(u16, uint16_t)
IRON_INTR_CARRY_U(u32, uint32_t)
IRON_INTR_CARRY_U(u64, uint64_t)
IRON_INTR_CARRY_S(i8,  int8_t,  INT8_MIN,  INT8_MAX)
IRON_INTR_CARRY_S(i16, int16_t, INT16_MIN, INT16_MAX)
IRON_INTR_CARRY_S(i32, int32_t, INT32_MIN, INT32_MAX)
#undef IRON_INTR_CARRY_U
#undef IRON_INTR_CARRY_S
IRON_INTR_FN bool iron_add_carry_ovf_i64(int64_t a, int64_t b, bool c) {
#if defined(__SIZEOF_INT128__)
    iron_i128_t s = (iron_i128_t)a + (iron_i128_t)b + (c ? 1 : 0);
    return s < (iron_i128_t)INT64_MIN || s > (iron_i128_t)INT64_MAX;
#else
    int64_t t, r;
    bool o1 = __builtin_add_overflow(a, b, &t);
    if (!c) return o1;
    bool o2 = __builtin_add_overflow(t, (int64_t)1, &r);
    /* a + b wrapped down to INT64_MAX and the + 1 wrapped back: the exact
     * sum is INT64_MIN, which fits. */
    if (o1 && o2) return false;
    return o1 | o2;
#endif
}

/* ── Bit casts ───────────────────────────────────────────────────────────── */
IRON_INTR_BITCAST(iron_f64_to_bits, uint64_t, double)
IRON_INTR_BITCAST(iron_f64_from_bits, double, uint64_t)
IRON_INTR_BITCAST(iron_f32_to_bits, uint32_t, float)
IRON_INTR_BITCAST(iron_f32_from_bits, float, uint32_t)
IRON_INTR_FN uint8_t  iron_i8_to_bits(int8_t x)   { return (uint8_t)x; }
IRON_INTR_FN int8_t   iron_i8_from_bits(uint8_t u)  { return (int8_t)u; }
IRON_INTR_FN uint16_t iron_i16_to_bits(int16_t x) { return (uint16_t)x; }
IRON_INTR_FN int16_t  iron_i16_from_bits(uint16_t u) { return (int16_t)u; }
IRON_INTR_FN uint32_t iron_i32_to_bits(int32_t x) { return (uint32_t)x; }
IRON_INTR_FN int32_t  iron_i32_from_bits(uint32_t u) { return (int32_t)u; }
IRON_INTR_FN uint64_t iron_i64_to_bits(int64_t x) { return (uint64_t)x; }
IRON_INTR_FN int64_t  iron_i64_from_bits(uint64_t u) { return (int64_t)u; }

/* ── Branch hints ────────────────────────────────────────────────────────────
 * Macros, so __builtin_expect sees the condition the branch tests. */
/* Only form an element pointer for a valid offset. A lookahead can cross the
 * end of a view on any iteration, including when the view is empty. */
#define iron_hint_prefetch(view, offset) do {                                   \
    __auto_type _view = (view);                                                 \
    int64_t _offset = (offset);                                                 \
    if ((uint64_t)_offset < (uint64_t)_view.len)                                \
        __builtin_prefetch(_view.ptr + _offset, 0, 3);                          \
} while (0)
#define iron_target_cacheline() ((int64_t)IRON_CACHELINE)
#define iron_hint_likely(c)   __builtin_expect(!!(c), 1)
#define iron_hint_unlikely(c) __builtin_expect(!!(c), 0)

/* Over-aligned storage: list buffers of an element type aligned above 16
 * bytes (an `//iron:align=N` object) come from these (iron_os.c:
 * posix_memalign, or _aligned_malloc on the Windows UCRT) and go back
 * through iron_mem_free_aligned. The IRON_LIST_* macros pick the plain or
 * aligned allocator from _Alignof(T) and the requested alignment. */
void *iron_mem_alloc_aligned(size_t size, size_t align);
void  iron_mem_free_aligned(void *p);
void *iron_mem_realloc_aligned(void *p, size_t old_size, size_t new_size, size_t align);
/* The storage alignment travels with the list through non-specialized
 * parameters. Zero in an ordinary list selects its element alignment. */
static inline size_t iron_list_alignment(size_t natural, size_t requested) {
    return natural > requested ? natural : requested;
}
#define IRON_LIST_PACKED UINT16_MAX
/* A packed list owns a weak reference to the allocation containing its
 * initial bytes. Clones and growing lists receive ordinary owned storage.
 * Legal element alignments are powers of two, so this value is reserved. */
static inline uint16_t iron_list_copy_alignment(uint16_t stored) {
    return stored == IRON_LIST_PACKED ? 0 : stored;
}
void *iron_list_aligned_grow(void *p, size_t old_bytes, size_t bytes, size_t align, uint16_t *stored);
void iron_list_aligned_free(void *p, size_t align);
static inline void *iron_list_alloc_bytes(size_t bytes, size_t align) {
    return align > 16 ? iron_mem_alloc_aligned(bytes, align) : iron_mem_alloc(bytes);
}
/* The buffer of a list grows through one of the two functions below. A
 * buffer pinned only for an element lent by value may move (#2310,
 * iron_list_grow_pin): the pin steps aside for the allocator and follows
 * the buffer. Whatever holds a value in the `old_bytes` at `p`, or a
 * place inside one, follows the value to the new buffer, as it follows an
 * element that shifts (IRON_MATCH_SHIFTED): a later release of the value
 * there parks it for the operation that reads it. */
/* While anything is pinned or held, the growth is done out of line
 * (iron_list_grow_slow): a pin of an element lent by value steps aside for
 * the allocator and follows the buffer, and while anything is held the
 * buffer is not handed to realloc at all. Between the moment realloc frees
 * the old block and the moment the holds are moved, another thread could
 * be given the old address and take a hold of its own there, which would
 * then be moved into this list; so the new block is allocated, pin and
 * holds move, and the old block is freed last. With nothing pinned and
 * nothing held there is nothing to move. */
void *iron_list_grow_slow(void *p, size_t old_bytes, size_t bytes, size_t align, uint16_t *stored);
static inline bool iron_list_grows_watched(void *p) {
    return p && __builtin_expect((atomic_load_explicit(&iron_list_pin_count, memory_order_relaxed) |
                                  atomic_load_explicit(&iron_cell_watch_count, memory_order_relaxed) |
                                  atomic_load_explicit(&iron_match_hold_count, memory_order_relaxed)) != 0, 0);
}
static inline void *iron_list_grow_bytes(void *p, size_t old_bytes, size_t bytes, size_t align) {
    if (iron_list_grows_watched(p)) return iron_list_grow_slow(p, old_bytes, bytes, align, NULL);
    return align > 16 ? iron_mem_realloc_aligned(p, old_bytes, bytes, align) : iron_mem_realloc(p, bytes);
}
static inline void *iron_list_grow_storage(void *p, size_t old_bytes, size_t bytes, size_t natural, uint16_t *stored) {
    size_t align = iron_list_alignment(natural, *stored);
    if (iron_list_grows_watched(p)) return iron_list_grow_slow(p, old_bytes, bytes, align, stored);
    return align > 16 ? iron_list_aligned_grow(p, old_bytes, bytes, align, stored) : iron_mem_realloc(p, bytes);
}
static inline void iron_list_free_bytes(void *p, size_t align) {
    if (align > 16) iron_list_aligned_free(p, align);
    else iron_mem_free(p);
}
#ifdef IRON_COUNT_ALLOCATIONS
/* Counted under the name of the list's function (a copy, a push). */
static inline void *iron_list_alloc_counted(size_t bytes, size_t align, const char *op) {
    iron_alloc_enter(IRON_ALLOC_HEAP, bytes, false, op);
    void *p = iron_list_alloc_bytes(bytes, align);
    iron_alloc_leave();
    return p;
}
static inline void *iron_list_grow_counted(void *p, size_t old_bytes, size_t bytes, size_t natural,
                                           uint16_t *stored, const char *op) {
    iron_alloc_enter(IRON_ALLOC_HEAP, bytes, p != NULL, op);
    void *q = iron_list_grow_storage(p, old_bytes, bytes, natural, stored);
    iron_alloc_leave();
    return q;
}
#define IRON_LIST_ALLOC(T, align, bytes) \
    iron_list_alloc_counted((bytes), iron_list_alignment(_Alignof(T), (align)), __func__)
#define IRON_LIST_REALLOC(T, align, p, old_bytes, new_bytes) \
    iron_list_grow_counted((p), (old_bytes), (new_bytes), _Alignof(T), &(align), __func__)
#else
#define IRON_LIST_ALLOC(T, align, bytes) \
    iron_list_alloc_bytes((bytes), iron_list_alignment(_Alignof(T), (align)))
#define IRON_LIST_REALLOC(T, align, p, old_bytes, new_bytes) \
    iron_list_grow_storage((p), (old_bytes), (new_bytes), _Alignof(T), &(align))
#endif
#define IRON_LIST_FREE(T, align, p) \
    iron_list_free_bytes((p), iron_list_alignment(_Alignof(T), (align)))

/* Replacing an unconstrained mutable parameter must keep the caller's
 * storage guarantee. Transfer the element bytes without running copy/drop
 * glue. Same-alignment operations and empty lists need no allocation. */
#define iron_list_realign(lp, requested, stride) do {                             \
    __typeof__(lp) _list = (lp);                                                 \
    uint16_t _requested = iron_list_copy_alignment(requested);                                           \
    if (_requested && _list->storage_align != _requested) {                      \
        if (_list->items) {                                                      \
            size_t _slots = _list->capacity < 0 ? (size_t)(-(_list->capacity + 1)) : (size_t)_list->capacity; \
            size_t _bytes = _slots * (stride);                                   \
            void *_new = IRON_LIST_ALLOC(__typeof__(*_list->items), _requested, _bytes); \
            if (!_new) iron_oom_abort("list alignment");                         \
            iron_mem_copy(_new, _list->items, _bytes);                           \
            IRON_LIST_FREE(__typeof__(*_list->items), _list->storage_align, _list->items); \
            _list->items = (__typeof__(_list->items))_new;                       \
        }                                                                        \
        _list->storage_align = _requested;                                       \
    }                                                                            \
} while (0)

/* ── Views ───────────────────────────────────────────────────────────────────
 * View[T] and ViewMut[T] are { T *ptr; int64_t len; } passed by value; the
 * emitter declares the struct for each element type it meets, the scalar
 * ones are here so the helpers below can name them. */
typedef struct Iron_View_int8_t   { int8_t   *ptr; int64_t len; } Iron_View_int8_t;
typedef struct Iron_View_int16_t  { int16_t  *ptr; int64_t len; } Iron_View_int16_t;
typedef struct Iron_View_int32_t  { int32_t  *ptr; int64_t len; } Iron_View_int32_t;
typedef struct Iron_View_int64_t  { int64_t  *ptr; int64_t len; } Iron_View_int64_t;
typedef struct Iron_View_uint8_t  { uint8_t  *ptr; int64_t len; } Iron_View_uint8_t;
typedef struct Iron_View_uint16_t { uint16_t *ptr; int64_t len; } Iron_View_uint16_t;
typedef struct Iron_View_uint32_t { uint32_t *ptr; int64_t len; } Iron_View_uint32_t;
typedef struct Iron_View_uint64_t { uint64_t *ptr; int64_t len; } Iron_View_uint64_t;
typedef struct Iron_View_float    { float    *ptr; int64_t len; } Iron_View_float;
typedef struct Iron_View_double   { double   *ptr; int64_t len; } Iron_View_double;
typedef struct Iron_View_bool     { bool     *ptr; int64_t len; } Iron_View_bool;
typedef struct Iron_View_Iron_String { Iron_String *ptr; int64_t len; } Iron_View_Iron_String;

/* A slice [a, z) of a view of `len` elements: 0 <= a <= z <= len, else an
 * Iron panic. One unsigned compare per bound; hoisted out of loops by clang
 * when the view is loop invariant. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_view_range(const char *site_file, int site_line,
                           int64_t start, int64_t end, int64_t len);
#if defined(IRON_DEBUG_TRAPS) && defined(__clang__)
static inline __attribute__((always_inline, nodebug, unused, noreturn))
void iron_dbg_panic_view_range(const char *f, int l, int64_t a, int64_t z, int64_t n) {
    if (iron_debug_panic_stop(f, l, "slice out of bounds (start %lld, end %lld, length %lld)",
                              (long long)a, (long long)z, (long long)n))
        __builtin_debugtrap();
    iron_panic_view_range(f, l, a, z, n);
}
#define iron_panic_view_range(...) iron_dbg_panic_view_range(__VA_ARGS__)
#endif
#define IRON_VIEW_CHECK_RANGE(a, z, n, ...)                                     \
    do {                                                                        \
        if ((uint64_t)(a) > (uint64_t)(z) || (uint64_t)(z) > (uint64_t)(n))     \
            iron_panic_view_range(__VA_ARGS__, (a), (z), (n));                  \
    } while (0)

/* The bytes of a String: the inline buffer or the heap characters. The
 * view points into *s, so the emitter passes the binding's own storage. */
IRON_INTR_FN Iron_View_uint8_t iron_string_bytes(const Iron_String *s) {
    Iron_View_uint8_t v;
    if (s->heap.flags & 0x01) {
        v.ptr = (uint8_t *)s->heap.data;
        v.len = (int64_t)s->heap.byte_length;
    } else {
        v.ptr = (uint8_t *)s->sso.data;
        v.len = (int64_t)s->sso.len;
    }
    return v;
}

/* Out-of-line bodies (iron_string.c). */
Iron_String iron_bytes_to_string(Iron_View_uint8_t b);   /* lossy: U+FFFD */
bool        iron_bytes_valid_utf8(Iron_View_uint8_t b);
bool        iron_bytes_to_text(Iron_View_uint8_t b, Iron_String *out);  /* false: not UTF-8 */
/* FileHandle.read_into and read_into_at (iron_os.c). */
int64_t     Iron_filehandle__read_into(int64_t fd, int64_t stamp, Iron_View_uint8_t out);
int64_t     Iron_filehandle__read_into_at(int64_t fd, int64_t stamp, int64_t offset,
                                          Iron_View_uint8_t out);
Iron_String iron_bytes_to_string_exact(Iron_View_uint8_t b);

IRON_INTR_FN int64_t iron_bytes_index_of(Iron_View_uint8_t b, uint8_t x) {
    if (b.len <= 0) return -1;
    const uint8_t *hit = (const uint8_t *)__builtin_memchr(b.ptr, x, (size_t)b.len);
    return hit ? (int64_t)(hit - b.ptr) : -1;
}

/* Eight bytes from b[i] as a little-endian word; bytes past the end are
 * `fill`. i must be inside the view (checked by the caller's emitted
 * bounds check). The fast path is one unaligned load. */
IRON_INTR_FN uint64_t iron_bytes_load_u64_le_or(Iron_View_uint8_t b, int64_t i, uint8_t fill) {
    const int64_t remaining = b.len - i;
    /* Written as a loop that stops eight bytes before the end writes it, so
     * the C compiler sees that such a loop has made this check. */
    if (b.len >= 8 && (uint64_t)i <= (uint64_t)(b.len - 8)) {
        uint64_t word;
        __builtin_memcpy(&word, b.ptr + i, sizeof word);
        const uint16_t one = 1;
        return *(const uint8_t *)&one ? word : __builtin_bswap64(word);
    }
    uint64_t word = (uint64_t)fill * UINT64_C(0x0101010101010101);
    for (int k = (int)remaining - 1; k >= 0; --k) word = (word << 8) | b.ptr[i + k];
    return word;
}

/* ── StringBuilder ───────────────────────────────────────────────────────────
 * The Iron object StringBuilder (stdlib/string.iron) has the layout of
 * Iron_SBRT: `data` is the address of a growing string buffer laid out like
 * a heap String's characters (a refcount header in front), so finish()
 * hands it to the String without copying. Helpers take the object by
 * address as void * (the generated struct type is not visible here). */
typedef struct {
    int64_t data;      /* char * after the header, 0 when empty */
    int64_t length;
    int64_t capacity;
} Iron_SBRT;

/* For native writers that bound their own spare capacity. */
void        iron_sb_grow_to(Iron_SBRT *sb, int64_t capacity);
Iron_String iron_sb_finish_with_slack(Iron_SBRT *sb, int64_t allowed_slack);
void        iron_sb_grow(Iron_SBRT *sb, int64_t extra);      /* iron_string.c */
Iron_String iron_sb_finish(Iron_SBRT *sb);                   /* iron_string.c */
void        iron_sb_push_int(void *sb, int64_t n);           /* iron_string.c */
void        iron_sb_push_uint(void *sb, uint64_t n);          /* iron_string.c */

IRON_INTR_FN void iron_sb_reserve(void *p, int64_t extra) {
    Iron_SBRT *sb = (Iron_SBRT *)p;
    if (sb->capacity < 0) sb->capacity = sb->length;
    if (extra > sb->capacity - sb->length) iron_sb_grow(sb, extra);
}
IRON_INTR_FN void iron_sb_push_byte(void *p, uint8_t b) {
    Iron_SBRT *sb = (Iron_SBRT *)p;
    if (sb->capacity < 0) sb->capacity = sb->length;
    if (sb->length == sb->capacity) iron_sb_grow(sb, 1);
    ((uint8_t *)(uintptr_t)sb->data)[sb->length++] = b;
}
IRON_INTR_FN void iron_sb_push_bytes(void *p, Iron_View_uint8_t b) {
    Iron_SBRT *sb = (Iron_SBRT *)p;
    if (sb->capacity < 0) sb->capacity = sb->length;
    if (b.len > sb->capacity - sb->length) iron_sb_grow(sb, b.len);
    if (b.len > 0)
        __builtin_memcpy((uint8_t *)(uintptr_t)sb->data + sb->length, b.ptr, (size_t)b.len);
    sb->length += b.len;
}
IRON_INTR_FN void iron_sb_push_str(void *p, Iron_String s) {
    iron_sb_push_bytes(p, iron_string_bytes(&s));
}
/* Spare capacity: n zeroed bytes past the length, written through the
 * returned view and kept with commit(k). */
IRON_INTR_FN Iron_View_uint8_t iron_sb_spare(void *p, int64_t n, const char *site_file, int site_line) {
    Iron_SBRT *sb = (Iron_SBRT *)p;
    if (n < 0) iron_panic_view_range(site_file, site_line, 0, n, 0);
    if (sb->capacity < 0) sb->capacity = sb->length;
    if (n > sb->capacity - sb->length) iron_sb_grow(sb, n);
    Iron_View_uint8_t v;
    v.ptr = (uint8_t *)(uintptr_t)sb->data + sb->length;
    v.len = n;
    if (n > 0) __builtin_memset(v.ptr, 0, (size_t)n);
    /* A negative capacity marks one active reservation and encodes its
     * exclusive end. Normal mutators cancel it before using capacity. */
    sb->capacity = -(sb->length + n) - 1;
    return v;
}
IRON_INTR_FN void iron_sb_commit(void *p, int64_t n, const char *site_file, int site_line) {
    Iron_SBRT *sb = (Iron_SBRT *)p;
    int64_t reserved = sb->capacity < 0 ? -(sb->capacity + 1) - sb->length : 0;
    if (sb->capacity >= 0 || (uint64_t)n > (uint64_t)reserved)
        iron_panic_view_range(site_file, site_line, 0, n, reserved);
    sb->length += n;
    sb->capacity = sb->length;  /* consume the reservation */
}
IRON_INTR_FN int64_t iron_sb_len(const void *p) { return ((const Iron_SBRT *)p)->length; }
IRON_INTR_FN void iron_sb_clear(void *p) {
    Iron_SBRT *sb = (Iron_SBRT *)p;
    if (sb->capacity < 0) sb->capacity = sb->length;
    /* The buffer stays, and what is added next is written over the bytes a
     * view of it reads (#3081). */
    IRON_VIEW_RANGE_CHECK((const void *)(uintptr_t)sb->data, (size_t)sb->length);
    sb->length = 0;
}
IRON_INTR_FN Iron_View_uint8_t iron_sb_bytes(const void *p) {
    const Iron_SBRT *sb = (const Iron_SBRT *)p;
    Iron_View_uint8_t v;
    v.ptr = (uint8_t *)(uintptr_t)sb->data;
    v.len = sb->length;
    return v;
}

#define iron_sb_spare_at(p, n)   iron_sb_spare((p), (n), IRON_SITE)
#define iron_sb_commit_at(p, n)  iron_sb_commit((p), (n), IRON_SITE)
#define iron_sb_finish_at(p)     iron_sb_finish((Iron_SBRT *)(void *)(p))
#define iron_t_sb_new(ST)        ((ST){ 0 })
#define iron_t_sb_with_capacity(ST, n) \
    ({ ST _sb = { 0 }; int64_t _n = (n); if (_n > 0) iron_sb_reserve(&_sb, _n); _sb; })
/* The drop of a StringBuilder (string.iron): frees an unfinished buffer. */
void Iron_stringbuilder__release(int64_t data);

/* ── View operations ─────────────────────────────────────────────────────────
 * Generic over the element type through __typeof__; every view struct is
 * { T *ptr; int64_t len; }. The macros that check a range report the Iron
 * line through IRON_SITE, which generated code defines per statement. */
#define iron_t_list_view(VT, lp) ((VT){ (lp)->items, (lp)->count })
/* The same of a list whose element type some list of the program keeps in
 * columns: a list in columns has no rows for the view to name (#2368). An
 * empty one has nothing to read either way. */
#define iron_t_list_rows_view(VT, lp)                                           \
    __extension__ ({ __typeof__(lp) _l = (lp);                                  \
       if (__builtin_expect(_l->soa && _l->count > 0, 0))                       \
           iron_panic_view_of_columns(IRON_SITE);                               \
       ((VT){ _l->items, _l->count }); })
#define iron_t_bvec_view(VT, bp) ((VT){ (bp)->data, (int64_t)(bp)->len })
#define iron_view_len(v)         ((v).len)
#define iron_view_as_read(v)     (v)
#define iron_view_slice(v, a, z)                                                \
    ({ __typeof__(v) _v = (v); int64_t _a = (a), _z = (z);                      \
       if (__builtin_constant_p(_z - _a) && _z - _a >= 0) {                     \
           if (__builtin_expect(_v.len < _z - _a ||                             \
                                (uint64_t)_a > (uint64_t)(_v.len - (_z - _a)), 0)) \
               iron_panic_view_range(IRON_SITE, _a, _z, _v.len);                \
       } else IRON_VIEW_CHECK_RANGE(_a, _z, _v.len, IRON_SITE);                 \
       _v.ptr += _a; _v.len = _z - _a; _v; })
/* The range check of `slice` alone, for a `for` loop over a slice of a list
 * made in its header, which runs over the list itself (#2357). */
#define iron_view_check_range(a, z, n)                                          \
    do { int64_t _a = (a), _z = (z), _n = (n);                                  \
         IRON_VIEW_CHECK_RANGE(_a, _z, _n, IRON_SITE); } while (0)
/* With an outstanding reservation, capacity encodes the allocated slot count
 * as -capacity-1. Keep the promised length past the exposed view, in the
 * last bytes of the allocation. Cancelling recovers the capacity from the
 * descriptor; a later spare can reuse the entire allocation. A zero-length
 * reservation in a full or empty list needs no storage. */
IRON_INTR_FN int64_t iron_list_spare_capacity(int64_t count, int64_t capacity,
                                               int64_t requested, size_t width) {
    if (!requested) return capacity;
    int64_t extra = 1 + (sizeof(int64_t) - 1) / width;
    if (requested > INT64_MAX - count || count + requested > INT64_MAX - extra)
        iron_oom_abort("spare");
    int64_t needed = count + requested + extra;
    if (needed <= capacity) return capacity;
    int64_t grown = capacity <= INT64_MAX / 2 ? capacity * 2 : needed;
    if (grown < 8) grown = 8;
    if (grown < needed || (uint64_t)grown > SIZE_MAX / width) grown = needed;
    if ((uint64_t)grown > SIZE_MAX / width) iron_oom_abort("spare");
    return grown;
}

IRON_INTR_FN void *iron_list_spare_marker(void *items, int64_t count,
                                          int64_t capacity, size_t width) {
    if ((uint64_t)(capacity - count) <= (sizeof(int64_t) - 1) / width)
        return NULL;
    return (unsigned char *)items + (size_t)capacity * width - sizeof(int64_t);
}
#define iron_t_list_spare(VT, lp, n)                                                  \
    __extension__ ({ __typeof__(lp) _l = (lp); int64_t _n = (n);                                    \
       if (_n < 0) iron_panic_view_range(IRON_SITE, 0, _n, 0);                        \
       IRON_LIST_CANCEL_SPARE(_l);                                                    \
       size_t _width = sizeof(*_l->items);                                            \
       int64_t _cap = iron_list_spare_capacity(_l->count, _l->capacity, _n, _width);  \
       if (_cap != _l->capacity) {                                                    \
           void *_ni = IRON_LIST_REALLOC(__typeof__(*_l->items), _l->storage_align,   \
                   _l->items, (size_t)_l->capacity * _width, (size_t)_cap * _width);  \
           if (!_ni) iron_oom_abort("spare");                                         \
           _l->items = (__typeof__(_l->items))_ni;                                    \
       }                                                                              \
       __typeof__(_l->items) _start = _l->items ? _l->items + _l->count : NULL;       \
       if (_n) iron_mem_set(_start, 0, (size_t)_n * _width);                          \
       void *_mark = iron_list_spare_marker(_l->items, _l->count, _cap, _width);      \
       if (_mark) __builtin_memcpy(_mark, &_n, sizeof(_n));                           \
       _l->capacity = -_cap - 1;                                                      \
       ((VT){ _start, _n }); })
#define iron_list_commit(lp, n)                                                       \
    do { __typeof__(lp) _l = (lp); int64_t _n = (n), _reserved = 0;                   \
         if (_l->capacity >= 0) iron_panic_view_range(IRON_SITE, 0, _n, 0);           \
         int64_t _cap = -(_l->capacity + 1);                                          \
         void *_mark = iron_list_spare_marker(_l->items, _l->count, _cap, sizeof(*_l->items));\
         if (_mark) __builtin_memcpy(&_reserved, _mark, sizeof(_reserved));           \
         if ((uint64_t)_n > (uint64_t)_reserved)                                      \
             iron_panic_view_range(IRON_SITE, 0, _n, _reserved);                      \
         _l->count += _n;                                                             \
         _l->capacity = _cap;                                                         \
    } while (0)
/* Element equality: bit equality for integers and Bool, == for floats
 * (so -0.0 equals 0.0 and NaN equals nothing, as with ==). */
#define IRON_VIEW_IS_FLOAT(v) _Generic((v).ptr, float *: 1, double *: 1, default: 0)
/* v.index_of(x): the position as an Int? (OT), null when no element equals x. */
#define iron_t_view_index_of(OT, v, x)                                                     \
    ({ int64_t _at = iron_view_index_of((v), (x)); OT _o;                                  \
       iron_mem_set(&_o, 0, sizeof _o);                                                    \
       if (_at >= 0) { _o.value = _at; _o.has_value = true; }                              \
       _o; })
#define iron_view_index_of(v, x)                                                           \
    ({ __typeof__(v) _v = (v); __typeof__(*_v.ptr) _x = (x); int64_t _r = -1;              \
       if (sizeof(_x) == 1 && _v.len > 0) {                                                \
           const unsigned char *_data = (const unsigned char *)_v.ptr;                     \
           const unsigned char *_hit = __builtin_memchr(_data, *(const unsigned char *)&_x, (size_t)_v.len); \
           if (_hit) _r = (int64_t)(_hit - _data);                                         \
       } else {                                                                            \
           for (int64_t _i = 0; _i < _v.len; ++_i) {                                       \
               if (_v.ptr[_i] == _x) { _r = _i; break; }                                   \
           }                                                                               \
       }                                                                                   \
       _r; })
/* Whether n bytes are the same. Up to 16 are compared here with two loads that
 * overlap, which read those bytes and no others: a call of memcmp costs more
 * than comparing the few bytes of a word, and one that is not expected does
 * not take the registers of the loop around it. A length the C compiler knows
 * is left to it. */
static inline __attribute__((always_inline)) bool iron_bytes_same(const void *a, const void *b, size_t n) {
    const unsigned char *p = (const unsigned char *)a, *q = (const unsigned char *)b;
    if (__builtin_constant_p(n)) return __builtin_memcmp(p, q, n) == 0;
    if (__builtin_expect(n > 16, 0)) return __builtin_memcmp(p, q, n) == 0;
    if (n >= 8) {
        uint64_t x[2], y[2];
        __builtin_memcpy(&x[0], p, 8);
        __builtin_memcpy(&y[0], q, 8);
        __builtin_memcpy(&x[1], p + n - 8, 8);
        __builtin_memcpy(&y[1], q + n - 8, 8);
        return ((x[0] ^ y[0]) | (x[1] ^ y[1])) == 0;
    }
    if (n >= 4) {
        uint32_t x[2], y[2];
        __builtin_memcpy(&x[0], p, 4);
        __builtin_memcpy(&y[0], q, 4);
        __builtin_memcpy(&x[1], p + n - 4, 4);
        __builtin_memcpy(&y[1], q + n - 4, 4);
        return ((x[0] ^ y[0]) | (x[1] ^ y[1])) == 0;
    }
    return n == 0 || ((p[0] ^ q[0]) | (p[n >> 1] ^ q[n >> 1]) | (p[n - 1] ^ q[n - 1])) == 0;
}
#define IRON_VIEW_SAME(p, q, n, isf)                                            \
    ({ bool _s = true;                                                          \
       if (isf) { for (int64_t _i = 0; _i < (n); _i++) if (!((p)[_i] == (q)[_i])) { _s = false; break; } } \
       else if ((n) > 0) _s = iron_bytes_same((p), (q), (size_t)(n) * sizeof(*(p)));  \
       _s; })
#define iron_view_starts_with(v, o)                                             \
    ({ __typeof__(v) _v = (v); __typeof__(v) _o = (o);                          \
       _o.len <= _v.len && IRON_VIEW_SAME(_v.ptr, _o.ptr, _o.len, IRON_VIEW_IS_FLOAT(_v)); })
#define iron_view_ends_with(v, o)                                               \
    ({ __typeof__(v) _v = (v); __typeof__(v) _o = (o);                          \
       _o.len <= _v.len &&                                                      \
       IRON_VIEW_SAME(_v.ptr + (_v.len - _o.len), _o.ptr, _o.len, IRON_VIEW_IS_FLOAT(_v)); })
#define iron_view_equals(v, o)                                                  \
    ({ __typeof__(v) _v = (v); __typeof__(v) _o = (o);                          \
       _o.len == _v.len && IRON_VIEW_SAME(_v.ptr, _o.ptr, _o.len, IRON_VIEW_IS_FLOAT(_v)); })
#define iron_view_fill(v, x)                                                    \
    do { __typeof__(v) _v = (v); __typeof__(*_v.ptr) _x = (x);                  \
         for (int64_t _i = 0; _i < _v.len; _i++) _v.ptr[_i] = _x; } while (0)
#define iron_view_copy_from(v, src)                                             \
    do { __typeof__(v) _v = (v); __typeof__(v) _s = (src);                      \
         if (_s.len > _v.len) iron_panic_view_range(IRON_SITE, 0, _s.len, _v.len); \
         if (_s.len > 0) iron_mem_move(_v.ptr, _s.ptr, (size_t)_s.len * sizeof(*_v.ptr)); \
    } while (0)
#define iron_t_view_to_list(LT, v)                                              \
    ({ __typeof__(v) _v = (v); LT _l = {0}; _l.count = _v.len; _l.capacity = _v.len;  \
       _l.items = NULL;                                                         \
       if (_v.len > 0) {                                                        \
           _l.items = (__typeof__(_l.items))IRON_LIST_ALLOC(__typeof__(*_v.ptr), 0, (size_t)_v.len * sizeof(*_v.ptr)); \
           if (!_l.items) iron_oom_abort("to_list");                            \
           iron_mem_copy(_l.items, _v.ptr, (size_t)_v.len * sizeof(*_v.ptr));   \
       }                                                                        \
       _l; })
#define iron_view_load_u64_le_or(v, i, fill)                                    \
    __extension__ ({ Iron_View_uint8_t _v = (v); int64_t _i = (i);                            \
       if ((uint64_t)_i >= (uint64_t)_v.len) iron_panic_index_oob(IRON_SITE, _i, _v.len); \
       iron_bytes_load_u64_le_or(_v, _i, (fill)); })
#define iron_t_string_from_utf8(OT, b)                                          \
    ({ Iron_View_uint8_t _b = (b); OT _r;                                       \
       iron_mem_set(&_r, 0, sizeof _r);                                         \
       _r.has_value = iron_bytes_to_text(_b, &_r.value);                         \
       _r; })


IRON_INTR_FN int64_t iron_view_block_count(int64_t len, int64_t lanes) {
    return len / lanes + (len % lanes != 0);
}
#include "runtime/iron_simd.h"

#endif /* IRON_INTRINSICS_H */
