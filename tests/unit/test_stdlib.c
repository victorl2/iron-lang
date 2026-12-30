#include "unity.h"
#include "stdlib/iron_math.h"
#include "stdlib/iron_io.h"
#include "stdlib/iron_time.h"
#include "stdlib/iron_log.h"
#include "runtime/iron_runtime.h"
#include "runtime/iron_errors.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "support/posix_test.h"

/* ── Unity boilerplate ───────────────────────────────────────────────────── */

void setUp(void)    { iron_runtime_init(0, NULL); }
void tearDown(void) { iron_runtime_shutdown(); }

#define EPSILON 1e-9

/* ═══════════════════════════════════════════════════════════════════════════
 * Math tests
 * ═══════════════════════════════════════════════════════════════════════════ */

void test_math_sin(void) {
    TEST_ASSERT_DOUBLE_WITHIN(EPSILON, 0.0, Iron_math_sin(0.0));
    TEST_ASSERT_DOUBLE_WITHIN(1e-6, 1.0, Iron_math_sin(IRON_PI / 2.0));
}

void test_math_cos(void) {
    TEST_ASSERT_DOUBLE_WITHIN(EPSILON, 1.0, Iron_math_cos(0.0));
    TEST_ASSERT_DOUBLE_WITHIN(1e-6, 0.0, Iron_math_cos(IRON_PI / 2.0));
}

void test_math_sqrt(void) {
    TEST_ASSERT_DOUBLE_WITHIN(EPSILON, 2.0, Iron_math_sqrt(4.0));
    TEST_ASSERT_DOUBLE_WITHIN(EPSILON, 0.0, Iron_math_sqrt(0.0));
}

void test_math_pow(void) {
    TEST_ASSERT_DOUBLE_WITHIN(EPSILON, 1024.0, Iron_math_pow(2.0, 10.0));
    TEST_ASSERT_DOUBLE_WITHIN(EPSILON, 1.0,    Iron_math_pow(5.0, 0.0));
}

void test_math_lerp(void) {
    TEST_ASSERT_DOUBLE_WITHIN(EPSILON, 5.0,  Iron_math_lerp(0.0, 10.0, 0.5));
    TEST_ASSERT_DOUBLE_WITHIN(EPSILON, 0.0,  Iron_math_lerp(0.0, 10.0, 0.0));
    TEST_ASSERT_DOUBLE_WITHIN(EPSILON, 10.0, Iron_math_lerp(0.0, 10.0, 1.0));
}

void test_math_floor_ceil(void) {
    TEST_ASSERT_DOUBLE_WITHIN(EPSILON, 2.0, Iron_math_floor(2.7));
    TEST_ASSERT_DOUBLE_WITHIN(EPSILON, 2.0, Iron_math_floor(2.0));
    TEST_ASSERT_DOUBLE_WITHIN(EPSILON, 3.0, Iron_math_ceil(2.3));
    TEST_ASSERT_DOUBLE_WITHIN(EPSILON, 2.0, Iron_math_ceil(2.0));
}

void test_math_constants(void) {
    TEST_ASSERT_DOUBLE_WITHIN(1e-10, 3.14159265358979, IRON_PI);
    TEST_ASSERT_DOUBLE_WITHIN(1e-10, 6.28318530717959, IRON_TAU);
    TEST_ASSERT_DOUBLE_WITHIN(1e-10, 2.71828182845905, IRON_E);
    /* TAU = 2 * PI */
    TEST_ASSERT_DOUBLE_WITHIN(1e-10, IRON_TAU, IRON_PI * 2.0);
}

void test_rng_create_next(void) {
    Iron_RNG rng = Iron_rng_create(42);
    uint64_t a = Iron_rng_next(&rng);
    uint64_t b = Iron_rng_next(&rng);
    /* Non-zero output */
    TEST_ASSERT_NOT_EQUAL_UINT64(0, a);
    /* Successive calls produce different values */
    TEST_ASSERT_NOT_EQUAL_UINT64(a, b);
}

/* Small seeds must not give near-zero first outputs or proportional
 * sequences (the seed used to be the raw xorshift state). */
void test_rng_small_seeds_scrambled(void) {
    double firsts[4];
    for (int s = 0; s < 4; s++) {
        Iron_RNG rng = Iron_rng_create((uint64_t)s);
        firsts[s] = Iron_rng_next_float(&rng);
        TEST_ASSERT_TRUE(firsts[s] >= 0.0 && firsts[s] < 1.0);
        TEST_ASSERT_TRUE(firsts[s] > 0.001);
    }
    /* Seeds 1, 2, 3 used to give first values k * 5.867e-11. */
    TEST_ASSERT_FALSE(firsts[2] > firsts[1] * 1.9 && firsts[2] < firsts[1] * 2.1 &&
                      firsts[3] > firsts[1] * 2.9 && firsts[3] < firsts[1] * 3.1);
}

void test_rng_next_int_range(void) {
    /* Inclusive at both ends, as Math.random_int documents (#573). */
    Iron_RNG rng = Iron_rng_create(12345);
    bool lo = false, hi = false;
    for (int i = 0; i < 1000; i++) {
        int64_t v = Iron_rng_next_int(&rng, 1, 11);
        TEST_ASSERT_GREATER_OR_EQUAL_INT64(1, v);
        TEST_ASSERT_LESS_OR_EQUAL_INT64(11, v);
        if (v == 1) lo = true;
        if (v == 11) hi = true;
    }
    TEST_ASSERT_TRUE(lo && hi);
}

void test_math_random(void) {
    /* Verify 20 samples are all in [0.0, 1.0) */
    int in_range = 1;
    for (int i = 0; i < 20; i++) {
        double val = Iron_math_random();
        if (val < 0.0 || val >= 1.0) { in_range = 0; }
    }
    TEST_ASSERT_TRUE(in_range);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * IO tests
 * ═══════════════════════════════════════════════════════════════════════════ */

static const char *s_tmp_file  = IRON_TEST_TMP "/iron_test_io_file.txt";
static const char *s_tmp_file2 = IRON_TEST_TMP "/iron_test_io_file2.txt";
static const char *s_tmp_dir   = IRON_TEST_TMP "/iron_test_io_dir";

static Iron_String make_str(const char *s) {
    return iron_string_from_cstr(s, strlen(s));
}

void test_io_write_and_read(void) {
    Iron_String path    = make_str(s_tmp_file);
    Iron_String content = make_str("hello, world!");

    TEST_ASSERT_EQUAL_INT64(0, Iron_io__write(path, content));
    TEST_ASSERT_EQUAL_INT64(0, iron_io_error_code());

    Iron_String text = Iron_io__read(path, INT64_MAX);
    TEST_ASSERT_EQUAL_INT64(0, iron_io_error_code());
    TEST_ASSERT_EQUAL_STRING("hello, world!", iron_string_cstr(&text));

    /* Clean up */
    remove(s_tmp_file);
    iron_string_release(&text);
}

void test_io_read_nonexistent(void) {
    /* "" with the reason in the thread's last file error: its kind, and
     * the system's error number. */
    Iron_String path = make_str(IRON_TEST_TMP "/iron_test_nonexistent_xyz123.txt");
    Iron_String text = Iron_io__read(path, INT64_MAX);
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&text));
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_NOT_FOUND, iron_io_error_code());
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_NOT_FOUND, Iron_filehandle__error_code());
    TEST_ASSERT_EQUAL_INT64(ENOENT, Iron_filehandle__error_errno());
    iron_string_release(&text);
}

void test_io_file_exists(void) {
    Iron_String path = make_str(s_tmp_file2);
    Iron_String content = make_str("exists test");

    /* Should not exist before write */
    TEST_ASSERT_FALSE(Iron_io_file_exists(path));

    Iron_io__write(path, content);
    TEST_ASSERT_TRUE(Iron_io_file_exists(path));

    remove(s_tmp_file2);
    TEST_ASSERT_FALSE(Iron_io_file_exists(path));
}

void test_io_make_dir(void) {
    Iron_String dir = make_str(s_tmp_dir);

    /* Remove if it already exists from a previous test run */
    rmdir(s_tmp_dir);

    TEST_ASSERT_EQUAL_INT64(0, Iron_io__make_dir(dir, false));
    TEST_ASSERT_EQUAL_INT64(0, iron_io_error_code());

    struct stat st;
    TEST_ASSERT_EQUAL_INT(0, stat(s_tmp_dir, &st));
    TEST_ASSERT_TRUE(S_ISDIR(st.st_mode));

    /* A directory that is already there is success. */
    TEST_ASSERT_EQUAL_INT64(0, Iron_io__make_dir(dir, false));
    TEST_ASSERT_EQUAL_INT64(0, iron_io_error_code());

    rmdir(s_tmp_dir);

    /* A file of that name is not. */
    Iron_String file = make_str(s_tmp_file);
    TEST_ASSERT_EQUAL_INT64(0, Iron_io__write(file, make_str("a file")));
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_ALREADY_EXISTS, Iron_io__make_dir(file, false));
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_ALREADY_EXISTS, iron_io_error_code());
    remove(s_tmp_file);
}

void test_io_remove(void) {
    Iron_String path    = make_str(s_tmp_file);
    Iron_String content = make_str("to be deleted");

    Iron_io__write(path, content);
    TEST_ASSERT_TRUE(Iron_io_file_exists(path));

    TEST_ASSERT_EQUAL_INT64(0, Iron_io__remove(path));
    TEST_ASSERT_EQUAL_INT64(0, iron_io_error_code());
    TEST_ASSERT_FALSE(Iron_io_file_exists(path));

    /* Deleting it again: there is no such file. */
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_NOT_FOUND, Iron_io__remove(path));
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_NOT_FOUND, iron_io_error_code());
    TEST_ASSERT_EQUAL_INT64(ENOENT, Iron_filehandle__error_errno());
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Time tests
 * ═══════════════════════════════════════════════════════════════════════════ */

void test_time_now_ms(void) {
    int64_t t1 = Iron_time_now_ms();
    int64_t t2 = Iron_time_now_ms();
    /* Monotonic: second call >= first call */
    TEST_ASSERT_GREATER_OR_EQUAL_INT64(t1, t2);
}

void test_time_sleep(void) {
    int64_t before = Iron_time_now_ms();
    Iron_time_sleep(10);
    int64_t after = Iron_time_now_ms();
    TEST_ASSERT_GREATER_OR_EQUAL_INT64(10, after - before);
}

void test_timer_create_done(void) {
    /* Timer with 0.001s (1ms) duration — should be done after sleeping 10ms */
    Iron_Timer t = Iron_time_Timer(0.001);
    TEST_ASSERT_FALSE(Iron_timer_done(t));
    Iron_timer_update(&t, 0.010);  /* simulate 10ms elapsed */
    TEST_ASSERT_TRUE(Iron_timer_done(t));
}

void test_timer_reset(void) {
    Iron_Timer t = Iron_time_Timer(0.050);  /* 50ms timer */
    Iron_timer_update(&t, 0.060);           /* exceed duration */
    TEST_ASSERT_TRUE(Iron_timer_done(t));
    Iron_timer_reset(&t);                   /* reset elapsed to 0 */
    TEST_ASSERT_FALSE(Iron_timer_done(t));  /* no longer done */
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Log tests
 * ═══════════════════════════════════════════════════════════════════════════ */

void test_log_set_level(void) {
    /* Set level to WARN — should not crash; INFO messages silently filtered */
    Iron_log_set_level(IRON_LOG_WARN);
    Iron_String msg = make_str("this info message is filtered");
    Iron_log_info(msg);  /* should be filtered (no crash) */

    Iron_String warn_msg = make_str("this warn message passes");
    Iron_log_warn(warn_msg);  /* should emit to stderr (no crash) */

    /* Reset to default for subsequent tests */
    Iron_log_set_level(IRON_LOG_INFO);
}

void test_log_debug_info_warn_error(void) {
    /* Set level to DEBUG so all messages pass */
    Iron_log_set_level(IRON_LOG_DEBUG);

    Iron_String dbg  = make_str("debug test message");
    Iron_String info = make_str("info test message");
    Iron_String warn = make_str("warn test message");
    Iron_String err  = make_str("error test message");

    /* All calls must complete without crash */
    Iron_log_debug(dbg);
    Iron_log_info(info);
    Iron_log_warn(warn);
    Iron_log_error(err);

    /* Reset to default */
    Iron_log_set_level(IRON_LOG_INFO);

    TEST_PASS_MESSAGE("log functions completed without crash");
}

#ifndef _WIN32
#include <unistd.h>
static const void *find_bytes(const char *hay, size_t n, const char *needle, size_t m) {
    for (size_t i = 0; i + m <= n; i++)
        if (memcmp(hay + i, needle, m) == 0) return hay + i;
    return NULL;
}
/* #625: a level below DEBUG shows everything and a message is written
 * with all its bytes (a zero byte does not end it). */
void test_log_negative_level_and_zero_byte(void) {
    char path[] = "/tmp/iron_log_test_XXXXXX";
    int fd = mkstemp(path);
    TEST_ASSERT_TRUE(fd >= 0);
    fflush(stderr);
    int saved = dup(2);
    dup2(fd, 2);
    Iron_log_set_level(-5);
    Iron_log_debug(make_str("shown"));
    Iron_String nul = iron_string_from_cstr("a\0b", 3);
    Iron_log_info(nul);
    Iron_log_set_level(99);
    Iron_log_error(make_str("hidden"));
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    Iron_log_set_level(IRON_LOG_INFO);
    char buf[512];
    ssize_t n = pread(fd, buf, sizeof(buf), 0);
    close(fd);
    unlink(path);
    TEST_ASSERT_TRUE(n > 0);
    TEST_ASSERT_NOT_NULL(find_bytes(buf, (size_t)n, "[DEBUG] shown\n", 14));
    TEST_ASSERT_NOT_NULL(find_bytes(buf, (size_t)n, "[INFO] a\0b\n", 11));
    TEST_ASSERT_NULL(find_bytes(buf, (size_t)n, "hidden", 6));
}
#endif

/* ═══════════════════════════════════════════════════════════════════════════
 * Test runner
 * ═══════════════════════════════════════════════════════════════════════════ */

int main(void) {
    UNITY_BEGIN();

    /* Math */
    RUN_TEST(test_math_sin);
    RUN_TEST(test_math_cos);
    RUN_TEST(test_math_sqrt);
    RUN_TEST(test_math_pow);
    RUN_TEST(test_math_lerp);
    RUN_TEST(test_math_floor_ceil);
    RUN_TEST(test_math_constants);
    RUN_TEST(test_rng_create_next);
    RUN_TEST(test_rng_next_int_range);
    RUN_TEST(test_rng_small_seeds_scrambled);
    RUN_TEST(test_math_random);

    /* IO */
    RUN_TEST(test_io_write_and_read);
    RUN_TEST(test_io_read_nonexistent);
    RUN_TEST(test_io_file_exists);
    RUN_TEST(test_io_make_dir);
    RUN_TEST(test_io_remove);

    /* Time */
    RUN_TEST(test_time_now_ms);
    RUN_TEST(test_time_sleep);
    RUN_TEST(test_timer_create_done);
    RUN_TEST(test_timer_reset);

    /* Log */
    RUN_TEST(test_log_set_level);
    RUN_TEST(test_log_debug_info_warn_error);
#ifndef _WIN32
    RUN_TEST(test_log_negative_level_and_zero_byte);
#endif

    return UNITY_END();
}
