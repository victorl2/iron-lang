#include "unity.h"
#include "support/test_timeouts.h"
#include "runtime/iron_runtime.h"
#include "runtime/iron_errors.h"
#include "stdlib/iron_http.h"
#include "stdlib/iron_net.h"
#include "stdlib/iron_tls.h"
#include "stdlib/iron_websocket.h"
#include "support/websocket_test.h"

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

static Iron_String istr(const char *text) {
    return iron_string_from_literal(text, strlen(text));
}

void setUp(void) { iron_runtime_init(0, NULL); }
void tearDown(void) { iron_runtime_shutdown(); }

typedef struct TlsServerCase {
    Iron_HttpsServer server;
    int64_t error;
    int expect_http;
    Iron_HttpRequest request;
} TlsServerCase;

typedef struct PendingHandshakeCase {
    Iron_HttpsPendingConnection pending;
    int64_t timeout;
    Iron_HttpsConnectionResult result;
} PendingHandshakeCase;

typedef struct TlsClientCase {
    Iron_String url;
    Iron_HttpResponse response;
} TlsClientCase;

static void *handshake_pending(void *pointer) {
    PendingHandshakeCase *test = (PendingHandshakeCase *)pointer;
    test->result = Iron_httpspendingconnection_handshake(
        test->pending, test->timeout);
    return NULL;
}

static void *request_with_test_ca(void *pointer) {
    TlsClientCase *test = (TlsClientCase *)pointer;
    test->response = Iron_http_get_with_ca(
        test->url, istr(certificate_path), TEST_IO_TIMEOUT_MS);
    return NULL;
}

static void *serve_tls_once(void *pointer) {
    TlsServerCase *test = (TlsServerCase *)pointer;
    Iron_HttpsConnectionResult accepted = Iron_httpsserver_accept(test->server, TEST_IO_TIMEOUT_MS);
    if (accepted.error != 0) {
        test->error = accepted.error;
        Iron_httpsconnectionresult_dispose(accepted);
        return NULL;
    }
    if (test->expect_http) {
        Iron_HttpRequest request = Iron_httpsconnection_read_request(
            accepted.connection, 16384, 1024, TEST_IO_TIMEOUT_MS);
        test->request = request;
        if (request.error != 0) {
            test->error = request.error;
        } else {
            Iron_HttpResponse response = Iron_http_text_response(
                200, istr("secure iron"));
            test->error = Iron_httpsconnection_send_response(
                accepted.connection, response, TEST_IO_TIMEOUT_MS);
            Iron_httpresponse_dispose(response);
        }
    }
    Iron_httpsconnection_close(accepted.connection);
    Iron_httpsconnectionresult_dispose(accepted);
    return NULL;
}

static void *serve_wss_once(void *pointer) {
    TlsServerCase *test = (TlsServerCase *)pointer;
    Iron_HttpsConnectionResult accepted = Iron_httpsserver_accept(test->server, TEST_IO_TIMEOUT_MS);
    if (accepted.error != 0) {
        test->error = accepted.error;
        Iron_httpsconnectionresult_dispose(accepted);
        return NULL;
    }
    Iron_HttpRequest request = Iron_httpsconnection_read_request(
        accepted.connection, 16384, 1024, TEST_IO_TIMEOUT_MS);
    if (request.error != 0) {
        test->error = request.error;
        Iron_httprequest_dispose(request);
        Iron_httpsconnection_close(accepted.connection);
        Iron_httpsconnectionresult_dispose(accepted);
        return NULL;
    }
    WsOpened upgraded = ws_upgrade_tls(
        accepted.connection, request, istr(""), 1024, TEST_IO_TIMEOUT_MS);
    if (upgraded.error != 0) {
        test->error = upgraded.error;
        ws_opened_release(upgraded);
        Iron_httprequest_dispose(request);
        Iron_httpsconnection_close(accepted.connection);
        Iron_httpsconnectionresult_dispose(accepted);
        return NULL;
    }
    Iron_httprequest_dispose(request);
    /* The upgrade took the connection: closing the HttpsConnection now,
     * once or twice, must leave the session's stream alone (#1909). */
    Iron_httpsconnection_close(accepted.connection);
    Iron_httpsconnection_close(accepted.connection);
    Iron_httpsconnectionresult_dispose(accepted);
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

static void *serve_wss_concurrent(void *pointer) {
    TlsServerCase *test = (TlsServerCase *)pointer;
    Iron_HttpsConnectionResult accepted = Iron_httpsserver_accept(test->server, TEST_IO_TIMEOUT_MS);
    if (accepted.error != 0) {
        test->error = accepted.error;
        Iron_httpsconnectionresult_dispose(accepted);
        return NULL;
    }
    Iron_HttpRequest request = Iron_httpsconnection_read_request(
        accepted.connection, 16384, 1024, TEST_IO_TIMEOUT_MS);
    if (request.error != 0) {
        test->error = request.error;
        Iron_httprequest_dispose(request);
        Iron_httpsconnection_close(accepted.connection);
        Iron_httpsconnectionresult_dispose(accepted);
        return NULL;
    }
    WsOpened upgraded = ws_upgrade_tls(
        accepted.connection, request, istr(""), 1024, TEST_IO_TIMEOUT_MS);
    if (upgraded.error != 0) {
        test->error = upgraded.error;
        ws_opened_release(upgraded);
        Iron_httprequest_dispose(request);
        Iron_httpsconnection_close(accepted.connection);
        Iron_httpsconnectionresult_dispose(accepted);
        return NULL;
    }
    Iron_httprequest_dispose(request);
    Iron_httpsconnectionresult_dispose(accepted);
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
    Iron_HttpsServerResult result = Iron_http_listen_tls(
        istr("127.0.0.1"), 0, istr(certificate_path), istr(private_key_path));
    TEST_ASSERT_EQUAL_INT64(0, result.error);
    *port = Iron_httpsserver_port(result.server);
    TEST_ASSERT_GREATER_THAN_INT64(0, *port);
    Iron_HttpsServer server = result.server;
    Iron_httpsserverresult_dispose(result);
    return server;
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
    Iron_HttpResponse response = Iron_http_request_with_ca(
        istr("POST"), istr(url), istr("Content-Type: application/json"),
        istr("{\"secure\":true}"), 1024, istr(certificate_path), TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, response.error);
    TEST_ASSERT_EQUAL_INT64(200, response.status);
    TEST_ASSERT_EQUAL_STRING_LEN("secure iron", iron_string_cstr(&response.body),
                                 strlen("secure iron"));
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, server.error);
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
    Iron_HttpResponse response = Iron_http_get(istr(url), TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_VERIFY, response.error);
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
    Iron_HttpResponse response = Iron_http_get_with_ca(
        istr(url), istr(certificate_path), TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_VERIFY, response.error);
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
    Iron_HttpResponse response = Iron_http_get_insecure(istr(url), TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, response.error);
    TEST_ASSERT_EQUAL_INT64(200, response.status);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    Iron_httpresponse_dispose(response);
    Iron_httprequest_dispose(server.request);
    Iron_httpsserver_close(server.server);
}

void test_https_server_rejects_missing_certificate(void) {
    Iron_HttpsServerResult result = Iron_http_listen_tls(
        istr("127.0.0.1"), 0, istr("/definitely/missing/cert.pem"),
        istr("/definitely/missing/key.pem"));
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_CERTIFICATE, result.error);
    TEST_ASSERT_EQUAL_INT64(-1, result.server.fd);
    Iron_httpsserverresult_dispose(result);
}

void test_https_stalled_tcp_does_not_block_next_client(void) {
    int64_t port = 0;
    Iron_HttpsServer server = make_tls_server(&port);

    Iron_Result_TcpSocket_Error raw = Iron_Net_tcp_dial_result(
        istr("127.0.0.1"), port, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, raw.v1.code);
    Iron_HttpsPendingConnectionResult stalled =
        Iron_httpsserver_accept_tcp(server, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, stalled.error);

    PendingHandshakeCase slow = {
        .pending = stalled.connection,
        .timeout = TEST_IO_TIMEOUT_MS,
    };
    TLS_THREAD slow_thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(
        &slow_thread, handshake_pending, &slow));
    Iron_httpspendingconnectionresult_dispose(stalled);

    char url[128];
    snprintf(url, sizeof(url), "https://localhost:%lld/admitted",
             (long long)port);
    TlsClientCase client = { .url = istr(url) };
    TLS_THREAD client_thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(
        &client_thread, request_with_test_ca, &client));

    Iron_HttpsPendingConnectionResult admitted =
        Iron_httpsserver_accept_tcp(server, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, admitted.error);

    /* Pending connections retain the certificate context, so listener
     * shutdown cannot invalidate either in-flight handshake. */
    Iron_httpsserver_close(server);
    Iron_HttpsConnectionResult connection =
        Iron_httpspendingconnection_handshake(admitted.connection, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, connection.error);
    Iron_HttpRequest request = Iron_httpsconnection_read_request(
        connection.connection, 16384, 1024, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, request.error);
    TEST_ASSERT_EQUAL_STRING("/admitted", iron_string_cstr(&request.path));
    Iron_HttpResponse response = Iron_http_text_response(200, istr("admitted"));
    TEST_ASSERT_EQUAL_INT64(0, Iron_httpsconnection_send_response(
        connection.connection, response, TEST_IO_TIMEOUT_MS));
    Iron_httpresponse_dispose(response);
    Iron_httprequest_dispose(request);
    Iron_httpsconnection_close(connection.connection);
    Iron_httpsconnectionresult_dispose(connection);
    Iron_httpspendingconnectionresult_dispose(admitted);

    TEST_ASSERT_EQUAL_INT(0, thread_join(client_thread));
    TEST_ASSERT_EQUAL_INT64(0, client.response.error);
    TEST_ASSERT_EQUAL_INT64(200, client.response.status);
    TEST_ASSERT_EQUAL_STRING("admitted",
                             iron_string_cstr(&client.response.body));
    Iron_httpresponse_dispose(client.response);

    Iron_tcpsocket_close(raw.v0);
    TEST_ASSERT_EQUAL_INT(0, thread_join(slow_thread));
    TEST_ASSERT_NOT_EQUAL(0, slow.result.error);
    Iron_httpsconnectionresult_dispose(slow.result);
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
    TEST_ASSERT_EQUAL_INT64(-1, Iron_httpsserver_port(copy));
    Iron_HttpsPendingConnectionResult pending = Iron_httpsserver_accept_tcp(copy, 10);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, pending.error);
    TEST_ASSERT_EQUAL_INT64(-1, pending.connection.fd);
    Iron_httpspendingconnectionresult_dispose(pending);
    Iron_HttpsConnectionResult accepted = Iron_httpsserver_accept(copy, 10);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, accepted.error);
    Iron_httpsconnectionresult_dispose(accepted);

    /* A server opened afterwards takes the freed entry; the stale value
     * must not name it. */
    int64_t second_port = 0;
    Iron_HttpsServer second = make_tls_server(&second_port);
    Iron_httpsserver_close(copy);
    TEST_ASSERT_EQUAL_INT64(second_port, Iron_httpsserver_port(second));
    TEST_ASSERT_EQUAL_INT64(-1, Iron_httpsserver_port(copy));
    Iron_httpsserver_close(second);

    /* A value that never held a server. */
    Iron_HttpsServer never = { -1, 0 };
    Iron_httpsserver_close(never);
    TEST_ASSERT_EQUAL_INT64(-1, Iron_httpsserver_port(never));
    pending = Iron_httpsserver_accept_tcp(never, 10);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_CONTEXT, pending.error);
    Iron_httpspendingconnectionresult_dispose(pending);
}

void test_https_pending_closed_twice_then_handshake(void) {
    int64_t port = 0;
    Iron_HttpsServer server = make_tls_server(&port);
    Iron_Result_TcpSocket_Error raw = Iron_Net_tcp_dial_result(
        istr("127.0.0.1"), port, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, raw.v1.code);
    Iron_HttpsPendingConnectionResult pending =
        Iron_httpsserver_accept_tcp(server, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, pending.error);
    Iron_httpspendingconnection_close(pending.connection);
    Iron_httpspendingconnection_close(pending.connection);
    Iron_HttpsConnectionResult late = Iron_httpspendingconnection_handshake(
        pending.connection, 10);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, late.error);
    TEST_ASSERT_EQUAL_INT64(0, late.connection.tls);
    Iron_httpsconnectionresult_dispose(late);
    Iron_httpspendingconnectionresult_dispose(pending);
    Iron_tcpsocket_close(raw.v0);

    /* A handshake consumes the pending connection too: a close or a
     * second handshake afterwards finds nothing. */
    raw = Iron_Net_tcp_dial_result(istr("127.0.0.1"), port, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, raw.v1.code);
    pending = Iron_httpsserver_accept_tcp(server, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, pending.error);
    Iron_tcpsocket_close(raw.v0);   /* the handshake fails: no TLS client */
    Iron_HttpsConnectionResult failed = Iron_httpspendingconnection_handshake(
        pending.connection, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_NOT_EQUAL(0, failed.error);
    Iron_httpsconnectionresult_dispose(failed);
    Iron_httpspendingconnection_close(pending.connection);
    late = Iron_httpspendingconnection_handshake(pending.connection, 10);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, late.error);
    Iron_httpsconnectionresult_dispose(late);
    Iron_httpspendingconnectionresult_dispose(pending);

    Iron_HttpsPendingConnection never = { -1, 0 };
    Iron_httpspendingconnection_close(never);
    late = Iron_httpspendingconnection_handshake(never, 10);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_HTTP_INVALID_ARGUMENT, late.error);
    Iron_httpsconnectionresult_dispose(late);
    Iron_httpsserver_close(server);
}

typedef struct ClosedConnectionCase {
    Iron_HttpsServer server;
    int64_t accept_error, request_error, send_error;
    int64_t late_read, late_send, late_keep_alive, late_upgrade;
} ClosedConnectionCase;

static void *serve_then_use_closed_connection(void *pointer) {
    ClosedConnectionCase *test = (ClosedConnectionCase *)pointer;
    Iron_HttpsConnectionResult accepted = Iron_httpsserver_accept(
        test->server, TEST_IO_TIMEOUT_MS);
    test->accept_error = accepted.error;
    if (accepted.error != 0) {
        Iron_httpsconnectionresult_dispose(accepted);
        return NULL;
    }
    Iron_HttpsConnection copy = accepted.connection;
    Iron_HttpRequest request = Iron_httpsconnection_read_request(
        accepted.connection, 16384, 1024, TEST_IO_TIMEOUT_MS);
    test->request_error = request.error;
    Iron_HttpResponse response = Iron_http_text_response(200, istr("secure iron"));
    test->send_error = Iron_httpsconnection_send_response(
        accepted.connection, response, TEST_IO_TIMEOUT_MS);
    Iron_httpsconnection_close(accepted.connection);
    Iron_httpsconnection_close(copy);
    Iron_httpsconnection_close(accepted.connection);
    Iron_HttpRequest late = Iron_httpsconnection_read_request(
        copy, 16384, 1024, 10);
    test->late_read = late.error;
    Iron_httprequest_dispose(late);
    test->late_send = Iron_httpsconnection_send_response(copy, response, 10);
    test->late_keep_alive = Iron_httpsconnection_send_response_keep_alive(
        copy, response, true, 10);
    WsOpened upgraded = ws_upgrade_tls(
        copy, request, istr(""), 1024, 10);
    test->late_upgrade = upgraded.error;
    ws_opened_release(upgraded);
    Iron_httpresponse_dispose(response);
    Iron_httprequest_dispose(request);
    Iron_httpsconnectionresult_dispose(accepted);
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
    Iron_HttpResponse response = Iron_http_get_with_ca(
        istr(url), istr(certificate_path), TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, response.error);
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
    Iron_HttpRequest request = Iron_httpsconnection_read_request(
        never, 16384, 1024, 10);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_BAD_FD, request.error);
    Iron_httprequest_dispose(request);
}

typedef struct AcceptWaitCase {
    Iron_HttpsServer server;
    Iron_HttpsPendingConnectionResult result;
} AcceptWaitCase;

static void *accept_until_closed(void *pointer) {
    AcceptWaitCase *test = (AcceptWaitCase *)pointer;
    test->result = Iron_httpsserver_accept_tcp(test->server, TEST_IO_TIMEOUT_MS);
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
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, waiter.result.error);
    Iron_httpspendingconnectionresult_dispose(waiter.result);
}

typedef struct ReadWaitCase {
    Iron_HttpsServer server;
    Iron_HttpsConnection connection;
    int ready;
    int64_t accept_error, first_error, second_error;
} ReadWaitCase;

static void *read_until_closed(void *pointer) {
    ReadWaitCase *test = (ReadWaitCase *)pointer;
    Iron_HttpsConnectionResult accepted = Iron_httpsserver_accept(
        test->server, TEST_IO_TIMEOUT_MS);
    test->accept_error = accepted.error;
    test->connection = accepted.connection;
    Iron_httpsconnectionresult_dispose(accepted);
    if (test->accept_error != 0) {
        __atomic_store_n(&test->ready, 1, __ATOMIC_RELEASE);
        return NULL;
    }
    Iron_HttpRequest first = Iron_httpsconnection_read_request(
        test->connection, 16384, 1024, TEST_IO_TIMEOUT_MS);
    test->first_error = first.error;
    Iron_httprequest_dispose(first);
    __atomic_store_n(&test->ready, 1, __ATOMIC_RELEASE);
    /* The client waits for an answer and sends nothing more: this read
     * waits until the other thread closes the connection. A read that
     * the close does not end runs to its limit and ends with
     * IRON_ERR_NET_TIMEOUT. */
    Iron_HttpRequest second = Iron_httpsconnection_read_request(
        test->connection, 16384, 1024, TEST_IO_TIMEOUT_MS);
    test->second_error = second.error;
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
    TEST_ASSERT_NOT_EQUAL(0, client.response.error);
    Iron_httpresponse_dispose(client.response);
    Iron_httpsserver_close(reader.server);
}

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
    RUN_TEST(test_https_stalled_tcp_does_not_block_next_client);
    RUN_TEST(test_https_server_closed_twice_then_used);
    RUN_TEST(test_https_pending_closed_twice_then_handshake);
    RUN_TEST(test_https_connection_closed_twice_then_used);
    RUN_TEST(test_https_server_close_wakes_accept_in_another_thread);
    RUN_TEST(test_https_connection_close_under_a_read_in_another_thread);
    RUN_TEST(test_wss_verified_upgrade_and_message_roundtrip);
    RUN_TEST(test_wss_concurrent_reader_and_writers);
    RUN_TEST(test_wss_untrusted_certificate_keeps_the_tls_cause);
    return UNITY_END();
}
