/* The end of a view (#3477): Simd.load_or with fewer elements left than the
 * vector has, and the comparison of two short runs of bytes. Both read with
 * loads that overlap, so the bytes are placed right after and right before
 * memory that cannot be read: one byte read outside of them stops the test.
 *
 * Built once for every processor in tests/unit/CMakeLists.txt. */
#include "runtime/iron_runtime.h"
#include "runtime/iron_simd.h"
#include "unity.h"

#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static unsigned char *s_page;   /* readable, with a closed page on each side */
static size_t s_size;

void setUp(void) {}
void tearDown(void) {}

#ifdef IRON_SIMD_SCALAR
#define VECTOR(T, N) typedef struct { T data[N]; } V_##T##_##N
#else
#define VECTOR(T, N) typedef T V_##T##_##N __attribute__((ext_vector_type(N), aligned(1)))
#endif

/* Every count of elements, at both ends of the page, from the start of the
 * view and from inside it, with a fill of zero bits and with others. The
 * fills are written out: a constant one has a path of its own. */
#define TAILS(T, N, FILL) \
    static void tails_##T##_##N(void) { \
        typedef struct { const T *ptr; int64_t len; } View; \
        for (int64_t n = 1; n <= N + 2; n++) for (int64_t skip = 0; skip < 3; skip++) for (int end = 0; end < 2; end++) { \
            size_t bytes = (size_t)(n + skip) * sizeof(T); \
            const unsigned char *at = end ? s_page + s_size - bytes : s_page; \
            View view = {(const T *)(const void *)at, n + skip}; \
            T want[3][N], got[3][N]; \
            volatile T given = (T)FILL; \
            V_##T##_##N a = iron_t_simd_load_or(V_##T##_##N, view, skip, (T)0); \
            V_##T##_##N b = iron_t_simd_load_or(V_##T##_##N, view, skip, (T)FILL); \
            V_##T##_##N c = iron_t_simd_load_or(V_##T##_##N, view, skip, given); \
            for (int i = 0; i < N; i++) { \
                want[0][i] = 0; want[1][i] = want[2][i] = (T)FILL; \
                if (i < n) for (int k = 0; k < 3; k++) memcpy(&want[k][i], at + (size_t)(i + skip) * sizeof(T), sizeof(T)); \
            } \
            memcpy(got[0], &a, sizeof(a)); memcpy(got[1], &b, sizeof(b)); memcpy(got[2], &c, sizeof(c)); \
            for (int k = 0; k < 3; k++) TEST_ASSERT_EQUAL_MEMORY(want[k], got[k], sizeof(want[k])); \
        } \
    }

VECTOR(uint8_t, 8);  TAILS(uint8_t, 8, 7)
VECTOR(uint8_t, 16); TAILS(uint8_t, 16, 32)
VECTOR(uint8_t, 32); TAILS(uint8_t, 32, 255)
VECTOR(uint8_t, 64); TAILS(uint8_t, 64, 128)
VECTOR(int8_t, 128);
VECTOR(int8_t, 64);  TAILS(int8_t, 64, -1)
VECTOR(uint16_t, 8); TAILS(uint16_t, 8, 40000)
VECTOR(int16_t, 16); TAILS(int16_t, 16, -2)
VECTOR(int32_t, 4);  TAILS(int32_t, 4, -3)
VECTOR(uint32_t, 16); TAILS(uint32_t, 16, 4000000000u)
VECTOR(int64_t, 2);  TAILS(int64_t, 2, -4)
VECTOR(uint64_t, 8); TAILS(uint64_t, 8, 5)
VECTOR(float, 4);    TAILS(float, 4, -0.0f)
VECTOR(float, 8);    TAILS(float, 8, 1.5f)
VECTOR(double, 4);   TAILS(double, 4, -0.0)
VECTOR(double, 8);   TAILS(double, 8, 2.5)
VECTOR(double, 16);  TAILS(double, 16, 3.5)

static void test_the_end_of_a_view(void) {
    tails_uint8_t_8(); tails_uint8_t_16(); tails_uint8_t_32(); tails_uint8_t_64(); tails_int8_t_64();
    tails_uint16_t_8(); tails_int16_t_16(); tails_int32_t_4(); tails_uint32_t_16();
    tails_int64_t_2(); tails_uint64_t_8();
    tails_float_4(); tails_float_8(); tails_double_4(); tails_double_8(); tails_double_16();
}

/* Every length up to 40, equal and with one bit changed in every position. */
static void test_short_bytes_compared(void) {
    unsigned char other[40];
    for (size_t n = 0; n <= sizeof(other); n++) for (int end = 0; end < 2; end++) {
        const unsigned char *at = end ? s_page + s_size - n : s_page;
        volatile size_t length = n;
        memcpy(other, at, n);
        TEST_ASSERT_TRUE(iron_bytes_same(at, other, length));
        for (size_t i = 0; i < n; i++) for (int bit = 0; bit < 8; bit++) {
            other[i] ^= (unsigned char)(1 << bit);
            TEST_ASSERT_FALSE(iron_bytes_same(at, other, length));
            TEST_ASSERT_FALSE(iron_bytes_same(other, at, length));
            other[i] ^= (unsigned char)(1 << bit);
        }
    }
    volatile size_t none = 0;
    TEST_ASSERT_TRUE(iron_bytes_same(NULL, NULL, none));
}

/* Every possible single hit and single miss, across the 16-byte
 * boundaries of a wide mask. Ask about the same mask after a branch. */
#define CHECK_MASK(T, N) do { \
    uint64_t full = UINT64_MAX >> (64 - (N)); \
    for (int invert = 0; invert < 2; invert++) { \
        for (int bit = 0; bit <= (N); bit++) { \
            uint64_t want = bit < (N) ? UINT64_C(1) << bit : 0; \
            if (invert) want ^= full; \
            V_##T##_##N m; \
            for (int i = 0; i < (N); i++) \
                IRON_SIMD_AT(m, i) = (T)-(int)((want >> i) & 1); \
            TEST_ASSERT_EQUAL_INT(want == full, iron_simd_all(m)); \
            TEST_ASSERT_EQUAL_INT(want == 0, iron_simd_none(m)); \
            TEST_ASSERT_EQUAL_INT(__builtin_popcountll(want), iron_simd_count(m)); \
            uint64_t bits = iron_simd_any(m) ? iron_simd_bits(m) : 0; \
            TEST_ASSERT_TRUE(bits == want); \
        } \
    } \
} while (0)

static void test_wide_masks(void) {
    CHECK_MASK(int64_t, 2);
    CHECK_MASK(int32_t, 4);
    CHECK_MASK(uint8_t, 16);
    CHECK_MASK(uint8_t, 32);
    CHECK_MASK(int8_t, 64);
    CHECK_MASK(int16_t, 16);
    CHECK_MASK(uint32_t, 16);
    CHECK_MASK(uint64_t, 8);
    V_int8_t_128 m = {0};
    for (int i = 0; i <= 128; i++) {
        TEST_ASSERT_EQUAL_INT(i, iron_simd_count(m));
        if (i < 128) IRON_SIMD_AT(m, i) = -1;
    }
}

int main(void) {
#if defined(__x86_64__) && defined(__clang__)
    __builtin_cpu_init();
#if defined(__AVX2__)
    if (!__builtin_cpu_supports("avx2")) { puts("SKIP: this processor has no AVX2"); return 0; }
#elif defined(__SSE4_2__)
    if (!__builtin_cpu_supports("sse4.2")) { puts("SKIP: this processor has no SSE4.2"); return 0; }
#endif
#endif
    s_size = (size_t)sysconf(_SC_PAGESIZE);
    unsigned char *all = mmap(NULL, 3 * s_size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (all == MAP_FAILED || mprotect(all + s_size, s_size, PROT_READ | PROT_WRITE) != 0) { perror("mmap"); return 1; }
    s_page = all + s_size;
    /* No byte is 0 or a fill, and neighbours differ. */
    for (size_t i = 0; i < s_size; i++) s_page[i] = (unsigned char)(1 + (i * 37 + i / 251) % 5 + (i % 23) * 5);
    UNITY_BEGIN();
    RUN_TEST(test_the_end_of_a_view);
    RUN_TEST(test_short_bytes_compared);
    RUN_TEST(test_wide_masks);
    return UNITY_END();
}
