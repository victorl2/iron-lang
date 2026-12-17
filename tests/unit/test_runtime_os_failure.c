/* test_runtime_os_failure.c: the two failures of os.iron that a program
 * cannot provoke by itself (#1876).
 *
 *   1. A signal handler that the system refuses stops the program with the
 *      signal and the system's error. OS.trap_shutdown_signals() ignored
 *      the result of sigaction, so a service went on believing that it
 *      trapped SIGTERM. The test asks for SIGKILL, which no process may
 *      handle (EINVAL).
 *   2. A variable whose copy cannot be allocated stops the program.
 *      OS.env_or returned the fallback and OS.has_env returned false, so
 *      a variable that is set read as not set. The child sets a large
 *      variable and then lowers its address space limit below what a
 *      second copy needs (Linux, and not under a sanitizer, whose
 *      allocator reserves address space of its own).
 *
 * Each case runs in a child, whose standard error the parent reads. */

#define _GNU_SOURCE
#include "runtime/iron_runtime.h"
#include "unity.h"

#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

void setUp(void)    {}
void tearDown(void) {}

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define OS_TEST_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#define OS_TEST_SANITIZED 1
#endif
#endif

/* Run `body(arg)` in a child; its standard error goes to `buf`. Returns
 * the wait status. */
static int run_child(void (*body)(const char *), const char *arg, char *buf, size_t cap) {
    int fds[2];
    TEST_ASSERT_EQUAL(0, pipe(fds));
    fflush(stdout);
    pid_t child = fork();
    TEST_ASSERT_TRUE(child >= 0);
    if (child == 0) {
        close(fds[0]);
        dup2(fds[1], 2);
        struct rlimit no_core = {0, 0};
        setrlimit(RLIMIT_CORE, &no_core);
        body(arg);
        _exit(99);
    }
    close(fds[1]);
    size_t total = 0;
    for (;;) {
        ssize_t n = read(fds[0], buf + total, cap - 1 - total);
        if (n <= 0) break;
        total += (size_t)n;
        if (total >= cap - 1) break;
    }
    buf[total] = 0;
    close(fds[0]);
    int status = 0;
    waitpid(child, &status, 0);
    return status;
}

static void trap_sigkill(const char *format) {
    if (format) setenv("IRON_PANIC_FORMAT", format, 1);
    else unsetenv("IRON_PANIC_FORMAT");
    iron_runtime_init(0, NULL);
    iron_os_trap_signal(SIGKILL, "SIGKILL");
}

void test_refused_handler_stops_the_program(void) {
    char buf[512];
    int status = run_child(trap_sigkill, NULL, buf, sizeof(buf));
    TEST_ASSERT_TRUE_MESSAGE(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT, buf);
    char want[256];
    snprintf(want, sizeof(want), "iron: cannot trap SIGKILL\n  error: %d (%s)\n",
             EINVAL, strerror(EINVAL));
    TEST_ASSERT_EQUAL_STRING(want, buf);
}

void test_refused_handler_json(void) {
    char buf[512];
    int status = run_child(trap_sigkill, "json", buf, sizeof(buf));
    TEST_ASSERT_TRUE_MESSAGE(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT, buf);
    char want[256];
    snprintf(want, sizeof(want),
             "{\"panic\":\"trap_signal_failed\",\"signal\":\"SIGKILL\",\"error\":%d,\"message\":\"%s\"}\n",
             EINVAL, strerror(EINVAL));
    TEST_ASSERT_EQUAL_STRING(want, buf);
}

static void trap_both(const char *unused) {
    (void)unused;
    iron_runtime_init(0, NULL);
    Iron_os_trap_shutdown_signals();
    if (Iron_os__shutdown_signal() != 0) _exit(98);
    raise(SIGTERM);
    _exit(Iron_os__shutdown_signal() == SIGTERM ? 0 : 97);
}

/* The two signals the trap is for are accepted, and the first is kept. */
void test_trap_installs_and_records(void) {
    char buf[512];
    int status = run_child(trap_both, NULL, buf, sizeof(buf));
    TEST_ASSERT_TRUE_MESSAGE(WIFEXITED(status), buf);
    TEST_ASSERT_EQUAL(0, WEXITSTATUS(status));
    TEST_ASSERT_EQUAL_STRING("", buf);
}

#if defined(__linux__) && !defined(OS_TEST_SANITIZED)
#define BIG_VALUE ((size_t)256 << 20)

static void read_variable_without_memory(const char *which) {
    iron_runtime_init(0, NULL);
    char *big = (char *)malloc(BIG_VALUE + 1);
    if (!big) _exit(96);
    memset(big, 'x', BIG_VALUE);
    big[BIG_VALUE] = 0;
    if (setenv("IRON_OS_TEST_BIG", big, 1) != 0) _exit(95);
    free(big);
    /* The address space in use now, plus less than a copy of the value. */
    long pages = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f || fscanf(f, "%ld", &pages) != 1) _exit(94);
    fclose(f);
    struct rlimit lim;
    lim.rlim_cur = lim.rlim_max = (rlim_t)pages * (rlim_t)sysconf(_SC_PAGESIZE) + ((rlim_t)32 << 20);
    if (setrlimit(RLIMIT_AS, &lim) != 0) _exit(93);
    Iron_String name = iron_string_from_cstr("IRON_OS_TEST_BIG", 16);
    if (which[0] == 'h') {
        _exit(Iron_os_has_env(name) ? 92 : 91);
    }
    Iron_String fallback = iron_string_from_cstr("unset", 5);
    Iron_String got = Iron_os_env_or(name, fallback);
    _exit(iron_string_byte_len(&got) == 5 ? 91 : 92);
}

void test_env_or_without_memory_stops_the_program(void) {
    char buf[512];
    int status = run_child(read_variable_without_memory, "env_or", buf, sizeof(buf));
    char note[600];
    snprintf(note, sizeof(note), "status %d (exit 91: the variable read as not set): %s",
             WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status), buf);
    TEST_ASSERT_TRUE_MESSAGE(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT, note);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(buf, "iron: out of memory at OS: environment variable"), buf);
}

void test_has_env_without_memory_stops_the_program(void) {
    char buf[512];
    int status = run_child(read_variable_without_memory, "has_env", buf, sizeof(buf));
    char note[600];
    snprintf(note, sizeof(note), "status %d (exit 91: the variable read as not set): %s",
             WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status), buf);
    TEST_ASSERT_TRUE_MESSAGE(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT, note);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(buf, "iron: out of memory at OS: environment variable"), buf);
}
#endif

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_refused_handler_stops_the_program);
    RUN_TEST(test_refused_handler_json);
    RUN_TEST(test_trap_installs_and_records);
#if defined(__linux__) && !defined(OS_TEST_SANITIZED)
    RUN_TEST(test_env_or_without_memory_stops_the_program);
    RUN_TEST(test_has_env_without_memory_stops_the_program);
#endif
    return UNITY_END();
}
