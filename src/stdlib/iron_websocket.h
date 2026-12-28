#ifndef IRON_WEBSOCKET_H
#define IRON_WEBSOCKET_H

#include <stdbool.h>
#include <stdint.h>

#include "iron_http.h"

/* Layout-compatible with src/stdlib/websocket.iron. The handle names a
 * registration of the session, not its memory. A successful HTTP upgrade
 * transfers ownership of the connection to the returned WebSocket. */
typedef struct Iron_WebSocket { int64_t handle; } Iron_WebSocket;

/* ── How failure is reported (#1882) ─────────────────────────────────────
 *
 * websocket.iron gives each operation as a function that returns
 * Result[T, WebSocketError]. The functions below are its private side
 * (`WebSocket._connect` is Iron_websocket__connect, and so on): each
 * answers with the value alone (a socket with handle 0, 0 for done, the
 * data of a message) and leaves the cause of a failure in the thread's
 * last WebSocket error, which the Iron wrapper reads at once and turns
 * into the enum. The C tests read the same record.
 *
 * `kind` is the WebSocketError variant, 0 for no error. What the other
 * accessors hold, by kind:
 *
 *   kind                 number            extra        flag      text
 *   INVALID_ARGUMENT                                              parameter name
 *   BAD_URL              byte position
 *   CONNECT                                port                   host
 *                        (the net module's last error says why)
 *   TLS                  0                                        -        (the TLS layer's last error is restored for `__tls_error`)
 *   HANDSHAKE            HTTP status, 0                           what was wrong
 *   PROTOCOL             close code sent                          the violation
 *   MESSAGE_TOO_LARGE    the limit         the length
 *   CLOSED_BY_PEER       close code                               close reason
 *   TRANSPORT            errno, 0                       in a frame message
 *   TIMED_OUT                                           usable
 */
enum {
    IRON_WS_ERROR_NONE = 0,
    IRON_WS_ERROR_INVALID_ARGUMENT = 1,
    IRON_WS_ERROR_BAD_URL = 2,
    IRON_WS_ERROR_CONNECT = 3,
    IRON_WS_ERROR_TLS = 4,
    IRON_WS_ERROR_HANDSHAKE = 5,
    IRON_WS_ERROR_PROTOCOL = 6,
    IRON_WS_ERROR_MESSAGE_TOO_LARGE = 7,
    IRON_WS_ERROR_INVALID_UTF8 = 8,
    IRON_WS_ERROR_CLOSED_BY_PEER = 9,
    IRON_WS_ERROR_CLOSED = 10,
    IRON_WS_ERROR_TRANSPORT = 11,
    IRON_WS_ERROR_TIMED_OUT = 12,
    IRON_WS_ERROR_FAILED = 13,
    IRON_WS_ERROR_OUT_OF_MEMORY = 14,
    IRON_WS_ERROR_CANCELLED = 15          /* flag: the socket is still usable */
};

int64_t     Iron_websocket__error_kind(void);
int64_t     Iron_websocket__error_number(void);
int64_t     Iron_websocket__error_extra(void);
bool        Iron_websocket__error_flag(void);
Iron_String Iron_websocket__error_text(void);

/* The kind of the message the last successful receive of this thread
 * returned, and the close code of a close frame (1005 when it had none). */
enum {
    IRON_WEBSOCKET_TEXT = 1,
    IRON_WEBSOCKET_BINARY = 2,
    IRON_WEBSOCKET_CLOSE = 8,
    IRON_WEBSOCKET_PING = 9,
    IRON_WEBSOCKET_PONG = 10
};
int64_t Iron_websocket__received_kind(void);
int64_t Iron_websocket__received_code(void);

/* Verification of a wss:// server: the chain and the name, or nothing. */
enum { IRON_WEBSOCKET_VERIFY = 0, IRON_WEBSOCKET_INSECURE = 1 };

/* Opens a client connection; handle 0 on a failure. `ca_file` "" uses the
 * system's trust roots; an empty `protocols` offers no subprotocol. */
Iron_WebSocket Iron_websocket__connect(Iron_String url, Iron_String headers,
                                       Iron_String ca_file, int64_t verify,
                                       Iron_List_Iron_String protocols,
                                       int64_t max_message_bytes,
                                       int64_t timeout);

/* Upgrades a connection whose request was read; handle 0 on a failure,
 * and the connection is then still the caller's. `protocol` "" selects no
 * subprotocol. */
Iron_WebSocket Iron_httpconnection__upgrade_websocket(
    Iron_HttpConnection connection, Iron_HttpRequest request,
    Iron_String protocol, int64_t max_message_bytes, int64_t timeout);
Iron_WebSocket Iron_httpsconnection__upgrade_websocket(
    Iron_HttpsConnection connection, Iron_HttpRequest request,
    Iron_String protocol, int64_t max_message_bytes, int64_t timeout);

/* 0 when the frame was sent, the error kind otherwise. */
int64_t Iron_websocket__send_text(Iron_WebSocket socket, Iron_String data,
                                  int64_t timeout);
int64_t Iron_websocket__send_bytes(Iron_WebSocket socket, Iron_String data,
                                   int64_t timeout);
int64_t Iron_websocket__ping(Iron_WebSocket socket, Iron_String data,
                             int64_t timeout);

/* The data of the next message (the reason of a close frame); "" with an
 * error kind set on a failure. */
Iron_String Iron_websocket__receive(Iron_WebSocket socket, int64_t timeout);

/* The closing handshake within the budget, then the transport is closed
 * and the socket freed, also when an argument is wrong. 0 or the error
 * kind. */
int64_t Iron_websocket__close(Iron_WebSocket socket, int64_t code,
                              Iron_String reason, int64_t timeout);

void Iron_websocket_abort(Iron_WebSocket socket);
bool Iron_websocket_is_open(Iron_WebSocket socket);
/* The subprotocol the handshake selected, "" when none was (or for a
 * socket that is closed). */
Iron_String Iron_websocket_protocol(Iron_WebSocket socket);

/* Fuzzing entry point (tests/fuzz/fuzz_stdlib.c): feeds `data` to the frame
 * decoder as the bytes a peer sent after the handshake and receives until
 * a receive fails. Returns the number of messages received, or -1 where it
 * is not available (Windows). */
int64_t iron_websocket_fuzz_frames(const uint8_t *data, size_t length,
                                   int is_client, size_t max_message);

#endif
