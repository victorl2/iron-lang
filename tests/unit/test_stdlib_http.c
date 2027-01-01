#include "unity.h"
#include "support/test_timeouts.h"
#include "runtime/iron_runtime.h"
#include "runtime/iron_errors.h"
#include "stdlib/iron_http.h"
#include "stdlib/iron_net.h"

#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "support/peer_close_test.h"

#ifdef _WIN32
  #include <windows.h>
  typedef HANDLE HTTP_THREAD;
#else
  #include <pthread.h>
  #include <errno.h>
  #include <fcntl.h>
  #include <sys/resource.h>
  #include <unistd.h>
  typedef pthread_t HTTP_THREAD;
#endif

typedef void *(*http_thread_fn)(void *);

#ifdef _WIN32
typedef struct ThreadStart { http_thread_fn fn; void *arg; } ThreadStart;
static DWORD WINAPI thread_trampoline(LPVOID p) {
    ThreadStart *start = (ThreadStart *)p;
    http_thread_fn fn = start->fn;
    void *arg = start->arg;
    free(start);
    (void)fn(arg);
    return 0;
}
static int thread_start(HTTP_THREAD *thread, http_thread_fn fn, void *arg) {
    ThreadStart *start = (ThreadStart *)malloc(sizeof(*start));
    if (!start) return -1;
    start->fn = fn;
    start->arg = arg;
    *thread = CreateThread(NULL, 0, thread_trampoline, start, 0, NULL);
    if (!*thread) { free(start); return -1; }
    return 0;
}
static int thread_join(HTTP_THREAD thread) {
    DWORD result = WaitForSingleObject(thread, TEST_IO_TIMEOUT_MS);
    CloseHandle(thread);
    return result == WAIT_OBJECT_0 ? 0 : -1;
}
#else
static int thread_start(HTTP_THREAD *thread, http_thread_fn fn, void *arg) {
    return pthread_create(thread, NULL, fn, arg);
}
static int thread_join(HTTP_THREAD thread) { return pthread_join(thread, NULL); }
#endif

void setUp(void) { iron_runtime_init(0, NULL); }
void tearDown(void) { iron_runtime_shutdown(); }

static Iron_String istr(const char *s) { return iron_string_from_literal(s, strlen(s)); }

static void assert_istr(const char *expected, Iron_String actual) {
    size_t len = iron_string_byte_len(&actual);
    TEST_ASSERT_EQUAL_size_t(strlen(expected), len);
    TEST_ASSERT_EQUAL_MEMORY(expected, iron_string_cstr(&actual), len);
}

/* `Http.get` and `Http.post_json` are Iron functions over the one-shot
 * request; these are the same calls for a C caller. */
enum { HTTP_TEST_MAX_BODY = 8 * 1024 * 1024 };

static Iron_HttpResponse http_get(Iron_String url, int64_t timeout) {
    return Iron_http__request(istr("GET"), url, istr(""), istr(""),
                              HTTP_TEST_MAX_BODY, false, timeout);
}

static Iron_HttpResponse http_post_json(Iron_String url, Iron_String body,
                                        int64_t timeout) {
    return Iron_http__request(
        istr("POST"), url,
        istr("Content-Type: application/json; charset=utf-8"), body,
        HTTP_TEST_MAX_BODY, false, timeout);
}

typedef struct ServerCase {
    Iron_HttpServer server;
    int mode;
    int64_t error;
    Iron_HttpRequest request;
} ServerCase;

static void *serve_one(void *arg) {
    ServerCase *ctx = (ServerCase *)arg;
    Iron_HttpConnection accepted = Iron_httpserver__accept(ctx->server, TEST_IO_TIMEOUT_MS);
    int64_t accepted_error = iron_http_last_code();
    if (accepted_error) {
        ctx->error = accepted_error;
        return NULL;
    }
    if (ctx->mode == 2 || ctx->mode == 3 || ctx->mode == 4 || ctx->mode == 5) {
        /* Consume the request before closing. Closing a TCP socket with unread
         * request bytes may produce a legal RST on Linux and make this raw
         * mock flaky even though the response bytes were already sent. */
        ctx->request = Iron_httpconnection__read_request(
            accepted, 16384, 1024, TEST_IO_TIMEOUT_MS);
        int64_t request_error = iron_http_last_code();
        if (request_error) {
            ctx->error = request_error;
            Iron_httpconnection_close(accepted);
            return NULL;
        }
        const char *wire;
        if (ctx->mode == 2) {
            wire = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                   "4\r\nWiki\r\n5\r\npedia\r\n0\r\nX-Trailer: yes\r\n\r\n";
        } else if (ctx->mode == 3) {
            wire = "HTTP/1.0 200 OK\r\nContent-Length: 6\r\n\r\nlegacy";
        } else if (ctx->mode == 4) {
            wire = "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked\r\n"
                   "Connection: close\r\n\r\n0\r\n\r\n";
        } else {
            wire = "HTTP/1.1 200 OK\r\nContent-Length: 123\r\n"
                   "Connection: close\r\n\r\n";
        }
        Iron_TcpSocket socket = { accepted.fd, 0 };
        Iron_Result_Int_Error wr = Iron_net_tcp_send_bytes(
            socket, (const uint8_t *)wire, (int64_t)strlen(wire), TEST_IO_TIMEOUT_MS);
        ctx->error = wr.v1.code;
        Iron_httpconnection_close(accepted);
        return NULL;
    }
    ctx->request = Iron_httpconnection__read_request(
        accepted, 16384, 1024 * 1024, TEST_IO_TIMEOUT_MS);
    int64_t request_error = iron_http_last_code();
    if (request_error) {
        ctx->error = request_error;
        Iron_httpconnection_close(accepted);
        return NULL;
    }
    Iron_HttpResponse response;
    if (ctx->mode == 0) {
        response = Iron_http__html_response(200,
            istr("<!doctype html><title>Iron</title><h1>networking works</h1>"));
    } else {
        response = Iron_http__json_response(201, istr("{\"created\":true}"));
    }
    ctx->error = Iron_httpconnection__send(accepted, response, false, TEST_IO_TIMEOUT_MS);
    Iron_httpresponse_dispose(response);
    Iron_httpconnection_close(accepted);
    return NULL;
}

static Iron_HttpServer make_server(int64_t *port_out) {
    Iron_HttpServer listen = Iron_http__listen(istr("127.0.0.1"), 0);
    int64_t listen_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, listen_error);
    *port_out = Iron_httpserver__port(listen);
    TEST_ASSERT_EQUAL_INT64(0, iron_http_last_code());
    TEST_ASSERT_GREATER_THAN_INT64(0, *port_out);
    return listen;
}

void test_http_response_models_and_header_lookup(void) {
    Iron_HttpResponse response = Iron_http__json_response(201, istr("{\"ok\":true}"));
    TEST_ASSERT_EQUAL_INT64(201, response.status);
    assert_istr("Created", response.reason);
    assert_istr("{\"ok\":true}", response.body);
    Iron_String ct = Iron_http__header(response.headers, istr("content-type"));
    TEST_ASSERT_FALSE(Iron_http__header_absent());
    assert_istr("application/json; charset=utf-8", ct);
    const char name_bytes[] = "Content-Type\0extra";
    Iron_String name = iron_string_from_cstr(name_bytes, sizeof(name_bytes) - 1);
    Iron_String missing = Iron_http__header(response.headers, name);
    TEST_ASSERT_TRUE(Iron_http__header_absent());
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&missing));
    iron_string_release(&missing);
    iron_string_release(&name);

    Iron_HttpResponse invalid = Iron_http__response(99, istr(""), istr(""));
    int64_t invalid_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_HTTP_INVALID_ARGUMENT, invalid_error);
    Iron_HttpResponse malformed = Iron_http__response(200, istr("Broken Header"), istr(""));
    int64_t malformed_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_HTTP_INVALID_ARGUMENT, malformed_error);

    const char *caller_headers =
        "X-Caller-Owned: this header remains valid after response release";
    const char *caller_body =
        "this caller-owned response body is deliberately larger than SSO";
    Iron_String dynamic_headers = iron_string_from_cstr(
        caller_headers, strlen(caller_headers));
    Iron_String dynamic_body = iron_string_from_cstr(
        caller_body, strlen(caller_body));
    Iron_HttpResponse cloned = Iron_http__response(
        200, dynamic_headers, dynamic_body);
    int64_t cloned_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, cloned_error);
    Iron_httpresponse_dispose(cloned);
    assert_istr(caller_headers, dynamic_headers);
    assert_istr(caller_body, dynamic_body);

    iron_string_release(&ct);
    Iron_httpresponse_dispose(response);
    Iron_httpresponse_dispose(invalid);
    Iron_httpresponse_dispose(malformed);
    iron_string_release(&dynamic_headers);
    iron_string_release(&dynamic_body);
}

void test_http_serves_webpage_and_client_gets_it(void) {
    int64_t port = 0;
    Iron_HttpServer server = make_server(&port);
    ServerCase ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.server = server;
    ctx.mode = 0;
    HTTP_THREAD thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(&thread, serve_one, &ctx));

    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%lld/", (long long)port);
    Iron_HttpResponse response = http_get(istr(url), TEST_IO_TIMEOUT_MS);
    int64_t response_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, response_error);
    TEST_ASSERT_EQUAL_INT64(200, response.status);
    TEST_ASSERT_TRUE(strstr(iron_string_cstr(&response.body), "networking works") != NULL);
    Iron_String content_type = Iron_http__header(
        response.headers, istr("Content-Type"));
    assert_istr("text/html; charset=utf-8", content_type);

    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, ctx.error);
    assert_istr("GET", ctx.request.method);
    assert_istr("/", ctx.request.path);
    iron_string_release(&content_type);
    Iron_httpresponse_dispose(response);
    Iron_httprequest_dispose(ctx.request);
    Iron_httpserver_close(server);
}

void test_http_rest_json_post_roundtrip(void) {
    int64_t port = 0;
    Iron_HttpServer server = make_server(&port);
    ServerCase ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.server = server;
    ctx.mode = 1;
    HTTP_THREAD thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(&thread, serve_one, &ctx));

    char url[160];
    snprintf(url, sizeof(url), "http://127.0.0.1:%lld/api/items?draft=1", (long long)port);
    Iron_HttpResponse response = http_post_json(
        istr(url), istr("{\"name\":\"anvil\"}"), TEST_IO_TIMEOUT_MS);
    int64_t response_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, response_error);
    TEST_ASSERT_EQUAL_INT64(201, response.status);
    assert_istr("{\"created\":true}", response.body);

    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, ctx.error);
    assert_istr("POST", ctx.request.method);
    assert_istr("/api/items", ctx.request.path);
    assert_istr("draft=1", ctx.request.query);
    assert_istr("{\"name\":\"anvil\"}", ctx.request.body);
    Iron_String content_type = Iron_http__header(
        ctx.request.headers, istr("content-type"));
    assert_istr("application/json; charset=utf-8", content_type);
    iron_string_release(&content_type);
    Iron_httpresponse_dispose(response);
    Iron_httprequest_dispose(ctx.request);
    Iron_httpserver_close(server);
}

void test_http_client_decodes_chunked_response(void) {
    int64_t port = 0;
    Iron_HttpServer server = make_server(&port);
    ServerCase ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.server = server;
    ctx.mode = 2;
    HTTP_THREAD thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(&thread, serve_one, &ctx));
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%lld/chunked", (long long)port);
    Iron_HttpResponse response = http_get(istr(url), TEST_IO_TIMEOUT_MS);
    int64_t response_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, response_error);
    TEST_ASSERT_EQUAL_INT64(200, response.status);
    assert_istr("Wikipedia", response.body);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, ctx.error);
    Iron_httpresponse_dispose(response);
    Iron_httprequest_dispose(ctx.request);
    Iron_httpserver_close(server);
}

void test_http_client_accepts_http_1_0_response(void) {
    int64_t port = 0;
    Iron_HttpServer server = make_server(&port);
    ServerCase ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.server = server;
    ctx.mode = 3;
    HTTP_THREAD thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(&thread, serve_one, &ctx));
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%lld/legacy", (long long)port);
    Iron_HttpResponse response = http_get(istr(url), TEST_IO_TIMEOUT_MS);
    int64_t response_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, response_error);
    TEST_ASSERT_EQUAL_INT64(200, response.status);
    assert_istr("legacy", response.body);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, ctx.error);
    Iron_httpresponse_dispose(response);
    Iron_httprequest_dispose(ctx.request);
    Iron_httpserver_close(server);
}

void test_http_client_head_does_not_read_declared_body(void) {
    int64_t port = 0;
    Iron_HttpServer server = make_server(&port);
    ServerCase ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.server = server;
    ctx.mode = 5;
    HTTP_THREAD thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(&thread, serve_one, &ctx));
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%lld/metadata",
             (long long)port);
    Iron_HttpResponse response = Iron_http__request(
        istr("HEAD"), istr(url), istr(""), istr(""), 1024, false,
        TEST_IO_TIMEOUT_MS);
    int64_t response_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, response_error);
    TEST_ASSERT_EQUAL_INT64(200, response.status);
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&response.body));
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, ctx.error);
    assert_istr("HEAD", ctx.request.method);
    Iron_httpresponse_dispose(response);
    Iron_httprequest_dispose(ctx.request);
    Iron_httpserver_close(server);
}

void test_http_rejects_unsupported_and_ambiguous_inputs(void) {
    Iron_HttpResponse unsupported = http_get(istr("ftp://example.com/"), 1000);
    int64_t unsupported_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_HTTP_UNSUPPORTED_SCHEME, unsupported_error);

    Iron_HttpResponse framed = Iron_http__request(
        istr("POST"), istr("http://127.0.0.1:1/"),
        istr("Content-Length: 999"), istr("x"), 1024, false, 100);
    int64_t framed_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_HTTP_INVALID_ARGUMENT, framed_error);

    Iron_HttpResponse control = Iron_http__response(
        200, istr("X-Test: bad\x7f"), istr(""));
    int64_t control_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_HTTP_INVALID_ARGUMENT, control_error);

    const char nul_url[] = "http://localhost/\0hidden";
    Iron_String nul_input = iron_string_from_cstr(
        nul_url, sizeof(nul_url) - 1);
    Iron_HttpResponse embedded_nul = http_get(nul_input, 100);
    int64_t embedded_nul_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_HTTP_BAD_URL, embedded_nul_error);

    Iron_HttpClient path_origin = Iron_httpclient__open(
        istr("http://example.com/api"), istr(""), false, 1, 1000);
    int64_t path_origin_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_HTTP_INVALID_ARGUMENT,
                            path_origin_error);
    TEST_ASSERT_EQUAL_INT64(0, path_origin.handle);
    Iron_HttpClient query_origin = Iron_httpclient__open(
        istr("http://example.com?tenant=one"), istr(""), false, 1, 1000);
    int64_t query_origin_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_HTTP_INVALID_ARGUMENT,
                            query_origin_error);
    TEST_ASSERT_EQUAL_INT64(0, query_origin.handle);
    Iron_HttpClient fragment_origin = Iron_httpclient__open(
        istr("http://example.com/#section"), istr(""), false, 1, 1000);
    int64_t fragment_origin_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_HTTP_INVALID_ARGUMENT,
                            fragment_origin_error);
    TEST_ASSERT_EQUAL_INT64(0, fragment_origin.handle);
    Iron_HttpClient plain_tls_options = Iron_httpclient__open(
        istr("http://example.com"), istr("ca.pem"), false, 1, 1000);
    int64_t plain_tls_options_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_HTTP_INVALID_ARGUMENT,
                            plain_tls_options_error);
    TEST_ASSERT_EQUAL_INT64(0, plain_tls_options.handle);
    Iron_HttpClient trailing_slash = Iron_httpclient__open(
        istr("http://example.com/"), istr(""), false, 1, 1000);
    int64_t trailing_slash_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, trailing_slash_error);
    Iron_httpclient_close(trailing_slash);
    iron_string_release(&nul_input);
    Iron_httpresponse_dispose(unsupported);
    Iron_httpresponse_dispose(framed);
    Iron_httpresponse_dispose(control);
    Iron_httpresponse_dispose(embedded_nul);
}

/* The request a server reads from `wire` and, in *error, the code of the
 * read (or of the step of the harness that failed before it). */
static Iron_HttpRequest parse_raw_request(const char *wire, int64_t max_body,
                                          int64_t *error) {
    Iron_HttpRequest out;
    memset(&out, 0, sizeof(out));
    *error = 0;
    int64_t port = 0;
    Iron_HttpServer server = make_server(&port);
    Iron_Result_TcpSocket_Error dial = Iron_Net_tcp_dial_result(
        istr("127.0.0.1"), port, TEST_IO_TIMEOUT_MS);
    if (dial.v1.code != 0) {
        *error = dial.v1.code;
        Iron_httpserver_close(server);
        return out;
    }
    Iron_HttpConnection accepted = Iron_httpserver__accept(server, TEST_IO_TIMEOUT_MS);
    int64_t accepted_error = iron_http_last_code();
    if (accepted_error != 0) {
        *error = accepted_error;
        Iron_tcpsocket_close(dial.v0);
        Iron_httpserver_close(server);
        return out;
    }
    Iron_Result_Int_Error sent = Iron_net_tcp_send_bytes(
        dial.v0, (const uint8_t *)wire, (int64_t)strlen(wire), TEST_IO_TIMEOUT_MS);
    if (sent.v1.code != 0) {
        *error = sent.v1.code;
    } else {
        out = Iron_httpconnection__read_request(
            accepted, 16384, max_body, TEST_IO_TIMEOUT_MS);
        *error = iron_http_last_code();
    }
    Iron_httpconnection_close(accepted);
    Iron_tcpsocket_close(dial.v0);
    Iron_httpserver_close(server);
    return out;
}

void test_http_server_rejects_ambiguous_and_bounded_requests(void) {
    int64_t empty_host_error = 0;
    Iron_HttpRequest empty_host = parse_raw_request(
        "GET / HTTP/1.1\r\nHost: \r\n\r\n", 1024, &empty_host_error);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_HTTP_MALFORMED_MESSAGE, empty_host_error);

    int64_t ambiguous_error = 0;
    Iron_HttpRequest ambiguous = parse_raw_request(
        "POST / HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n"
        "Transfer-Encoding: chunked\r\n\r\n", 1024, &ambiguous_error);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_HTTP_MALFORMED_MESSAGE, ambiguous_error);

    int64_t bad_length_error = 0;
    Iron_HttpRequest bad_length = parse_raw_request(
        "POST / HTTP/1.1\r\nHost: localhost\r\nContent-Length: nope\r\n\r\n",
        1024, &bad_length_error);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_HTTP_BAD_CONTENT_LENGTH, bad_length_error);

    int64_t oversized_error = 0;
    Iron_HttpRequest oversized = parse_raw_request(
        "POST / HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\nhello",
        4, &oversized_error);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_HTTP_BODY_TOO_LARGE, oversized_error);

    int64_t chunked_error = 0;
    Iron_HttpRequest chunked = parse_raw_request(
        "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"
        "4\r\nping\r\n0\r\nX-Checksum: ok\r\n\r\n", 1024, &chunked_error);
    TEST_ASSERT_EQUAL_INT64(0, chunked_error);
    assert_istr("ping", chunked.body);

    int64_t bad_trailer_error = 0;
    Iron_HttpRequest bad_trailer = parse_raw_request(
        "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"
        "1\r\nx\r\n0\r\nContent-Length: 9\r\n\r\n", 1024, &bad_trailer_error);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_HTTP_MALFORMED_MESSAGE, bad_trailer_error);

    int64_t legacy_keep_alive_error = 0;
    Iron_HttpRequest legacy_keep_alive = parse_raw_request(
        "GET /legacy HTTP/1.0\r\nConnection: keep-alive\r\n\r\n", 1024, &legacy_keep_alive_error);
    TEST_ASSERT_EQUAL_INT64(0, legacy_keep_alive_error);
    TEST_ASSERT_TRUE(legacy_keep_alive.keep_alive);

    int64_t explicit_close_error = 0;
    Iron_HttpRequest explicit_close = parse_raw_request(
        "GET /close HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
        1024, &explicit_close_error);
    TEST_ASSERT_EQUAL_INT64(0, explicit_close_error);
    TEST_ASSERT_FALSE(explicit_close.keep_alive);
    Iron_httprequest_dispose(empty_host);
    Iron_httprequest_dispose(ambiguous);
    Iron_httprequest_dispose(bad_length);
    Iron_httprequest_dispose(oversized);
    Iron_httprequest_dispose(chunked);
    Iron_httprequest_dispose(bad_trailer);
    Iron_httprequest_dispose(legacy_keep_alive);
    Iron_httprequest_dispose(explicit_close);
}

void test_http_client_rejects_transfer_coding_chain(void) {
    int64_t port = 0;
    Iron_HttpServer server = make_server(&port);
    ServerCase ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.server = server;
    ctx.mode = 4;
    HTTP_THREAD thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(&thread, serve_one, &ctx));
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%lld/coding", (long long)port);
    Iron_HttpResponse response = http_get(istr(url), TEST_IO_TIMEOUT_MS);
    int64_t response_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_HTTP_UNSUPPORTED_TRANSFER, response_error);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, ctx.error);
    Iron_httpresponse_dispose(response);
    Iron_httprequest_dispose(ctx.request);
    Iron_httpserver_close(server);
}

enum { STRESS_CLIENTS = 32 };
typedef struct StressServer {
    Iron_HttpServer server;
    int64_t errors;
} StressServer;

static void *stress_server(void *arg) {
    StressServer *ctx = (StressServer *)arg;
    for (int i = 0; i < STRESS_CLIENTS; i++) {
        Iron_HttpConnection accepted = Iron_httpserver__accept(ctx->server, TEST_IO_TIMEOUT_MS);
        int64_t accepted_error = iron_http_last_code();
        if (accepted_error) {
            ctx->errors++;
            continue;
        }
        Iron_HttpRequest request = Iron_httpconnection__read_request(
            accepted, 16384, 1024, TEST_IO_TIMEOUT_MS);
        int64_t request_error = iron_http_last_code();
        if (request_error) ctx->errors++;
        else {
            Iron_HttpResponse response = Iron_http__json_response(200, istr("{\"ok\":true}"));
            if (Iron_httpconnection__send(accepted, response, false, TEST_IO_TIMEOUT_MS)) ctx->errors++;
            Iron_httpresponse_dispose(response);
        }
        Iron_httprequest_dispose(request);
        Iron_httpconnection_close(accepted);
    }
    return NULL;
}

typedef struct StressClient { char url[128]; int64_t error; } StressClient;
static void *stress_client(void *arg) {
    StressClient *ctx = (StressClient *)arg;
    Iron_HttpResponse response = http_get(istr(ctx->url), TEST_IO_TIMEOUT_MS);
    int64_t response_error = iron_http_last_code();
    ctx->error = response_error != 0 ? response_error : (response.status == 200 ? 0 : -1);
    Iron_httpresponse_dispose(response);
    return NULL;
}

void test_http_32_concurrent_clients(void) {
    int64_t port = 0;
    StressServer server_ctx;
    memset(&server_ctx, 0, sizeof(server_ctx));
    server_ctx.server = make_server(&port);
    HTTP_THREAD server_thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(&server_thread, stress_server, &server_ctx));
    HTTP_THREAD clients[STRESS_CLIENTS];
    StressClient client_ctx[STRESS_CLIENTS];
    for (int i = 0; i < STRESS_CLIENTS; i++) {
        memset(&client_ctx[i], 0, sizeof(client_ctx[i]));
        snprintf(client_ctx[i].url, sizeof(client_ctx[i].url),
                 "http://127.0.0.1:%lld/api/status?client=%d",
                 (long long)port, i);
        TEST_ASSERT_EQUAL_INT(0, thread_start(&clients[i], stress_client, &client_ctx[i]));
    }
    for (int i = 0; i < STRESS_CLIENTS; i++) {
        TEST_ASSERT_EQUAL_INT(0, thread_join(clients[i]));
        TEST_ASSERT_EQUAL_INT64(0, client_ctx[i].error);
    }
    TEST_ASSERT_EQUAL_INT(0, thread_join(server_thread));
    TEST_ASSERT_EQUAL_INT64(0, server_ctx.errors);
    Iron_httpserver_close(server_ctx.server);
}

typedef struct PersistentServer {
    Iron_HttpServer server;
    int requests;
    int accepts;
    int64_t error;
} PersistentServer;

static void *persistent_server(void *arg) {
    PersistentServer *ctx = (PersistentServer *)arg;
    Iron_HttpConnection accepted = Iron_httpserver__accept(ctx->server, TEST_IO_TIMEOUT_MS);
    int64_t accepted_error = iron_http_last_code();
    if (accepted_error) {
        ctx->error = accepted_error;
        return NULL;
    }
    ctx->accepts++;
    for (int i = 0; i < 3; i++) {
        Iron_HttpRequest request = Iron_httpconnection__read_request(
            accepted, 16384, 1024, TEST_IO_TIMEOUT_MS);
        int64_t request_error = iron_http_last_code();
        if (request_error) {
            ctx->error = request_error;
            Iron_httprequest_dispose(request);
            break;
        }
        ctx->requests++;
        int keep = i < 2;
        Iron_HttpResponse response = Iron_http__text_response(200, request.path);
        ctx->error = Iron_httpconnection__send(
            accepted, response, keep, TEST_IO_TIMEOUT_MS);
        Iron_httpresponse_dispose(response);
        Iron_httprequest_dispose(request);
        if (ctx->error) break;
    }
    Iron_httpconnection_close(accepted);
    return NULL;
}

/* Reject non-origin targets before trying to connect (#1951). */
void test_http_client_requires_origin_form(void) {
    const struct { const char *method, *target; } bad[] = {
        { "GET", "http://other.example/x" },
        { "OPTIONS", "*" },
        { "CONNECT", "other.example:443" },
        { "GET", "api/no-slash" },
        { "GET", "" },
        { "GET", "/bad path" }
    };
    Iron_HttpClient client = Iron_httpclient__open(
        istr("http://127.0.0.1:1"), istr(""), false, 1, 1000);
    TEST_ASSERT_EQUAL_INT64(0, iron_http_last_code());
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        Iron_HttpResponse response = Iron_httpclient__request(
            client, istr(bad[i].method), istr(bad[i].target), istr(""), istr(""), 1024, 200);
        TEST_ASSERT_EQUAL_INT64(IRON_ERR_HTTP_INVALID_ARGUMENT, iron_http_last_code());
        Iron_String word = Iron_http__error_word();
        assert_istr("target", word);
        iron_string_release(&word);
        Iron_httpresponse_dispose(response);
    }
    Iron_httpclient_close(client);
}

void test_http_client_reuses_one_connection_sequentially(void) {
    int64_t port = 0;
    PersistentServer server = { make_server(&port), 0, 0, 0 };
    HTTP_THREAD thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(&thread, persistent_server, &server));
    char origin[128];
    snprintf(origin, sizeof(origin), "http://127.0.0.1:%lld",
             (long long)port);
    Iron_HttpClient opened = Iron_httpclient__open(
        istr(origin), istr(""), false, 1, TEST_IO_TIMEOUT_MS);
    int64_t opened_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, opened_error);
    const char *targets[] = { "/one", "/two", "/three" };
    for (int i = 0; i < 3; i++) {
        Iron_HttpResponse response = Iron_httpclient__request(
            opened, istr("GET"), istr(targets[i]), istr(""), istr(""),
            1024, TEST_IO_TIMEOUT_MS);
        int64_t response_error = iron_http_last_code();
        TEST_ASSERT_EQUAL_INT64(0, response_error);
        TEST_ASSERT_EQUAL_INT64(200, response.status);
        assert_istr(targets[i], response.body);
        TEST_ASSERT_EQUAL_INT(i < 2, response.keep_alive);
        Iron_httpresponse_dispose(response);
    }
    Iron_httpclient_close(opened);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    TEST_ASSERT_EQUAL_INT(1, server.accepts);
    TEST_ASSERT_EQUAL_INT(3, server.requests);
    Iron_httpserver_close(server.server);
}

static void *stale_retry_server(void *arg) {
    PersistentServer *ctx = (PersistentServer *)arg;
    for (int connection_index = 0; connection_index < 2; connection_index++) {
        Iron_HttpConnection accepted = Iron_httpserver__accept(
            ctx->server, TEST_IO_TIMEOUT_MS);
        int64_t accepted_error = iron_http_last_code();
        if (accepted_error) {
            ctx->error = accepted_error;
            return NULL;
        }
        ctx->accepts++;
        Iron_HttpRequest request = Iron_httpconnection__read_request(
            accepted, 16384, 1024, TEST_IO_TIMEOUT_MS);
        int64_t request_error = iron_http_last_code();
        if (request_error) {
            ctx->error = request_error;
            Iron_httprequest_dispose(request);
            Iron_httpconnection_close(accepted);
            return NULL;
        }
        ctx->requests++;
        Iron_HttpResponse response = Iron_http__text_response(
            200, istr(connection_index == 0 ? "first" : "retried"));
        ctx->error = Iron_httpconnection__send(
            accepted, response, connection_index == 0, TEST_IO_TIMEOUT_MS);
        Iron_httpresponse_dispose(response);
        Iron_httprequest_dispose(request);
        Iron_httpconnection_close(accepted);
        if (ctx->error) return NULL;
    }
    return NULL;
}

void test_http_client_retries_stale_get_connection(void) {
    int64_t port = 0;
    PersistentServer server = { make_server(&port), 0, 0, 0 };
    HTTP_THREAD thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(&thread, stale_retry_server, &server));
    char origin[128];
    snprintf(origin, sizeof(origin), "http://127.0.0.1:%lld",
             (long long)port);
    Iron_HttpClient opened = Iron_httpclient__open(
        istr(origin), istr(""), false, 1, TEST_IO_TIMEOUT_MS);
    int64_t opened_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, opened_error);
    Iron_HttpResponse first = Iron_httpclient__request(
        opened, istr("GET"), istr("/first"), istr(""), istr(""),
        1024, TEST_IO_TIMEOUT_MS);
    int64_t first_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, first_error);
    assert_istr("first", first.body);
    Iron_HttpResponse second = Iron_httpclient__request(
        opened, istr("GET"), istr("/second"), istr(""), istr(""),
        1024, TEST_IO_TIMEOUT_MS);
    int64_t second_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, second_error);
    assert_istr("retried", second.body);
    Iron_httpclient_close(opened);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    TEST_ASSERT_EQUAL_INT(2, server.accepts);
    Iron_httpresponse_dispose(first);
    Iron_httpresponse_dispose(second);
    Iron_httpserver_close(server.server);
}

static void *stale_post_server(void *arg) {
    PersistentServer *ctx = (PersistentServer *)arg;
    Iron_HttpConnection accepted = Iron_httpserver__accept(ctx->server, TEST_IO_TIMEOUT_MS);
    int64_t accepted_error = iron_http_last_code();
    if (accepted_error) {
        ctx->error = accepted_error;
        return NULL;
    }
    ctx->accepts++;
    Iron_HttpRequest request = Iron_httpconnection__read_request(
        accepted, 16384, 1024, TEST_IO_TIMEOUT_MS);
    int64_t request_error = iron_http_last_code();
    if (request_error) {
        ctx->error = request_error;
        Iron_httprequest_dispose(request);
        Iron_httpconnection_close(accepted);
        return NULL;
    }
    ctx->requests++;
    Iron_HttpResponse response = Iron_http__text_response(200, istr("primed"));
    ctx->error = Iron_httpconnection__send(
        accepted, response, true, TEST_IO_TIMEOUT_MS);
    Iron_httpresponse_dispose(response);
    Iron_httprequest_dispose(request);
    if (!ctx->error) {
        /* The POST arrives on the same connection and gets no answer. */
        request = Iron_httpconnection__read_request(
            accepted, 16384, 1024, TEST_IO_TIMEOUT_MS);
        ctx->error = iron_http_last_code();
        if (!ctx->error) ctx->requests++;
        Iron_httprequest_dispose(request);
    }
    Iron_httpconnection_close(accepted);
    if (ctx->error) return NULL;

    /* A POST the server has read must not be replayed onto a new
     * connection. A short accept timeout provides the negative oracle. */
    Iron_HttpConnection replay = Iron_httpserver__accept(ctx->server, 300);
    int64_t replay_error = iron_http_last_code();
    if (replay_error == 0) {
        ctx->error = -90;
        Iron_httpconnection_close(replay);
    } else if (replay_error != IRON_ERR_NET_TIMEOUT) {
        ctx->error = replay_error;
    }
    return NULL;
}

void test_http_client_does_not_retry_stale_post(void) {
    int64_t port = 0;
    PersistentServer server = { make_server(&port), 0, 0, 0 };
    HTTP_THREAD thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(&thread, stale_post_server, &server));
    char origin[128];
    snprintf(origin, sizeof(origin), "http://127.0.0.1:%lld",
             (long long)port);
    Iron_HttpClient opened = Iron_httpclient__open(
        istr(origin), istr(""), false, 1, TEST_IO_TIMEOUT_MS);
    int64_t opened_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, opened_error);
    Iron_HttpResponse primed = Iron_httpclient__request(
        opened, istr("GET"), istr("/prime"), istr(""), istr(""),
        1024, TEST_IO_TIMEOUT_MS);
    int64_t primed_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, primed_error);
    Iron_HttpResponse post = Iron_httpclient__request(
        opened, istr("POST"), istr("/side-effect"),
        istr("Content-Type: text/plain"), istr("create"), 1024, TEST_IO_TIMEOUT_MS);
    int64_t post_error = iron_http_last_code();
    TEST_ASSERT_NOT_EQUAL(0, post_error);
    Iron_httpclient_close(opened);
    TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    TEST_ASSERT_EQUAL_INT(1, server.accepts);
    Iron_httpresponse_dispose(primed);
    Iron_httpresponse_dispose(post);
    Iron_httpserver_close(server.server);
}

#ifndef _WIN32
typedef struct AnswerOnce {
    Iron_HttpServer server;
    const char *wire;
    bool stays_open;
    Iron_HttpConnection accepted;
    char target[32];
    int64_t error;
} AnswerOnce;

/* One connection, one request, the answer as it stands, and a close. */
static void *answer_once(void *pointer) {
    AnswerOnce *once = (AnswerOnce *)pointer;
    once->accepted = Iron_httpserver__accept(once->server, TEST_IO_TIMEOUT_MS);
    once->error = iron_http_last_code();
    if (once->error) return NULL;
    Iron_HttpRequest request = Iron_httpconnection__read_request(
        once->accepted, 16384, 1024, TEST_IO_TIMEOUT_MS);
    once->error = iron_http_last_code();
    if (!once->error) {
        snprintf(once->target, sizeof(once->target), "%s", iron_string_cstr(&request.target));
        Iron_TcpSocket socket = { once->accepted.fd, 0 };
        once->error = Iron_net_tcp_send_bytes(
            socket, (const uint8_t *)once->wire, (int64_t)strlen(once->wire),
            TEST_IO_TIMEOUT_MS).v1.code;
    }
    Iron_httprequest_dispose(request);
    if (!once->stays_open) Iron_httpconnection_close(once->accepted);
    return NULL;
}

/* A connection the server closed after its answer, or sent more on than
 * the answer, is not written to: the POST that comes next goes out on a
 * new one, once (#1910). */
static void posts_twice(const char *wire, bool stays_open) {
    int64_t port = 0;
    Iron_HttpServer server = make_server(&port);
    char origin[128];
    snprintf(origin, sizeof(origin), "http://127.0.0.1:%lld", (long long)port);
    Iron_HttpClient client = Iron_httpclient__open(
        istr(origin), istr(""), false, 1, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, iron_http_last_code());
    static const char *const targets[] = { "/first", "/order" };
    AnswerOnce once[2];
    for (int turn = 0; turn < 2; turn++) {
        once[turn] = (AnswerOnce){ .server = server, .wire = wire, .stays_open = stays_open };
        HTTP_THREAD thread;
        TEST_ASSERT_EQUAL_INT(0, thread_start(&thread, answer_once, &once[turn]));
        Iron_HttpResponse response = Iron_httpclient__request(
            client, istr("POST"), istr(targets[turn]), istr(""), istr("body"),
            1024, TEST_IO_TIMEOUT_MS);
        TEST_ASSERT_EQUAL_INT64(0, iron_http_last_code());
        TEST_ASSERT_EQUAL_INT64(200, response.status);
        Iron_httpresponse_dispose(response);
        TEST_ASSERT_EQUAL_INT(0, thread_join(thread));
        TEST_ASSERT_EQUAL_INT64(0, once[turn].error);
        TEST_ASSERT_EQUAL_STRING(targets[turn], once[turn].target);
        if (!stays_open) TEST_ASSERT_TRUE(peer_close_arrived(port, TEST_IO_TIMEOUT_MS));
    }
    Iron_httpclient_close(client);
    for (int turn = 0; turn < 2 && stays_open; turn++)
        Iron_httpconnection_close(once[turn].accepted);
    Iron_httpserver_close(server);
}

void test_http_client_replaces_a_connection_the_server_closed(void) {
    posts_twice("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok", false);
}

void test_http_client_replaces_a_connection_with_unasked_bytes(void) {
    posts_twice("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nokHTTP/1.1 500 No\r\n\r\n", true);
}
#endif

enum { POOLED_REQUESTS = 12, POOL_LIMIT = 4 };
typedef struct PoolServer {
    Iron_HttpServer server;
    atomic_int active;
    atomic_int peak;
    atomic_int errors;
    atomic_int release_first_wave;
} PoolServer;

typedef struct PoolHandler {
    PoolServer *server;
    Iron_HttpConnection connection;
} PoolHandler;

static void pool_pause_one_millisecond(void) {
#ifdef _WIN32
    Sleep(1);
#else
    struct timespec pause = { 0, 1000 * 1000 };
    nanosleep(&pause, NULL);
#endif
}

static void *pool_handler(void *arg) {
    PoolHandler *handler = (PoolHandler *)arg;
    int active = atomic_fetch_add(&handler->server->active, 1) + 1;
    int peak = atomic_load(&handler->server->peak);
    while (peak < active && !atomic_compare_exchange_weak(
        &handler->server->peak, &peak, active)) { }
    /* Hold the first admitted requests so no client slot can be released.
     * The test can then observe the admission bound without counting the
     * server-side close/bookkeeping interval as an extra connection. */
    while (!atomic_load_explicit(&handler->server->release_first_wave,
                                 memory_order_acquire))
        pool_pause_one_millisecond();
    Iron_HttpRequest request = Iron_httpconnection__read_request(
        handler->connection, 16384, 1024, TEST_IO_TIMEOUT_MS);
    int64_t request_error = iron_http_last_code();
    Iron_HttpResponse response = Iron_http__text_response(200, istr("pooled"));
    if (request_error || Iron_httpconnection__send(
            handler->connection, response, false, TEST_IO_TIMEOUT_MS))
        atomic_fetch_add(&handler->server->errors, 1);
    Iron_httpresponse_dispose(response);
    Iron_httprequest_dispose(request);
    Iron_httpconnection_close(handler->connection);
    atomic_fetch_sub(&handler->server->active, 1);
    return NULL;
}

static void *pool_server(void *arg) {
    PoolServer *ctx = (PoolServer *)arg;
    HTTP_THREAD handlers[POOLED_REQUESTS];
    PoolHandler cases[POOLED_REQUESTS];
    int started = 0;
    for (int i = 0; i < POOLED_REQUESTS; i++) {
        Iron_HttpConnection accepted = Iron_httpserver__accept(
            ctx->server, TEST_IO_TIMEOUT_MS);
        int64_t accepted_error = iron_http_last_code();
        if (accepted_error) {
            atomic_fetch_add(&ctx->errors, 1);
            break;
        }
        cases[i].server = ctx;
        cases[i].connection = accepted;
        if (thread_start(&handlers[i], pool_handler, &cases[i]) != 0) {
            atomic_fetch_add(&ctx->errors, 1);
            Iron_httpconnection_close(accepted);
            break;
        }
        started++;
    }
    for (int i = 0; i < started; i++)
        if (thread_join(handlers[i]) != 0) atomic_fetch_add(&ctx->errors, 1);
    return NULL;
}

typedef struct PoolClient {
    Iron_HttpClient client;
    int64_t error;
} PoolClient;

static void *pool_client(void *arg) {
    PoolClient *test = (PoolClient *)arg;
    Iron_HttpResponse response = Iron_httpclient__request(
        test->client, istr("GET"), istr("/pool"), istr(""), istr(""),
        1024, TEST_IO_TIMEOUT_MS);
    int64_t response_error = iron_http_last_code();
    test->error = response_error;
    Iron_httpresponse_dispose(response);
    return NULL;
}

void test_http_client_pool_bounds_concurrent_connections(void) {
    int64_t port = 0;
    PoolServer server;
    memset(&server, 0, sizeof(server));
    server.server = make_server(&port);
    atomic_init(&server.active, 0);
    atomic_init(&server.peak, 0);
    atomic_init(&server.errors, 0);
    atomic_init(&server.release_first_wave, 0);
    HTTP_THREAD server_thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(&server_thread, pool_server, &server));
    char origin[128];
    snprintf(origin, sizeof(origin), "http://127.0.0.1:%lld",
             (long long)port);
    Iron_HttpClient opened = Iron_httpclient__open(
        istr(origin), istr(""), false, POOL_LIMIT, TEST_IO_TIMEOUT_MS);
    int64_t opened_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, opened_error);
    HTTP_THREAD threads[POOLED_REQUESTS];
    PoolClient clients[POOLED_REQUESTS];
    for (int i = 0; i < POOLED_REQUESTS; i++) {
        clients[i].client = opened;
        clients[i].error = 0;
        TEST_ASSERT_EQUAL_INT(0, thread_start(
            &threads[i], pool_client, &clients[i]));
    }
    /* Wait for the four slots to fill, then leave them blocked briefly. If
     * the pool admits a fifth request, the server peak records it before the
     * barrier is released. */
    for (int i = 0; i < TEST_IO_TIMEOUT_MS &&
         atomic_load_explicit(&server.active, memory_order_acquire) <
             POOL_LIMIT; i++)
        pool_pause_one_millisecond();
    for (int i = 0; i < 100; i++) pool_pause_one_millisecond();
    int first_wave_peak = atomic_load_explicit(&server.peak,
                                                memory_order_acquire);
    atomic_store_explicit(&server.release_first_wave, 1,
                          memory_order_release);
    for (int i = 0; i < POOLED_REQUESTS; i++) {
        TEST_ASSERT_EQUAL_INT(0, thread_join(threads[i]));
        TEST_ASSERT_EQUAL_INT64(0, clients[i].error);
    }
    Iron_httpclient_close(opened);
    TEST_ASSERT_EQUAL_INT(0, thread_join(server_thread));
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&server.errors));
    TEST_ASSERT_EQUAL_INT(POOL_LIMIT, first_wave_peak);
    Iron_httpserver_close(server.server);
}

/* ── #1909: an HttpClient is the number of a registration, not an address ── */

void test_http_client_closed_twice_then_used(void) {
    Iron_HttpClient opened = Iron_httpclient__open(
        istr("http://127.0.0.1:1"), istr(""), false, 2, 1000);
    int64_t opened_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, opened_error);
    TEST_ASSERT_NOT_EQUAL(0, opened.handle);
    Iron_HttpClient copy = opened;
    Iron_httpclient_close(opened);
    Iron_httpclient_close(copy);
    Iron_httpclient_close(opened);
    Iron_HttpResponse late = Iron_httpclient__request(
        copy, istr("GET"), istr("/late"), istr(""), istr(""), 1024, 200);
    int64_t late_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, late_error);
    Iron_httpresponse_dispose(late);

    /* A client opened afterwards takes the freed entry: the stale value
     * names neither it nor anything else, and closing the stale value
     * again leaves the new client open. */
    Iron_HttpClient second = Iron_httpclient__open(
        istr("http://127.0.0.1:1"), istr(""), false, 2, 1000);
    int64_t second_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, second_error);
    TEST_ASSERT_NOT_EQUAL(copy.handle, second.handle);
    Iron_httpclient_close(copy);
    late = Iron_httpclient__request(
        copy, istr("GET"), istr("/late"), istr(""), istr(""), 1024, 200);
    late_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, late_error);
    Iron_httpresponse_dispose(late);
    Iron_HttpResponse refused = Iron_httpclient__request(
        second, istr("GET"), istr("/x"), istr(""), istr(""), 1024, 1000);
    int64_t refused_error = iron_http_last_code();
    TEST_ASSERT_NOT_EQUAL(0, refused_error);
    TEST_ASSERT_NOT_EQUAL(IRON_ERR_NET_CLOSED, refused_error);
    Iron_httpresponse_dispose(refused);
    Iron_httpclient_close(second);
    Iron_httpclient_close(second);

    /* A value that never held a client. */
    Iron_HttpClient never = { 0 };
    Iron_httpclient_close(never);
    late = Iron_httpclient__request(
        never, istr("GET"), istr("/"), istr(""), istr(""), 1024, 200);
    late_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, late_error);
    Iron_httpresponse_dispose(late);
}

typedef struct ClosedPoolRequest {
    Iron_HttpClient client;
    int64_t error;
} ClosedPoolRequest;

static void *request_on_closing_client(void *pointer) {
    ClosedPoolRequest *request = (ClosedPoolRequest *)pointer;
    Iron_HttpResponse response = Iron_httpclient__request(
        request->client, istr("GET"), istr("/stalled"), istr(""), istr(""),
        1024, TEST_IO_TIMEOUT_MS);
    int64_t response_error = iron_http_last_code();
    request->error = response_error;
    Iron_httpresponse_dispose(response);
    return NULL;
}

typedef struct ClientCloser {
    Iron_HttpClient client;
    int returned;
} ClientCloser;

static void *close_client(void *pointer) {
    ClientCloser *closer = (ClientCloser *)pointer;
    Iron_httpclient_close(closer->client);
    __atomic_store_n(&closer->returned, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* One task closes the client while another is inside a request and a
 * third waits for the pool's only connection. The close wakes the third,
 * which finds the client closed instead of waiting out its timeout, and
 * waits for the first (its state must not be freed under it).
 *
 * No step is ordered by a pause and no elapsed time is asserted (#1825):
 * the accept proves that the first request holds the connection, the
 * third request returns IRON_ERR_NET_CLOSED whether the close finds it
 * waiting or comes first, and the first request ends when the server
 * drops its connection, which happens only after the third returned. A
 * close that does not wake the third leaves it waiting out the limit and
 * the test fails on its error code. */
void test_http_client_close_under_requests_in_other_threads(void) {
    int64_t port = 0;
    Iron_HttpServer server = make_server(&port);
    char origin[128];
    snprintf(origin, sizeof(origin), "http://127.0.0.1:%lld", (long long)port);
    Iron_HttpClient opened = Iron_httpclient__open(
        istr(origin), istr(""), false, 1, TEST_IO_TIMEOUT_MS);
    int64_t opened_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, opened_error);
    ClosedPoolRequest inside = { opened, 0 };
    ClosedPoolRequest waiting = { opened, 0 };
    ClientCloser closer = { opened, 0 };
    HTTP_THREAD inside_thread, waiting_thread, closer_thread;
    TEST_ASSERT_EQUAL_INT(0, thread_start(
        &inside_thread, request_on_closing_client, &inside));
    /* The first request has the pool's only connection once the server
     * holds its other end. The request is never answered. */
    Iron_HttpConnection held = Iron_httpserver__accept(server, TEST_IO_TIMEOUT_MS);
    int64_t held_error = iron_http_last_code();
    TEST_ASSERT_EQUAL_INT64(0, held_error);
    TEST_ASSERT_EQUAL_INT(0, thread_start(
        &waiting_thread, request_on_closing_client, &waiting));
    /* Lets the third reach its wait for the connection, the case this
     * test is about. The result is the same when it does not. */
    for (int i = 0; i < 300; i++) pool_pause_one_millisecond();
    TEST_ASSERT_EQUAL_INT(0, thread_start(&closer_thread, close_client, &closer));
    TEST_ASSERT_EQUAL_INT(0, thread_join(waiting_thread));
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, waiting.error);
    /* The first request is still inside, so the close has not returned. */
    TEST_ASSERT_EQUAL_INT(0, __atomic_load_n(&closer.returned, __ATOMIC_ACQUIRE));
    Iron_httpconnection_close(held);
    TEST_ASSERT_EQUAL_INT(0, thread_join(inside_thread));
    TEST_ASSERT_EQUAL_INT(0, thread_join(closer_thread));
    TEST_ASSERT_NOT_EQUAL(0, inside.error);
    TEST_ASSERT_NOT_EQUAL(IRON_ERR_NET_TIMEOUT, inside.error);
    Iron_httpclient_close(opened);
    Iron_httpserver_close(server);
}

typedef struct ConnectionReader {
    Iron_HttpConnection connection;
    int64_t error;
} ConnectionReader;

static void *read_on_closing_connection(void *pointer) {
    ConnectionReader *reader = (ConnectionReader *)pointer;
    Iron_HttpRequest request = Iron_httpconnection__read_request(
        reader->connection, 4096, 4096, TEST_IO_TIMEOUT_MS);
    reader->error = iron_http_last_code();
    Iron_httprequest_dispose(request);
    return NULL;
}

/* One task closes a connection while another reads on a copy of it and
 * the client sends nothing (#1970). The reader ends with
 * IRON_ERR_NET_CLOSED whether the close finds it waiting or comes first,
 * never with a timeout or an end of stream; and the value owns nothing
 * afterwards: a second close, a read, a send, the port and an accept
 * through a closed server all fail as closed.
 *
 * No step is ordered by a pause and no elapsed time is asserted: a close
 * that does not wake the reader leaves it waiting out the limit, and the
 * test fails on its error code. */
void test_http_connection_close_under_a_read_in_another_thread(void) {
    int64_t port = 0;
    Iron_HttpServer server = make_server(&port);
    for (int round = 0; round < 20; round++) {
        Iron_Result_TcpSocket_Error client = Iron_Net_tcp_dial_result(
            istr("127.0.0.1"), port, TEST_IO_TIMEOUT_MS);
        TEST_ASSERT_EQUAL_INT64(0, client.v1.code);
        Iron_HttpConnection accepted = Iron_httpserver__accept(server, TEST_IO_TIMEOUT_MS);
        TEST_ASSERT_EQUAL_INT64(0, iron_http_last_code());
        TEST_ASSERT_NOT_EQUAL(0, accepted.stamp);
        ConnectionReader reader = { accepted, 0 };
        HTTP_THREAD reader_thread;
        TEST_ASSERT_EQUAL_INT(0, thread_start(
            &reader_thread, read_on_closing_connection, &reader));
        /* Odd rounds let the reader reach its wait; the result is the
         * same when it does not. */
        if (round % 2) for (int i = 0; i < 20; i++) pool_pause_one_millisecond();
        Iron_httpconnection_close(accepted);
        TEST_ASSERT_EQUAL_INT(0, thread_join(reader_thread));
        TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, reader.error);

        Iron_httpconnection_close(accepted);
        Iron_HttpRequest late = Iron_httpconnection__read_request(
            accepted, 4096, 4096, 10);
        TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, iron_http_last_code());
        TEST_ASSERT_EQUAL_INT64(16, Iron_http__error_kind());   /* HttpError.Closed */
        Iron_httprequest_dispose(late);
        Iron_HttpResponse response = Iron_http__text_response(200, istr("late"));
        TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED,
                                Iron_httpconnection__send(accepted, response, false, 10));
        Iron_httpresponse_dispose(response);
        Iron_tcpsocket_close(client.v0);
    }
    /* A value that never held a socket closes nothing and is closed. */
    Iron_HttpConnection nothing = { 0, 0 };
    Iron_httpconnection_close(nothing);
    Iron_HttpRequest none = Iron_httpconnection__read_request(nothing, 4096, 4096, 10);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, iron_http_last_code());
    Iron_httprequest_dispose(none);

    Iron_httpserver_close(server);
    Iron_httpserver_close(server);
    TEST_ASSERT_EQUAL_INT64(-1, Iron_httpserver__port(server));
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, iron_http_last_code());
    Iron_HttpConnection late_accept = Iron_httpserver__accept(server, 10);
    TEST_ASSERT_EQUAL_INT64(-1, late_accept.fd);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, iron_http_last_code());
    TEST_ASSERT_EQUAL_INT64(0, Iron_httppollernative_open(server, 0));
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, iron_http_last_code());
}

/* ── A read_request that ran out of time is taken up again (#2458) ─────── */

typedef struct CutPair {
    Iron_HttpServer server;
    Iron_TcpSocket client;
    Iron_HttpConnection accepted;
} CutPair;

static CutPair cut_pair(void) {
    CutPair pair;
    int64_t port = 0;
    pair.server = make_server(&port);
    Iron_Result_TcpSocket_Error dialed = Iron_Net_tcp_dial_result(
        istr("127.0.0.1"), port, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, dialed.v1.code);
    pair.client = dialed.v0;
    pair.accepted = Iron_httpserver__accept(pair.server, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, iron_http_last_code());
    return pair;
}

static void cut_pair_close(CutPair pair) {
    Iron_httpconnection_close(pair.accepted);
    Iron_tcpsocket_close(pair.client);
    Iron_httpserver_close(pair.server);
}

static void cut_send(CutPair pair, const char *bytes, size_t length) {
    while (length > 0) {
        Iron_Result_Int_Error sent = Iron_net_tcp_send_bytes(
            pair.client, (const uint8_t *)bytes, (int64_t)length, TEST_IO_TIMEOUT_MS);
        TEST_ASSERT_EQUAL_INT64(0, sent.v1.code);
        bytes += sent.v0;
        length -= (size_t)sent.v0;
    }
}

static void cut_read_times_out(CutPair pair, const char *what) {
    Iron_HttpRequest none = Iron_httpconnection__read_request(pair.accepted, 4096, 4096, 1);
    TEST_ASSERT_EQUAL_INT64_MESSAGE(9, Iron_http__error_kind(), what);  /* TimedOut */
    Iron_httprequest_dispose(none);
}

typedef struct CutMessage { const char *wire; const char *target; const char *body; } CutMessage;

/* Every request is cut at every byte, some twice, on one connection: a
 * byte lost or read twice anywhere is seen in the next request at the
 * latest. */
void test_http_request_cut_by_the_timeout_is_read_again(void) {
    static const CutMessage messages[] = {
        { "GET /plain?q=1 HTTP/1.1\r\nHost: a\r\nX-One: 1\r\n\r\n", "/plain?q=1", "" },
        { "POST /fixed HTTP/1.1\r\nHost: a\r\nContent-Length: 11\r\n\r\nhello\r\nbody",
          "/fixed", "hello\r\nbody" },
        { "POST /chunks HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n"
          "4\r\nWiki\r\n5;name=\"v\"\r\npedia\r\n"
          "12\r\n in\r\n\r\nchunks 0123\r\n0\r\nX-First: 1\r\nX-Second: 2\r\n\r\n",
          "/chunks", "Wikipedia in\r\n\r\nchunks 0123" },
        { "POST /expect HTTP/1.1\r\nHost: a\r\nExpect: 100-continue\r\n"
          "Content-Length: 4\r\n\r\nabcd", "/expect", "abcd" },
    };
    CutPair pair = cut_pair();
    size_t expects = 0;
    for (size_t m = 0; m < sizeof(messages) / sizeof(messages[0]); m++) {
        const CutMessage *message = &messages[m];
        size_t whole = strlen(message->wire);
        for (size_t cut = 0; cut < whole; cut++) {
            char what[96];
            snprintf(what, sizeof(what), "%s cut at byte %zu", message->target, cut);
            cut_send(pair, message->wire, cut);
            cut_read_times_out(pair, what);
            size_t second = cut + (whole - cut) / 2;
            cut_send(pair, message->wire + cut, second - cut);
            if (cut % 3 == 0) cut_read_times_out(pair, what);
            cut_send(pair, message->wire + second, whole - second);
            Iron_HttpRequest request = Iron_httpconnection__read_request(
                pair.accepted, 4096, 4096, TEST_IO_TIMEOUT_MS);
            TEST_ASSERT_EQUAL_INT64_MESSAGE(0, iron_http_last_code(), what);
            TEST_ASSERT_EQUAL_STRING_MESSAGE(message->target,
                                             iron_string_cstr(&request.target), what);
            TEST_ASSERT_EQUAL_STRING_MESSAGE(message->body,
                                             iron_string_cstr(&request.body), what);
            Iron_httprequest_dispose(request);
            if (strcmp(message->target, "/expect") == 0) expects++;
        }
    }
    /* Each request that asked for it got one 100 Continue, not one a read. */
    static const char interim[] = "HTTP/1.1 100 Continue\r\n\r\n";
    size_t length = expects * strlen(interim);
    char *answers = (char *)malloc(length + 64);
    TEST_ASSERT_NOT_NULL(answers);
    Iron_HttpResponse last = Iron_http__text_response(204, istr(""));
    TEST_ASSERT_EQUAL_INT64(0, Iron_httpconnection__send(pair.accepted, last, true,
                                                         TEST_IO_TIMEOUT_MS));
    Iron_httpresponse_dispose(last);
    size_t have = 0;
    while (have < length + strlen("HTTP/1.1 204")) {
        Iron_Result_Int_Error got = Iron_net_tcp_recv_bytes(
            pair.client, (uint8_t *)answers + have, (int64_t)(length + 64 - have),
            TEST_IO_TIMEOUT_MS);
        TEST_ASSERT_EQUAL_INT64(0, got.v1.code);
        TEST_ASSERT_GREATER_THAN_INT64(0, got.v0);
        have += (size_t)got.v0;
    }
    for (size_t i = 0; i < expects; i++)
        TEST_ASSERT_EQUAL_MEMORY(interim, answers + i * strlen(interim), strlen(interim));
    TEST_ASSERT_EQUAL_MEMORY("HTTP/1.1 204", answers + length, strlen("HTTP/1.1 204"));
    free(answers);
    cut_pair_close(pair);
}

/* The limits hold for a request that is read in several calls, and a
 * client that goes away in the middle is Truncated. */
void test_http_request_read_again_keeps_its_limits(void) {
    static const char head[] = "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n";
    CutPair pair = cut_pair();
    cut_send(pair, head, strlen(head));
    for (int i = 0; i < 4; i++) {
        cut_send(pair, "400\r\n", 5);
        char block[0x400];
        memset(block, 'x', sizeof(block));
        cut_send(pair, block, sizeof(block));
        cut_send(pair, "\r\n", 2);
        cut_read_times_out(pair, "chunks up to the limit");
    }
    cut_send(pair, "1\r\nx\r\n", 6);
    Iron_HttpRequest none = Iron_httpconnection__read_request(
        pair.accepted, 4096, 4096, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_HTTP_BODY_TOO_LARGE, iron_http_last_code());
    Iron_httprequest_dispose(none);
    cut_pair_close(pair);

    pair = cut_pair();
    cut_send(pair, "GET / HT", 8);
    cut_read_times_out(pair, "half a request line");
    Iron_tcpsocket_close(pair.client);
    none = Iron_httpconnection__read_request(pair.accepted, 4096, 4096, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_HTTP_TRUNCATED_MESSAGE, iron_http_last_code());
    TEST_ASSERT_EQUAL_INT64(8, Iron_http__error_count());
    Iron_httprequest_dispose(none);
    cut_pair_close(pair);
}

/* A parked connection with the beginning of a request is not ready until
 * more of it arrives: it would only time out again, in a loop. */
void test_http_poller_waits_for_the_rest_of_a_cut_request(void) {
    CutPair pair = cut_pair();
    int64_t poller = Iron_httppollernative_open(pair.server, 0);
    TEST_ASSERT_NOT_EQUAL(0, poller);
    cut_send(pair, "GET /parked HT", 14);
    cut_read_times_out(pair, "half a request line");
    TEST_ASSERT_EQUAL_INT64(0, Iron_httppollernative_park(poller, pair.accepted));
    Iron_HttpConnection none = Iron_httppollernative_next(poller, 50);
    TEST_ASSERT_EQUAL_INT64(9, Iron_http__error_kind());        /* TimedOut */
    TEST_ASSERT_EQUAL_INT64(-1, none.fd);
    cut_send(pair, "TP/1.1\r\nHost: a\r\n\r\n", 19);
    Iron_HttpConnection ready = Iron_httppollernative_next(poller, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, iron_http_last_code());
    TEST_ASSERT_EQUAL_INT64(pair.accepted.stamp, ready.stamp);
    Iron_HttpRequest request = Iron_httpconnection__read_request(
        ready, 4096, 4096, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, iron_http_last_code());
    assert_istr("/parked", request.target);
    Iron_httprequest_dispose(request);
    Iron_httppollernative_discard(poller, ready);
    Iron_httppollernative_close(poller);
    Iron_httppollernative_free(poller);
    cut_pair_close(pair);
}

#ifndef _WIN32
/* The descriptor limit is reached while a client waits in the listen
 * queue. accept fails, the listener stays ready, and next() used to
 * swallow the failure and spin on it until its timeout, then say "timed
 * out". It now returns the system's error at once (#1881). */
void test_http_poller_next_reports_a_refused_accept(void) {
    int64_t port = 0;
    Iron_HttpServer server = make_server(&port);
    int64_t poller = Iron_httppollernative_open(server, 0);
    TEST_ASSERT_NOT_EQUAL(0, poller);
    Iron_Result_TcpSocket_Error client = Iron_Net_tcp_dial_result(
        istr("127.0.0.1"), port, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, client.v1.code);

    /* The lowest free descriptor becomes the limit: none is left. */
    struct rlimit before;
    TEST_ASSERT_EQUAL_INT(0, getrlimit(RLIMIT_NOFILE, &before));
    int lowest = open("/dev/null", O_RDONLY);
    TEST_ASSERT_TRUE(lowest >= 0);
    close(lowest);
    struct rlimit none = before;
    none.rlim_cur = (rlim_t)lowest;
    TEST_ASSERT_EQUAL_INT(0, setrlimit(RLIMIT_NOFILE, &none));

    /* No elapsed time is asserted: waiting for the timeout would end in
     * a timeout code, which is what the kind below rules out. */
    Iron_HttpConnection refused = Iron_httppollernative_next(poller, 3000);
    int64_t code = iron_http_last_code();
    int64_t kind = Iron_http__error_kind();
    int64_t sys = Iron_http__error_errno();
    int64_t kept_port = Iron_http__error_port();
    /* The limit is put back before anything is asserted. */
    int restored = setrlimit(RLIMIT_NOFILE, &before);

    TEST_ASSERT_EQUAL_INT(0, restored);
    TEST_ASSERT_EQUAL_INT64(-1, refused.fd);
    TEST_ASSERT_NOT_EQUAL(IRON_ERR_NET_TIMEOUT, code);
    TEST_ASSERT_NOT_EQUAL(0, code);
    TEST_ASSERT_EQUAL_INT64(5, kind);          /* HttpError.Connect */
    TEST_ASSERT_EQUAL_INT64(EMFILE, sys);
    TEST_ASSERT_EQUAL_INT64(port, kept_port);

    /* With descriptors again a client is accepted and handed out once its
     * request arrives. Which client is the system's choice: Linux leaves
     * the refused connection in the listen queue, so it is the same one;
     * macOS closes a connection it could give no descriptor (#2243: this
     * test waited two minutes there for a client that was gone), so it is
     * the next one to connect. The poller is ready for either. */
    Iron_TcpSocket requester = client.v0;
#ifdef __APPLE__
    Iron_Result_TcpSocket_Error second = Iron_Net_tcp_dial_result(
        istr("127.0.0.1"), port, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, second.v1.code);
    requester = second.v0;
#endif
    Iron_Result_Int_Error sent = Iron_net_tcp_send_bytes(
        requester, (const uint8_t *)"GET / HTTP/1.1\r\nHost: a\r\n\r\n", 27,
        TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, sent.v1.code);
    Iron_HttpConnection ready = Iron_httppollernative_next(poller, TEST_IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT64(0, iron_http_last_code());
    TEST_ASSERT_TRUE(ready.fd >= 0);

    /* park on a closed poller closes the connection and says so. */
    Iron_httppollernative_close(poller);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED,
                            Iron_httppollernative_park(poller, ready));
    TEST_ASSERT_EQUAL_INT64(16, Iron_http__error_kind());   /* HttpError.Closed */
    Iron_httppollernative_free(poller);
#ifdef __APPLE__
    Iron_tcpsocket_close(second.v0);
#endif
    Iron_tcpsocket_close(client.v0);
    Iron_httpserver_close(server);
}
#endif

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_http_response_models_and_header_lookup);
    RUN_TEST(test_http_serves_webpage_and_client_gets_it);
    RUN_TEST(test_http_rest_json_post_roundtrip);
    RUN_TEST(test_http_client_decodes_chunked_response);
    RUN_TEST(test_http_client_accepts_http_1_0_response);
    RUN_TEST(test_http_client_head_does_not_read_declared_body);
    RUN_TEST(test_http_rejects_unsupported_and_ambiguous_inputs);
    RUN_TEST(test_http_server_rejects_ambiguous_and_bounded_requests);
    RUN_TEST(test_http_client_rejects_transfer_coding_chain);
    RUN_TEST(test_http_32_concurrent_clients);
    RUN_TEST(test_http_client_requires_origin_form);
    RUN_TEST(test_http_client_reuses_one_connection_sequentially);
    RUN_TEST(test_http_client_retries_stale_get_connection);
    RUN_TEST(test_http_client_does_not_retry_stale_post);
#ifndef _WIN32
    RUN_TEST(test_http_client_replaces_a_connection_the_server_closed);
    RUN_TEST(test_http_client_replaces_a_connection_with_unasked_bytes);
#endif
    RUN_TEST(test_http_client_pool_bounds_concurrent_connections);
    RUN_TEST(test_http_client_closed_twice_then_used);
    RUN_TEST(test_http_client_close_under_requests_in_other_threads);
    RUN_TEST(test_http_connection_close_under_a_read_in_another_thread);
    RUN_TEST(test_http_request_cut_by_the_timeout_is_read_again);
    RUN_TEST(test_http_request_read_again_keeps_its_limits);
    RUN_TEST(test_http_poller_waits_for_the_rest_of_a_cut_request);
#ifndef _WIN32
    RUN_TEST(test_http_poller_next_reports_a_refused_accept);
#endif
    return UNITY_END();
}
