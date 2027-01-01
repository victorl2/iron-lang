#include "unity.h"
#include "support/test_timeouts.h"
#include "runtime/iron_runtime.h"
#include "runtime/iron_errors.h"
#include "stdlib/iron_http.h"
#include "stdlib/iron_net.h"
#include "stdlib/iron_tls.h"
#include "stdlib/iron_websocket.h"
#include "support/nodelay_test.h"
#include "support/websocket_test.h"
#include "support/peer_close_test.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
typedef HANDLE TLS_THREAD;
typedef struct ThreadStart { void *(*fn)(void *); void *arg; } ThreadStart;
static DWORD WINAPI thread_trampoline(LPVOID pointer) {
    ThreadStart *start = (ThreadStart *)pointer;
    void *(*fn)(void *) = start->fn;
    void *arg = start->arg;
    free(start);
    (void)fn(arg);
    return 0;
}
static int thread_start(TLS_THREAD *thread, void *(*fn)(void *), void *arg) {
    ThreadStart *start = (ThreadStart *)malloc(sizeof(*start));
    if (!start) return -1;
    start->fn = fn;
    start->arg = arg;
    *thread = CreateThread(NULL, 0, thread_trampoline, start, 0, NULL);
    if (!*thread) { free(start); return -1; }
    return 0;
}
static int thread_join(TLS_THREAD thread) {
    DWORD result = WaitForSingleObject(thread, TEST_IO_TIMEOUT_MS);
    CloseHandle(thread);
    return result == WAIT_OBJECT_0 ? 0 : -1;
}
#else
#include <pthread.h>
typedef pthread_t TLS_THREAD;
static int thread_start(TLS_THREAD *thread, void *(*fn)(void *), void *arg) {
    return pthread_create(thread, NULL, fn, arg);
}
static int thread_join(TLS_THREAD thread) { return pthread_join(thread, NULL); }
#endif

static const char *certificate_path;
static const char *private_key_path;
enum { WSS_WRITERS = 24 };

/* The thread's last HTTP error is a TLS one of this kind (the numbers of
 * http.iron's `__http_tls_error`) that names this file or host. */
static void assert_tls_cause(int64_t tls_kind, const char *name) {
    int64_t kind = Iron_http__error_kind();
    int64_t inner = Iron_tlsnative__error_kind();
    Iron_String kept = Iron_tlsnative__error_name();
    int same = strcmp(name, iron_string_cstr(&kept)) == 0;
    iron_string_release(&kept);
    TEST_ASSERT_EQUAL_INT64(6, kind);
    TEST_ASSERT_EQUAL_INT64(tls_kind, inner);
    TEST_ASSERT_TRUE_MESSAGE(same, name);
}

static Iron_String istr(const char *text) {
    return iron_string_from_literal(text, strlen(text));
}

void setUp(void) { iron_runtime_init(0, NULL); }
void tearDown(void) { iron_runtime_shutdown(); }

/* `Http.get`, `Http.get_with_ca` and `Http.get_insecure` are Iron functions
 * over the one-shot request; these are the same calls for a C caller. */
enum { HTTP_TEST_MAX_BODY = 8 * 1024 * 1024 };

static Iron_HttpResponse http_get(Iron_String url, int64_t timeout) {
    return Iron_http__request(istr("GET"), url, istr(""), istr(""),
                              HTTP_TEST_MAX_BODY, false, timeout);
}

static Iron_HttpResponse http_get_insecure(Iron_String url, int64_t timeout) {
    return Iron_http__request(istr("GET"), url, istr(""), istr(""),
                              HTTP_TEST_MAX_BODY, true, timeout);
}

static Iron_HttpResponse http_get_with_ca(Iron_String url, Iron_String ca_file,
                                          int64_t timeout) {
    return Iron_http__request_with_ca(istr("GET"), url, istr(""), istr(""),
                                      HTTP_TEST_MAX_BODY, ca_file, timeout);
}

typedef struct TlsServerCase {
    Iron_HttpsServer server;
    int64_t error;
    int expect_http;
    int sends_at_once;      /* the accepted connection has TCP_NODELAY (#1948) */
    Iron_HttpRequest request;
} TlsServerCase;

typedef struct PendingHandshakeCase {
    Iron_HttpsPendingConnection pending;
    int64_t timeout;
    Iron_HttpsConnection result;
    int64_t error;
} PendingHandshakeCase;

typedef struct TlsClientCase {
    Iron_String url;
    Iron_HttpResponse response;
    int64_t error;
} TlsClientCase;

static void *handshake_pending(void *pointer) {
    PendingHandshakeCase *test = (PendingHandshakeCase *)pointer;
    test->result = Iron_httpspendingconnection__handshake(
        test->pending, test->timeout);
    /* The code belongs to the thread that made the call. */
    test->error = iron_http_last_code();
    return NULL;
}

static void *request_with_test_ca(void *pointer) {
    TlsClientCase *test = (TlsClientCase *)pointer;
    test->response = http_get_with_ca(
        test->url, istr(certificate_path), TEST_IO_TIMEOUT_MS);
    test->error = iron_http_last_code();
    return NULL;
}

static void *serve_tls_once(void *pointer) {
    TlsServerCase *test = (TlsServerCase *)pointer;
    Iron_HttpsConnection accepted = Iron_httpsserver__accept(test->server, TEST_IO_TIMEOUT_MS);
    int64_t accepted_error = iron_http_last_code();
    if (accepted_error != 0) {
        test->error = accepted_error;
        return NULL;
    }
    test->sends_at_once = socket_sends_at_once(accepted.fd);
    if (test->expect_http) {
        Iron_HttpRequest request = Iron_httpsconnection__read_request(
            accepted, 16384, 1024, TEST_IO_TIMEOUT_MS);
        int64_t request_error = iron_http_last_code();
        test->request = request;
        if (request_error != 0) {
            test->error = request_error;
        } else {
            Iron_HttpResponse response = Iron_http__text_response(
                200, istr("secure iron"));
            test->error = Iron_httpsconnection__send(
                accepted, response, false, TEST_IO_TIMEOUT_MS);
            Iron_httpresponse_dispose(response);
        }
    }
    Iron_httpsconnection_close(accepted);
    return NULL;
}

static void *serve_wss_once(void *pointer) {
    TlsServerCase *test = (TlsServerCase *)pointer;
    Iron_HttpsConnection accepted = Iron_httpsserver__accept(test->server, TEST_IO_TIMEOUT_MS);
    int64_t accepted_error = iron_http_last_code();
    if (accepted_error != 0) {
        test->error = accepted_error;
        return NULL;
    }
    Iron_HttpRequest request = Iron_httpsconnection__read_request(
        accepted, 16384, 1024, TEST_IO_TIMEOUT_MS);
    int64_t request_error = iron_http_last_code();
    if (request_error != 0) {
        test->error = request_error;
        Iron_httprequest_dispose(request);
        Iron_httpsconnection_close(accepted);
        return NULL;
    }
    WsOpened upgraded = ws_upgrade_tls(
        accepted, request, istr(""), 1024, TEST_IO_TIMEOUT_MS);
    if (upgraded.error != 0) {
        test->error = upgraded.error;
        ws_opened_release(upgraded);
        Iron_httprequest_dispose(request);
        Iron_httpsconnection_close(accepted);
        return NULL;
    }
    Iron_httprequest_dispose(request);
    /* The upgrade took the connection: closing the HttpsConnection now,
     * once or twice, must leave the session's stream alone (#1909). */
    Iron_httpsconnection_close(accepted);
    Iron_httpsconnection_close(accepted);
    WsReceived message = ws_receive(upgraded.socket, TEST_IO_TIMEOUT_MS);
    if (message.error != 0 || message.kind != IRON_WEBSOCKET_TEXT) {
        test->error = message.error ? message.error : -1;
    } else {
        test->error = Iron_websocket__send_text(upgraded.socket, message.data, TEST_IO_TIMEOUT_MS);
    }
    ws_received_release(message);
    if (!test->error) {
        WsReceived close = ws_receive(upgraded.socket, TEST_IO_TIMEOUT_MS);
        if (close.error != 0 || close.kind != IRON_WEBSOCKET_CLOSE)
            test->error = close.error ? close.error : -2;
        ws_received_release(close);
    }
    Iron_websocket_abort(upgraded.socket);
    ws_opened_release(upgraded);
    return NULL;
}

/* #1980: says nothing; what it receives next is the client's close frame
 * (error 0) or the end of the connection. */
static void *serve_wss_silent(void *pointer) {
    TlsServerCase *test = (TlsServerCase *)pointer;
    Iron_HttpsConnection accepted = Iron_httpsserver__accept(test->server, TEST_IO_TIMEOUT_MS);
    int64_t accepted_error = iron_http_last_code();
    if (accepted_error != 0) {
        test->error = accepted_error;
        return NULL;
    }
    Iron_HttpRequest request = Iron_httpsconnection__read_request(
        accepted, 16384, 1024, TEST_IO_TIMEOUT_MS);
    int64_t request_error = iron_http_last_code();
    if (request_error != 0) {
        test->error = request_error;
        Iron_httprequest_dispose(request);
        Iron_httpsconnection_close(accepted);
        return NULL;
    }
    WsOpened upgraded = ws_upgrade_tls(
        accepted, request, istr(""), 1024, TEST_IO_TIMEOUT_MS);
    Iron_httprequest_dispose(request);
    if (upgraded.error != 0) {
        test->error = upgraded.error;
        ws_opened_release(upgraded);
        Iron_httpsconnection_close(accepted);
        return NULL;
    }
    WsReceived message = ws_receive(upgraded.socket, TEST_IO_TIMEOUT_MS);
    if (message.error != 0) test->error = message.error;
    else if (message.kind != IRON_WEBSOCKET_CLOSE) test->error = -3;
    ws_received_release(message);
    Iron_websocket_abort(upgraded.socket);
    ws_opened_release(upgraded);
    return NULL;
}

static void *serve_wss_concurrent(void *pointer) {
    TlsServerCase *test = (TlsServerCase *)pointer;
    Iron_HttpsConnection accepted = Iron_httpsserver__accept(test->server, TEST_IO_TIMEOUT_MS);
    int64_t accepted_error = iron_http_last_code();
    if (accepted_error != 0) {
        test->error = accepted_error;
        return NULL;
    }
    Iron_HttpRequest request = Iron_httpsconnection__read_request(
        accepted, 16384, 1024, TEST_IO_TIMEOUT_MS);
    int64_t request_error = iron_http_last_code();
    if (request_error != 0) {
        test->error = request_error;
        Iron_httprequest_dispose(request);
        Iron_httpsconnection_close(accepted);
        return NULL;
    }
    WsOpened upgraded = ws_upgrade_tls(
        accepted, request, istr(""), 1024, TEST_IO_TIMEOUT_MS);
    if (upgraded.error != 0) {
        test->error = upgraded.error;
        ws_opened_release(upgraded);
        Iron_httprequest_dispose(request);
        Iron_httpsconnection_close(accepted);
        return NULL;
    }
    Iron_httprequest_dispose(request);
    for (int i = 0; i < WSS_WRITERS && test->error == 0; i++) {
        WsReceived message = ws_receive(upgraded.socket, TEST_IO_TIMEOUT_MS);
        if (message.error != 0 || message.kind != IRON_WEBSOCKET_TEXT) {
            test->error = message.error ? message.error : -10;
            ws_received_release(message);
            break;
        }
        test->error = Iron_websocket__send_text(upgraded.socket, message.data, TEST_IO_TIMEOUT_MS);
        ws_received_release(message);
    }
    if (test->error == 0) {
        WsReceived close = ws_receive(upgraded.socket, TEST_IO_TIMEOUT_MS);
        if (close.error != 0 || close.kind != IRON_WEBSOCKET_CLOSE)
            test->error = close.error ? close.error : -11;
        ws_received_release(close);
    }
    Iron_websocket_abort(upgraded.socket);
    ws_opened_release(upgraded);
    return NULL;
}

typedef struct WssWriterCase {
    Iron_WebSocket socket;
    Iron_String payload;
    int64_t error;
} WssWriterCase;

typedef struct WssReaderCase {
    Iron_WebSocket socket;
    int64_t error;
} WssReaderCase;

static void *send_wss_message(void *pointer) {
    WssWriterCase *writer = (WssWriterCase *)pointer;
    writer->error = Iron_websocket__send_text(
        writer->socket, writer->payload, TEST_IO_TIMEOUT_MS);
    return NULL;
}

static void *receive_wss_echoes(void *pointer) {
    WssReaderCase *reader = (WssReaderCase *)pointer;
    for (int i = 0; i < WSS_WRITERS; i++) {
        WsReceived message = ws_receive(reader->socket, TEST_IO_TIMEOUT_MS);
        if (message.error != 0 || message.kind != IRON_WEBSOCKET_TEXT) {
            reader->error = message.error ? message.error : -20;
            ws_received_release(message);
            return NULL;
        }
        ws_received_release(message);
    }
    return NULL;
}

static Iron_HttpsServer make_tls_server(int64_t *port) {
    Iron_HttpsServer result = Iron_http__listen_tls(
        istr("127.0.0.1"), 0, istr(certificate_path), istr(private_key_path));
    int64_t result_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, result_error);
    *port = Iron_httpsserver__port(result);
    TEST_ASSERT_GREATER_THAN_INT64(0, *port);
    return result;
}

static void start_case(TlsServerCase *test, TLS_THREAD *thread, int expect_http,
                       int64_t *port) {
    memset(test, 0, sizeof(*test));
    test->server = make_tls_server(port);
    test->expect_http = expect_http;
    TEST_ASSERT_EQUAL_INT(0, thread_start(thread, serve_tls_once, test));
}

void test_https_verified_custom_ca_roundtrip(void) {
    int64_t port = 0;
    TlsServerCase server;
    TLS_THREAD thread;
    start_case(&server, &thread, 1, &port);
    char url[128];
    snprintf(url, sizeof(url), "https://localhost:%lld/secure", (long long)port);
    Iron_HttpResponse response = Iron_http__request_with_ca(
        istr("POST"), istr(url), istr("Content-Type: application/json"),
        istr("{\"secure\":true}"), 1024, istr(certificate_path), TEST_IO_TIMEOUT_MS);
    int64_t response_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, response_error);
    TEST_ASSERT_EQUAL_INT64(200, response.status);
    TEST_ASSERT_EQUAL_STRING_LEN("secure iron", iron_string_cstr(&response.body),
                                 strlen("secure iron"));
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    TEST_ASSERT_TRUE(server.sends_at_once);
    TEST_ASSERT_EQUAL_STRING("POST", iron_string_cstr(&server.request.method));
    TEST_ASSERT_EQUAL_STRING("{\"secure\":true}",
                             iron_string_cstr(&server.request.body));
    Iron_httpresponse_dispose(response);
    Iron_httprequest_dispose(server.request);
    Iron_httpsserver_close(server.server);
}

void test_https_default_rejects_untrusted_certificate(void) {
    int64_t port = 0;
    TlsServerCase server;
    TLS_THREAD thread;
    start_case(&server, &thread, 0, &port);
    char url[128];
    snprintf(url, sizeof(url), "https://localhost:%lld/", (long long)port);
    Iron_HttpResponse response = http_get(istr(url), TEST_IO_TIMEOUT_MS);
    int64_t response_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_VERIFY, response_error);
    /* What the Iron side builds its error from: HttpError.Tls holding
     * TlsError.Verify with the name that was checked. */
    assert_tls_cause(8, "localhost");
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_TRUE(server.error == IRON_ERR_TLS_HANDSHAKE ||
                     server.error == IRON_ERR_TLS_CLOSED ||
                     server.error == IRON_ERR_TLS_IO);
    Iron_httpresponse_dispose(response);
    Iron_httpsserver_close(server.server);
}

void test_https_rejects_hostname_mismatch(void) {
    int64_t port = 0;
    TlsServerCase server;
    TLS_THREAD thread;
    start_case(&server, &thread, 0, &port);
    char url[128];
    snprintf(url, sizeof(url), "https://127.0.0.1:%lld/", (long long)port);
    Iron_HttpResponse response = http_get_with_ca(
        istr(url), istr(certificate_path), TEST_IO_TIMEOUT_MS);
    int64_t response_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_VERIFY, response_error);
    assert_tls_cause(8, "127.0.0.1");
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    Iron_httpresponse_dispose(response);
    Iron_httpsserver_close(server.server);
}

void test_https_explicit_insecure_mode_roundtrip(void) {
    int64_t port = 0;
    TlsServerCase server;
    TLS_THREAD thread;
    start_case(&server, &thread, 1, &port);
    char url[128];
    snprintf(url, sizeof(url), "https://127.0.0.1:%lld/dev", (long long)port);
    Iron_HttpResponse response = http_get_insecure(istr(url), TEST_IO_TIMEOUT_MS);
    int64_t response_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, response_error);
    TEST_ASSERT_EQUAL_INT64(200, response.status);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    Iron_httpresponse_dispose(response);
    Iron_httprequest_dispose(server.request);
    Iron_httpsserver_close(server.server);
}

void test_https_server_rejects_missing_certificate(void) {
    Iron_HttpsServer result = Iron_http__listen_tls(
        istr("127.0.0.1"), 0, istr("/definitely/missing/cert.pem"),
        istr("/definitely/missing/key.pem"));
    int64_t result_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_CERTIFICATE, result_error);
    TEST_ASSERT_EQUAL_INT64(-1, result.fd);
    /* TlsError.Certificate with the file. */
    assert_tls_cause(5, "/definitely/missing/cert.pem");
}

/* Each TLS cause that needs no peer, as the Iron side sees it: the
 * variant of TlsError and the file or argument it names (#1881). */
void test_https_failure_names_its_cause(void) {
    Iron_HttpsServer no_key = Iron_http__listen_tls(
        istr("127.0.0.1"), 0, istr(certificate_path),
        istr("/definitely/missing/key.pem"));
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_PRIVATE_KEY, iron_http_last_code());
    TEST_ASSERT_EQUAL_INT64(-1, no_key.fd);
    assert_tls_cause(6, "/definitely/missing/key.pem");

    /* A certificate offered as the key does not match it. */
    Iron_HttpsServer wrong_key = Iron_http__listen_tls(
        istr("127.0.0.1"), 0, istr(certificate_path), istr(certificate_path));
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_PRIVATE_KEY, iron_http_last_code());
    TEST_ASSERT_EQUAL_INT64(-1, wrong_key.fd);
    assert_tls_cause(6, certificate_path);

    /* A zero byte in a file name: the argument is named, nothing is
     * opened under the prefix. */
    Iron_String cut = iron_string_from_cstr("cert\0.pem", 9);
    Iron_HttpsServer zero = Iron_http__listen_tls(
        istr("127.0.0.1"), 0, cut, istr(private_key_path));
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_INVALID_ARGUMENT, iron_http_last_code());
    TEST_ASSERT_EQUAL_INT64(-1, zero.fd);
    TEST_ASSERT_EQUAL_INT64(6, Iron_http__error_kind());
    TEST_ASSERT_EQUAL_INT64(2, Iron_tlsnative__error_kind());
    Iron_String word = Iron_tlsnative__error_detail();
    TEST_ASSERT_EQUAL_STRING("certificate_file", iron_string_cstr(&word));
    iron_string_release(&word);
    iron_string_release(&cut);

    /* A CA file that is not there: TlsError.TrustStore with the file. The
     * server never gets a handshake, so its own thread only times out. */
    int64_t port = 0;
    TlsServerCase server;
    TLS_THREAD thread;
    start_case(&server, &thread, 0, &port);
    char url[128];
    snprintf(url, sizeof(url), "https://localhost:%lld/", (long long)port);
    Iron_HttpResponse response = http_get_with_ca(
        istr(url), istr("/definitely/missing/roots.pem"), TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_TRUST_STORE, iron_http_last_code());
    assert_tls_cause(4, "/definitely/missing/roots.pem");
    Iron_httpresponse_dispose(response);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_NOT_EQUAL(0, server.error);
    Iron_httpsserver_close(server.server);
}

void test_https_stalled_tcp_does_not_block_next_client(void) {
    int64_t port = 0;
    Iron_HttpsServer server = make_tls_server(&port);

    Iron_Result_TcpSocket_Error raw = Iron_Net_tcp_dial_result(
        istr("127.0.0.1"), port, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, raw.v1.code);
    Iron_HttpsPendingConnection stalled = Iron_httpsserver__accept_tcp(server, TEST_IO_TIMEOUT_MS);
    int64_t stalled_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, stalled_error);

    PendingHandshakeCase slow = {
        .pending = stalled,
        .timeout = TEST_IO_TIMEOUT_MS,
    };
    TLS_THREAD slow_thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(
        &slow_thread, handshake_pending, &slow));

    char url[128];
    snprintf(url, sizeof(url), "https://localhost:%lld/admitted",
             (long long)port);
    TlsClientCase client = { .url = istr(url) };
    TLS_THREAD client_thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(
        &client_thread, request_with_test_ca, &client));

    Iron_HttpsPendingConnection admitted = Iron_httpsserver__accept_tcp(server, TEST_IO_TIMEOUT_MS);
    int64_t admitted_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, admitted_error);

    /* Pending connections retain the certificate context, so listener
     * shutdown cannot invalidate either in-flight handshake. */
    Iron_httpsserver_close(server);
    Iron_HttpsConnection connection = Iron_httpspendingconnection__handshake(admitted, TEST_IO_TIMEOUT_MS);
    int64_t connection_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, connection_error);
    Iron_HttpRequest request = Iron_httpsconnection__read_request(
        connection, 16384, 1024, TEST_IO_TIMEOUT_MS);
    int64_t request_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, request_error);
    TEST_ASSERT_EQUAL_STRING("/admitted", iron_string_cstr(&request.path));
    Iron_HttpResponse response = Iron_http__text_response(200, istr("admitted"));
    TEST_ASSERT_EQUAL_INT64(0, Iron_httpsconnection__send(
        connection, response, false, TEST_IO_TIMEOUT_MS));
    Iron_httpresponse_dispose(response);
    Iron_httprequest_dispose(request);
    Iron_httpsconnection_close(connection);

    TEST_ASSERT_EQUAL_INT(0, thread_join(client_thread));
    TEST_ASSERT_EQUAL_INT64(0, client.error);
    TEST_ASSERT_EQUAL_INT64(200, client.response.status);
    TEST_ASSERT_EQUAL_STRING("admitted",
                             iron_string_cstr(&client.response.body));
    Iron_httpresponse_dispose(client.response);

    Iron_tcpsocket_close(raw.v0);
    TEST_ASSERT_EQUAL_INT(0, thread_join(slow_thread));
    TEST_ASSERT_NOT_EQUAL(0, slow.error);
    TEST_ASSERT_EQUAL_INT64(0, slow.result.tls);
}

/* ── #1909: the handles are numbers of registrations, not addresses ──── */

static void pause_ms(int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
#endif
}

void test_https_server_closed_twice_then_used(void) {
    int64_t port = 0;
    Iron_HttpsServer server = make_tls_server(&port);
    Iron_HttpsServer copy = server;
    Iron_httpsserver_close(server);
    Iron_httpsserver_close(copy);
    Iron_httpsserver_close(server);
    TEST_ASSERT_EQUAL_INT64(-1, Iron_httpsserver__port(copy));
    Iron_HttpsPendingConnection pending = Iron_httpsserver__accept_tcp(copy, 10);
    int64_t pending_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, pending_error);
    TEST_ASSERT_EQUAL_INT64(-1, pending.fd);
    Iron_HttpsConnection accepted = Iron_httpsserver__accept(copy, 10);
    int64_t accepted_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, accepted_error);
    TEST_ASSERT_EQUAL_INT64(0, accepted.tls);

    /* A server opened afterwards takes the freed entry; the stale value
     * must not name it. */
    int64_t second_port = 0;
    Iron_HttpsServer second = make_tls_server(&second_port);
    Iron_httpsserver_close(copy);
    TEST_ASSERT_EQUAL_INT64(second_port, Iron_httpsserver__port(second));
    TEST_ASSERT_EQUAL_INT64(-1, Iron_httpsserver__port(copy));
    Iron_httpsserver_close(second);

    /* A value that never held a server. */
    Iron_HttpsServer never = { -1, 0 };
    Iron_httpsserver_close(never);
    TEST_ASSERT_EQUAL_INT64(-1, Iron_httpsserver__port(never));
    pending = Iron_httpsserver__accept_tcp(never, 10);
    pending_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, pending_error);
}

void test_https_pending_closed_twice_then_handshake(void) {
    int64_t port = 0;
    Iron_HttpsServer server = make_tls_server(&port);
    Iron_Result_TcpSocket_Error raw = Iron_Net_tcp_dial_result(
        istr("127.0.0.1"), port, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, raw.v1.code);
    Iron_HttpsPendingConnection pending = Iron_httpsserver__accept_tcp(server, TEST_IO_TIMEOUT_MS);
    int64_t pending_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, pending_error);
    Iron_httpspendingconnection_close(pending);
    Iron_httpspendingconnection_close(pending);
    Iron_HttpsConnection late = Iron_httpspendingconnection__handshake(
        pending, 10);
    int64_t late_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, late_error);
    TEST_ASSERT_EQUAL_INT64(0, late.tls);
    Iron_tcpsocket_close(raw.v0);

    /* A handshake consumes the pending connection too: a close or a
     * second handshake afterwards finds nothing. */
    raw = Iron_Net_tcp_dial_result(istr("127.0.0.1"), port, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, raw.v1.code);
    pending = Iron_httpsserver__accept_tcp(server, TEST_IO_TIMEOUT_MS);
    pending_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, pending_error);
    Iron_tcpsocket_close(raw.v0);   /* the handshake fails: no TLS client */
    Iron_HttpsConnection failed = Iron_httpspendingconnection__handshake(
        pending, TEST_IO_TIMEOUT_MS);
    int64_t failed_error = iron_http_last_code();
    TEST_ASSERT_NOT_EQUAL(0, failed_error);
    TEST_ASSERT_EQUAL_INT64(0, failed.tls);
    Iron_httpspendingconnection_close(pending);
    late = Iron_httpspendingconnection__handshake(pending, 10);
    late_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, late_error);

    Iron_HttpsPendingConnection never = { -1, 0 };
    Iron_httpspendingconnection_close(never);
    late = Iron_httpspendingconnection__handshake(never, 10);
    late_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, late_error);
    Iron_httpsserver_close(server);
}

typedef struct ClosedConnectionCase {
    Iron_HttpsServer server;
    int64_t accept_error, request_error, send_error;
    int64_t late_read, late_send, late_keep_alive, late_upgrade;
} ClosedConnectionCase;

static void *serve_then_use_closed_connection(void *pointer) {
    ClosedConnectionCase *test = (ClosedConnectionCase *)pointer;
    Iron_HttpsConnection accepted = Iron_httpsserver__accept(
        test->server, TEST_IO_TIMEOUT_MS);
    int64_t accepted_error = iron_http_last_code();
    test->accept_error = accepted_error;
    if (accepted_error != 0) {
        return NULL;
    }
    Iron_HttpsConnection copy = accepted;
    Iron_HttpRequest request = Iron_httpsconnection__read_request(
        accepted, 16384, 1024, TEST_IO_TIMEOUT_MS);
    int64_t request_error = iron_http_last_code();
    test->request_error = request_error;
    Iron_HttpResponse response = Iron_http__text_response(200, istr("secure iron"));
    test->send_error = Iron_httpsconnection__send(
        accepted, response, false, TEST_IO_TIMEOUT_MS);
    Iron_httpsconnection_close(accepted);
    Iron_httpsconnection_close(copy);
    Iron_httpsconnection_close(accepted);
    Iron_HttpRequest late = Iron_httpsconnection__read_request(
        copy, 16384, 1024, 10);
    int64_t late_error = iron_http_last_code();
    test->late_read = late_error;
    Iron_httprequest_dispose(late);
    test->late_send = Iron_httpsconnection__send(copy, response, false, 10);
    test->late_keep_alive = Iron_httpsconnection__send(
        copy, response, true, 10);
    WsOpened upgraded = ws_upgrade_tls(
        copy, request, istr(""), 1024, 10);
    test->late_upgrade = upgraded.error;
    ws_opened_release(upgraded);
    Iron_httpresponse_dispose(response);
    Iron_httprequest_dispose(request);
    return NULL;
}

void test_https_connection_closed_twice_then_used(void) {
    int64_t port = 0;
    ClosedConnectionCase server;
    memset(&server, 0, sizeof(server));
    server.server = make_tls_server(&port);
    TLS_THREAD thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(
        &thread, serve_then_use_closed_connection, &server));
    char url[128];
    snprintf(url, sizeof(url), "https://localhost:%lld/x", (long long)port);
    Iron_HttpResponse response = http_get_with_ca(
        istr(url), istr(certificate_path), TEST_IO_TIMEOUT_MS);
    int64_t response_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, response_error);
    TEST_ASSERT_EQUAL_INT64(200, response.status);
    Iron_httpresponse_dispose(response);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, server.accept_error);
    TEST_ASSERT_EQUAL_INT64(0, server.request_error);
    TEST_ASSERT_EQUAL_INT64(0, server.send_error);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, server.late_read);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, server.late_send);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, server.late_keep_alive);
    TEST_ASSERT_NOT_EQUAL(0, server.late_upgrade);
    Iron_httpsserver_close(server.server);

    Iron_HttpsConnection never = { -1, 0 };
    Iron_httpsconnection_close(never);
    Iron_HttpRequest request = Iron_httpsconnection__read_request(
        never, 16384, 1024, 10);
    int64_t request_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, request_error);
    Iron_httprequest_dispose(request);
}

typedef struct AcceptWaitCase {
    Iron_HttpsServer server;
    Iron_HttpsPendingConnection result;
    int64_t error;
} AcceptWaitCase;

static void *accept_until_closed(void *pointer) {
    AcceptWaitCase *test = (AcceptWaitCase *)pointer;
    test->result = Iron_httpsserver__accept_tcp(test->server, TEST_IO_TIMEOUT_MS);
    /* The code belongs to the thread that made the call. */
    test->error = iron_http_last_code();
    return NULL;
}

/* The shutdown pattern: a task waits in accept, another closes the
 * server. The close must wake the wait, and must not free the server's
 * state or give its descriptor away while the accept is still inside.
 * A wait that is not woken runs to its limit and ends with
 * IRON_ERR_NET_TIMEOUT: the error code tells, not the time (#1825). */
void test_https_server_close_wakes_accept_in_another_thread(void) {
    int64_t port = 0;
    AcceptWaitCase waiter;
    memset(&waiter, 0, sizeof(waiter));
    waiter.server = make_tls_server(&port);
    TLS_THREAD thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(&thread, accept_until_closed, &waiter));
    pause_ms(300);
    Iron_httpsserver_close(waiter.server);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, waiter.error);
}

typedef struct ReadWaitCase {
    Iron_HttpsServer server;
    Iron_HttpsConnection connection;
    int ready;
    int64_t accept_error, first_error, second_error;
} ReadWaitCase;

static void *read_until_closed(void *pointer) {
    ReadWaitCase *test = (ReadWaitCase *)pointer;
    Iron_HttpsConnection accepted = Iron_httpsserver__accept(
        test->server, TEST_IO_TIMEOUT_MS);
    int64_t accepted_error = iron_http_last_code();
    test->accept_error = accepted_error;
    test->connection = accepted;
    if (test->accept_error != 0) {
        __atomic_store_n(&test->ready, 1, __ATOMIC_RELEASE);
        return NULL;
    }
    Iron_HttpRequest first = Iron_httpsconnection__read_request(
        test->connection, 16384, 1024, TEST_IO_TIMEOUT_MS);
    int64_t first_error = iron_http_last_code();
    test->first_error = first_error;
    Iron_httprequest_dispose(first);
    __atomic_store_n(&test->ready, 1, __ATOMIC_RELEASE);
    /* The client waits for an answer and sends nothing more: this read
     * waits until the other thread closes the connection. A read that
     * the close does not end runs to its limit and ends with
     * IRON_ERR_NET_TIMEOUT. */
    Iron_HttpRequest second = Iron_httpsconnection__read_request(
        test->connection, 16384, 1024, TEST_IO_TIMEOUT_MS);
    int64_t second_error = iron_http_last_code();
    test->second_error = second_error;
    Iron_httprequest_dispose(second);
    return NULL;
}

void test_https_connection_close_under_a_read_in_another_thread(void) {
    int64_t port = 0;
    ReadWaitCase reader;
    memset(&reader, 0, sizeof(reader));
    reader.server = make_tls_server(&port);
    TLS_THREAD thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(&thread, read_until_closed, &reader));
    char url[128];
    snprintf(url, sizeof(url), "https://localhost:%lld/wait", (long long)port);
    TlsClientCase client = { .url = istr(url) };
    TLS_THREAD client_thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(
        &client_thread, request_with_test_ca, &client));
    for (int i = 0; i < TEST_IO_TIMEOUT_MS &&
         !__atomic_load_n(&reader.ready, __ATOMIC_ACQUIRE); i++)
        pause_ms(1);
    TEST_ASSERT_EQUAL_INT64(0, reader.accept_error);
    TEST_ASSERT_EQUAL_INT64(0, reader.first_error);
    pause_ms(200);
    Iron_httpsconnection_close(reader.connection);
    Iron_httpsconnection_close(reader.connection);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_NOT_EQUAL(0, reader.second_error);
    TEST_ASSERT_NOT_EQUAL(IRON_ERR_NET_TIMEOUT, reader.second_error);
    TEST_ASSERT_EQUAL_INT(0, thread_join(client_thread));
    TEST_ASSERT_NOT_EQUAL(0, client.error);
    Iron_httpresponse_dispose(client.response);
    Iron_httpsserver_close(reader.server);
}

/* A request that a read_request left unfinished at its timeout is there for
 * the next one over TLS too (#2458). */
static void *accept_https(void *pointer) {
    ReadWaitCase *test = (ReadWaitCase *)pointer;
    test->connection = Iron_httpsserver__accept(test->server, TEST_IO_TIMEOUT_MS);
    test->accept_error = iron_http_last_code();
    return NULL;
}

void test_https_request_cut_by_the_timeout_is_read_again(void) {
    static const char wire[] =
        "POST /cut HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"
        "5\r\nhello\r\n6\r\n again\r\n0\r\n\r\n";
    int64_t port = 0;
    ReadWaitCase server;
    memset(&server, 0, sizeof(server));
    server.server = make_tls_server(&port);
    TLS_THREAD thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(&thread, accept_https, &server));
    Iron_Result_TcpSocket_Error dialed = Iron_Net_tcp_dial_result(
        istr("localhost"), port, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, dialed.v1.code);
    Iron_TlsStreamResult client = iron_tls_client_connect(
        dialed.v0, istr("localhost"), istr(certificate_path), false,
        Iron_deadline_from_timeout_ms(TEST_IO_TIMEOUT_MS));
    TEST_ASSERT_NOT_NULL(client.stream);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, server.accept_error);

    size_t whole = strlen(wire);
    for (size_t cut = 1; cut < whole; cut += 3) {
        const size_t ends[] = { cut, whole };
        size_t at = 0;
        for (size_t part = 0; part < 2; part++) {
            Iron_TlsIoResult sent = iron_tls_write(
                client.stream, (const uint8_t *)wire + at, (int64_t)(ends[part] - at),
                Iron_deadline_from_timeout_ms(TEST_IO_TIMEOUT_MS));
            TEST_ASSERT_EQUAL_INT64((int64_t)(ends[part] - at), sent.count);
            at = ends[part];
            Iron_HttpRequest request = Iron_httpsconnection__read_request(
                server.connection, 4096, 4096, part == 0 ? 1 : TEST_IO_TIMEOUT_MS);
            int64_t error = iron_http_last_code();
            if (part == 0) {
                TEST_ASSERT_EQUAL_INT64_MESSAGE(9, Iron_http__error_kind(), "TimedOut");
            } else {
                TEST_ASSERT_EQUAL_INT64(0, error);
                TEST_ASSERT_EQUAL_STRING("/cut", iron_string_cstr(&request.target));
                TEST_ASSERT_EQUAL_STRING("hello again", iron_string_cstr(&request.body));
            }
            Iron_httprequest_dispose(request);
        }
    }
    iron_tls_stream_close(client.stream);
    Iron_tcpsocket_close(dialed.v0);
    Iron_httpsconnection_close(server.connection);
    Iron_httpsserver_close(server.server);
}

#ifndef _WIN32
/* An HTTPS connection the server closed after its answer is not written
 * to: the POST that comes next goes out on a new one, once (#1910). One
 * that is still open is used again. */
typedef struct HttpsAnswers {
    Iron_HttpsServer server;
    int requests;       /* to answer on one connection, which is then closed */
    int64_t error;
} HttpsAnswers;

static void *answer_https(void *pointer) {
    HttpsAnswers *test = (HttpsAnswers *)pointer;
    Iron_HttpsConnection accepted = Iron_httpsserver__accept(test->server, TEST_IO_TIMEOUT_MS);
    test->error = iron_http_last_code();
    for (int i = 0; i < test->requests && !test->error; i++) {
        Iron_HttpRequest request = Iron_httpsconnection__read_request(
            accepted, 16384, 1024, TEST_IO_TIMEOUT_MS);
        test->error = iron_http_last_code();
        if (!test->error) {
            Iron_HttpResponse response = Iron_http__text_response(200, request.target);
            test->error = Iron_httpsconnection__send(accepted, response, true, TEST_IO_TIMEOUT_MS);
            Iron_httpresponse_dispose(response);
        }
        Iron_httprequest_dispose(request);
    }
    Iron_httpsconnection_close(accepted);
    return NULL;
}

void test_https_client_replaces_a_connection_the_server_closed(void) {
    int64_t port = 0;
    HttpsAnswers answers = { make_tls_server(&port), 2, 0 };
    char origin[128];
    snprintf(origin, sizeof(origin), "https://localhost:%lld", (long long)port);
    Iron_HttpClient client = Iron_httpclient__open(
        istr(origin), istr(certificate_path), false, 1, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, iron_http_last_code());
    for (int turn = 0; turn < 2; turn++) {
        TLS_THREAD thread;
        TEST_ASSERT_EQUAL_INT(0, thread_start(&thread, answer_https, &answers));
        for (int i = 0; i < answers.requests; i++) {
            Iron_HttpResponse response = Iron_httpclient__request(
                client, istr("POST"), istr("/order"), istr(""), istr("body"),
                1024, TEST_IO_TIMEOUT_MS);
            TEST_ASSERT_EQUAL_INT64(0, iron_http_last_code());
            TEST_ASSERT_EQUAL_STRING("/order", iron_string_cstr(&response.body));
            Iron_httpresponse_dispose(response);
        }
        TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
        TEST_ASSERT_EQUAL_INT64(0, answers.error);
        TEST_ASSERT_TRUE(peer_close_arrived(port, TEST_IO_TIMEOUT_MS));
    }
    Iron_httpclient_close(client);
    Iron_httpsserver_close(answers.server);
}
#endif

void test_wss_verified_upgrade_and_message_roundtrip(void) {
    int64_t port = 0;
    TlsServerCase server;
    memset(&server, 0, sizeof(server));
    server.server = make_tls_server(&port);
    TLS_THREAD thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(&thread, serve_wss_once, &server));
    char url[128];
    snprintf(url, sizeof(url), "wss://localhost:%lld/events", (long long)port);
    WsOpened connected = ws_connect_with_ca(
        istr(url), istr(""), istr(certificate_path), 1024, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, connected.error);
    TEST_ASSERT_EQUAL_INT64(0, Iron_websocket__send_text(
        connected.socket, istr("secure websocket"), TEST_IO_TIMEOUT_MS));
    WsReceived echoed = ws_receive(connected.socket, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, echoed.error);
    TEST_ASSERT_EQUAL_INT64(IRON_WEBSOCKET_TEXT, echoed.kind);
    TEST_ASSERT_EQUAL_STRING_LEN("secure websocket",
        iron_string_cstr(&echoed.data), strlen("secure websocket"));
    TEST_ASSERT_EQUAL_INT64(0, Iron_websocket__close(
        connected.socket, 1000, istr("done"), TEST_IO_TIMEOUT_MS));
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    ws_received_release(echoed);
    ws_opened_release(connected);
    Iron_httpsserver_close(server.server);
}

static void *receive_wss_once(void *pointer) {
    WssReaderCase *reader = (WssReaderCase *)pointer;
    WsReceived message = ws_receive(reader->socket, TEST_IO_TIMEOUT_MS);
    reader->error = message.error;
    ws_received_release(message);
    return NULL;
}

/* #1980: close or abort while another thread waits in receive on the
 * same socket, over TLS. The receive is woken and fails as closed (its
 * deadline is the test's limit for a hang), the stream and the session
 * are freed only after it has left, and close still does its handshake:
 * the server receives the close frame. */
void test_wss_close_and_abort_wake_a_receive_in_another_thread(void) {
    for (int use_abort = 0; use_abort < 2; use_abort++) {
        int64_t port = 0;
        TlsServerCase server;
        memset(&server, 0, sizeof(server));
        server.server = make_tls_server(&port);
        TLS_THREAD thread, reader_thread;
        TEST_ASSERT_EQUAL_INT(0, thread_start(&thread, serve_wss_silent, &server));
        char url[128];
        snprintf(url, sizeof(url), "wss://localhost:%lld/events", (long long)port);
        WsOpened connected = ws_connect_with_ca(
            istr(url), istr(""), istr(certificate_path), 1024, TEST_IO_TIMEOUT_MS);
        TEST_ASSERT_EQUAL_INT64(0, connected.error);
        WssReaderCase reader = { connected.socket, 0 };
        TEST_ASSERT_EQUAL_INT(0, thread_start(&reader_thread, receive_wss_once, &reader));
        /* Lets the reader get inside its receive. Only a lower bound: a
         * receive that starts after the close reports the same thing. */
#ifdef _WIN32
        Sleep(200);
#else
        struct timespec pause = { 0, 200 * 1000 * 1000 };
        nanosleep(&pause, NULL);
#endif
        if (use_abort) Iron_websocket_abort(connected.socket);
        else TEST_ASSERT_EQUAL_INT64(0, Iron_websocket__close(
            connected.socket, 1000, istr("done"), TEST_IO_TIMEOUT_MS));
        TEST_ASSERT_EQUAL_INT(0, thread_join(reader_thread));
        TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_CLOSED, reader.error);
        TEST_ASSERT_FALSE(Iron_websocket_is_open(connected.socket));
        TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
        if (use_abort) TEST_ASSERT_NOT_EQUAL(0, server.error);
        else TEST_ASSERT_EQUAL_INT64(0, server.error);
        ws_opened_release(connected);
        Iron_httpsserver_close(server.server);
    }
}

/* #1882: a wss connect that TLS refuses is IRON_WS_ERROR_TLS, and what the
 * Iron side reads is the TLS layer's record of that failure, also when
 * other TLS work replaced the thread's last TLS error in between. */
void test_wss_untrusted_certificate_keeps_the_tls_cause(void) {
    int64_t port = 0;
    TlsServerCase server;
    TLS_THREAD thread;
    start_case(&server, &thread, 0, &port);
    char url[128];
    snprintf(url, sizeof(url), "wss://localhost:%lld/", (long long)port);
    WsOpened connected = ws_connect(istr(url), istr(""), 1024, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_TLS, connected.error);
    TEST_ASSERT_EQUAL_INT64(0, connected.socket.handle);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_VERIFY, iron_tls_last_error()->kind);
    Iron_TlsError other = iron_tls_error_of_kind(IRON_TLS_CONTEXT);
    iron_tls_remember_error(&other, "");
    TEST_ASSERT_EQUAL_INT(IRON_TLS_CONTEXT, iron_tls_last_error()->kind);
    TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_TLS, Iron_websocket__error_kind());
    TEST_ASSERT_EQUAL_INT(IRON_TLS_VERIFY, iron_tls_last_error()->kind);
    TEST_ASSERT_EQUAL_STRING("localhost", iron_tls_last_error_name());
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    ws_opened_release(connected);
    Iron_httpsserver_close(server.server);
}

void test_wss_concurrent_reader_and_writers(void) {
    int64_t port = 0;
    TlsServerCase server;
    memset(&server, 0, sizeof(server));
    server.server = make_tls_server(&port);
    TLS_THREAD server_thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(
        &server_thread, serve_wss_concurrent, &server));
    char url[128];
    snprintf(url, sizeof(url), "wss://localhost:%lld/concurrent",
             (long long)port);
    WsOpened connected = ws_connect_with_ca(
        istr(url), istr(""), istr(certificate_path), 1024, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, connected.error);

    WssReaderCase reader = { connected.socket, 0 };
    TLS_THREAD reader_thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(
        &reader_thread, receive_wss_echoes, &reader));
    TLS_THREAD writers[WSS_WRITERS];
    WssWriterCase writer_cases[WSS_WRITERS];
    char payloads[WSS_WRITERS][32];
    for (int i = 0; i < WSS_WRITERS; i++) {
        snprintf(payloads[i], sizeof(payloads[i]), "secure-writer-%d", i);
        writer_cases[i].socket = connected.socket;
        writer_cases[i].payload = istr(payloads[i]);
        writer_cases[i].error = 0;
        TEST_ASSERT_EQUAL_INT(0, thread_start(
            &writers[i], send_wss_message, &writer_cases[i]));
    }
    for (int i = 0; i < WSS_WRITERS; i++) {
        TEST_ASSERT_EQUAL_INT(0, thread_join(writers[i]));
        TEST_ASSERT_EQUAL_INT64(0, writer_cases[i].error);
    }
    TEST_ASSERT_EQUAL_INT(0, thread_join(reader_thread));
    TEST_ASSERT_EQUAL_INT64(0, reader.error);
    TEST_ASSERT_EQUAL_INT64(0, Iron_websocket__close(
        connected.socket, 1000, istr("concurrency done"), TEST_IO_TIMEOUT_MS));
    TEST_ASSERT_EQUAL_INT(0, thread_join(server_thread));
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    ws_opened_release(connected);
    Iron_httpsserver_close(server.server);
}

int main(void) {
    certificate_path = getenv("IRON_TEST_TLS_CERT");
    private_key_path = getenv("IRON_TEST_TLS_KEY");
    if (!certificate_path || !private_key_path) {
        fprintf(stderr, "IRON_TEST_TLS_CERT and IRON_TEST_TLS_KEY are required\n");
        return 2;
    }
    UNITY_BEGIN();
    RUN_TEST(test_https_verified_custom_ca_roundtrip);
    RUN_TEST(test_https_default_rejects_untrusted_certificate);
    RUN_TEST(test_https_rejects_hostname_mismatch);
    RUN_TEST(test_https_explicit_insecure_mode_roundtrip);
    RUN_TEST(test_https_server_rejects_missing_certificate);
    RUN_TEST(test_https_failure_names_its_cause);
    RUN_TEST(test_https_stalled_tcp_does_not_block_next_client);
    RUN_TEST(test_https_server_closed_twice_then_used);
    RUN_TEST(test_https_pending_closed_twice_then_handshake);
    RUN_TEST(test_https_connection_closed_twice_then_used);
    RUN_TEST(test_https_server_close_wakes_accept_in_another_thread);
    RUN_TEST(test_https_connection_close_under_a_read_in_another_thread);
    RUN_TEST(test_https_request_cut_by_the_timeout_is_read_again);
#ifndef _WIN32
    RUN_TEST(test_https_client_replaces_a_connection_the_server_closed);
#endif
    RUN_TEST(test_wss_verified_upgrade_and_message_roundtrip);
    RUN_TEST(test_wss_concurrent_reader_and_writers);
    RUN_TEST(test_wss_close_and_abort_wake_a_receive_in_another_thread);
    RUN_TEST(test_wss_untrusted_certificate_keeps_the_tls_cause);
    return UNITY_END();
}
