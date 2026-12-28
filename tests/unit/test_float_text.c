/* Float as text (#1820): negative zero keeps its sign, the text of every
 * Float reads back as the same value (the three words included), and
 * Float.to_fixed is correctly rounded by exact arithmetic. */
#include "unity.h"
#include "runtime/iron_runtime.h"

#include <fenv.h>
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

static double parse(const char *text, bool *ok) {
    Iron_String s = iron_string_from_cstr(text, strlen(text));
    double v = Iron_string__parse_float(s);
    *ok = Iron_string__parse_status() == 0;
    iron_string_release(&s);
    return v;
}

void test_negative_zero_keeps_its_sign(void) {
    char buf[IRON_FMT_FLOAT_BUF];
    TEST_ASSERT_EQUAL_STRING("-0", iron_fmt_float(-0.0, false, buf));
    TEST_ASSERT_EQUAL_STRING("0", iron_fmt_float(0.0, false, buf));
    TEST_ASSERT_EQUAL_STRING("-0", iron_fmt_float(-0.0, true, buf));
    Iron_String s = Iron_float_to_string(-0.0);
    TEST_ASSERT_EQUAL_STRING("-0", iron_string_cstr(&s));
}

void test_special_values_read_back(void) {
    bool ok;
    double v = parse("-0", &ok);
    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_EQUAL_HEX64(to_bits(-0.0), to_bits(v));
    v = parse("inf", &ok);
    TEST_ASSERT_TRUE(ok && isinf(v) && v > 0);
    v = parse(" -inf\n", &ok);
    TEST_ASSERT_TRUE(ok && isinf(v) && v < 0);
    v = parse("NaN", &ok);
    TEST_ASSERT_TRUE(ok && isnan(v));
    /* Only the spellings the formatter writes. */
    static const char *const refused[] = {
        "+inf", "Inf", "INF", "infinity", "-infinity", "nan", "NAN", "-NaN", "+NaN",
        "nan(1)", "NaN(1)", "in", "Na", "-in", "infx", "NaN1", "inf inf", "i", "-",
    };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        v = parse(refused[i], &ok);
        TEST_ASSERT_FALSE_MESSAGE(ok, refused[i]);
        TEST_ASSERT_EQUAL_HEX64_MESSAGE(0, to_bits(v), refused[i]);
    }
    /* The fallback form agrees. */
    Iron_String s = iron_string_from_cstr("inf", 3);
    TEST_ASSERT_TRUE(isinf(Iron_string_to_float_or(s, 1.0)));
    s = iron_string_from_cstr("nan", 3);
    TEST_ASSERT_EQUAL_DOUBLE(1.0, Iron_string_to_float_or(s, 1.0));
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
        bool ok;
        double back = parse(buf, &ok);
        TEST_ASSERT_TRUE_MESSAGE(ok, buf);
        if (isnan(v)) TEST_ASSERT_TRUE_MESSAGE(isnan(back), buf);
        else TEST_ASSERT_EQUAL_HEX64_MESSAGE(bits, to_bits(back), buf);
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

/* to_float converts most numbers itself (#3277). The bits must be those of
 * a correctly rounding strtod for every shape: any number of digits, zeros
 * in front and behind, a dot anywhere, exponents up to and past the range,
 * and texts that lie on or next to the middle of two Floats. */
static void check_as_strtod(const char *text) {
    bool ok;
    double got = parse(text, &ok), want = strtod(text, NULL);
    if (isinf(want)) {
        TEST_ASSERT_FALSE_MESSAGE(ok, text);
        return;
    }
    TEST_ASSERT_TRUE_MESSAGE(ok, text);
    TEST_ASSERT_EQUAL_HEX64_MESSAGE(to_bits(want), to_bits(got), text);
}

static void random_number(char text[256]) {
    size_t n = 0, digits = 1 + rng() % (rng() % 8 ? 19 : 45), dot = rng() % (digits + 1);
    if (rng() % 2) text[n++] = rng() % 2 ? '-' : '+';
    for (size_t zeros = rng() % 4 ? 0 : rng() % 30; zeros; zeros--) text[n++] = '0';
    for (size_t i = 0; i < digits; i++) {
        if (i == dot) text[n++] = '.';
        text[n++] = (char)('0' + (rng() % 16 ? rng() % 10 : 0));
    }
    int wide = rng() % 4 == 0;
    if (rng() % 2) n += (size_t)snprintf(text + n, 256 - n, "%c%d", rng() % 2 ? 'e' : 'E', (int)(rng() % (wide ? 800 : 60)) - (wide ? 420 : 30));
    text[n] = 0;
}

void test_parse_gives_the_bits_of_strtod(void) {
    static const char *const texts[] = {
        "0", "-0.0", "0e999999999", "1e23", "9007199254740993", "9007199254740992.5", "9007199254740993e0",
        "4503599627370496.5", "4503599627370497.5", "1.7976931348623157e308", "1.7976931348623158e308",
        "1.7976931348623159e308", "2.2250738585072014e-308", "2.2250738585072011e-308", "5e-324", "2e-324",
        "1e-400", "-1e-400", "1e400", "1e0000000000001", "1e-0000000000001", "1e99999999999999999999", "0.1e-99999999999999999999",
        "00000000000000000000000000012345678901234567890", "0.00000000000000000000000000000000012345",
        "12345678901234567890", "1234567890123456789", "18446744073709551616", "99999999", "123456789.12345678",
    };
    char text[256];
    for (size_t i = 0; i < sizeof texts / sizeof texts[0]; i++) check_as_strtod(texts[i]);
    /* A fraction so long that its exponent must be counted, not capped:
     * 0.(199,998 zeros)7e200000 is 70. Windows' strtod caps it and gives
     * infinity, so the value is written here. */
    char *lots = malloc(200100);
    TEST_ASSERT_NOT_NULL(lots);
    memset(lots, '0', 200000);
    lots[1] = '.';
    memcpy(lots + 200000, "7e200000", 9);
    bool ok;
    double seventy = parse(lots, &ok);
    free(lots);
    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_EQUAL_HEX64(to_bits(70.0), to_bits(seventy));
    for (int i = 0; i < 400000; i++) {
        random_number(text);
        check_as_strtod(text);
    }
    for (int i = 0; i < 200000; i++) {
        double v = from_bits(rng() & UINT64_C(0x7fffffffffffffff));
        if (!isfinite(v)) continue;
        snprintf(text, sizeof text, "%.*g", 15 + (int)(rng() % 6), v);
        check_as_strtod(text);
        /* The middle of two neighbours below 2^63 is a short decimal. */
        double whole = ldexp((double)(rng() >> 11 | UINT64_C(1) << 52), (int)(rng() % 10));
        snprintf(text, sizeof text, "%.0f", whole);
        uint64_t middle = strtoull(text, NULL, 10) + (uint64_t)((nextafter(whole, INFINITY) - whole) / 2);
        for (int d = -1; d <= 1; d++) {
            snprintf(text, sizeof text, "%llu", (unsigned long long)middle + (unsigned long long)(long long)d);
            check_as_strtod(text);
        }
    }
}

/* String.to_float() and to_float_or() read the usual shape of a number,
 * digits, a point and digits, in a way of their own: it gives what the
 * parser gives, for numbers and for texts that are nearly one. */
static void check_quick_way(const char *text, size_t len) {
    Iron_String s = iron_string_from_cstr(text, len);
    double want = Iron_string__parse_float(s);
    if (Iron_string__parse_status() != 0) want = -12.5;
    TEST_ASSERT_EQUAL_HEX64_MESSAGE(to_bits(want), to_bits(Iron_string_to_float_or(s, -12.5)), text);
    iron_string_release(&s);
}

void test_the_quick_way_gives_the_same(void) {
    char text[64];
    /* Every number of digits on both sides of the point. */
    for (int whole = 0; whole <= 21; whole++)
        for (int part = 0; part <= 22; part++)
            for (int round = 0; round < 400; round++) {
                size_t n = 0;
                if (rng() % 2) text[n++] = '-';
                for (int i = 0; i < whole; i++) text[n++] = (char)('0' + (round < 4 ? round * 3 : (int)(rng() % 10)));
                text[n++] = '.';
                for (int i = 0; i < part; i++) text[n++] = (char)('0' + (round < 4 ? round * 3 : (int)(rng() % 10)));
                text[n] = 0;
                check_quick_way(text, n);
                /* One byte of it is any other byte. */
                text[rng() % n] = (char)(rng() & 255);
                check_quick_way(text, n);
            }
    /* Halfway between two Floats, and next to it: 2^52 to 2^54 with a
     * fraction of one or two digits. */
    static const char *const ends[] = {".5", ".25", ".75", ".49", ".51", ".0", ".00"};
    for (int i = 0; i < 100000; i++) {
        uint64_t v = (UINT64_C(1) << 52) + rng() % (UINT64_C(3) << 52);
        int n = snprintf(text, sizeof text, "%llu%s", (unsigned long long)v, ends[rng() % 7]);
        check_quick_way(text, (size_t)n);
        /* The same digits with the point further left. */
        n = snprintf(text, sizeof text, "%llu", (unsigned long long)v);
        int at = 1 + (int)(rng() % 7);
        memmove(text + at + 1, text + at, (size_t)(n - at) + 1);
        text[at] = '.';
        check_quick_way(text, (size_t)n + 1);
    }
}

void test_parse_follows_the_rounding_mode(void) {
#if defined(FE_UPWARD) && defined(FE_DOWNWARD)
    static const char *const texts[] = {"0.1", "1e23", "0.3", "65.613616999999977", "-2.7", "1234567890.123"};
    static const int modes[] = {FE_UPWARD, FE_DOWNWARD};
    for (size_t m = 0; m < 2; m++)
        for (size_t i = 0; i < sizeof texts / sizeof texts[0]; i++) {
            bool ok;
            fesetround(modes[m]);
            double got = parse(texts[i], &ok), want = strtod(texts[i], NULL);
            check_quick_way(texts[i], strlen(texts[i]));
            fesetround(FE_TONEAREST);
            TEST_ASSERT_TRUE(ok);
            TEST_ASSERT_EQUAL_HEX64_MESSAGE(to_bits(want), to_bits(got), texts[i]);
        }
#endif
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_negative_zero_keeps_its_sign);
    RUN_TEST(test_special_values_read_back);
    RUN_TEST(test_random_patterns_round_trip);
    RUN_TEST(test_parse_gives_the_bits_of_strtod);
    RUN_TEST(test_the_quick_way_gives_the_same);
    RUN_TEST(test_parse_follows_the_rounding_mode);
    RUN_TEST(test_to_fixed_vectors);
    RUN_TEST(test_to_fixed_extremes);
    RUN_TEST(test_to_fixed_against_libc);
    return UNITY_END();
}
