/* What the http and websocket modules ask of the system for a message
 * (#1948): the connections send at once, and a WebSocket frame is one
 * write. Times are not looked at: the calls are.
 *
 * The program defines `send` itself, so the library's calls come here. It
 * is POSIX only for that reason. */
#include "unity.h"
#include "support/nodelay_test.h"
#include "support/posix_test.h"
#include "support/test_timeouts.h"
#include "support/websocket_test.h"
#include "runtime/iron_runtime.h"
#include "stdlib/iron_http.h"
#include "stdlib/iron_net.h"
#include "stdlib/iron_websocket.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

/* The sends of this thread since the count was cleared. */
static _Thread_local int sends;
static _Thread_local int send_fd;
static _Thread_local size_t first_send;

ssize_t send(int fd, const void *bytes, size_t length, int flags) {
    if (sends++ == 0) first_send = length;
    send_fd = fd;
    return sendto(fd, bytes, length, flags, NULL, 0);
}

void setUp(void) { iron_runtime_init(0, NULL); }
void tearDown(void) { iron_runtime_shutdown(); }

static Iron_String istr(const char *text) {
    return iron_string_from_literal(text, strlen(text));
}

typedef struct FrameCase {
    size_t payload;
    size_t server_header;   /* a client's has 4 more bytes, the mask */
    bool   counted;         /* small enough that the system takes it whole */
} FrameCase;

static const FrameCase frame_cases[] = {
    { 0, 2, true }, { 5, 2, true }, { 125, 2, true }, { 126, 4, true },
    { 4080, 4, true }, { 4096, 4, true }, { 9000, 4, true }, { 60000, 4, false },
};
enum { FRAME_CASES = sizeof(frame_cases) / sizeof(frame_cases[0]) };

typedef struct Peer {
    Iron_HttpServer server;
    char problem[160];
} Peer;

static Iron_String frame_text(size_t length) {
    char *bytes = (char *)malloc(length + 1);
    for (size_t i = 0; i < length; i++) bytes[i] = (char)('a' + i % 23);
    Iron_String text = iron_string_from_cstr(bytes, length);
    free(bytes);
    return text;
}

/* Sends one frame of each size and says what was wrong, "" for nothing. */
static void send_frames(Iron_WebSocket socket, size_t mask, char *problem, size_t cap) {
    for (int i = 0; i < FRAME_CASES && problem[0] == '\0'; i++) {
        const FrameCase *c = &frame_cases[i];
        Iron_String text = frame_text(c->payload);
        sends = 0;
        int64_t error = Iron_websocket__send_text(socket, text, TEST_IO_TIMEOUT_MS);
        int count = sends;
        iron_string_release(&text);
        size_t whole = c->server_header + mask + c->payload;
        if (error != 0)
            snprintf(problem, cap, "a frame of %zu bytes: error %lld", c->payload, (long long)error);
        else if (first_send != whole)
            snprintf(problem, cap, "a frame of %zu bytes: the first write has %zu of %zu",
                     c->payload, first_send, whole);
        else if (c->counted && count != 1)
            snprintf(problem, cap, "a frame of %zu bytes: %d writes", c->payload, count);
        else if (!socket_sends_at_once(send_fd))
            snprintf(problem, cap, "the connection has no TCP_NODELAY");
    }
}

static void receive_frames(Iron_WebSocket socket, char *problem, size_t cap) {
    for (int i = 0; i < FRAME_CASES && problem[0] == '\0'; i++) {
        WsReceived got = ws_receive(socket, TEST_IO_TIMEOUT_MS);
        Iron_String want = frame_text(frame_cases[i].payload);
        if (got.error != 0)
            snprintf(problem, cap, "receive %d: error %lld", i, (long long)got.error);
        else if (iron_string_byte_len(&got.data) != iron_string_byte_len(&want) ||
                 memcmp(iron_string_cstr(&got.data), iron_string_cstr(&want),
                        iron_string_byte_len(&want)) != 0)
            snprintf(problem, cap, "receive %d: another text", i);
        iron_string_release(&want);
        ws_received_release(got);
    }
}

static void *serve(void *pointer) {
    Peer *peer = (Peer *)pointer;
    Iron_HttpConnection accepted = Iron_httpserver__accept(peer->server, TEST_IO_TIMEOUT_MS);
    if (iron_http_last_code() != 0) {
        snprintf(peer->problem, sizeof(peer->problem), "accept failed");
        return NULL;
    }
    if (!socket_sends_at_once(accepted.fd))
        snprintf(peer->problem, sizeof(peer->problem), "HttpServer.accept: no TCP_NODELAY");
    Iron_HttpRequest request = Iron_httpconnection__read_request(
        accepted, 16384, 1024, TEST_IO_TIMEOUT_MS);
    WsOpened up = ws_upgrade(accepted, request, istr(""), 100000, TEST_IO_TIMEOUT_MS);
    Iron_httprequest_dispose(request);
    if (up.error != 0) {
        snprintf(peer->problem, sizeof(peer->problem), "upgrade: error %lld", (long long)up.error);
        Iron_httpconnection_close(accepted);
    } else {
        receive_frames(up.socket, peer->problem, sizeof(peer->problem));
        send_frames(up.socket, 0, peer->problem, sizeof(peer->problem));
        Iron_websocket_abort(up.socket);
    }
    ws_opened_release(up);
    return NULL;
}

void test_a_websocket_frame_is_one_write(void) {
    Peer peer = { Iron_http__listen(istr("127.0.0.1"), 0), "" };
    TEST_ASSERT_EQUAL_INT64(0, iron_http_last_code());
    pthread_t thread;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&thread, NULL, serve, &peer));
    char url[64];
    snprintf(url, sizeof(url), "ws://127.0.0.1:%lld/", (long long)Iron_httpserver__port(peer.server));
    WsOpened client = ws_connect(istr(url), istr(""), 100000, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, client.error);
    char problem[160] = "";
    send_frames(client.socket, 4, problem, sizeof(problem));
    if (problem[0] == '\0') receive_frames(client.socket, problem, sizeof(problem));
    Iron_websocket_abort(client.socket);
    ws_opened_release(client);
    pthread_join(thread, NULL);
    Iron_httpserver_close(peer.server);
    TEST_ASSERT_EQUAL_STRING_MESSAGE("", peer.problem, "server");
    TEST_ASSERT_EQUAL_STRING_MESSAGE("", problem, "client");
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_a_websocket_frame_is_one_write);
    return UNITY_END();
}
