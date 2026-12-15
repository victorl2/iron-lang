#ifndef IRON_HTTP_H
#define IRON_HTTP_H

#include <stdint.h>
#include <stdbool.h>
#include "runtime/iron_runtime.h"

/* These layouts must match src/stdlib/http.iron exactly. */
typedef struct Iron_HttpServer { int64_t fd; } Iron_HttpServer;
typedef struct Iron_HttpConnection { int64_t fd; } Iron_HttpConnection;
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

typedef struct Iron_HttpServerResult {
    Iron_HttpServer server;
    int64_t error;
    Iron_String error_message;
} Iron_HttpServerResult;

typedef struct Iron_HttpConnectionResult {
    Iron_HttpConnection connection;
    int64_t error;
    Iron_String error_message;
} Iron_HttpConnectionResult;

typedef struct Iron_HttpsServerResult {
    Iron_HttpsServer server;
    int64_t error;
    Iron_String error_message;
} Iron_HttpsServerResult;

typedef struct Iron_HttpsConnectionResult {
    Iron_HttpsConnection connection;
    int64_t error;
    Iron_String error_message;
} Iron_HttpsConnectionResult;

typedef struct Iron_HttpsPendingConnectionResult {
    Iron_HttpsPendingConnection connection;
    int64_t error;
    Iron_String error_message;
} Iron_HttpsPendingConnectionResult;

typedef struct Iron_HttpClientResult {
    Iron_HttpClient client;
    int64_t error;
    Iron_String error_message;
} Iron_HttpClientResult;

typedef struct Iron_HttpRequest {
    Iron_String method;
    Iron_String target;
    Iron_String path;
    Iron_String query;
    Iron_String version;
    Iron_String headers;
    Iron_String body;
    bool keep_alive;
    int64_t error;
    Iron_String error_message;
} Iron_HttpRequest;

typedef struct Iron_HttpResponse {
    int64_t status;
    Iron_String reason;
    Iron_String headers;
    Iron_String body;
    bool keep_alive;
    int64_t error;
    Iron_String error_message;
} Iron_HttpResponse;

/* Iron-visible compatibility hooks. Generated Iron code applies automatic
 * drop glue after these return, so direct C callers must use the _dispose
 * functions below instead. Resource handles are not closed by either form. */
void Iron_httpserverresult_release(Iron_HttpServerResult result);
void Iron_httpconnectionresult_release(Iron_HttpConnectionResult result);
void Iron_httpsserverresult_release(Iron_HttpsServerResult result);
void Iron_httpsconnectionresult_release(Iron_HttpsConnectionResult result);
void Iron_httpspendingconnectionresult_release(
    Iron_HttpsPendingConnectionResult result);
void Iron_httpclientresult_release(Iron_HttpClientResult result);
void Iron_httprequest_release(Iron_HttpRequest request);
void Iron_httpresponse_release(Iron_HttpResponse response);

/* Direct C callers do not run Iron's automatic drop glue. Use these
 * disposal functions to release the owned strings in returned values. */
void Iron_httpserverresult_dispose(Iron_HttpServerResult result);
void Iron_httpconnectionresult_dispose(Iron_HttpConnectionResult result);
void Iron_httpsserverresult_dispose(Iron_HttpsServerResult result);
void Iron_httpsconnectionresult_dispose(Iron_HttpsConnectionResult result);
void Iron_httpspendingconnectionresult_dispose(
    Iron_HttpsPendingConnectionResult result);
void Iron_httpclientresult_dispose(Iron_HttpClientResult result);
void Iron_httprequest_dispose(Iron_HttpRequest request);
void Iron_httpresponse_dispose(Iron_HttpResponse response);

Iron_HttpServerResult Iron_http_listen(Iron_String host, int64_t port);
Iron_HttpConnectionResult Iron_httpserver_accept(Iron_HttpServer server,
                                                  int64_t timeout);
int64_t Iron_httpserver_port(Iron_HttpServer server);
void Iron_httpserver_close(Iron_HttpServer server);

Iron_HttpRequest Iron_httpconnection_read_request(Iron_HttpConnection connection,
                                                   int64_t max_header_bytes,
                                                   int64_t max_body_bytes,
                                                   int64_t timeout);
int64_t Iron_httpconnection_send_response(Iron_HttpConnection connection,
                                           Iron_HttpResponse response,
                                           int64_t timeout);
int64_t Iron_httpconnection_send_response_keep_alive(
    Iron_HttpConnection connection, Iron_HttpResponse response,
    bool keep_alive, int64_t timeout);
void Iron_httpconnection_close(Iron_HttpConnection connection);

Iron_HttpsServerResult Iron_http_listen_tls(Iron_String host, int64_t port,
                                             Iron_String certificate_file,
                                             Iron_String private_key_file);
Iron_HttpsConnectionResult Iron_httpsserver_accept(Iron_HttpsServer server,
                                                    int64_t timeout);
Iron_HttpsPendingConnectionResult Iron_httpsserver_accept_tcp(
    Iron_HttpsServer server, int64_t timeout);
Iron_HttpsConnectionResult Iron_httpspendingconnection_handshake(
    Iron_HttpsPendingConnection connection, int64_t timeout);
void Iron_httpspendingconnection_close(Iron_HttpsPendingConnection connection);
int64_t Iron_httpsserver_port(Iron_HttpsServer server);
void Iron_httpsserver_close(Iron_HttpsServer server);
Iron_HttpRequest Iron_httpsconnection_read_request(Iron_HttpsConnection connection,
                                                    int64_t max_header_bytes,
                                                    int64_t max_body_bytes,
                                                    int64_t timeout);
int64_t Iron_httpsconnection_send_response(Iron_HttpsConnection connection,
                                            Iron_HttpResponse response,
                                            int64_t timeout);
int64_t Iron_httpsconnection_send_response_keep_alive(
    Iron_HttpsConnection connection, Iron_HttpResponse response,
    bool keep_alive, int64_t timeout);
void Iron_httpsconnection_close(Iron_HttpsConnection connection);

Iron_HttpResponse Iron_http_request(Iron_String method, Iron_String url,
                                     Iron_String headers, Iron_String body,
                                     int64_t max_body_bytes, int64_t timeout);
Iron_HttpResponse Iron_http_request_with_ca(
    Iron_String method, Iron_String url, Iron_String headers, Iron_String body,
    int64_t max_body_bytes, Iron_String ca_file, int64_t timeout);
Iron_HttpResponse Iron_http_request_insecure(
    Iron_String method, Iron_String url, Iron_String headers, Iron_String body,
    int64_t max_body_bytes, int64_t timeout);
Iron_HttpResponse Iron_http_get(Iron_String url, int64_t timeout);
Iron_HttpResponse Iron_http_post_json(Iron_String url, Iron_String body,
                                       int64_t timeout);
Iron_HttpResponse Iron_http_get_with_ca(Iron_String url, Iron_String ca_file,
                                        int64_t timeout);
Iron_HttpResponse Iron_http_get_insecure(Iron_String url, int64_t timeout);

Iron_HttpClientResult Iron_httpclient_open(
    Iron_String origin, Iron_String ca_file, bool insecure,
    int64_t max_connections, int64_t idle_timeout);
Iron_HttpResponse Iron_httpclient_request(
    Iron_HttpClient client, Iron_String method, Iron_String target,
    Iron_String headers, Iron_String body, int64_t max_body_bytes,
    int64_t timeout);
void Iron_httpclient_close(Iron_HttpClient client);
/* The debugger's summary of a client (src/debug). */
const char *iron_http_debug_text(int64_t handle);

Iron_HttpResponse Iron_http_response(int64_t status, Iron_String headers,
                                      Iron_String body);
Iron_HttpResponse Iron_http_json_response(int64_t status, Iron_String body);
Iron_HttpResponse Iron_http_html_response(int64_t status, Iron_String body);
Iron_HttpResponse Iron_http_text_response(int64_t status, Iron_String body);
Iron_HttpResponse Iron_http_file_response(int64_t status, Iron_String path,
                                           Iron_String content_type,
                                           int64_t max_body_bytes);
Iron_String Iron_http_header(Iron_String headers, Iron_String name);

/* HttpPoller (http.iron): readiness-driven keep-alive serving. Handles are
 * opaque pointers; negative results are -(error code). */
int64_t Iron_httppollernative_open(int64_t listen_fd, int64_t idle_timeout);
int64_t Iron_httppollernative_next(int64_t h, int64_t timeout);
void Iron_httppollernative_park(int64_t h, int64_t fd);
void Iron_httppollernative_discard(int64_t h, int64_t fd);
void Iron_httppollernative_close(int64_t h);
void Iron_httppollernative_free(int64_t h);
int64_t Iron_httppollernative_count(int64_t h, int64_t what);
Iron_String Iron_httppollernative_error_message(int64_t code);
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

#endif
