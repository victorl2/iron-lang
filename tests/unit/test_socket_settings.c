/* A socket whose settings the system refuses is not handed out (#1907): the
 * call fails with the system's error, and the socket is closed. Without
 * its non-blocking mode a socket keeps no time limit, and without its
 * options a listener is not the one that was asked for.
 *
 * The program stands in for `setsockopt` and `fcntl`, for no program can
 * make the system refuse them. POSIX only for that reason. */
#include "unity.h"
#include "support/posix_test.h"
#include "support/test_timeouts.h"
#include "runtime/iron_runtime.h"
#include "runtime/iron_errors.h"
#include "stdlib/iron_http.h"
#include "stdlib/iron_net.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum { NOTHING, NONBLOCKING, REUSE_ADDRESS, DUAL_STACK };
static atomic_int g_refused;    /* the setting the system refuses */
static atomic_int g_refusals;

static int refuse(int setting) {
    if (atomic_load(&g_refused) != setting) return 0;
    atomic_fetch_add(&g_refusals, 1);
    errno = EPERM;
    return 1;
}

int setsockopt(int fd, int level, int option, const void *value, socklen_t length) {
    typedef int (*Set)(int, int, int, const void *, socklen_t);
    static _Atomic(Set) real;
    Set set = atomic_load(&real);
    if (!set) {
        *(void **)&set = dlsym(RTLD_NEXT, "setsockopt");
        atomic_store(&real, set);
    }
    if (level == SOL_SOCKET && option == SO_REUSEADDR && refuse(REUSE_ADDRESS)) return -1;
    if (level == IPPROTO_IPV6 && option == IPV6_V6ONLY && refuse(DUAL_STACK)) return -1;
    return set(fd, level, option, value, length);
}

int fcntl(int fd, int command, ...) {
    typedef int (*Control)(int, int, ...);
    static _Atomic(Control) real;
    Control control = atomic_load(&real);
    if (!control) {
        *(void **)&control = dlsym(RTLD_NEXT, "fcntl");
        atomic_store(&real, control);
    }
    va_list rest;
    va_start(rest, command);
    long argument = va_arg(rest, long);
    va_end(rest);
    if (command == F_SETFL && (argument & O_NONBLOCK) && refuse(NONBLOCKING)) return -1;
    return control(fd, command, argument);
}

void setUp(void) {
    atomic_store(&g_refused, NOTHING);
    atomic_store(&g_refusals, 0);
    iron_runtime_init(0, NULL);
}
void tearDown(void) {
    atomic_store(&g_refused, NOTHING);
    iron_runtime_shutdown();
}

static Iron_String istr(const char *text) {
    return iron_string_from_literal(text, strlen(text));
}

/* The number the system would give the next descriptor: the same before
 * and after a call that left none open. */
static int next_descriptor(void) {
    int fd = dup(STDIN_FILENO);
    if (fd >= 0) close(fd);
    return fd;
}

static void assert_refused(int64_t fd, int descriptor) {
    TEST_ASSERT_EQUAL_INT64(-1, fd);
    TEST_ASSERT_GREATER_THAN_INT(0, atomic_load(&g_refusals));
    TEST_ASSERT_NOT_EQUAL(0, Iron_net__error_kind());
    TEST_ASSERT_EQUAL_INT64(EPERM, Iron_net__error_errno());
    TEST_ASSERT_EQUAL_INT_MESSAGE(descriptor, next_descriptor(), "the socket stayed open");
}

static void listen_is_refused(const char *host, int setting) {
    /* (the first call may open what the process keeps) */
    Iron_TcpListener listener = Iron_net__tcp_listen(istr(host), 0);
    if (listener.fd < 0) TEST_IGNORE_MESSAGE("this system has no such address");
    Iron_tcplistener_close(listener);
    int descriptor = next_descriptor();
    atomic_store(&g_refused, setting);
    listener = Iron_net__tcp_listen(istr(host), 0);
    assert_refused(listener.fd, descriptor);
}

void test_listen_says_that_it_cannot_be_non_blocking(void) {
    listen_is_refused("127.0.0.1", NONBLOCKING);
}
void test_listen_says_that_it_cannot_reuse_the_address(void) {
    listen_is_refused("127.0.0.1", REUSE_ADDRESS);
}
void test_listen_says_that_it_cannot_serve_ipv4_too(void) {
    listen_is_refused("::", DUAL_STACK);
}

static void bind_is_refused(const char *host, int setting) {
    Iron_UdpSocket bound = Iron_net__udp_bind(istr(host), 0);
    if (bound.fd < 0) TEST_IGNORE_MESSAGE("this system has no such address");
    Iron_udpsocket_close(bound);
    int descriptor = next_descriptor();
    atomic_store(&g_refused, setting);
    bound = Iron_net__udp_bind(istr(host), 0);
    assert_refused(bound.fd, descriptor);
}

void test_udp_bind_says_that_it_cannot_be_non_blocking(void) {
    bind_is_refused("127.0.0.1", NONBLOCKING);
}
void test_udp_bind_says_that_it_cannot_receive_ipv4_too(void) {
    bind_is_refused("::", DUAL_STACK);
}

/* The poller closes a connection it cannot make non-blocking, and next()
 * says why. It goes on with the next connection. */
void test_poller_next_says_that_a_connection_cannot_be_non_blocking(void) {
    Iron_HttpServer server = Iron_http__listen(istr("127.0.0.1"), 0);
    TEST_ASSERT_EQUAL_INT64(0, iron_http_last_code());
    int64_t port = Iron_httpserver__port(server);
    int64_t poller = Iron_httppollernative_open(server, 0);
    TEST_ASSERT_NOT_EQUAL(0, poller);
    static const char wire[] = "GET / HTTP/1.1\r\nHost: a\r\n\r\n";
    for (int turn = 0; turn < 2; turn++) {
        Iron_TcpSocket client = Iron_net__tcp_dial(istr("127.0.0.1"), port, TEST_IO_TIMEOUT_MS);
        TEST_ASSERT_EQUAL_INT64(0, Iron_net__error_kind());
        Iron_Result_Int_Error sent = Iron_net_tcp_send_bytes(
            client, (const uint8_t *)wire, (int64_t)strlen(wire), TEST_IO_TIMEOUT_MS);
        TEST_ASSERT_EQUAL_INT64(0, sent.v1.code);
        atomic_store(&g_refused, turn == 0 ? NONBLOCKING : NOTHING);
        Iron_HttpConnection ready = Iron_httppollernative_next(poller, TEST_IO_TIMEOUT_MS);
        /* (the client of the next turn is made non-blocking by fcntl where
         * socket() has no flag for it, as on macOS) */
        atomic_store(&g_refused, NOTHING);
        if (turn == 0) {
            TEST_ASSERT_EQUAL_INT64(-1, ready.fd);
            TEST_ASSERT_EQUAL_INT64(EPERM, Iron_http__error_errno());
            TEST_ASSERT_EQUAL_INT(1, atomic_load(&g_refusals));
            uint8_t byte;
            Iron_Result_Int_Error got = Iron_net_tcp_recv_bytes(
                client, &byte, 1, TEST_IO_TIMEOUT_MS);
            TEST_ASSERT_NOT_EQUAL_MESSAGE(1, got.v0, "nothing was answered");
            TEST_ASSERT_NOT_EQUAL_MESSAGE(IRON_ERR_NET_TIMEOUT, got.v1.code, "it was closed");
        } else {
            TEST_ASSERT_EQUAL_INT64(0, iron_http_last_code());
            Iron_httpconnection_close(ready);
        }
        Iron_tcpsocket_close(client);
    }
    Iron_httppollernative_close(poller);
    Iron_httppollernative_free(poller);
    Iron_httpserver_close(server);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_listen_says_that_it_cannot_be_non_blocking);
    RUN_TEST(test_listen_says_that_it_cannot_reuse_the_address);
    RUN_TEST(test_listen_says_that_it_cannot_serve_ipv4_too);
    RUN_TEST(test_udp_bind_says_that_it_cannot_be_non_blocking);
    RUN_TEST(test_udp_bind_says_that_it_cannot_receive_ipv4_too);
    RUN_TEST(test_poller_next_says_that_a_connection_cannot_be_non_blocking);
    return UNITY_END();
}
