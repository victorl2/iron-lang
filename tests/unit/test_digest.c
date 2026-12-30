/* The digest of a text (parser/decl_text.h): every bit and the length of it
 * count, in short texts and in those that go through the lanes. */
#include "unity.h"
#include "parser/decl_text.h"

#include <stdlib.h>
#include <string.h>

void setUp(void) {}
void tearDown(void) {}

static Iron_Digest of(const unsigned char *s, size_t n) {
    Iron_Digest d = iron_digest_start(1);
    iron_digest_bytes(&d, s, n);
    return iron_digest_end(d);
}

static int by_value(const void *x, const void *y) {
    uint64_t a = *(const uint64_t *)x, b = *(const uint64_t *)y;
    return a < b ? -1 : a > b;
}

/* Both halves of the digests are all different. */
static void all_differ(uint64_t *half[2], size_t count) {
    for (int h = 0; h < 2; h++) {
        qsort(half[h], count, sizeof(uint64_t), by_value);
        for (size_t i = 1; i < count; i++) TEST_ASSERT_TRUE(half[h][i - 1] != half[h][i]);
    }
}

static void each_bit(unsigned char fill) {
    enum { SIZE = 700 };
    unsigned char s[SIZE];
    uint64_t *half[2] = { malloc(sizeof(uint64_t) * (SIZE * 8 + 1)), malloc(sizeof(uint64_t) * (SIZE * 8 + 1)) };
    TEST_ASSERT_TRUE(half[0] && half[1]);
    static const size_t sizes[] = { 1, 7, 8, 63, 255, 256, 257, 320, 519, SIZE };
    for (size_t k = 0; k < sizeof(sizes) / sizeof(sizes[0]); k++) {
        size_t n = sizes[k], count = 0;
        memset(s, fill, sizeof(s));
        for (size_t bit = 0; bit <= n * 8; bit++) {
            if (bit < n * 8) s[bit / 8] ^= (unsigned char)(1u << (bit % 8));
            Iron_Digest d = of(s, n);
            if (bit < n * 8) s[bit / 8] ^= (unsigned char)(1u << (bit % 8));
            half[0][count] = d.a;
            half[1][count++] = d.b;
        }
        all_differ(half, count);
    }
    free(half[0]);
    free(half[1]);
}

static void test_each_bit_of_zeros(void) { each_bit(0); }
static void test_each_bit_of_ones(void) { each_bit(0xFF); }
static void test_each_bit_of_text(void) { each_bit('a'); }

static void test_each_length(void) {
    enum { SIZE = 2000 };
    static unsigned char s[SIZE];
    uint64_t *half[2] = { malloc(sizeof(uint64_t) * SIZE), malloc(sizeof(uint64_t) * SIZE) };
    TEST_ASSERT_TRUE(half[0] && half[1]);
    for (size_t n = 0; n < SIZE; n++) {
        Iron_Digest d = of(s, n);
        half[0][n] = d.a;
        half[1][n] = d.b;
    }
    all_differ(half, SIZE);
    free(half[0]);
    free(half[1]);
}

/* Two blocks of the lanes in the other order, two words, and two lanes. */
static void test_order(void) {
    unsigned char s[512], t[512];
    for (size_t i = 0; i < sizeof(s); i++) s[i] = (unsigned char)(i * 37 + i / 64);
    static const size_t steps[] = { 8, 16, 64, 128 };
    for (size_t k = 0; k < sizeof(steps) / sizeof(steps[0]); k++) {
        size_t n = steps[k];
        memcpy(t, s, sizeof(t));
        memcpy(t, s + n, n);
        memcpy(t + n, s, n);
        Iron_Digest a = of(s, sizeof(s)), b = of(t, sizeof(t));
        TEST_ASSERT_TRUE(a.a != b.a && a.b != b.b);
    }
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_each_bit_of_zeros);
    RUN_TEST(test_each_bit_of_ones);
    RUN_TEST(test_each_bit_of_text);
    RUN_TEST(test_each_length);
    RUN_TEST(test_order);
    return UNITY_END();
}
