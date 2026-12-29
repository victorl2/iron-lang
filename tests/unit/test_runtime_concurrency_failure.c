/* test_runtime_concurrency_failure.c: what the concurrency runtime does
 * when it cannot do what it was asked (#1878).
 *
 * A thread the system refuses. The program used to stop with
 * "iron: out of memory at iron_handle_start thread" (and two like it for
 * the pools), though it was not out of memory, and the error number of
 * iron_thread_create was thrown away. It now stops with
 *
 *   iron: cannot start a thread: <system message> (error <code>)
 *     task: <name>            (or "pool: <name>")
 *
 * The condition cannot be produced portably from an Iron program, so this
 * file defines pthread_create itself: the runtime, linked statically into
 * this program, calls this definition, which refuses with a chosen error
 * number or hands on to the real one. Each case runs in a forked child,
 * whose abort the parent sees as SIGABRT and whose stderr it reads.
 *
 * A channel capacity that is not one. Iron_channel_create(0) used to make
 * a channel of capacity 1, and the generated code cast an Int capacity to
 * a C int first, so 4294967297 made a channel of capacity 1 as well. Both
 * are a panic now, with the Iron line and the capacity given. The closed
 * state nothing could reach is gone, so send and recv have one behaviour.
 */

#define _GNU_SOURCE
#include "runtime/iron_runtime.h"
#include "unity.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

void setUp(void)    { iron_runtime_init(0, NULL); }
void tearDown(void) { iron_runtime_shutdown(); }

/* 0: threads start. Otherwise the error number every pthread_create
 * answers. */
static int s_refuse_with = 0;

int pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                   void *(*start)(void *), void *arg) {
    if (s_refuse_with != 0) return s_refuse_with;
    typedef int (*create_fn)(pthread_t *, const pthread_attr_t *,
                             void *(*)(void *), void *);
    static create_fn real = NULL;
    if (!real) {
        /* An object pointer to a function pointer, the way POSIX says
         * dlsym is to be used. */
        /* In a sanitizer build the real one is the sanitizer's, which
         * must see every thread it is later asked to join. */
        void *sym = dlsym(RTLD_DEFAULT, "__interceptor_pthread_create");
        if (!sym) sym = dlsym(RTLD_NEXT, "pthread_create");
        memcpy(&real, &sym, sizeof(real));
    }
    return real(thread, attr, start, arg);
}

/* Runs `body` in a child, with pthread_create refusing with `refuse` when
 * it is not 0. Returns the child's wait status; `err` receives its
 * stderr. A child that returns from `body` exits with 99. */
static int run_child(void (*body)(void), int refuse, char *err, size_t cap) {
    int fds[2];
    TEST_ASSERT_EQUAL(0, pipe(fds));
    fflush(stdout);
    fflush(stderr);
    pid_t child = fork();
    TEST_ASSERT_TRUE(child >= 0);
    if (child == 0) {
        close(fds[0]);
        dup2(fds[1], 2);
        close(fds[1]);
        s_refuse_with = refuse;
        body();
        _exit(99);
    }
    close(fds[1]);
    size_t total = 0;
    for (;;) {
        ssize_t n = read(fds[0], err + total, cap - 1 - total);
        if (n <= 0) break;
        total += (size_t)n;
        if (total >= cap - 1) break;
    }
    err[total] = 0;
    close(fds[0]);
    int status = 0;
    waitpid(child, &status, 0);
    return status;
}

static void assert_aborted_with(int status, const char *err, const char *want) {
    TEST_ASSERT_TRUE_MESSAGE(WIFSIGNALED(status), err);
    TEST_ASSERT_EQUAL_MESSAGE(SIGABRT, WTERMSIG(status), err);
    TEST_ASSERT_EQUAL_STRING(want, err);
}

/* What the runtime must print for a refusal with `code`. */
static const char *refusal(const char *kind_and_name, int code) {
    static char text[512];
    if (kind_and_name) {
        snprintf(text, sizeof(text), "iron: cannot start a thread: %s (error %d)\n  %s\n",
                 strerror(code), code, kind_and_name);
    } else {
        snprintf(text, sizeof(text), "iron: cannot start a thread: %s (error %d)\n",
                 strerror(code), code);
    }
    return text;
}

static void task_body(void *arg) { (void)arg; }
static void result_body(void *arg, Iron_Handle *h) { (void)arg; (void)h; }

/* ── The text ────────────────────────────────────────────────────────────── */

void test_message_names_the_cause_the_code_and_the_task(void) {
    char buf[512];
    iron_thread_start_message(buf, sizeof(buf), "task", "fetch", EAGAIN);
    TEST_ASSERT_EQUAL_STRING(refusal("task: fetch", EAGAIN), buf);
    TEST_ASSERT_NOT_NULL(strstr(buf, "iron: cannot start a thread: "));
    TEST_ASSERT_NULL(strstr(buf, "out of memory"));

    iron_thread_start_message(buf, sizeof(buf), "pool", "io", EPERM);
    TEST_ASSERT_EQUAL_STRING(refusal("pool: io", EPERM), buf);
}

void test_message_without_a_name_is_one_line(void) {
    char buf[512];
    iron_thread_start_message(buf, sizeof(buf), "task", NULL, EAGAIN);
    TEST_ASSERT_EQUAL_STRING(refusal(NULL, EAGAIN), buf);
    iron_thread_start_message(buf, sizeof(buf), "task", "", EAGAIN);
    TEST_ASSERT_EQUAL_STRING(refusal(NULL, EAGAIN), buf);
}

void test_message_fits_a_small_buffer(void) {
    char buf[24];
    memset(buf, 'x', sizeof(buf));
    iron_thread_start_message(buf, sizeof(buf), "task", "a-long-task-name", EAGAIN);
    TEST_ASSERT_EQUAL_STRING("iron: cannot start a th", buf);
}

/* ── iron_thread_create hands the error number on ────────────────────────── */

void test_thread_create_returns_the_error_number(void) {
    iron_thread_t t;
    s_refuse_with = EAGAIN;
    int rc = iron_thread_create(&t, NULL, NULL);
    s_refuse_with = 0;
    TEST_ASSERT_EQUAL(EAGAIN, rc);
}

/* ── A bound spawn ───────────────────────────────────────────────────────── */

static void spawn_named(void)   { Iron_handle_create(task_body, NULL, "fetch"); }
static void spawn_unnamed(void) { Iron_handle_create(task_body, NULL, NULL); }
static void spawn_result(void)  { Iron_handle_create_result(result_body, NULL, "sum"); }
static void spawn_self(void)    { iron_handle_create_self_ref(task_body, "self"); }

void test_bound_spawn_refused_names_the_task(void) {
    char err[1024];
    int status = run_child(spawn_named, EAGAIN, err, sizeof(err));
    assert_aborted_with(status, err, refusal("task: fetch", EAGAIN));
}

void test_bound_spawn_refused_reports_the_code_it_was_given(void) {
    char err[1024];
    int status = run_child(spawn_named, EPERM, err, sizeof(err));
    assert_aborted_with(status, err, refusal("task: fetch", EPERM));
}

void test_bound_spawn_without_a_name(void) {
    char err[1024];
    int status = run_child(spawn_unnamed, EAGAIN, err, sizeof(err));
    assert_aborted_with(status, err, refusal(NULL, EAGAIN));
}

void test_bound_spawn_with_a_result_and_self_reference(void) {
    char err[1024];
    int status = run_child(spawn_result, EAGAIN, err, sizeof(err));
    assert_aborted_with(status, err, refusal("task: sum", EAGAIN));
    status = run_child(spawn_self, EAGAIN, err, sizeof(err));
    assert_aborted_with(status, err, refusal("task: self", EAGAIN));
}

/* ── Pools ───────────────────────────────────────────────────────────────── */

static void fixed_pool_first_task(void) {
    Iron_Pool *pool = Iron_pool_create("io", 2);
    Iron_pool_submit(pool, task_body, NULL);
}

static void fixed_pool_handle(void) {
    Iron_Pool *pool = Iron_pool_create("workers", 2);
    iron_handle_start(pool, task_body, NULL, NULL, false);
}

static void elastic_pool_first_task(void) {
    Iron_Pool *pool = Iron_elastic_pool_create("dns", 4, 1000);
    Iron_pool_submit(pool, task_body, NULL);
}

void test_fixed_pool_refused_names_the_pool(void) {
    char err[1024];
    int status = run_child(fixed_pool_first_task, EAGAIN, err, sizeof(err));
    assert_aborted_with(status, err, refusal("pool: io", EAGAIN));
}

void test_spawn_on_a_pool_refused_names_the_pool(void) {
    char err[1024];
    int status = run_child(fixed_pool_handle, EAGAIN, err, sizeof(err));
    assert_aborted_with(status, err, refusal("pool: workers", EAGAIN));
}

void test_elastic_pool_refused_names_the_pool(void) {
    char err[1024];
    int status = run_child(elastic_pool_first_task, EAGAIN, err, sizeof(err));
    assert_aborted_with(status, err, refusal("pool: dns", EAGAIN));
}

/* The interposed pthread_create hands on when it is not refusing: the same
 * calls work, in a child as above so that the two are compared like for
 * like. */
static void spawn_and_wait(void) {
    Iron_Handle *h = Iron_handle_create(task_body, NULL, "fetch");
    Iron_handle_wait(h);
    Iron_handle_destroy(h);
    Iron_Pool *pool = Iron_pool_create("io", 2);
    Iron_pool_submit(pool, task_body, NULL);
    Iron_pool_barrier(pool);
    Iron_pool_destroy(pool);
    _exit(0);
}

void test_threads_start_when_the_system_allows(void) {
    char err[1024];
    int status = run_child(spawn_and_wait, 0, err, sizeof(err));
    TEST_ASSERT_TRUE_MESSAGE(WIFEXITED(status), err);
    TEST_ASSERT_EQUAL_MESSAGE(0, WEXITSTATUS(status), err);
    TEST_ASSERT_EQUAL_STRING("", err);
}

/* ── Channel capacity ────────────────────────────────────────────────────── */

static void channel_zero(void)      { (Iron_channel_create_of)(0, sizeof(void *), "prog.iron", 7); }
static void channel_negative(void)  { (Iron_channel_create_of)(-1, sizeof(void *), "prog.iron", 8); }
static void channel_lowest(void)    { (Iron_channel_create_of)(INT64_MIN, sizeof(void *), "prog.iron", 9); }
static void channel_above_int(void) { (Iron_channel_create_of)(2147483648LL, sizeof(void *), "prog.iron", 10); }
/* 2^32 + 1: the cast to a C int made this a channel of capacity 1. */
static void channel_wraps_to_1(void) { (Iron_channel_create_of)(4294967297LL, sizeof(void *), "prog.iron", 11); }
static void channel_c_zero(void)    { Iron_channel_create(0); }

void test_channel_capacity_below_one_panics_with_the_line(void) {
    char err[1024];
    int status = run_child(channel_zero, 0, err, sizeof(err));
    assert_aborted_with(status, err,
        "iron: Channel with a capacity below 1\n  site: prog.iron:7\n  capacity: 0\n");
    status = run_child(channel_negative, 0, err, sizeof(err));
    assert_aborted_with(status, err,
        "iron: Channel with a capacity below 1\n  site: prog.iron:8\n  capacity: -1\n");
    status = run_child(channel_lowest, 0, err, sizeof(err));
    assert_aborted_with(status, err,
        "iron: Channel with a capacity below 1\n  site: prog.iron:9\n"
        "  capacity: -9223372036854775808\n");
}

void test_channel_capacity_above_the_int_range_panics(void) {
    char err[1024];
    int status = run_child(channel_above_int, 0, err, sizeof(err));
    assert_aborted_with(status, err,
        "iron: Channel with a capacity above 2147483647\n  site: prog.iron:10\n"
        "  capacity: 2147483648\n");
    status = run_child(channel_wraps_to_1, 0, err, sizeof(err));
    assert_aborted_with(status, err,
        "iron: Channel with a capacity above 2147483647\n  site: prog.iron:11\n"
        "  capacity: 4294967297\n");
}

void test_channel_create_from_c_checks_too(void) {
    char err[1024];
    int status = run_child(channel_c_zero, 0, err, sizeof(err));
    TEST_ASSERT_TRUE_MESSAGE(WIFSIGNALED(status), err);
    TEST_ASSERT_EQUAL_MESSAGE(SIGABRT, WTERMSIG(status), err);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(err, "iron: Channel with a capacity below 1\n"), err);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(err, "  capacity: 0\n"), err);
}

void test_channel_capacity_one_holds_one_item(void) {
    Iron_Channel *ch = (Iron_channel_create_of)(1, sizeof(void *), "prog.iron", 12);
    int value = 7;
    void *out = NULL;
    TEST_ASSERT_FALSE(Iron_channel_try_recv(ch, &out));
    Iron_channel_send(ch, &value);
    TEST_ASSERT_EQUAL_PTR(&value, Iron_channel_recv(ch));
    TEST_ASSERT_FALSE(Iron_channel_try_recv(ch, &out));
    Iron_channel_destroy(ch);
}

/* The macro generated code calls through supplies the site. */
static void channel_through_macro(void) {
#undef IRON_SITE
#define IRON_SITE "macro.iron", 33
    Iron_channel_create_of(0, sizeof(void *));
}

void test_channel_macro_passes_the_site(void) {
    char err[1024];
    int status = run_child(channel_through_macro, 0, err, sizeof(err));
    assert_aborted_with(status, err,
        "iron: Channel with a capacity below 1\n  site: macro.iron:33\n  capacity: 0\n");
}

/* ── A channel that is not there ─────────────────────────────────────────── */

static void send_on_nothing(void) { int v = 1; Iron_channel_send(NULL, &v); }
static void recv_on_nothing(void) { Iron_channel_recv(NULL); }

void test_send_and_recv_on_no_channel_stop(void) {
    char err[1024];
    int status = run_child(send_on_nothing, 0, err, sizeof(err));
    assert_aborted_with(status, err,
        "iron: panic: send on a channel that was already released\n");
    status = run_child(recv_on_nothing, 0, err, sizeof(err));
    assert_aborted_with(status, err,
        "iron: panic: recv on a channel that was already released\n");
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_message_names_the_cause_the_code_and_the_task);
    RUN_TEST(test_message_without_a_name_is_one_line);
    RUN_TEST(test_message_fits_a_small_buffer);
    RUN_TEST(test_thread_create_returns_the_error_number);
    RUN_TEST(test_bound_spawn_refused_names_the_task);
    RUN_TEST(test_bound_spawn_refused_reports_the_code_it_was_given);
    RUN_TEST(test_bound_spawn_without_a_name);
    RUN_TEST(test_bound_spawn_with_a_result_and_self_reference);
    RUN_TEST(test_fixed_pool_refused_names_the_pool);
    RUN_TEST(test_spawn_on_a_pool_refused_names_the_pool);
    RUN_TEST(test_elastic_pool_refused_names_the_pool);
    RUN_TEST(test_threads_start_when_the_system_allows);
    RUN_TEST(test_channel_capacity_below_one_panics_with_the_line);
    RUN_TEST(test_channel_capacity_above_the_int_range_panics);
    RUN_TEST(test_channel_create_from_c_checks_too);
    RUN_TEST(test_channel_capacity_one_holds_one_item);
    RUN_TEST(test_channel_macro_passes_the_site);
    RUN_TEST(test_send_and_recv_on_no_channel_stop);
    return UNITY_END();
}
