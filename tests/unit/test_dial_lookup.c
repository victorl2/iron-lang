/* The timeout of a dial covers looking the name up (#1906): a name server
 * that does not answer holds neither Net.tcp_dial nor a client of http or
 * websocket past its budget.
 *
 * The program defines `getaddrinfo` itself, so the library's lookups come
 * here, and a lookup of the name "held.test" does not return before the
 * test lets it go. POSIX only for that reason. */
#include "unity.h"
#include "support/posix_test.h"
#include "support/test_timeouts.h"
#include "support/websocket_test.h"
#include "runtime/iron_runtime.h"
#include "runtime/iron_errors.h"
#include "stdlib/iron_http.h"
#include "stdlib/iron_net.h"

#include <dlfcn.h>
#include <netdb.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>

static atomic_int g_let_go;     /* held lookups return */
static atomic_int g_outlasted;  /* one returned without being let go */
static atomic_int g_asked;      /* lookups that may ask a server */

static void pause_ms(int ms) {
    struct timespec ts = { 0, (long)ms * 1000 * 1000 };
    nanosleep(&ts, NULL);
}

int getaddrinfo(const char *restrict node, const char *restrict service,
                const struct addrinfo *restrict hints, struct addrinfo **restrict found) {
    typedef int (*Lookup)(const char *, const char *, const struct addrinfo *, struct addrinfo **);
    static _Atomic(Lookup) real;
    Lookup lookup = atomic_load(&real);
    if (!lookup) {
        *(void **)&lookup = dlsym(RTLD_NEXT, "getaddrinfo");
        atomic_store(&real, lookup);
    }
    if (hints && (hints->ai_flags & AI_NUMERICHOST)) return lookup(node, service, hints, found);
    atomic_fetch_add(&g_asked, 1);
    if (!node || strcmp(node, "held.test") != 0) return lookup(node, service, hints, found);
    /* A dial that waits for the lookup would hang the test: the hold ends
     * by itself, and is then a failure. */
    uint64_t start = Iron_monotonic_now_ms();
    while (!atomic_load(&g_let_go)) {
        if (Iron_monotonic_now_ms() - start > 20000) {
            atomic_store(&g_outlasted, 1);
            break;
        }
        pause_ms(1);
    }
    return EAI_AGAIN;
}

void setUp(void) {
    atomic_store(&g_let_go, 0);
    atomic_store(&g_outlasted, 0);
    atomic_store(&g_asked, 0);
    iron_runtime_init(0, NULL);
}

/* The end of the runtime waits for the workers of the held lookups. */
void tearDown(void) {
    atomic_store(&g_let_go, 1);
    iron_runtime_shutdown();
}

static Iron_String istr(const char *text) {
    return iron_string_from_literal(text, strlen(text));
}

/* The dial looks at its deadline only when a worker is in the lookup. */
static void until_asked(Iron_PoolWait *unused) {
    (void)unused;
    uint64_t start = Iron_monotonic_now_ms();
    while (atomic_load(&g_asked) == 0 && Iron_monotonic_now_ms() - start < TEST_IO_TIMEOUT_MS)
        pause_ms(1);
}

void test_a_dial_does_not_outlast_its_budget_in_the_lookup(void) {
    int leaked = Iron_pool_leaked_count(Iron_io_pool);
    iron_net_test_before_dns_deadline(until_asked);
    Iron_TcpSocket socket = Iron_net__tcp_dial(istr("held.test"), 80, 100);
    iron_net_test_before_dns_deadline(NULL);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, atomic_load(&g_outlasted), "the dial waited for the lookup");
    TEST_ASSERT_EQUAL_INT64(-1, socket.fd);
    TEST_ASSERT_EQUAL_INT64_MESSAGE(10, Iron_net__error_kind(), "NetError.TimedOut");
    /* The worker is still in the lookup, and another may take its place. */
    TEST_ASSERT_EQUAL_INT(leaked + 1, Iron_pool_leaked_count(Iron_io_pool));
}

void test_the_clients_do_not_outlast_their_budget_in_the_lookup(void) {
    Iron_HttpResponse response = Iron_http__request(
        istr("GET"), istr("http://held.test/"), istr(""), istr(""), 1024, false, 100);
    int64_t kind = Iron_http__error_kind();
    Iron_String phase = Iron_http__error_phase();
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, atomic_load(&g_outlasted), "the request waited for the lookup");
    TEST_ASSERT_EQUAL_INT64_MESSAGE(9, kind, "HttpError.TimedOut");
    TEST_ASSERT_EQUAL_STRING("connect", iron_string_cstr(&phase));
    iron_string_release(&phase);
    Iron_httpresponse_dispose(response);

    WsOpened opened = ws_connect(istr("ws://held.test/"), istr(""), 1024, 100);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, atomic_load(&g_outlasted), "the connect waited for the lookup");
    TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_CONNECT, opened.error);
    TEST_ASSERT_EQUAL_INT64_MESSAGE(10, Iron_net__error_kind(), "NetError.TimedOut");
    ws_opened_release(opened);
}

void test_a_name_connects_and_an_address_asks_nobody(void) {
    Iron_TcpListener listener = Iron_net__tcp_listen(istr("127.0.0.1"), 0);
    TEST_ASSERT_EQUAL_INT64(0, Iron_net__error_kind());
    struct sockaddr_in bound;
    socklen_t length = sizeof(bound);
    TEST_ASSERT_EQUAL_INT(0, getsockname((int)listener.fd, (struct sockaddr *)&bound, &length));
    int64_t port = ntohs(bound.sin_port);
    atomic_store(&g_asked, 0);      /* (the listen may ask) */

    Iron_TcpSocket byname = Iron_net__tcp_dial(istr("localhost"), port, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, Iron_net__error_kind());
    TEST_ASSERT_GREATER_THAN_INT64(0, byname.stamp);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&g_asked));

    Iron_TcpSocket bynumber = Iron_net__tcp_dial(istr("127.0.0.1"), port, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, Iron_net__error_kind());
    TEST_ASSERT_GREATER_THAN_INT64(0, bynumber.stamp);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&g_asked));

    Iron_tcpsocket_close(byname);
    Iron_tcpsocket_close(bynumber);
    Iron_tcplistener_close(listener);
}

/* A name that has no address is Resolve, with the system's code. */
void test_a_name_that_does_not_resolve_is_resolve(void) {
    atomic_store(&g_let_go, 1);
    Iron_TcpSocket socket = Iron_net__tcp_dial(istr("held.test"), 80, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(-1, socket.fd);
    TEST_ASSERT_EQUAL_INT64_MESSAGE(3, Iron_net__error_kind(), "NetError.Resolve");
    TEST_ASSERT_EQUAL_INT64(EAI_AGAIN, Iron_net__error_errno());
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_a_dial_does_not_outlast_its_budget_in_the_lookup);
    RUN_TEST(test_the_clients_do_not_outlast_their_budget_in_the_lookup);
    RUN_TEST(test_a_name_connects_and_an_address_asks_nobody);
    RUN_TEST(test_a_name_that_does_not_resolve_is_resolve);
    return UNITY_END();
}
