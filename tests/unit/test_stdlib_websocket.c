#include "unity.h"
#include "support/test_timeouts.h"
#include "runtime/iron_runtime.h"
#include "runtime/iron_errors.h"
#include "stdlib/iron_http.h"
#include "stdlib/iron_net.h"
#include "stdlib/iron_websocket.h"
#include "support/websocket_test.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
typedef HANDLE WS_THREAD;
typedef struct ThreadStart { void *(*fn)(void *); void *arg; } ThreadStart;
static DWORD WINAPI thread_trampoline(LPVOID pointer) {
    ThreadStart *start = (ThreadStart *)pointer;
    void *(*fn)(void *) = start->fn;
    void *arg = start->arg;
    free(start);
    (void)fn(arg);
    return 0;
}
static int thread_start(WS_THREAD *thread, void *(*fn)(void *), void *arg) {
    ThreadStart *start = (ThreadStart *)malloc(sizeof(*start));
    if (!start) return -1;
    start->fn = fn; start->arg = arg;
    *thread = CreateThread(NULL, 0, thread_trampoline, start, 0, NULL);
    if (!*thread) { free(start); return -1; }
    return 0;
}
static int thread_join(WS_THREAD thread) {
    DWORD result = WaitForSingleObject(thread, TEST_IO_TIMEOUT_MS);
    CloseHandle(thread);
    return result == WAIT_OBJECT_0 ? 0 : -1;
}
#else
#include "support/posix_test.h"
typedef pthread_t WS_THREAD;
static int thread_start(WS_THREAD *thread, void *(*fn)(void *), void *arg) {
    return pthread_create(thread, NULL, fn, arg);
}
static int thread_join(WS_THREAD thread) { return pthread_join(thread, NULL); }
#endif

static Iron_String istrn(const void *bytes, size_t length) {
    return iron_string_from_cstr((const char *)bytes, length);
}
static Iron_String istr(const char *text) {
    return iron_string_from_literal(text, strlen(text));
}

void setUp(void) { iron_runtime_init(0, NULL); }
void tearDown(void) { iron_runtime_shutdown(); }

static void assert_bytes(const void *expected, size_t expected_length,
                         Iron_String actual) {
    TEST_ASSERT_EQUAL_size_t(expected_length, iron_string_byte_len(&actual));
    TEST_ASSERT_EQUAL_MEMORY(expected, iron_string_cstr(&actual), expected_length);
}

typedef struct WsServerCase {
    Iron_HttpServer server;
    int mode;
    int64_t error;
    Iron_String text;
    Iron_String binary;
    Iron_String protocol;
    atomic_int release;     /* modes 14, 15: the test lets the peer go on */
    Iron_WebSocket socket;  /* modes 16, 17: the socket, for the test to close */
    atomic_int ready;       /* mode 16: `socket` is set */
} WsServerCase;

enum { WS_WRITERS = 24 };

static int server_upgrade(WsServerCase *test, Iron_WebSocket *socket,
                          int64_t max_message) {
    Iron_HttpConnection accepted = Iron_httpserver__accept(test->server, TEST_IO_TIMEOUT_MS);
    int64_t accepted_error = iron_http_last_code();
    if (accepted_error != 0) {
        int error = (int)accepted_error;
        return error;
    }
    Iron_HttpRequest request = Iron_httpconnection__read_request(
        accepted, 16384, 1024, TEST_IO_TIMEOUT_MS);
    int64_t request_error = iron_http_last_code();
    if (request_error != 0) {
        int error = (int)request_error;
        Iron_httprequest_dispose(request);
        Iron_httpconnection_close(accepted);
        return error;
    }
    WsOpened upgraded = ws_upgrade(
        accepted, request,
        istr(test->mode == 7 ? "graphql-transport-ws" : test->mode == 8 ? "mqtt" : ""),
        max_message, TEST_IO_TIMEOUT_MS);
    if (upgraded.error != 0) {
        int error = (int)upgraded.error;
        ws_opened_release(upgraded);
        Iron_httprequest_dispose(request);
        Iron_httpconnection_close(accepted);
        return error;
    }
    *socket = upgraded.socket;
    test->protocol = iron_string_from_cstr(
        iron_string_cstr(&upgraded.protocol),
        iron_string_byte_len(&upgraded.protocol));
    ws_opened_release(upgraded);
    Iron_httprequest_dispose(request);
    return 0;
}

static void release_server_case(WsServerCase *test) {
    iron_string_release(&test->text);
    iron_string_release(&test->binary);
    iron_string_release(&test->protocol);
}

static void short_pause(int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec pause = { 0, (long)ms * 1000 * 1000 };
    nanosleep(&pause, NULL);
#endif
}

static void *serve_websocket(void *pointer) {
    WsServerCase *test = (WsServerCase *)pointer;
    Iron_WebSocket socket;
    int64_t max_message = test->mode == 3 ? 5 : test->mode == 5 ? 70000
                        : test->mode == 17 ? 64 * 1024 * 1024 : 1024;
    int error = server_upgrade(test, &socket, max_message);
    if (error) { test->error = error; return NULL; }
    if (test->mode == 0) {
        WsReceived text = ws_receive(socket, TEST_IO_TIMEOUT_MS);
        if (text.error || text.kind != IRON_WEBSOCKET_TEXT) {
            test->error = text.error ? text.error : -1;
            ws_received_release(text);
            Iron_websocket_abort(socket);
            return NULL;
        }
        test->text = iron_string_from_cstr(
            iron_string_cstr(&text.data), iron_string_byte_len(&text.data));
        test->error = Iron_websocket__send_text(socket, text.data, TEST_IO_TIMEOUT_MS);
        ws_received_release(text);
        if (test->error) { Iron_websocket_abort(socket); return NULL; }

        WsReceived binary = ws_receive(socket, TEST_IO_TIMEOUT_MS);
        if (binary.error || binary.kind != IRON_WEBSOCKET_BINARY) {
            test->error = binary.error ? binary.error : -2;
            ws_received_release(binary);
            Iron_websocket_abort(socket);
            return NULL;
        }
        test->binary = iron_string_from_cstr(
            iron_string_cstr(&binary.data), iron_string_byte_len(&binary.data));
        test->error = Iron_websocket__send_bytes(socket, binary.data, TEST_IO_TIMEOUT_MS);
        ws_received_release(binary);
        if (test->error) { Iron_websocket_abort(socket); return NULL; }

        WsReceived ping = ws_receive(socket, TEST_IO_TIMEOUT_MS);
        if (ping.error || ping.kind != IRON_WEBSOCKET_PING) {
            test->error = ping.error ? ping.error : -3;
            ws_received_release(ping);
            Iron_websocket_abort(socket);
            return NULL;
        }
        ws_received_release(ping);
        WsReceived close = ws_receive(socket, TEST_IO_TIMEOUT_MS);
        if (close.error || close.kind != IRON_WEBSOCKET_CLOSE ||
            close.close_code != 1000) {
            test->error = close.error ? close.error : -4;
        }
        ws_received_release(close);
        Iron_websocket_abort(socket);
        return NULL;
    }
    if (test->mode == 1) {
        WsReceived ping = ws_receive(socket, TEST_IO_TIMEOUT_MS);
        if (ping.error || ping.kind != IRON_WEBSOCKET_PING)
            test->error = ping.error ? ping.error : -10;
        ws_received_release(ping);
        if (!test->error) {
            WsReceived text = ws_receive(socket, TEST_IO_TIMEOUT_MS);
            if (text.error || text.kind != IRON_WEBSOCKET_TEXT)
                test->error = text.error ? text.error : -11;
            else test->text = iron_string_from_cstr(
                iron_string_cstr(&text.data), iron_string_byte_len(&text.data));
            ws_received_release(text);
        }
    } else if (test->mode == 4) {
        for (int i = 0; i < WS_WRITERS; i++) {
            WsReceived message = ws_receive(socket, TEST_IO_TIMEOUT_MS);
            if (message.error != 0 || message.kind != IRON_WEBSOCKET_TEXT) {
                test->error = message.error ? message.error : -20;
                ws_received_release(message);
                break;
            }
            ws_received_release(message);
        }
        if (!test->error) {
            WsReceived close = ws_receive(socket, TEST_IO_TIMEOUT_MS);
            if (close.error != 0 || close.kind != IRON_WEBSOCKET_CLOSE)
                test->error = close.error ? close.error : -21;
            ws_received_release(close);
        }
    } else if (test->mode == 5) {
        WsReceived small_msg = ws_receive(socket, TEST_IO_TIMEOUT_MS);
        if (small_msg.error != 0 || small_msg.kind != IRON_WEBSOCKET_BINARY) {
            test->error = small_msg.error ? small_msg.error : -29;
        } else {
            test->error = Iron_websocket__send_bytes(socket, small_msg.data, TEST_IO_TIMEOUT_MS);
        }
        ws_received_release(small_msg);
        WsReceived message = ws_receive(socket, TEST_IO_TIMEOUT_MS);
        if (message.error != 0 || message.kind != IRON_WEBSOCKET_BINARY) {
            test->error = message.error ? message.error : -30;
        } else {
            test->binary = iron_string_from_cstr(
                iron_string_cstr(&message.data),
                iron_string_byte_len(&message.data));
            test->error = Iron_websocket__send_bytes(socket, message.data, TEST_IO_TIMEOUT_MS);
        }
        ws_received_release(message);
        if (!test->error) {
            WsReceived close = ws_receive(socket, TEST_IO_TIMEOUT_MS);
            if (close.error != 0 || close.kind != IRON_WEBSOCKET_CLOSE)
                test->error = close.error ? close.error : -31;
            ws_received_release(close);
        }
    } else if (test->mode == 9) {
        /* #607: a failed receive fails the connection. The next receive
         * must not read the rest of the bad frame as a frame header. */
        WsReceived bad = ws_receive(socket, TEST_IO_TIMEOUT_MS);
        int64_t first = bad.error;
        ws_received_release(bad);
        bool open_after = Iron_websocket_is_open(socket);
        WsReceived next = ws_receive(socket, TEST_IO_TIMEOUT_MS);
        int64_t second = next.error;
        ws_received_release(next);
        int64_t sent = Iron_websocket__send_text(socket, istr("late"), TEST_IO_TIMEOUT_MS);
        if (first != IRON_WS_ERROR_PROTOCOL) test->error = first ? first : -50;
        else if (open_after) test->error = -51;
        else if (second != IRON_WS_ERROR_FAILED) test->error = second ? second : -52;
        else if (sent != IRON_WS_ERROR_FAILED) test->error = sent ? sent : -53;
    } else if (test->mode == 10) {
        /* #607: no data frame after the close frame (RFC 6455 5.5.1). */
        WsReceived close = ws_receive(socket, TEST_IO_TIMEOUT_MS);
        if (close.error != 0 || close.kind != IRON_WEBSOCKET_CLOSE) {
            test->error = close.error ? close.error : -60;
        } else {
            int64_t sent = Iron_websocket__send_text(socket, istr("late"), TEST_IO_TIMEOUT_MS);
            int64_t ping = Iron_websocket__ping(socket, istr("p"), TEST_IO_TIMEOUT_MS);
            if (Iron_websocket_is_open(socket)) test->error = -61;
            else if (sent != IRON_WS_ERROR_CLOSED_BY_PEER) test->error = sent ? sent : -62;
            else if (ping != IRON_WS_ERROR_CLOSED_BY_PEER) test->error = ping ? ping : -63;
        }
        ws_received_release(close);
    } else if (test->mode == 11) {
        /* #1980: two messages for two receiving threads, then the close. */
        test->error = Iron_websocket__send_text(socket, istr("one"), TEST_IO_TIMEOUT_MS);
        if (!test->error)
            test->error = Iron_websocket__send_text(socket, istr("two"), TEST_IO_TIMEOUT_MS);
        if (!test->error) {
            WsReceived close = ws_receive(socket, TEST_IO_TIMEOUT_MS);
            if (close.error != 0 || close.kind != IRON_WEBSOCKET_CLOSE)
                test->error = close.error ? close.error : -70;
            ws_received_release(close);
        }
    } else if (test->mode == 12) {
        /* #1980: takes what the writers send until the client is gone. */
        for (;;) {
            WsReceived message = ws_receive(socket, TEST_IO_TIMEOUT_MS);
            int64_t error = message.error;
            ws_received_release(message);
            if (error) break;
        }
    } else if (test->mode == 14) {
        /* #1980: reads nothing, so the writers of the client fill the
         * connection and wait in their writes. Holds the connection until
         * the test says so. */
        while (!atomic_load(&test->release)) short_pause(10);
    } else if (test->mode == 15) {
        /* #1980: reads nothing until the test says so, then everything
         * up to the client's close frame. */
        while (!atomic_load(&test->release)) short_pause(10);
        for (;;) {
            WsReceived message = ws_receive(socket, TEST_IO_TIMEOUT_MS);
            int64_t error = message.error;
            int64_t kind = message.kind;
            ws_received_release(message);
            if (error) { test->error = error; break; }
            if (kind == IRON_WEBSOCKET_CLOSE) break;
        }
    } else if (test->mode == 16) {
        /* #1980: the socket under test is this side's. The test closes
         * it from its own thread while this receive is in progress. */
        test->socket = socket;
        atomic_store(&test->ready, 1);
        WsReceived message = ws_receive(socket, TEST_IO_TIMEOUT_MS);
        test->error = message.error;
        ws_received_release(message);
        return NULL;
    } else if (test->mode == 17) {
        /* #3086: the socket under test is this side's; the test sends on
         * it and closes it from threads of its own. */
        test->socket = socket;
        return NULL;
    } else if (test->mode == 7 || test->mode == 13) {
        WsReceived close = ws_receive(socket, TEST_IO_TIMEOUT_MS);
        if (close.error != 0 || close.kind != IRON_WEBSOCKET_CLOSE)
            test->error = close.error ? close.error : -40;
        ws_received_release(close);
    } else {
        WsReceived message = ws_receive(socket, TEST_IO_TIMEOUT_MS);
        test->error = message.error;
        ws_received_release(message);
    }
    Iron_websocket_abort(socket);
    return NULL;
}

typedef struct WriterCase {
    Iron_WebSocket socket;
    int index;
    int64_t error;
} WriterCase;

static void *send_from_writer(void *pointer) {
    WriterCase *writer = (WriterCase *)pointer;
    char payload[64];
    snprintf(payload, sizeof(payload), "writer-%d", writer->index);
    writer->error = Iron_websocket__send_text(writer->socket, istr(payload), TEST_IO_TIMEOUT_MS);
    return NULL;
}

static Iron_HttpServer make_server(int64_t *port) {
    Iron_HttpServer result = Iron_http__listen(istr("127.0.0.1"), 0);
    int64_t result_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, result_error);
    *port = Iron_httpserver__port(result);
    TEST_ASSERT_GREATER_THAN_INT64(0, *port);
    return result;
}

static void start_server_case(WsServerCase *test, WS_THREAD *thread,
                              int mode, int64_t *port) {
    memset(test, 0, sizeof(*test));
    test->server = make_server(port);
    test->mode = mode;
    TEST_ASSERT_EQUAL_INT(0, thread_start(thread, serve_websocket, test));
}

void test_websocket_client_server_text_binary_ping_close(void) {
    int64_t port = 0;
    WsServerCase server;
    WS_THREAD thread;
    start_server_case(&server, &thread, 0, &port);
    char url[128];
    snprintf(url, sizeof(url), "ws://127.0.0.1:%lld/chat?room=iron", (long long)port);
    WsOpened connected = ws_connect(
        istr(url), istr("Authorization: Bearer local-test"), 1024, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, connected.error);
    TEST_ASSERT_TRUE(Iron_websocket_is_open(connected.socket));
    TEST_ASSERT_EQUAL_INT64(0, Iron_websocket__send_text(
        connected.socket, istr("hello websocket"), TEST_IO_TIMEOUT_MS));
    WsReceived text = ws_receive(connected.socket, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, text.error);
    TEST_ASSERT_EQUAL_INT64(IRON_WEBSOCKET_TEXT, text.kind);
    assert_bytes("hello websocket", 15, text.data);

    const uint8_t binary_bytes[] = { 0x00, 0x01, 0x7f, 0x80, 0xfe, 0xff };
    Iron_String outbound_binary = istrn(binary_bytes, sizeof(binary_bytes));
    TEST_ASSERT_EQUAL_INT64(0, Iron_websocket__send_bytes(
        connected.socket, outbound_binary, TEST_IO_TIMEOUT_MS));
    iron_string_release(&outbound_binary);
    WsReceived binary = ws_receive(connected.socket, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, binary.error);
    TEST_ASSERT_EQUAL_INT64(IRON_WEBSOCKET_BINARY, binary.kind);
    assert_bytes(binary_bytes, sizeof(binary_bytes), binary.data);

    TEST_ASSERT_EQUAL_INT64(0, Iron_websocket__ping(
        connected.socket, istr("health"), TEST_IO_TIMEOUT_MS));
    WsReceived pong = ws_receive(connected.socket, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, pong.error);
    TEST_ASSERT_EQUAL_INT64(IRON_WEBSOCKET_PONG, pong.kind);
    assert_bytes("health", 6, pong.data);
    TEST_ASSERT_EQUAL_INT64(0, Iron_websocket__close(
        connected.socket, 1000, istr("done"), TEST_IO_TIMEOUT_MS));

    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    assert_bytes("hello websocket", 15, server.text);
    assert_bytes(binary_bytes, sizeof(binary_bytes), server.binary);
    ws_received_release(text);
    ws_received_release(binary);
    ws_received_release(pong);
    ws_opened_release(connected);
    release_server_case(&server);
    Iron_httpserver_close(server.server);
}

static Iron_TcpSocket raw_send_upgrade(int64_t port, const char *key) {
    Iron_Result_TcpSocket_Error dial = Iron_Net_tcp_dial_result(
        istr("127.0.0.1"), port, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, dial.v1.code);
    char request[512];
    int request_length = snprintf(request, sizeof(request),
        "GET /raw HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n"
        "Connection: keep-alive, Upgrade\r\n"
        "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n", key);
    TEST_ASSERT_GREATER_THAN_INT(0, request_length);
    TEST_ASSERT_LESS_THAN_INT((int)sizeof(request), request_length);
    Iron_Result_Int_Error sent = Iron_net_tcp_send_bytes(
        dial.v0, (const uint8_t *)request, request_length, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, sent.v1.code);
    return dial.v0;
}

static Iron_TcpSocket raw_upgrade(int64_t port) {
    Iron_TcpSocket socket = raw_send_upgrade(
        port, "dGhlIHNhbXBsZSBub25jZQ==");
    char response[512];
    size_t used = 0;
    while (used + 1 < sizeof(response)) {
        Iron_Result_Int_Error read = Iron_net_tcp_recv_bytes(
            socket, (uint8_t *)response + used,
            (int64_t)(sizeof(response) - used - 1), TEST_IO_TIMEOUT_MS);
        TEST_ASSERT_EQUAL_INT64(0, read.v1.code);
        TEST_ASSERT_GREATER_THAN_INT64(0, read.v0);
        used += (size_t)read.v0;
        response[used] = '\0';
        if (strstr(response, "\r\n\r\n")) break;
    }
    TEST_ASSERT_NOT_NULL(strstr(response, "HTTP/1.1 101"));
    TEST_ASSERT_NOT_NULL(strstr(response,
        "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo="));
    return socket;
}

static void raw_send_masked(Iron_TcpSocket socket, uint8_t first,
                            const uint8_t *payload, size_t length,
                            const uint8_t mask[4]) {
    TEST_ASSERT_LESS_OR_EQUAL_size_t(125, length);
    uint8_t frame[2 + 4 + 125];
    frame[0] = first;
    frame[1] = (uint8_t)(0x80 | length);
    memcpy(frame + 2, mask, 4);
    for (size_t i = 0; i < length; i++) frame[6 + i] = payload[i] ^ mask[i & 3];
    Iron_Result_Int_Error sent = Iron_net_tcp_send_bytes(
        socket, frame, (int64_t)(6 + length), TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, sent.v1.code);
    TEST_ASSERT_EQUAL_INT64((int64_t)(6 + length), sent.v0);
}

static void raw_read_exact(Iron_TcpSocket socket, uint8_t *bytes, size_t length) {
    size_t used = 0;
    while (used < length) {
        Iron_Result_Int_Error read = Iron_net_tcp_recv_bytes(
            socket, bytes + used, (int64_t)(length - used), TEST_IO_TIMEOUT_MS);
        TEST_ASSERT_EQUAL_INT64(0, read.v1.code);
        TEST_ASSERT_GREATER_THAN_INT64(0, read.v0);
        used += (size_t)read.v0;
    }
}

void test_websocket_fragmentation_with_interleaved_ping(void) {
    int64_t port = 0;
    WsServerCase server;
    WS_THREAD thread;
    start_server_case(&server, &thread, 1, &port);
    Iron_TcpSocket raw = raw_upgrade(port);
    const uint8_t mask1[4] = { 1, 2, 3, 4 };
    const uint8_t mask2[4] = { 5, 6, 7, 8 };
    const uint8_t mask3[4] = { 9, 10, 11, 12 };
    raw_send_masked(raw, 0x01, (const uint8_t *)"Hel", 3, mask1);
    raw_send_masked(raw, 0x89, (const uint8_t *)"hi", 2, mask2);
    uint8_t pong[4];
    raw_read_exact(raw, pong, sizeof(pong));
    TEST_ASSERT_EQUAL_HEX8(0x8a, pong[0]);
    TEST_ASSERT_EQUAL_HEX8(0x02, pong[1]);
    TEST_ASSERT_EQUAL_MEMORY("hi", pong + 2, 2);
    raw_send_masked(raw, 0x80, (const uint8_t *)"lo", 2, mask3);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    assert_bytes("Hello", 5, server.text);
    release_server_case(&server);
    Iron_tcpsocket_close(raw);
    Iron_httpserver_close(server.server);
}

void test_websocket_rejects_unmasked_client_frame(void) {
    int64_t port = 0;
    WsServerCase server;
    WS_THREAD thread;
    start_server_case(&server, &thread, 2, &port);
    Iron_TcpSocket raw = raw_upgrade(port);
    const uint8_t frame[] = { 0x81, 0x01, 'x' };
    Iron_Result_Int_Error sent = Iron_net_tcp_send_bytes(
        raw, frame, sizeof(frame), TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, sent.v1.code);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_PROTOCOL, server.error);
    release_server_case(&server);
    Iron_tcpsocket_close(raw);
    Iron_httpserver_close(server.server);
}

void test_websocket_enforces_message_limit(void) {
    int64_t port = 0;
    WsServerCase server;
    WS_THREAD thread;
    start_server_case(&server, &thread, 3, &port);
    Iron_TcpSocket raw = raw_upgrade(port);
    const uint8_t mask[4] = { 12, 34, 56, 78 };
    raw_send_masked(raw, 0x82, (const uint8_t *)"123456", 6, mask);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_MESSAGE_TOO_LARGE, server.error);
    release_server_case(&server);
    Iron_tcpsocket_close(raw);
    Iron_httpserver_close(server.server);
}

void test_websocket_rejects_invalid_utf8_text(void) {
    int64_t port = 0;
    WsServerCase server;
    WS_THREAD thread;
    start_server_case(&server, &thread, 6, &port);
    Iron_TcpSocket raw = raw_upgrade(port);
    const uint8_t invalid[] = { 0xc0, 0xaf };
    const uint8_t mask[4] = { 99, 7, 41, 3 };
    raw_send_masked(raw, 0x81, invalid, sizeof(invalid), mask);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_INVALID_UTF8, server.error);
    release_server_case(&server);
    Iron_tcpsocket_close(raw);
    Iron_httpserver_close(server.server);
}

void test_websocket_rejects_handshake_header_override(void) {
    WsOpened result = ws_connect(
        istr("ws://127.0.0.1:1/"), istr("Sec-WebSocket-Key: attacker"),
        1024, 100);
    TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_INVALID_ARGUMENT, result.error);
    ws_opened_release(result);
}

void test_websocket_negotiates_ordered_subprotocols(void) {
    int64_t port = 0;
    WsServerCase server;
    WS_THREAD thread;
    start_server_case(&server, &thread, 7, &port);
    char url[128];
    snprintf(url, sizeof(url), "ws://127.0.0.1:%lld/graphql",
             (long long)port);
    Iron_String requested_items[] = {
        istr("graphql-transport-ws"), istr("graphql-ws")
    };
    Iron_List_Iron_String requested = { .items = requested_items, .count = 2, .capacity = 2 };
    WsOpened connected = ws_connect_with_protocols(
        istr(url), istr(""), requested, 1024, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, connected.error);
    TEST_ASSERT_EQUAL_STRING("graphql-transport-ws",
                             iron_string_cstr(&connected.protocol));
    TEST_ASSERT_EQUAL_INT64(0, Iron_websocket__close(
        connected.socket, 1000, istr("negotiated"), TEST_IO_TIMEOUT_MS));
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    TEST_ASSERT_EQUAL_STRING("graphql-transport-ws",
                             iron_string_cstr(&server.protocol));
    ws_opened_release(connected);
    release_server_case(&server);
    Iron_httpserver_close(server.server);
}

void test_websocket_rejects_unoffered_server_protocol(void) {
    int64_t port = 0;
    WsServerCase server;
    WS_THREAD thread;
    start_server_case(&server, &thread, 8, &port);
    char url[128];
    snprintf(url, sizeof(url), "ws://127.0.0.1:%lld/protocol",
             (long long)port);
    Iron_String requested_items[] = { istr("graphql-transport-ws") };
    Iron_List_Iron_String requested = { .items = requested_items, .count = 1, .capacity = 1 };
    WsOpened connected = ws_connect_with_protocols(
        istr(url), istr(""), requested, 1024, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_NOT_EQUAL(0, connected.error);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_HANDSHAKE, server.error);
    ws_opened_release(connected);
    release_server_case(&server);
    Iron_httpserver_close(server.server);
}

void test_websocket_rejects_invalid_or_duplicate_protocols(void) {
    Iron_String invalid_items[] = { istr("graphql transport") };
    Iron_List_Iron_String invalid = { .items = invalid_items, .count = 1, .capacity = 1 };
    WsOpened bad = ws_connect_with_protocols(
        istr("ws://127.0.0.1:1/"), istr(""), invalid, 1024, 100);
    TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_INVALID_ARGUMENT, bad.error);
    ws_opened_release(bad);

    Iron_String duplicate_items[] = { istr("mqtt"), istr("mqtt") };
    Iron_List_Iron_String duplicate = { .items = duplicate_items, .count = 2, .capacity = 2 };
    bad = ws_connect_with_protocols(
        istr("ws://127.0.0.1:1/"), istr(""), duplicate, 1024, 100);
    TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_INVALID_ARGUMENT, bad.error);
    ws_opened_release(bad);
}

void test_websocket_rejects_noncanonical_client_key(void) {
    int64_t port = 0;
    WsServerCase server;
    WS_THREAD thread;
    start_server_case(&server, &thread, 2, &port);
    Iron_TcpSocket raw = raw_send_upgrade(
        port, "dGhlIHNhbXBsZSBub25jZR==");
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_HANDSHAKE, server.error);
    release_server_case(&server);
    Iron_tcpsocket_close(raw);
    Iron_httpserver_close(server.server);
}

void test_websocket_serializes_concurrent_writers(void) {
    int64_t port = 0;
    WsServerCase server;
    WS_THREAD server_thread;
    start_server_case(&server, &server_thread, 4, &port);
    char url[128];
    snprintf(url, sizeof(url), "ws://127.0.0.1:%lld/concurrent", (long long)port);
    WsOpened connected = ws_connect(
        istr(url), istr(""), 1024, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, connected.error);
    WS_THREAD threads[WS_WRITERS];
    WriterCase writers[WS_WRITERS];
    for (int i = 0; i < WS_WRITERS; i++) {
        writers[i].socket = connected.socket;
        writers[i].index = i;
        writers[i].error = 0;
        TEST_ASSERT_EQUAL_INT(0, thread_start(&threads[i], send_from_writer, &writers[i]));
    }
    for (int i = 0; i < WS_WRITERS; i++) {
        TEST_ASSERT_EQUAL_INT(0, thread_join(threads[i]));
        TEST_ASSERT_EQUAL_INT64(0, writers[i].error);
    }
    TEST_ASSERT_EQUAL_INT64(0, Iron_websocket__close(
        connected.socket, 1000, istr("writers done"), TEST_IO_TIMEOUT_MS));
    TEST_ASSERT_EQUAL_INT(0, thread_join(server_thread));
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    ws_opened_release(connected);
    release_server_case(&server);
    Iron_httpserver_close(server.server);
}

void test_websocket_64_bit_length_binary_roundtrip(void) {
    const size_t payload_length = 65536;
    uint8_t *payload = (uint8_t *)malloc(payload_length);
    TEST_ASSERT_NOT_NULL(payload);
    for (size_t i = 0; i < payload_length; i++) payload[i] = (uint8_t)(i * 31u);
    int64_t port = 0;
    WsServerCase server;
    WS_THREAD thread;
    start_server_case(&server, &thread, 5, &port);
    char url[128];
    snprintf(url, sizeof(url), "ws://127.0.0.1:%lld/large", (long long)port);
    WsOpened connected = ws_connect(
        istr(url), istr(""), 70000, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, connected.error);
    uint8_t medium[126];
    for (size_t i = 0; i < sizeof(medium); i++) medium[i] = (uint8_t)i;
    Iron_String medium_out = istrn(medium, sizeof(medium));
    TEST_ASSERT_EQUAL_INT64(0, Iron_websocket__send_bytes(
        connected.socket, medium_out, TEST_IO_TIMEOUT_MS));
    iron_string_release(&medium_out);
    WsReceived medium_echo = ws_receive(connected.socket, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, medium_echo.error);
    assert_bytes(medium, sizeof(medium), medium_echo.data);
    Iron_String payload_out = istrn(payload, payload_length);
    TEST_ASSERT_EQUAL_INT64(0, Iron_websocket__send_bytes(
        connected.socket, payload_out, TEST_IO_TIMEOUT_MS));
    iron_string_release(&payload_out);
    WsReceived echoed = ws_receive(connected.socket, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, echoed.error);
    TEST_ASSERT_EQUAL_INT64(IRON_WEBSOCKET_BINARY, echoed.kind);
    assert_bytes(payload, payload_length, echoed.data);
    TEST_ASSERT_EQUAL_INT64(0, Iron_websocket__close(
        connected.socket, 1000, istr("large done"), TEST_IO_TIMEOUT_MS));
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    assert_bytes(payload, payload_length, server.binary);
    ws_received_release(medium_echo);
    ws_received_release(echoed);
    ws_opened_release(connected);
    release_server_case(&server);
    Iron_httpserver_close(server.server);
    free(payload);
}

/* #607: close and abort free the session; a later call through the same
 * value is a stale handle, not a read of freed memory. */
void test_websocket_stale_handle_after_close_and_abort(void) {
    for (int use_abort = 0; use_abort < 2; use_abort++) {
        int64_t port = 0;
        WsServerCase server;
        WS_THREAD thread;
        start_server_case(&server, &thread, 7, &port);
        char url[128];
        snprintf(url, sizeof(url), "ws://127.0.0.1:%lld/", (long long)port);
        Iron_String offered[] = { istr("graphql-transport-ws") };
        Iron_List_Iron_String protocols = { .items = offered, .count = 1, .capacity = 1 };
        WsOpened connected = ws_connect_with_protocols(
            istr(url), istr(""), protocols, 1024, TEST_IO_TIMEOUT_MS);
        TEST_ASSERT_EQUAL_INT64(0, connected.error);
        Iron_WebSocket socket = connected.socket;
        TEST_ASSERT_TRUE(Iron_websocket_is_open(socket));
        if (use_abort) {
            TEST_ASSERT_EQUAL_INT64(0, Iron_websocket__send_text(socket, istr("x"), TEST_IO_TIMEOUT_MS));
            Iron_websocket_abort(socket);
        } else {
            TEST_ASSERT_EQUAL_INT64(0, Iron_websocket__close(socket, 1000, istr(""), TEST_IO_TIMEOUT_MS));
        }
        TEST_ASSERT_FALSE(Iron_websocket_is_open(socket));
        TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_CLOSED,
            Iron_websocket__send_text(socket, istr("late"), TEST_IO_TIMEOUT_MS));
        TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_CLOSED,
            Iron_websocket__send_bytes(socket, istr("late"), TEST_IO_TIMEOUT_MS));
        TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_CLOSED,
            Iron_websocket__ping(socket, istr("p"), TEST_IO_TIMEOUT_MS));
        WsReceived late = ws_receive(socket, 100);
        TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_CLOSED, late.error);
        ws_received_release(late);
        TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_CLOSED,
            Iron_websocket__close(socket, 1000, istr(""), 100));
        Iron_websocket_abort(socket);
        TEST_ASSERT_FALSE(Iron_websocket_is_open(socket));
        /* never a handle: closed, not a crash */
        Iron_WebSocket none = { 0 };
        Iron_WebSocket junk = { 0x7fffffff00000001LL };
        TEST_ASSERT_FALSE(Iron_websocket_is_open(none));
        TEST_ASSERT_FALSE(Iron_websocket_is_open(junk));
        TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_CLOSED,
            Iron_websocket__send_text(junk, istr("x"), 100));
        TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
        if (!use_abort) TEST_ASSERT_EQUAL_INT64(0, server.error);
        ws_opened_release(connected);
        release_server_case(&server);
        Iron_httpserver_close(server.server);
    }
}

/* ── #1980: close or abort while another thread is inside a call ───────────
 * A program stops a reader by closing the socket from another task. The
 * session was freed and its descriptor closed under the receive, which
 * went on reading both and returned only at its own deadline. */

typedef struct ReaderCase {
    Iron_WebSocket socket;
    int64_t error;
    int64_t kind;
    char text[16];
} ReaderCase;

static void *receive_one(void *pointer) {
    ReaderCase *reader = (ReaderCase *)pointer;
    WsReceived message = ws_receive(reader->socket, TEST_IO_TIMEOUT_MS);
    reader->error = message.error;
    reader->kind = message.kind;
    size_t length = iron_string_byte_len(&message.data);
    if (length >= sizeof(reader->text)) length = sizeof(reader->text) - 1;
    memcpy(reader->text, iron_string_cstr(&message.data), length);
    reader->text[length] = '\0';
    ws_received_release(message);
    return NULL;
}

/* Lets the other threads get inside their calls. Only a lower bound:
 * a call that had not started by the time of the close finds the socket
 * closed and reports the same thing. */
static void let_calls_start(void) { short_pause(200); }

static Iron_WebSocket connect_to_case(int64_t port, WsOpened *connected) {
    char url[128];
    snprintf(url, sizeof(url), "ws://127.0.0.1:%lld/", (long long)port);
    *connected = ws_connect(istr(url), istr(""), 1024, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, connected->error);
    return connected->socket;
}

/* The receive is woken and fails as closed. Its deadline is the test's
 * limit for a hang, so a receive that is not woken fails the test. */
void test_websocket_abort_wakes_a_receive_in_another_thread(void) {
    int64_t port = 0;
    WsServerCase server;
    WS_THREAD server_thread, reader_thread;
    start_server_case(&server, &server_thread, 6, &port);
    WsOpened connected;
    ReaderCase reader = { connect_to_case(port, &connected), 0, 0, "" };
    TEST_ASSERT_EQUAL_INT(0, thread_start(&reader_thread, receive_one, &reader));
    let_calls_start();
    Iron_websocket_abort(reader.socket);
    TEST_ASSERT_EQUAL_INT(0, thread_join(reader_thread));
    TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_CLOSED, reader.error);
    TEST_ASSERT_FALSE(Iron_websocket_is_open(reader.socket));
    TEST_ASSERT_EQUAL_INT(0, thread_join(server_thread));
    ws_opened_release(connected);
    release_server_case(&server);
    Iron_httpserver_close(server.server);
}

/* close gets the receive out between two frames, then does its
 * handshake on a stream that is still in step: the peer sees the close
 * frame and the close succeeds. */
void test_websocket_close_wakes_a_receive_in_another_thread(void) {
    int64_t port = 0;
    WsServerCase server;
    WS_THREAD server_thread, reader_thread;
    start_server_case(&server, &server_thread, 13, &port);
    WsOpened connected;
    ReaderCase reader = { connect_to_case(port, &connected), 0, 0, "" };
    TEST_ASSERT_EQUAL_INT(0, thread_start(&reader_thread, receive_one, &reader));
    let_calls_start();
    TEST_ASSERT_EQUAL_INT64(0, Iron_websocket__close(
        reader.socket, 1000, istr("done"), TEST_IO_TIMEOUT_MS));
    TEST_ASSERT_EQUAL_INT(0, thread_join(reader_thread));
    TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_CLOSED, reader.error);
    TEST_ASSERT_EQUAL_INT(0, thread_join(server_thread));
    /* The server received the close frame as a message. */
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    ws_opened_release(connected);
    release_server_case(&server);
    Iron_httpserver_close(server.server);
}

/* Two receives on one socket take turns: each gets one whole message. */
void test_websocket_two_receiving_threads_take_turns(void) {
    int64_t port = 0;
    WsServerCase server;
    WS_THREAD server_thread, threads[2];
    start_server_case(&server, &server_thread, 11, &port);
    WsOpened connected;
    Iron_WebSocket socket = connect_to_case(port, &connected);
    ReaderCase readers[2] = { { socket, 0, 0, "" }, { socket, 0, 0, "" } };
    for (int i = 0; i < 2; i++)
        TEST_ASSERT_EQUAL_INT(0, thread_start(&threads[i], receive_one, &readers[i]));
    for (int i = 0; i < 2; i++) {
        TEST_ASSERT_EQUAL_INT(0, thread_join(threads[i]));
        TEST_ASSERT_EQUAL_INT64(0, readers[i].error);
        TEST_ASSERT_EQUAL_INT64(IRON_WEBSOCKET_TEXT, readers[i].kind);
    }
    int first = strcmp(readers[0].text, "one") == 0 ? 0 : 1;
    TEST_ASSERT_EQUAL_STRING("one", readers[first].text);
    TEST_ASSERT_EQUAL_STRING("two", readers[1 - first].text);
    TEST_ASSERT_EQUAL_INT64(0, Iron_websocket__close(
        socket, 1000, istr(""), TEST_IO_TIMEOUT_MS));
    TEST_ASSERT_EQUAL_INT(0, thread_join(server_thread));
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    ws_opened_release(connected);
    release_server_case(&server);
    Iron_httpserver_close(server.server);
}

/* A second receive whose deadline passes while another thread holds the
 * turn leaves the socket as it was. */
void test_websocket_receive_waiting_for_its_turn_times_out_usable(void) {
    int64_t port = 0;
    WsServerCase server;
    WS_THREAD server_thread, reader_thread;
    start_server_case(&server, &server_thread, 6, &port);
    WsOpened connected;
    ReaderCase reader = { connect_to_case(port, &connected), 0, 0, "" };
    TEST_ASSERT_EQUAL_INT(0, thread_start(&reader_thread, receive_one, &reader));
    /* Whichever of the two has the turn, the server sends nothing: this
     * receive ends at its deadline with the socket usable. */
    WsReceived second = ws_receive(reader.socket, 300);
    TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_TIMED_OUT, second.error);
    TEST_ASSERT_TRUE(second.flag);
    ws_received_release(second);
    TEST_ASSERT_TRUE(Iron_websocket_is_open(reader.socket));
    Iron_websocket_abort(reader.socket);
    TEST_ASSERT_EQUAL_INT(0, thread_join(reader_thread));
    TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_CLOSED, reader.error);
    TEST_ASSERT_EQUAL_INT(0, thread_join(server_thread));
    ws_opened_release(connected);
    release_server_case(&server);
    Iron_httpserver_close(server.server);
}

static void *send_until_closed(void *pointer) {
    WriterCase *writer = (WriterCase *)pointer;
    char payload[512];
    memset(payload, 'a' + writer->index % 26, sizeof(payload));
    Iron_String data = istrn(payload, sizeof(payload));
    do {
        writer->error = Iron_websocket__send_bytes(
            writer->socket, data, TEST_IO_TIMEOUT_MS);
    } while (writer->error == 0);
    iron_string_release(&data);
    return NULL;
}

/* Senders, a receiver and is_open in other threads while the socket is
 * aborted or closed: every call ends, and ends as closed. */
void test_websocket_calls_in_other_threads_end_as_closed(void) {
    enum { SENDERS = 6 };
    for (int use_abort = 0; use_abort < 2; use_abort++) {
        int64_t port = 0;
        WsServerCase server;
        WS_THREAD server_thread, reader_thread, threads[SENDERS];
        start_server_case(&server, &server_thread, 12, &port);
        WsOpened connected;
        Iron_WebSocket socket = connect_to_case(port, &connected);
        ReaderCase reader = { socket, 0, 0, "" };
        WriterCase writers[SENDERS];
        TEST_ASSERT_EQUAL_INT(0, thread_start(&reader_thread, receive_one, &reader));
        for (int i = 0; i < SENDERS; i++) {
            writers[i].socket = socket;
            writers[i].index = i;
            writers[i].error = 0;
            TEST_ASSERT_EQUAL_INT(0, thread_start(&threads[i], send_until_closed, &writers[i]));
        }
        let_calls_start();
        if (use_abort) Iron_websocket_abort(socket);
        else TEST_ASSERT_EQUAL_INT64(0, Iron_websocket__close(
            socket, 1000, istr(""), TEST_IO_TIMEOUT_MS));
        TEST_ASSERT_FALSE(Iron_websocket_is_open(socket));
        for (int i = 0; i < SENDERS; i++) {
            TEST_ASSERT_EQUAL_INT(0, thread_join(threads[i]));
            TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_CLOSED, writers[i].error);
        }
        TEST_ASSERT_EQUAL_INT(0, thread_join(reader_thread));
        TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_CLOSED, reader.error);
        TEST_ASSERT_EQUAL_INT(0, thread_join(server_thread));
        ws_opened_release(connected);
        release_server_case(&server);
        Iron_httpserver_close(server.server);
    }
}

/* Writers that wait in a write, because the peer reads nothing, are
 * woken by an abort and fail as closed. Their deadline is the test's
 * limit for a hang. */
void test_websocket_abort_wakes_writers_waiting_in_a_write(void) {
    enum { SENDERS = 4 };
    int64_t port = 0;
    WsServerCase server;
    WS_THREAD server_thread, threads[SENDERS];
    start_server_case(&server, &server_thread, 14, &port);
    WsOpened connected;
    Iron_WebSocket socket = connect_to_case(port, &connected);
    WriterCase writers[SENDERS];
    for (int i = 0; i < SENDERS; i++) {
        writers[i].socket = socket;
        writers[i].index = i;
        writers[i].error = 0;
        TEST_ASSERT_EQUAL_INT(0, thread_start(&threads[i], send_until_closed, &writers[i]));
    }
    let_calls_start();
    Iron_websocket_abort(socket);
    for (int i = 0; i < SENDERS; i++) {
        TEST_ASSERT_EQUAL_INT(0, thread_join(threads[i]));
        TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_CLOSED, writers[i].error);
    }
    atomic_store(&server.release, 1);
    TEST_ASSERT_EQUAL_INT(0, thread_join(server_thread));
    ws_opened_release(connected);
    release_server_case(&server);
    Iron_httpserver_close(server.server);
}

static atomic_long empty_frames_sent;

static void *send_empty_until_closed(void *pointer) {
    WriterCase *writer = (WriterCase *)pointer;
    do {
        writer->error = Iron_websocket__send_bytes(
            writer->socket, istr(""), TEST_IO_TIMEOUT_MS);
        if (writer->error == 0) atomic_fetch_add(&empty_frames_sent, 1);
    } while (writer->error == 0);
    return NULL;
}

typedef struct CloserCase {
    Iron_WebSocket socket;
    int64_t timeout;
    int64_t error;
} CloserCase;

static void *close_from_thread(void *pointer) {
    CloserCase *closer = (CloserCase *)pointer;
    closer->error = Iron_websocket__close(
        closer->socket, 1000, istr("done"), closer->timeout);
    return NULL;
}

/* Writers that wait in a write, because the peer reads nothing, are
 * stopped by a close and fail as closed. A send stopped before any byte
 * of its frame went out leaves the stream in step: the close frame
 * follows whole frames, the peer answers it and close succeeds. The
 * system may take part of a frame when the connection fills up: that
 * writer finishes it once the peer reads (#3086), so close succeeds
 * then as well. */
void test_websocket_close_stops_waiting_writers_and_still_closes(void) {
    enum { SENDERS = 3 };
    int64_t port = 0;
    WsServerCase server;
    WS_THREAD server_thread, closer_thread, threads[SENDERS];
    start_server_case(&server, &server_thread, 15, &port);
    WsOpened connected;
    Iron_WebSocket socket = connect_to_case(port, &connected);
    WriterCase writers[SENDERS];
    atomic_store(&empty_frames_sent, 0);
    for (int i = 0; i < SENDERS; i++) {
        writers[i].socket = socket;
        writers[i].index = i;
        writers[i].error = 0;
        TEST_ASSERT_EQUAL_INT(0, thread_start(&threads[i], send_empty_until_closed, &writers[i]));
    }
    /* Until no frame went out for a while: the writers wait. */
    long sent = -1;
    for (int still = 0; still < 15; ) {
        short_pause(20);
        long now = atomic_load(&empty_frames_sent);
        still = now == sent ? still + 1 : 0;
        sent = now;
    }
    CloserCase closer = { socket, TEST_IO_TIMEOUT_MS, 0 };
    TEST_ASSERT_EQUAL_INT(0, thread_start(&closer_thread, close_from_thread, &closer));
    let_calls_start();
    atomic_store(&server.release, 1);
    TEST_ASSERT_EQUAL_INT(0, thread_join(closer_thread));
    for (int i = 0; i < SENDERS; i++) {
        TEST_ASSERT_EQUAL_INT(0, thread_join(threads[i]));
        TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_CLOSED, writers[i].error);
    }
    TEST_ASSERT_EQUAL_INT(0, thread_join(server_thread));
    TEST_ASSERT_EQUAL_INT64(0, closer.error);
    /* The peer received the close frame after whole frames only. */
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    ws_opened_release(connected);
    release_server_case(&server);
    Iron_httpserver_close(server.server);
}

enum { WS_LARGE_FRAME = 32 * 1024 * 1024 };

typedef struct LargeSend {
    Iron_WebSocket socket;
    int64_t error;
} LargeSend;

static void *send_large_frame(void *pointer) {
    LargeSend *send = (LargeSend *)pointer;
    char *payload = (char *)malloc(WS_LARGE_FRAME);
    if (!payload) { send->error = -1; return NULL; }
    memset(payload, 'p', WS_LARGE_FRAME);
    Iron_String data = istrn(payload, WS_LARGE_FRAME);
    free(payload);
    send->error = Iron_websocket__send_bytes(send->socket, data, TEST_IO_TIMEOUT_MS);
    iron_string_release(&data);
    return NULL;
}

/* #3086: close while a send in another thread has part of its frame out,
 * which is certain here: the peer has read the frame's header, and the
 * frame is larger than what the system holds for a connection. When the
 * peer reads on, the send finishes and succeeds, the close frame follows
 * a whole frame and close succeeds. It used to cut the frame after a
 * tenth of a second and to report a failed connection. When the peer
 * reads nothing more, close cuts the connection at its own time limit. */
void test_websocket_close_lets_a_send_finish_its_frame(void) {
    for (int stalled = 0; stalled < 2; stalled++) {
        int64_t port = 0;
        WsServerCase server;
        WS_THREAD server_thread, sender_thread, closer_thread;
        start_server_case(&server, &server_thread, 17, &port);
        Iron_TcpSocket raw = raw_upgrade(port);
        TEST_ASSERT_EQUAL_INT(0, thread_join(server_thread));
        TEST_ASSERT_EQUAL_INT64(0, server.error);
        LargeSend sender = { server.socket, 0 };
        TEST_ASSERT_EQUAL_INT(0, thread_start(&sender_thread, send_large_frame, &sender));
        uint8_t header[10];
        raw_read_exact(raw, header, sizeof(header));
        TEST_ASSERT_EQUAL_HEX8(0x82, header[0]);
        TEST_ASSERT_EQUAL_HEX8(127, header[1]);
        CloserCase closer = { server.socket, stalled ? 400 : TEST_IO_TIMEOUT_MS, 0 };
        TEST_ASSERT_EQUAL_INT(0, thread_start(&closer_thread, close_from_thread, &closer));
        while (Iron_websocket_is_open(server.socket)) short_pause(5);
        if (stalled) {
            TEST_ASSERT_EQUAL_INT(0, thread_join(closer_thread));
            TEST_ASSERT_EQUAL_INT(0, thread_join(sender_thread));
            TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_TIMED_OUT, closer.error);
            TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_CLOSED, sender.error);
        } else {
            /* Longer than a send waits before it looks for a close. */
            short_pause(350);
            uint8_t *rest = (uint8_t *)malloc(WS_LARGE_FRAME);
            TEST_ASSERT_NOT_NULL(rest);
            raw_read_exact(raw, rest, WS_LARGE_FRAME);
            TEST_ASSERT_EQUAL_HEX8('p', rest[0]);
            TEST_ASSERT_EQUAL_HEX8('p', rest[WS_LARGE_FRAME - 1]);
            free(rest);
            uint8_t close[8];
            const uint8_t expected[8] = { 0x88, 6, 0x03, 0xe8, 'd', 'o', 'n', 'e' };
            raw_read_exact(raw, close, sizeof(close));
            TEST_ASSERT_EQUAL_MEMORY(expected, close, sizeof(close));
            const uint8_t mask[4] = { 1, 2, 3, 4 };
            raw_send_masked(raw, 0x88, expected + 2, 2, mask);
            TEST_ASSERT_EQUAL_INT(0, thread_join(closer_thread));
            TEST_ASSERT_EQUAL_INT(0, thread_join(sender_thread));
            TEST_ASSERT_EQUAL_INT64(0, sender.error);
            TEST_ASSERT_EQUAL_INT64(0, closer.error);
        }
        Iron_tcpsocket_close(raw);
        release_server_case(&server);
        Iron_httpserver_close(server.server);
    }
}

typedef struct TrickleCase {
    Iron_TcpSocket raw;
    int trickle;    /* 0: part of a frame, then nothing */
} TrickleCase;

/* The start of a masked binary frame of 1000 bytes, then nothing, or
 * the rest a byte at a time until the connection is gone. */
static void *send_part_of_a_frame(void *pointer) {
    TrickleCase *test = (TrickleCase *)pointer;
    const uint8_t head[] = { 0x82, 0x80 | 126, 1000 >> 8, 1000 & 0xff,
                             1, 2, 3, 4, 'a', 'b', 'c' };
    Iron_Result_Int_Error sent = Iron_net_tcp_send_bytes(
        test->raw, head, sizeof(head), TEST_IO_TIMEOUT_MS);
    for (int i = 0; test->trickle && sent.v1.code == 0 && i < 900; i++) {
        short_pause(10);
        sent = Iron_net_tcp_send_bytes(
            test->raw, (const uint8_t *)"x", 1, TEST_IO_TIMEOUT_MS);
    }
    return NULL;
}

/* close while a receive in another thread is inside a frame. The
 * receive fails as closed and close returns within its own time limit,
 * not the receive's: at once when the frame has stalled (the stream is
 * out of step, so there is no handshake: Failed), at its deadline when
 * bytes keep arriving (the connection is cut: TimedOut). Which of the
 * two a run sees depends on how the threads are scheduled; that close
 * returns, and the receive with it, does not. */
void test_websocket_close_is_bounded_under_a_receive_inside_a_frame(void) {
    for (int trickle = 0; trickle < 2; trickle++) {
        int64_t port = 0;
        WsServerCase server;
        WS_THREAD server_thread, peer_thread;
        start_server_case(&server, &server_thread, 16, &port);
        TrickleCase peer = { raw_upgrade(port), trickle };
        while (!atomic_load(&server.ready)) short_pause(10);
        TEST_ASSERT_EQUAL_INT(0, thread_start(&peer_thread, send_part_of_a_frame, &peer));
        let_calls_start();
        int64_t closed = Iron_websocket__close(server.socket, 1000, istr(""), 400);
        TEST_ASSERT_TRUE(closed == IRON_WS_ERROR_FAILED ||
                         closed == IRON_WS_ERROR_TIMED_OUT);
        TEST_MESSAGE(closed == IRON_WS_ERROR_TIMED_OUT
            ? (trickle ? "close under a frame that keeps arriving: cut at the deadline"
                       : "close under a stalled frame: cut at the deadline")
            : (trickle ? "close under a frame that keeps arriving: the receive left at a stall"
                       : "close under a stalled frame: the receive left at once"));
        TEST_ASSERT_EQUAL_INT(0, thread_join(server_thread));
        TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_CLOSED, server.error);
        TEST_ASSERT_FALSE(Iron_websocket_is_open(server.socket));
        TEST_ASSERT_EQUAL_INT(0, thread_join(peer_thread));
        Iron_tcpsocket_close(peer.raw);
        release_server_case(&server);
        Iron_httpserver_close(server.server);
    }
}

void test_websocket_failed_receive_fails_the_connection(void) {
    int64_t port = 0;
    WsServerCase server;
    WS_THREAD thread;
    start_server_case(&server, &thread, 9, &port);
    Iron_TcpSocket raw = raw_upgrade(port);
    /* an unmasked frame whose payload reads as a valid masked text frame:
     * read from the middle, it would be accepted as a message */
    const uint8_t frame[] = { 0x82, 0x07, 0x81, 0x81, 0, 0, 0, 0, 'x' };
    Iron_Result_Int_Error sent = Iron_net_tcp_send_bytes(
        raw, frame, sizeof(frame), TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, sent.v1.code);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    release_server_case(&server);
    Iron_tcpsocket_close(raw);
    Iron_httpserver_close(server.server);
}

void test_websocket_sends_nothing_after_close_frame(void) {
    int64_t port = 0;
    WsServerCase server;
    WS_THREAD thread;
    start_server_case(&server, &thread, 10, &port);
    Iron_TcpSocket raw = raw_upgrade(port);
    const uint8_t code[2] = { 0x03, 0xe8 };
    const uint8_t mask[4] = { 4, 3, 2, 1 };
    raw_send_masked(raw, 0x88, code, sizeof(code), mask);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    release_server_case(&server);
    Iron_tcpsocket_close(raw);
    Iron_httpserver_close(server.server);
}

/* #607: the last byte of a custom header line is validated too. */
void test_websocket_rejects_control_byte_ending_a_header(void) {
    const char bad[] = { 'X', ':', ' ', 'a', 0x01 };
    Iron_String headers = istrn(bad, sizeof(bad));
    WsOpened result = ws_connect(
        istr("ws://127.0.0.1:1/"), headers, 1024, 100);
    TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_INVALID_ARGUMENT, result.error);
    ws_opened_release(result);
    iron_string_release(&headers);
}

/* A server that reads the upgrade request and answers with `answer`,
 * byte for byte. */
typedef struct RawAnswerCase {
    Iron_HttpServer server;
    const char *answer;
    int64_t error;
} RawAnswerCase;

static void *serve_raw_answer(void *pointer) {
    RawAnswerCase *test = (RawAnswerCase *)pointer;
    Iron_HttpConnection accepted = Iron_httpserver__accept(test->server, TEST_IO_TIMEOUT_MS);
    if (iron_http_last_code() != 0) {
        test->error = iron_http_last_code();
        return NULL;
    }
    Iron_HttpRequest request = Iron_httpconnection__read_request(
        accepted, 16384, 1024, TEST_IO_TIMEOUT_MS);
    test->error = iron_http_last_code();
    Iron_httprequest_dispose(request);
    Iron_TcpSocket raw = { accepted.fd, 0 };
    Iron_Result_Int_Error sent = Iron_net_tcp_send_bytes(
        raw, (const uint8_t *)test->answer, (int64_t)strlen(test->answer), TEST_IO_TIMEOUT_MS);
    if (!test->error) test->error = sent.v1.code;
    Iron_httpconnection_close(accepted);
    return NULL;
}

static void assert_refused(const char *answer, int64_t status, const char *what) {
    int64_t port = 0;
    RawAnswerCase server = { make_server(&port), answer, 0 };
    WS_THREAD thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(&thread, serve_raw_answer, &server));
    char url[128];
    snprintf(url, sizeof(url), "ws://127.0.0.1:%lld/", (long long)port);
    WsOpened connected = ws_connect(istr(url), istr(""), 1024, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_HANDSHAKE, connected.error);
    TEST_ASSERT_EQUAL_INT64(0, connected.socket.handle);
    TEST_ASSERT_EQUAL_INT64(status, connected.number);
    assert_bytes(what, strlen(what), connected.text);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    ws_opened_release(connected);
    Iron_httpserver_close(server.server);
}

/* #1882: an answer that is a status line and nothing else. Its header
 * block is empty; the length of that block used to be computed as
 * (size_t)-1, and the search for Sec-WebSocket-Protocol read past the end
 * of the response buffer until it left mapped memory. */
void test_websocket_answer_without_header_lines(void) {
    assert_refused("HTTP/1.1 200 OK\r\n\r\n", 200, "status");
    assert_refused("HTTP/1.1 101 Switching Protocols\r\n\r\n", 101, "upgrade");
    assert_refused("nonsense\r\n\r\n", 0, "status");
    assert_refused("\r\n\r\n", 0, "status");
}

/* #1882: a refused handshake says what the answer was and what was wrong. */
void test_websocket_handshake_refusal_keeps_status_and_cause(void) {
    assert_refused("HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n", 403, "status");
    assert_refused("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                   "Connection: Upgrade\r\n"
                   "Sec-WebSocket-Accept: AAAAAAAAAAAAAAAAAAAAAAAAAAA=\r\n\r\n", 101, "accept");
    assert_refused("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                   "Bad Header Line\r\n\r\n", 101, "headers");
}

/* #1882: close reports an argument it cannot use and closes all the same;
 * before, nothing was closed and the socket stayed registered. */
void test_websocket_close_with_a_bad_argument_still_closes(void) {
    int64_t port = 0;
    WsServerCase server;
    WS_THREAD thread;
    start_server_case(&server, &thread, 2, &port);
    char url[128];
    snprintf(url, sizeof(url), "ws://127.0.0.1:%lld/", (long long)port);
    WsOpened connected = ws_connect(istr(url), istr(""), 1024, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, connected.error);
    TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_INVALID_ARGUMENT,
        Iron_websocket__close(connected.socket, 1006, istr(""), TEST_IO_TIMEOUT_MS));
    Iron_String name = Iron_websocket__error_text();
    assert_bytes("code", 4, name);
    iron_string_release(&name);
    TEST_ASSERT_FALSE(Iron_websocket_is_open(connected.socket));
    TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_CLOSED,
        Iron_websocket__send_text(connected.socket, istr("late"), TEST_IO_TIMEOUT_MS));
    /* The server's receive ends because the transport was closed: no
     * close frame was sent, so it is the end of the stream. */
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_TRANSPORT, server.error);
    ws_opened_release(connected);
    release_server_case(&server);
    Iron_httpserver_close(server.server);
}

/* #1912: the host of the URL is a string of its own while the connection
 * is made, and was never released (a host too long to be stored inside
 * the string value leaked on every connect, reached or not). Checked by
 * the LeakSanitizer run of this test. */
void test_websocket_connect_releases_the_host(void) {
    for (int i = 0; i < 3; i++) {
        WsOpened connected = ws_connect(
            istr("ws://a-host-name-long-enough-to-live-on-the-heap.invalid/"),
            istr(""), 1024, TEST_IO_TIMEOUT_MS);
        TEST_ASSERT_EQUAL_INT64(IRON_WS_ERROR_CONNECT, connected.error);
        TEST_ASSERT_EQUAL_INT64(0, connected.socket.handle);
        ws_opened_release(connected);
    }
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_websocket_client_server_text_binary_ping_close);
    RUN_TEST(test_websocket_fragmentation_with_interleaved_ping);
    RUN_TEST(test_websocket_rejects_unmasked_client_frame);
    RUN_TEST(test_websocket_enforces_message_limit);
    RUN_TEST(test_websocket_rejects_invalid_utf8_text);
    RUN_TEST(test_websocket_rejects_handshake_header_override);
    RUN_TEST(test_websocket_negotiates_ordered_subprotocols);
    RUN_TEST(test_websocket_rejects_unoffered_server_protocol);
    RUN_TEST(test_websocket_rejects_invalid_or_duplicate_protocols);
    RUN_TEST(test_websocket_rejects_noncanonical_client_key);
    RUN_TEST(test_websocket_serializes_concurrent_writers);
    RUN_TEST(test_websocket_64_bit_length_binary_roundtrip);
    RUN_TEST(test_websocket_stale_handle_after_close_and_abort);
    RUN_TEST(test_websocket_abort_wakes_a_receive_in_another_thread);
    RUN_TEST(test_websocket_close_wakes_a_receive_in_another_thread);
    RUN_TEST(test_websocket_two_receiving_threads_take_turns);
    RUN_TEST(test_websocket_receive_waiting_for_its_turn_times_out_usable);
    RUN_TEST(test_websocket_calls_in_other_threads_end_as_closed);
    RUN_TEST(test_websocket_abort_wakes_writers_waiting_in_a_write);
    RUN_TEST(test_websocket_close_stops_waiting_writers_and_still_closes);
    RUN_TEST(test_websocket_close_lets_a_send_finish_its_frame);
    RUN_TEST(test_websocket_close_is_bounded_under_a_receive_inside_a_frame);
    RUN_TEST(test_websocket_failed_receive_fails_the_connection);
    RUN_TEST(test_websocket_sends_nothing_after_close_frame);
    RUN_TEST(test_websocket_rejects_control_byte_ending_a_header);
    RUN_TEST(test_websocket_answer_without_header_lines);
    RUN_TEST(test_websocket_handshake_refusal_keeps_status_and_cause);
    RUN_TEST(test_websocket_close_with_a_bad_argument_still_closes);
    RUN_TEST(test_websocket_connect_releases_the_host);
    return UNITY_END();
}
