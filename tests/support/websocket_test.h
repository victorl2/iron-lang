#ifndef IRON_TEST_WEBSOCKET_H
#define IRON_TEST_WEBSOCKET_H

/* What the C tests use of the websocket module: the functions
 * websocket.iron wraps, with the thread's last error read into a record
 * the way the Iron wrappers read it into a Result. `error` is the
 * IRON_WS_ERROR_* kind, 0 for success. */

#include "stdlib/iron_websocket.h"

typedef struct WsOpened {
    Iron_WebSocket socket;
    int64_t error;
    int64_t number;
    Iron_String text;
    Iron_String protocol;
} WsOpened;

typedef struct WsReceived {
    int64_t error;
    int64_t number;
    int64_t extra;
    bool flag;
    Iron_String text;
    int64_t kind;
    int64_t close_code;
    Iron_String data;
} WsReceived;

static inline WsOpened ws_opened(Iron_WebSocket socket) {
    WsOpened out;
    out.socket = socket;
    out.error = Iron_websocket__error_kind();
    out.number = Iron_websocket__error_number();
    out.text = Iron_websocket__error_text();
    out.protocol = Iron_websocket_protocol(socket);
    return out;
}

static inline void ws_opened_release(WsOpened opened) {
    iron_string_release(&opened.text);
    iron_string_release(&opened.protocol);
}

static inline WsOpened ws_connect(Iron_String url, Iron_String headers,
                                  int64_t max_message_bytes, int64_t timeout) {
    Iron_List_Iron_String none = {0};
    return ws_opened(Iron_websocket__connect(
        url, headers, iron_string_from_literal("", 0), IRON_WEBSOCKET_VERIFY,
        none, max_message_bytes, timeout));
}

static inline WsOpened ws_connect_with_protocols(
    Iron_String url, Iron_String headers, Iron_List_Iron_String protocols,
    int64_t max_message_bytes, int64_t timeout) {
    return ws_opened(Iron_websocket__connect(
        url, headers, iron_string_from_literal("", 0), IRON_WEBSOCKET_VERIFY,
        protocols, max_message_bytes, timeout));
}

static inline WsOpened ws_connect_with_ca(Iron_String url, Iron_String headers,
                                          Iron_String ca_file,
                                          int64_t max_message_bytes,
                                          int64_t timeout) {
    Iron_List_Iron_String none = {0};
    return ws_opened(Iron_websocket__connect(
        url, headers, ca_file, IRON_WEBSOCKET_VERIFY, none,
        max_message_bytes, timeout));
}

static inline WsOpened ws_upgrade(Iron_HttpConnection connection,
                                  Iron_HttpRequest request, Iron_String protocol,
                                  int64_t max_message_bytes, int64_t timeout) {
    return ws_opened(Iron_httpconnection__upgrade_websocket(
        connection, request, protocol, max_message_bytes, timeout));
}

static inline WsOpened ws_upgrade_tls(Iron_HttpsConnection connection,
                                      Iron_HttpRequest request, Iron_String protocol,
                                      int64_t max_message_bytes, int64_t timeout) {
    return ws_opened(Iron_httpsconnection__upgrade_websocket(
        connection, request, protocol, max_message_bytes, timeout));
}

static inline WsReceived ws_receive(Iron_WebSocket socket, int64_t timeout) {
    WsReceived out;
    out.data = Iron_websocket__receive(socket, timeout);
    out.error = Iron_websocket__error_kind();
    out.number = Iron_websocket__error_number();
    out.extra = Iron_websocket__error_extra();
    out.flag = Iron_websocket__error_flag();
    out.text = Iron_websocket__error_text();
    out.kind = Iron_websocket__received_kind();
    out.close_code = Iron_websocket__received_code();
    return out;
}

static inline void ws_received_release(WsReceived received) {
    iron_string_release(&received.data);
    iron_string_release(&received.text);
}

#endif
