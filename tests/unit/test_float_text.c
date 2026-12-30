/* Float as text (#1820): negative zero keeps its sign, the text of every
 * Float reads back as the same value (the three words included), and
 * Float.to_fixed is correctly rounded by exact arithmetic. */
#include "unity.h"
#include "runtime/iron_runtime.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void setUp(void)    { iron_runtime_init(0, NULL); }
void tearDown(void) { iron_runtime_shutdown(); }

static uint64_t rng_state = UINT64_C(0x9E3779B97F4A7C15);
static uint64_t rng(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

static double from_bits(uint64_t b) { double d; memcpy(&d, &b, sizeof d); return d; }
static uint64_t to_bits(double d) { uint64_t b; memcpy(&b, &d, sizeof b); return b; }

static void check_fixed(double v, int64_t decimals, const char *want) {
    Iron_String s = Iron_float_to_fixed(v, decimals);
    TEST_ASSERT_EQUAL_STRING(want, iron_string_cstr(&s));
    TEST_ASSERT_EQUAL_size_t(strlen(want), iron_string_byte_len(&s));
    iron_string_release(&s);
}

void test_negative_zero_keeps_its_sign(void) {
    char buf[IRON_FMT_FLOAT_BUF];
    TEST_ASSERT_EQUAL_STRING("-0", iron_fmt_float(-0.0, false, buf));
    TEST_ASSERT_EQUAL_STRING("0", iron_fmt_float(0.0, false, buf));
    TEST_ASSERT_EQUAL_STRING("-0", iron_fmt_float(-0.0, true, buf));
    Iron_String s = Iron_float_to_string(-0.0);
    TEST_ASSERT_EQUAL_STRING("-0", iron_string_cstr(&s));
}

/* Every bit pattern: text, then the same bits back (any NaN reads back as
 * a NaN: its payload has no text). */
void test_random_patterns_round_trip(void) {
    char buf[IRON_FMT_FLOAT_BUF];
    for (int i = 0; i < 300000; i++) {
        uint64_t bits = rng();
        if (i % 16 == 0) bits &= UINT64_C(0x800fffffffffffff);         /* subnormal or zero */
        if (i % 16 == 1) bits |= UINT64_C(0x7ff0000000000000);         /* inf or NaN */
        if (i % 64 == 2) bits &= UINT64_C(0xfff0000000000000);         /* powers of two, zeros, inf */
        double v = from_bits(bits);
        iron_fmt_float(v, false, buf);
        char *end;
        double back = strtod(buf, &end);
        TEST_ASSERT_EQUAL_CHAR_MESSAGE(0, *end, buf);
        if (isnan(v)) TEST_ASSERT_TRUE_MESSAGE(isnan(back), buf);
        else TEST_ASSERT_EQUAL_HEX64_MESSAGE(bits, to_bits(back), buf);
    }
}

/* The narrower side of a power of two can exclude the nearest decimal
 * at a precision where the other neighbour still works. JSON uses that
 * neighbour. The text of a Float has always used the next precision. */
void test_nearest_power_of_two(void) {
    char buf[IRON_FMT_FLOAT_BUF];
    TEST_ASSERT_EQUAL_STRING("7.1202363472230444e-307", iron_fmt_float(0x1p-1017, false, buf));
    TEST_ASSERT_EQUAL_STRING("6.84940421565126e-195", iron_fmt_float(0x1p-645, false, buf));
    TEST_ASSERT_EQUAL_STRING("-1.26217745e-29", iron_fmt_float(-0x1p-96, true, buf));
    TEST_ASSERT_EQUAL_STRING("1.54742505e+26", iron_fmt_float(0x1p87, true, buf));
    TEST_ASSERT_EQUAL_STRING("1.23794004e+27", iron_fmt_float(0x1p90, true, buf));
    int decimal;
    uint64_t sig = iron_ryu_digits(0, 6, false, false, &decimal);
    TEST_ASSERT_EQUAL_UINT64(UINT64_C(7120236347223045), sig);
    TEST_ASSERT_EQUAL_INT(-322, decimal);
}

void test_float32_round_trip(void) {
    char buf[IRON_FMT_FLOAT_BUF];
    for (int i = 0; i < 100000; i++) {
        uint32_t bits = (uint32_t)rng();
        if (i % 16 == 0) bits &= UINT32_C(0x807fffff);
        if (i % 16 == 1) bits &= UINT32_C(0xff800000);
        float v;
        memcpy(&v, &bits, sizeof v);
        iron_fmt_float(v, true, buf);
        char *end;
        float back = (float)strtod(buf, &end);
        TEST_ASSERT_EQUAL_CHAR_MESSAGE(0, *end, buf);
        if (isnan(v)) TEST_ASSERT_TRUE_MESSAGE(isnan(back), buf);
        else {
            uint32_t got;
            memcpy(&got, &back, sizeof got);
            TEST_ASSERT_EQUAL_HEX32_MESSAGE(bits, got, buf);
        }
    }
}

void test_to_fixed_vectors(void) {
    check_fixed(2.5, 2, "2.50");
    check_fixed(100.0, 2, "100.00");
    check_fixed(100.0, 0, "100");
    check_fixed(0.0, 0, "0");
    check_fixed(0.0, 3, "0.000");
    check_fixed(-0.0, 0, "-0");
    check_fixed(-0.0, 2, "-0.00");
    check_fixed(-0.001, 2, "-0.00");
    check_fixed(0.005, 2, "0.01");      /* the Float is above 0.005 */
    check_fixed(1.005, 2, "1.00");      /* the Float is below 1.005 */
    check_fixed(0.125, 2, "0.12");      /* exact ties go to the even digit */
    check_fixed(0.375, 2, "0.38");
    check_fixed(0.5, 0, "0");
    check_fixed(1.5, 0, "2");
    check_fixed(2.5, 0, "2");
    check_fixed(-2.5, 0, "-2");
    check_fixed(-3.5, 0, "-4");
    check_fixed(0.999, 2, "1.00");      /* the carry reaches the whole part */
    check_fixed(9.9999, 3, "10.000");
    check_fixed(999999.995, 2, "999999.99");  /* below the tie in binary */
    check_fixed(1234.5678, 2, "1234.57");
    check_fixed(-1234.5678, 1, "-1234.6");
    check_fixed(0.1, 1, "0.1");
    check_fixed(0.1, 25, "0.1000000000000000055511151");
    check_fixed(0.1, 55, "0.1000000000000000055511151231257827021181583404541015625");
    check_fixed(0.1, 60, "0.100000000000000005551115123125782702118158340454101562500000");
    check_fixed(1e21, 1, "1000000000000000000000.0");
    check_fixed(1e23, 0, "99999999999999991611392");
    check_fixed(9007199254740993.0, 2, "9007199254740992.00");
    check_fixed(4.9406564584124654e-324, 3, "0.000");
    check_fixed(4.9406564584124654e-324, 0, "0");
    check_fixed(-4.9406564584124654e-324, 1, "-0.0");
    check_fixed(from_bits(UINT64_C(0x7ff8000000000000)), 2, "NaN");
    check_fixed(from_bits(UINT64_C(0xfff8000000000000)), 2, "NaN");
    check_fixed(HUGE_VAL, 2, "inf");
    check_fixed(-HUGE_VAL, 0, "-inf");
}

void test_to_fixed_extremes(void) {
    /* The largest Float is an integer of 309 digits. */
    Iron_String s = Iron_float_to_fixed(1.7976931348623157e308, 2);
    const char *t = iron_string_cstr(&s);
    TEST_ASSERT_EQUAL_size_t(312, iron_string_byte_len(&s));
    TEST_ASSERT_EQUAL_INT(0, strncmp(t, "17976931348623157081452742373170435679807056752584", 50));
    TEST_ASSERT_EQUAL_STRING(".00", t + 309);
    iron_string_release(&s);
    /* The smallest has 1074 decimals, the last of them 5; more are zeros. */
    s = Iron_float_to_fixed(4.9406564584124654e-324, 1080);
    t = iron_string_cstr(&s);
    TEST_ASSERT_EQUAL_size_t(1082, iron_string_byte_len(&s));
    TEST_ASSERT_EQUAL_INT(0, strncmp(t, "0.000", 5));
    TEST_ASSERT_EQUAL_INT(0, strncmp(t + 2 + 323, "4940656458412465441765687928682213723650598026143247", 52));
    TEST_ASSERT_EQUAL_STRING("5000000", t + 2 + 1073);
    iron_string_release(&s);
    /* The widest product: the largest subnormal with every decimal. */
    s = Iron_float_to_fixed(from_bits(UINT64_C(0x000fffffffffffff)), 1074);
    TEST_ASSERT_EQUAL_size_t(1076, iron_string_byte_len(&s));
    iron_string_release(&s);
    s = Iron_float_to_fixed(1.0, 100000);
    TEST_ASSERT_EQUAL_size_t(100002, iron_string_byte_len(&s));
    t = iron_string_cstr(&s);
    for (size_t i = 2; i < 100002; i++) TEST_ASSERT_EQUAL_CHAR('0', t[i]);
    iron_string_release(&s);
}

/* glibc and Apple's libc print "%.Nf" exactly, with ties to even, so they
 * are the reference; other C libraries are not (which is why to_fixed does
 * not call printf), and there the fixed vectors above are the test. */
void test_to_fixed_against_libc(void) {
#if defined(__GLIBC__) || defined(__APPLE__)
    static char want[2048];
    for (int i = 0; i < 400000; i++) {
        uint64_t bits = rng();
        int kind = i % 8;
        if (kind == 0) bits &= UINT64_C(0x800fffffffffffff);                       /* subnormal */
        if (kind == 1 || kind == 2 || kind == 3) {
            /* Magnitudes a program prints: 2^-40 .. 2^40. */
            uint64_t e = 1023 - 40 + rng() % 81;
            bits = (bits & UINT64_C(0x800fffffffffffff)) | (e << 52);
        }
        if (kind == 4) {
            /* A decimal with few digits: ties and near-ties after rounding. */
            double scale[] = {1, 10, 100, 1000, 10000, 100000, 2, 4, 8, 16, 64, 1024};
            bits = to_bits((double)(int64_t)(rng() % 2000001 - 1000000) / scale[rng() % 12]);
        }
        double v = from_bits(bits);
        if (isnan(v) || isinf(v)) continue;
        int decimals = (int)(rng() % 12);
        if (i % 5 == 0) decimals = (int)(rng() % 40);
        if (i % 97 == 0) decimals = (int)(rng() % 1200);
        snprintf(want, sizeof want, "%.*f", decimals, v);
        Iron_String s = Iron_float_to_fixed(v, decimals);
        if (strcmp(want, iron_string_cstr(&s)) != 0) {
            char msg[128];
            snprintf(msg, sizeof msg, "bits 0x%016llx decimals %d", (unsigned long long)bits, decimals);
            TEST_ASSERT_EQUAL_STRING_MESSAGE(want, iron_string_cstr(&s), msg);
        }
        iron_string_release(&s);
    }
#else
    TEST_IGNORE_MESSAGE("no exact printf to compare with on this platform");
#endif
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_negative_zero_keeps_its_sign);
    RUN_TEST(test_random_patterns_round_trip);
    RUN_TEST(test_nearest_power_of_two);
    RUN_TEST(test_float32_round_trip);
    RUN_TEST(test_to_fixed_vectors);
    RUN_TEST(test_to_fixed_extremes);
    RUN_TEST(test_to_fixed_against_libc);
    return UNITY_END();
}
