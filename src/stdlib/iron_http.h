#ifndef IRON_HTTP_H
#define IRON_HTTP_H

#include <stdint.h>
#include <stdbool.h>
#include "runtime/iron_runtime.h"

/* These layouts must match src/stdlib/http.iron exactly. */
/* `stamp` is the registration of the socket in iron_net.c: the value owns
 * the descriptor only while it is registered under that stamp (#1970). */
typedef struct Iron_HttpServer { int64_t fd; int64_t stamp; } Iron_HttpServer;
typedef struct Iron_HttpConnection { int64_t fd; int64_t stamp; } Iron_HttpConnection;
typedef struct Iron_HttpsServer { int64_t fd; int64_t context; } Iron_HttpsServer;
typedef struct Iron_HttpsPendingConnection {
    int64_t fd;
    int64_t context;
} Iron_HttpsPendingConnection;
typedef struct Iron_HttpsConnection { int64_t fd; int64_t tls; } Iron_HttpsConnection;
typedef struct Iron_HttpClient { int64_t handle; } Iron_HttpClient;

/* The `context`, `tls` and `handle` members above are not addresses: each
 * is the number under which iron_http.c registered the native state, so a
 * copy of a value that was closed names nothing (see "Handles" there). */

typedef struct Iron_HttpRequest {
    Iron_String method;
    Iron_String target;
    Iron_String path;
    Iron_String query;
    Iron_String version;
    Iron_String headers;
    Iron_String body;
    bool keep_alive;
} Iron_HttpRequest;

typedef struct Iron_HttpResponse {
    int64_t status;
    Iron_String reason;
    Iron_String headers;
    Iron_String body;
    bool keep_alive;
} Iron_HttpResponse;

/* ── How a failure is reported (#1881) ───────────────────────────────────
 *
 * The operations of http.iron return Result[T, HttpError]. Each is an
 * Iron function that calls one of the functions below (the private
 * `Http._listen`, `HttpServer._accept`, ...), which answers with the value
 * alone (a descriptor of -1, a handle of 0, an empty request or response)
 * and leaves the cause of a failure in the thread's last HTTP error. The
 * wrapper reads it at once through Iron_http__error_* and builds the
 * enum. The public operations are Iron functions, so no C function may be
 * named as one would be (`Iron_http_listen`, `Iron_httpserver_accept`).
 *
 * A C caller reads iron_http_last_code() after the call: 0, or the code of
 * iron_errors.h the failure has. */
int64_t iron_http_last_code(void);

int64_t     Iron_http__error_kind(void);
int64_t     Iron_http__error_status(void);
int64_t     Iron_http__error_timeout(void);
int64_t     Iron_http__error_count(void);
int64_t     Iron_http__error_limit(void);
int64_t     Iron_http__error_declared(void);
int64_t     Iron_http__error_port(void);
int64_t     Iron_http__error_errno(void);
Iron_String Iron_http__error_phase(void);
Iron_String Iron_http__error_word(void);
Iron_String Iron_http__error_host(void);
Iron_String Iron_http__error_message(void);

/* Direct C callers do not run Iron's automatic drop glue. Use these
 * disposal functions to release the owned strings in returned values. */
void Iron_httprequest_dispose(Iron_HttpRequest request);
void Iron_httpresponse_dispose(Iron_HttpResponse response);

Iron_HttpServer Iron_http__listen(Iron_String host, int64_t port);
Iron_HttpConnection Iron_httpserver__accept(Iron_HttpServer server,
                                            int64_t timeout);
/* The port, or -1. */
int64_t Iron_httpserver__port(Iron_HttpServer server);
void Iron_httpserver_close(Iron_HttpServer server);

Iron_HttpRequest Iron_httpconnection__read_request(Iron_HttpConnection connection,
                                                    int64_t max_header_bytes,
                                                    int64_t max_body_bytes,
                                                    int64_t timeout);
/* 0, or the code. */
int64_t Iron_httpconnection__send(Iron_HttpConnection connection,
                                  Iron_HttpResponse response,
                                  bool keep_alive, int64_t timeout);
void Iron_httpconnection_close(Iron_HttpConnection connection);

Iron_HttpsServer Iron_http__listen_tls(Iron_String host, int64_t port,
                                       Iron_String certificate_file,
                                       Iron_String private_key_file);
Iron_HttpsConnection Iron_httpsserver__accept(Iron_HttpsServer server,
                                              int64_t timeout);
Iron_HttpsPendingConnection Iron_httpsserver__accept_tcp(
    Iron_HttpsServer server, int64_t timeout);
Iron_HttpsConnection Iron_httpspendingconnection__handshake(
    Iron_HttpsPendingConnection connection, int64_t timeout);
void Iron_httpspendingconnection_close(Iron_HttpsPendingConnection connection);
int64_t Iron_httpsserver__port(Iron_HttpsServer server);
void Iron_httpsserver_close(Iron_HttpsServer server);
Iron_HttpRequest Iron_httpsconnection__read_request(Iron_HttpsConnection connection,
                                                     int64_t max_header_bytes,
                                                     int64_t max_body_bytes,
                                                     int64_t timeout);
int64_t Iron_httpsconnection__send(Iron_HttpsConnection connection,
                                   Iron_HttpResponse response,
                                   bool keep_alive, int64_t timeout);
void Iron_httpsconnection_close(Iron_HttpsConnection connection);

/* One request on a connection of its own. `_request` verifies an https
 * peer against the system's trust roots unless `insecure`; `_request_with_ca`
 * verifies it against the roots of `ca_file`. */
Iron_HttpResponse Iron_http__request(Iron_String method, Iron_String url,
                                      Iron_String headers, Iron_String body,
                                      int64_t max_body_bytes, bool insecure,
                                      int64_t timeout);
Iron_HttpResponse Iron_http__request_with_ca(
    Iron_String method, Iron_String url, Iron_String headers, Iron_String body,
    int64_t max_body_bytes, Iron_String ca_file, int64_t timeout);

Iron_HttpClient Iron_httpclient__open(
    Iron_String origin, Iron_String ca_file, bool insecure,
    int64_t max_connections, int64_t idle_timeout);
Iron_HttpResponse Iron_httpclient__request(
    Iron_HttpClient client, Iron_String method, Iron_String target,
    Iron_String headers, Iron_String body, int64_t max_body_bytes,
    int64_t timeout);
void Iron_httpclient_close(Iron_HttpClient client);
/* The debugger's summary of a client (src/debug). */
const char *iron_http_debug_text(int64_t handle);

Iron_HttpResponse Iron_http__response(int64_t status, Iron_String headers,
                                       Iron_String body);
Iron_HttpResponse Iron_http__json_response(int64_t status, Iron_String body);
Iron_HttpResponse Iron_http__html_response(int64_t status, Iron_String body);
Iron_HttpResponse Iron_http__text_response(int64_t status, Iron_String body);
/* `Http.file_response` reads its file as `io` does. After a failure:
 * the size of a file over the limit (-1: not known), and the system's
 * error number. */
Iron_String Iron_http__read_file(Iron_String path, int64_t max_bytes);
int64_t Iron_http__file_size(void);
int64_t Iron_http__file_errno(void);
Iron_String Iron_http__file_text(void);
bool Iron_http__field_value_ok(Iron_String value);
/* The value of a header field, "" when there is none; `_header_absent`
 * then tells the two apart for the call just made on this thread. */
Iron_String Iron_http__header(Iron_String headers, Iron_String name);
bool Iron_http__header_absent(void);

/* HttpPoller (http.iron): readiness-driven keep-alive serving. A handle is
 * an opaque pointer. open answers 0, next -1 and park a code on a failure,
 * each with the cause in the thread's last HTTP error. */
int64_t Iron_httppollernative_open(Iron_HttpServer server, int64_t idle_timeout);
Iron_HttpConnection Iron_httppollernative_next(int64_t h, int64_t timeout);
int64_t Iron_httppollernative_park(int64_t h, Iron_HttpConnection connection);
void Iron_httppollernative_discard(int64_t h, Iron_HttpConnection connection);
void Iron_httppollernative_close(int64_t h);
void Iron_httppollernative_free(int64_t h);
int64_t Iron_httppollernative_count(int64_t h, int64_t what);
bool Iron_httppollernative_closed(int64_t h);

/* For the WebSocket upgrade of an HTTPS connection (iron_websocket.c).
 * `take` gives the caller the socket and the TLS stream of an open
 * connection for its exclusive use and returns false for a closed one;
 * then either `taken`
 * (the caller owns the socket and the stream, the HttpsConnection names
 * nothing any more) or `give_back` (the connection is as it was). */
struct Iron_TlsStream;
bool iron_http_tls_connection_take(Iron_HttpsConnection connection,
                                   int64_t *fd, struct Iron_TlsStream **tls);
void iron_http_tls_connection_taken(Iron_HttpsConnection connection);
void iron_http_tls_connection_give_back(Iron_HttpsConnection connection);

/* The next reader (HTTP or a WebSocket after a successful handshake)
 * owns the returned buffer. The key is the one used to read the request. */
uint8_t *iron_http_pending_take(int64_t fd, int64_t stamp, size_t *len);

/* Discard anything a concurrent HTTP reader stored under the old stamp
 * between taking the input and changing the registration. */
void iron_http_connection_taken(Iron_HttpConnection connection);

#endif
