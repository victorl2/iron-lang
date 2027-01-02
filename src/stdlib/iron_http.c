/* iron_http.c -- bounded, synchronous HTTP/1.1 client/server support.
 *
 * HTTP composes over iron_net.c instead of owning a second socket layer. Every
 * parser allocation is bounded by an API limit, all writes handle partial
 * send(), and server framing rejects ambiguous Content-Length /
 * Transfer-Encoding combinations. Plain HTTP and verified HTTPS share the
 * same framing/parser implementation through a small transport adapter.
 * One-shot calls advertise `Connection: close`; explicit HttpClient pools and
 * server keep-alive responses support bounded persistent HTTP/1.1 sessions.
 */

/* The bundled archive's private helpers share this translation unit. */
#ifndef IRON_BUILDING_ARCHIVE
#define IRON_BUILDING_ARCHIVE
#endif
#include "runtime/iron_sched.h"
#include "iron_http.h"
#include "iron_http_bench.h"
#include "iron_io.h"
#include "iron_net.h"
#include "iron_tls.h"
#include "runtime/iron_errors.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include <windows.h>
#else
  #include <sys/types.h>
  #include <sys/socket.h>
  #include <netinet/in.h>
  #include <arpa/inet.h>
  #include <netinet/tcp.h>
  #include <pthread.h>
#endif
#include <sys/stat.h>

#ifdef MSG_NOSIGNAL
  #define MSG_NOSIGNAL_IF_ANY MSG_NOSIGNAL
#else
  #define MSG_NOSIGNAL_IF_ANY 0
#endif

enum {
    HTTP_DEFAULT_MAX_BODY = 8 * 1024 * 1024,
    HTTP_DEFAULT_MAX_HEADER = 64 * 1024,
    HTTP_IO_CHUNK = 8192,
    HTTP_MAX_URL = 8192,
    HTTP_MAX_HOST = 1024
};

static Iron_String http_str(const char *s) {
    return iron_string_from_cstr(s ? s : "", s ? strlen(s) : 0);
}

static Iron_String http_slice(const char *s, size_t n) {
    return iron_string_from_cstr(s ? s : "", s ? n : 0);
}

/* Assemble a request head and body into one buffer so it leaves in one
 * write. Sent in pieces (request line, headers, separator, body), a request
 * on a persistent connection meets Nagle's algorithm and the server's
 * delayed ACK and waits ~40 ms on Linux. *out is malloc'd; 0 or an error. */
static int64_t http_build_request(char **out, size_t *out_len,
                                  const char *head, size_t head_len,
                                  const char *headers, size_t headers_len,
                                  const char *body, size_t body_len) {
    int headers_need_crlf = headers_len &&
        (headers_len < 2 || headers[headers_len - 2] != '\r' ||
         headers[headers_len - 1] != '\n');
    size_t total = head_len + headers_len + (headers_need_crlf ? 2 : 0) + 2;
    if (body_len > SIZE_MAX - total) return IRON_ERR_HTTP_INVALID_ARGUMENT;
    total += body_len;
    char *msg = (char *)malloc(total ? total : 1);
    if (!msg) return IRON_ERR_NET_NO_MEMORY;
    size_t at = 0;
    memcpy(msg, head, head_len);
    at += head_len;
    if (headers_len) {
        memcpy(msg + at, headers, headers_len);
        at += headers_len;
        if (headers_need_crlf) {
            memcpy(msg + at, "\r\n", 2);
            at += 2;
        }
    }
    memcpy(msg + at, "\r\n", 2);
    at += 2;
    if (body_len) memcpy(msg + at, body, body_len);
    *out = msg;
    *out_len = total;
    return 0;
}

/* ── What the last failed operation of this thread knew (#1881) ─────────────
 *
 * Inside this file a failure travels as a code of iron_errors.h, as it
 * always did. The Iron side reports an HttpError enum that keeps the cause:
 * the phase, the status read so far, the system's error number, the limit,
 * the count, the name of the argument. Each place that fails leaves what it
 * knows here; the function an Iron wrapper calls (Iron_http__*,
 * Iron_httpserver__*, ...) clears the record first and names the failure
 * last (http_last_end), and the wrapper in http.iron reads it at once, as
 * `io` does with the thread's last file error.
 *
 * The numbers of `kind` are those `Http._failure` of http.iron goes by.
 * A TLS failure is kept as the record iron_tls.c gave (#1880), and
 * `__tls_error` of tls.iron builds the TlsError from the thread's last TLS
 * error, which http_last_end makes that record again: a connection closed
 * on the way out may have replaced it. */
enum {
    HTTP_E_INVALID_ARGUMENT = 1,
    HTTP_E_BAD_URL = 2,
    HTTP_E_UNSUPPORTED_SCHEME = 3,
    HTTP_E_RESOLVE = 4,
    HTTP_E_CONNECT = 5,
    HTTP_E_TLS = 6,
    HTTP_E_SEND = 7,
    HTTP_E_RECEIVE = 8,
    HTTP_E_TIMED_OUT = 9,
    HTTP_E_TRUNCATED = 10,
    HTTP_E_MALFORMED = 11,
    HTTP_E_UNSUPPORTED_TRANSFER = 12,
    HTTP_E_HEADERS_TOO_LARGE = 13,
    HTTP_E_BODY_TOO_LARGE = 14,
    HTTP_E_CLOSED = 16,
    HTTP_E_OUT_OF_MEMORY = 17,
    HTTP_E_CANCELLED = 18
};

#define HTTP_LAST_NAME_CAP 4097

typedef struct HttpLast {
    int64_t kind;        /* HTTP_E_*, 0: no failure */
    int64_t code;        /* the code of iron_errors.h, for the C callers */
    const char *phase;   /* "connect", "tls", "send", "receive", "pool", "accept" */
    int64_t status;      /* the status read so far, 0 before the status line */
    int64_t timeout;     /* the budget of the call, milliseconds */
    int64_t sys;         /* errno (the Winsock error on Windows), 0: none */
    int64_t eai;         /* the getaddrinfo code of a name that did not resolve */
    int resolve;         /* the failure is one of name resolution */
    int64_t count;       /* bytes sent, bytes of the message received, URL position */
    int64_t limit;       /* the limit that was passed */
    int64_t declared;    /* the declared Content-Length, -1: none */
    int64_t port;
    const char *word;    /* the argument, or what was malformed */
    int tls_failed;      /* `tls` holds the record of a TLS failure */
    Iron_TlsError tls;
    char host[HTTP_MAX_HOST + 1];      /* host, or the scheme of a URL */
    char tls_name[HTTP_LAST_NAME_CAP]; /* the file or the name checked */
} HttpLast;

#ifdef IRON_TASKS_VIRTUAL
static IronTaskSlot http_last_slot;
#define http_last (*(HttpLast *)iron_task_slot(&http_last_slot, sizeof(HttpLast)))
#else
static _Thread_local HttpLast http_last;
#endif

static void http_last_begin(int64_t timeout) {
    http_last.kind = 0;
    http_last.code = 0;
    http_last.phase = "";
    http_last.status = 0;
    http_last.timeout = timeout;
    http_last.sys = 0;
    http_last.eai = 0;
    http_last.resolve = 0;
    http_last.count = 0;
    http_last.limit = 0;
    http_last.declared = -1;
    http_last.port = 0;
    http_last.word = "";
    http_last.tls_failed = 0;
    http_last.host[0] = '\0';
    http_last.tls_name[0] = '\0';
}

static void http_last_copy(char *out, size_t cap, const char *text, size_t len) {
    if (len >= cap) len = cap - 1;
    if (len) memcpy(out, text, len);
    out[len] = '\0';
}

static void http_last_host(const char *host, int64_t port) {
    http_last_copy(http_last.host, sizeof(http_last.host), host, strlen(host));
    http_last.port = port;
}

/* An argument the call cannot use: `name` is the parameter. */
static int64_t http_bad_argument(const char *name) {
    http_last.word = name;
    return IRON_ERR_HTTP_INVALID_ARGUMENT;
}

/* A message that is not HTTP: `what` is the part that was wrong. */
static int64_t http_malformed(const char *what) {
    http_last.word = what;
    return IRON_ERR_HTTP_MALFORMED_MESSAGE;
}

/* The system's error number of a failed call made here. */
static int http_sys_error(void) {
#ifdef _WIN32
    return (int)WSAGetLastError();
#else
    return errno;
#endif
}

/* An engine of iron_net.c is about to run: what it leaves in the net
 * record is then this call's. */
static void http_net_begin(void) {
    iron_net_last_begin();
}

/* An engine of iron_net.c failed with `code`: keep what it knew. */
static int64_t http_net_failed(int64_t code) {
    int64_t eai = 0;
    http_last.sys = iron_net_last_sys();
    if (iron_net_last_resolve(&eai)) {
        http_last.resolve = 1;
        http_last.eai = eai;
    }
    const char *argument = iron_net_last_argument();
    if (argument[0] != '\0') http_last.word = argument;
    return code;
}

/* A TLS call failed with `error`: keeps the record and the name
 * iron_tls.c kept with it (the file, or the host name checked), and gives
 * the code of iron_errors.h. A deadline that passed inside TLS and an
 * allocation that failed there are the call's own TimedOut and
 * OutOfMemory, as their codes say. */
static int64_t http_tls_failed(const Iron_TlsError *error) {
    const char *name = iron_tls_last_error_name();
    http_last.tls = *error;
    http_last.tls_failed = 1;
    http_last_copy(http_last.tls_name, sizeof(http_last.tls_name),
                   name, strlen(name));
    return iron_tls_error_code(error);
}

/* The same for a failure this file finds before it calls into TLS. */
static int64_t http_tls_failed_kind(int kind) {
    Iron_TlsError error = iron_tls_error_of_kind(kind);
    iron_tls_remember_error(&error, "");
    return http_tls_failed(&error);
}

#ifdef _WIN32
#define HTTP_SYS_TIMED_OUT WSAETIMEDOUT
#else
#define HTTP_SYS_TIMED_OUT ETIMEDOUT
#endif

/* Names the failure of the call that is ending: which HttpError variant
 * `code` is, given the phase the call was in. Returns `code`. */
static int64_t http_last_end(int64_t code) {
    http_last.code = code;
    http_last.kind = 0;
    if (code == 0) return 0;
    switch (code) {
        case IRON_ERR_HTTP_INVALID_ARGUMENT:
        case IRON_ERR_NET_INVALID_ARGUMENT:
            http_last.kind = HTTP_E_INVALID_ARGUMENT; return code;
        case IRON_ERR_HTTP_BAD_URL:
            http_last.kind = HTTP_E_BAD_URL; return code;
        case IRON_ERR_HTTP_UNSUPPORTED_SCHEME:
            http_last.kind = HTTP_E_UNSUPPORTED_SCHEME; return code;
        case IRON_ERR_HTTP_BAD_CONTENT_LENGTH:
            http_last.word = "content-length";
            http_last.kind = HTTP_E_MALFORMED; return code;
        case IRON_ERR_HTTP_MALFORMED_MESSAGE:
            http_last.kind = HTTP_E_MALFORMED; return code;
        case IRON_ERR_HTTP_HEADERS_TOO_LARGE:
            http_last.kind = HTTP_E_HEADERS_TOO_LARGE; return code;
        case IRON_ERR_HTTP_BODY_TOO_LARGE:
            http_last.kind = HTTP_E_BODY_TOO_LARGE; return code;
        case IRON_ERR_HTTP_TRUNCATED_MESSAGE:
            http_last.kind = HTTP_E_TRUNCATED; return code;
        case IRON_ERR_HTTP_UNSUPPORTED_TRANSFER:
            http_last.kind = HTTP_E_UNSUPPORTED_TRANSFER; return code;
        case IRON_ERR_NET_TIMEOUT:
            /* The system's own timeout (a connection attempt or a peer
             * that stopped acknowledging) is not the budget of the call
             * ending: it is reported with its error number, below. */
            if (http_last.sys == HTTP_SYS_TIMED_OUT) break;
            http_last.kind = HTTP_E_TIMED_OUT; return code;
        case IRON_ERR_NET_NO_MEMORY:
            http_last.kind = HTTP_E_OUT_OF_MEMORY; return code;
        case IRON_ERR_NET_CANCELLED:
            http_last.kind = HTTP_E_CANCELLED; return code;
        default: break;
    }
    if (http_last.tls_failed && iron_tls_error_code(&http_last.tls) == code) {
        http_last.kind = HTTP_E_TLS;
        iron_tls_remember_error(&http_last.tls, http_last.tls_name);
        return code;
    }
    /* What is left is a code of iron_net.c. The program closed the handle
     * or the socket, or the value never held one. */
    if (code == IRON_ERR_NET_CLOSED || code == IRON_ERR_NET_BAD_FD) {
        http_last.kind = HTTP_E_CLOSED;
        return code;
    }
    if (http_last.resolve) http_last.kind = HTTP_E_RESOLVE;
    else if (strcmp(http_last.phase, "send") == 0) http_last.kind = HTTP_E_SEND;
    else if (strcmp(http_last.phase, "receive") == 0) http_last.kind = HTTP_E_RECEIVE;
    else http_last.kind = HTTP_E_CONNECT;
    return code;
}

/* Begins a call that may wait, in `phase`. True when the task was asked to
 * stop before it: the call then ends as Cancelled without having touched
 * the network (#3348). One under way ends at its next wait. */
static bool http_last_begin_wait(int64_t timeout, const char *phase) {
    http_last_begin(timeout);
    if (!iron_task_cancelled()) return false;
    http_last.phase = phase;
    http_last_end(IRON_ERR_NET_CANCELLED);
    return true;
}

int64_t iron_http_last_code(void) { return http_last.code; }

int64_t Iron_http__error_kind(void) { return http_last.kind; }
int64_t Iron_http__error_status(void) { return http_last.status; }
int64_t Iron_http__error_timeout(void) { return http_last.timeout; }
int64_t Iron_http__error_count(void) { return http_last.count; }
int64_t Iron_http__error_limit(void) { return http_last.limit; }
int64_t Iron_http__error_declared(void) { return http_last.declared; }
int64_t Iron_http__error_port(void) { return http_last.port; }

/* The system's error number, or the getaddrinfo code of a Resolve. */
int64_t Iron_http__error_errno(void) {
    return http_last.resolve ? http_last.eai : http_last.sys;
}

Iron_String Iron_http__error_phase(void) { return http_str(http_last.phase); }
Iron_String Iron_http__error_word(void) { return http_str(http_last.word); }
Iron_String Iron_http__error_host(void) { return http_str(http_last.host); }

/* The text of the cause: gai_strerror, or the system's message for the
 * error number; "" when the system gave no number. */
Iron_String Iron_http__error_message(void) {
    if (http_last.resolve) return http_str(iron_net_resolve_text(http_last.eai));
    if (http_last.sys == 0) return http_str("");
#ifdef _WIN32
    char buf[256];
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             NULL, (DWORD)http_last.sys, 0, buf, (DWORD)sizeof(buf), NULL);
    while (n > 0 && (buf[n - 1] == '\r' || buf[n - 1] == '\n' || buf[n - 1] == ' ')) n--;
    buf[n] = '\0';
    return http_str(n > 0 ? buf : "unknown system error");
#else
    return http_str(strerror((int)http_last.sys));
#endif
}


static Iron_HttpRequest http_request_empty(void) {
    Iron_HttpRequest r;
    memset(&r, 0, sizeof(r));
    r.method = http_str("");
    r.target = http_str("");
    r.path = http_str("");
    r.query = http_str("");
    r.version = http_str("");
    r.headers = http_str("");
    r.body = http_str("");
    return r;
}

static Iron_HttpResponse http_response_empty(void) {
    Iron_HttpResponse r;
    memset(&r, 0, sizeof(r));
    r.reason = http_str("");
    r.headers = http_str("");
    r.body = http_str("");
    return r;
}

/* For the C callers, which do not run Iron's drop glue. */
void Iron_httprequest_dispose(Iron_HttpRequest request) {
    iron_string_release(&request.method);
    iron_string_release(&request.target);
    iron_string_release(&request.path);
    iron_string_release(&request.query);
    iron_string_release(&request.version);
    iron_string_release(&request.headers);
    iron_string_release(&request.body);
}

void Iron_httpresponse_dispose(Iron_HttpResponse response) {
    iron_string_release(&response.reason);
    iron_string_release(&response.headers);
    iron_string_release(&response.body);
}

/* A response that failed part way: nothing of it is handed out. */
static void http_response_reset(Iron_HttpResponse *r) {
    Iron_httpresponse_dispose(*r);
    *r = http_response_empty();
}

static int ascii_ieq_n(const char *a, size_t an, const char *b, size_t bn) {
    if (an != bn) return 0;
    for (size_t i = 0; i < an; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return 0;
    }
    return 1;
}

static bool Iron_http_kernel_tchar(uint8_t c);
static int64_t Iron_http_kernel_version(Iron_View_uint8_t data, int64_t at);
static int64_t Iron_http_kernel_request_line(Iron_View_uint8_t line, int64_t *method_end,
                                             int64_t *target_end);
static int64_t Iron_http_kernel_status_line(Iron_View_uint8_t line, int64_t *status);

static int http_is_tchar(unsigned char c) {
    return Iron_http_kernel_tchar(c);
}

static int http_is_hex(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

/* Implementations are compiled from kernels/http_head.iron below, in the
 * same translation unit as the transport so the C optimizer can inline them. */
static int64_t Iron_http_kernel_head_end(Iron_View_uint8_t data);
static int64_t Iron_http_kernel_line_end(Iron_View_uint8_t data, int64_t start);
static int64_t Iron_http_kernel_find_byte(Iron_View_uint8_t data, int64_t start, uint8_t needle);

static size_t find_header_end(const uint8_t *buf, size_t len) {
    Iron_View_uint8_t data = {(uint8_t *)buf, (int64_t)len};
    return (size_t)Iron_http_kernel_head_end(data);
}

static size_t find_crlf(const char *buf, size_t start, size_t len) {
    Iron_View_uint8_t data = {(uint8_t *)buf, (int64_t)len};
    return (size_t)Iron_http_kernel_line_end(data, (int64_t)start);
}

static size_t find_colon(const char *headers, size_t start, size_t line_end) {
    Iron_View_uint8_t line = {(uint8_t *)headers, (int64_t)line_end};
    return (size_t)Iron_http_kernel_find_byte(line, (int64_t)start, ':');
}

static int header_value_span(const char *headers, size_t len, const char *name,
                             size_t name_len, const char **value_out, size_t *value_len_out) {
    size_t pos = 0;
    while (pos < len) {
        size_t end = find_crlf(headers, pos, len);
        if (end == SIZE_MAX) end = len;
        size_t colon = find_colon(headers, pos, end);
        if (colon < end && ascii_ieq_n(headers + pos, colon - pos, name, name_len)) {
            size_t vstart = colon + 1;
            while (vstart < end && (headers[vstart] == ' ' || headers[vstart] == '\t')) vstart++;
            size_t vend = end;
            while (vend > vstart && (headers[vend - 1] == ' ' || headers[vend - 1] == '\t')) vend--;
            *value_out = headers + vstart;
            *value_len_out = vend - vstart;
            return 1;
        }
        pos = end == len ? len : end + 2;
    }
    return 0;
}

static int header_has_token(const char *headers, size_t len, const char *name,
                            const char *wanted) {
    size_t name_len = strlen(name);
    size_t wanted_len = strlen(wanted);
    size_t pos = 0;
    while (pos < len) {
        size_t line_end = find_crlf(headers, pos, len);
        if (line_end == SIZE_MAX) line_end = len;
        size_t colon = find_colon(headers, pos, line_end);
        if (colon < line_end &&
            ascii_ieq_n(headers + pos, colon - pos, name, name_len)) {
            size_t item = colon + 1;
            while (item <= line_end) {
                while (item < line_end &&
                       (headers[item] == ' ' || headers[item] == '\t')) item++;
                size_t end = item;
                while (end < line_end && headers[end] != ',') end++;
                size_t finish = end;
                while (finish > item &&
                       (headers[finish - 1] == ' ' || headers[finish - 1] == '\t'))
                    finish--;
                if (ascii_ieq_n(headers + item, finish - item,
                                wanted, wanted_len)) return 1;
                if (end == line_end) break;
                item = end + 1;
            }
        }
        pos = line_end == len ? len : line_end + 2;
    }
    return 0;
}

static int parse_content_length(const char *headers, size_t len,
                                size_t *out, int *present) {
    *out = 0;
    *present = 0;
    size_t pos = 0;
    while (pos < len) {
        size_t line_end = find_crlf(headers, pos, len);
        if (line_end == SIZE_MAX) line_end = len;
        size_t colon = find_colon(headers, pos, line_end);
        if (colon < line_end &&
            ascii_ieq_n(headers + pos, colon - pos,
                        "Content-Length", strlen("Content-Length"))) {
            size_t item = colon + 1;
            int saw_item = 0;
            while (item <= line_end) {
                while (item < line_end &&
                       (headers[item] == ' ' || headers[item] == '\t')) item++;
                size_t end = item;
                while (end < line_end && headers[end] != ',') end++;
                size_t finish = end;
                while (finish > item &&
                       (headers[finish - 1] == ' ' || headers[finish - 1] == '\t'))
                    finish--;
                if (finish == item) return 0;
                size_t n = 0;
                for (size_t i = item; i < finish; i++) {
                    if (headers[i] < '0' || headers[i] > '9') return 0;
                    unsigned digit = (unsigned)(headers[i] - '0');
                    if (n > (SIZE_MAX - digit) / 10) return 0;
                    n = n * 10 + digit;
                }
                if (*present && n != *out) return 0;
                *out = n;
                *present = 1;
                saw_item = 1;
                if (end == line_end) break;
                item = end + 1;
            }
            if (!saw_item) return 0;
        }
        pos = line_end == len ? len : line_end + 2;
    }
    return 1;
}

static int headers_have_forbidden_framing(const char *headers, size_t len) {
    const char *unused = NULL;
    size_t unused_len = 0;
    return header_value_span(headers, len, "Content-Length", sizeof("Content-Length") - 1, &unused, &unused_len) ||
           header_value_span(headers, len, "Transfer-Encoding", sizeof("Transfer-Encoding") - 1, &unused, &unused_len) ||
           header_value_span(headers, len, "Connection", sizeof("Connection") - 1, &unused, &unused_len) ||
           header_value_span(headers, len, "Host", sizeof("Host") - 1, &unused, &unused_len);
}

static int64_t Iron_http_kernel_headers(Iron_View_uint8_t data, bool trailing_crlf, int64_t *host_len);

static int raw_headers_valid(const char *headers, size_t len) {
    Iron_View_uint8_t data = {(uint8_t *)headers, (int64_t)len};
    int64_t host_len = 0;
    return Iron_http_kernel_headers(data, true, &host_len) >= 0;
}

static int header_count(const char *headers, size_t len, const char *name) {
    size_t name_len = strlen(name);
    size_t pos = 0;
    int count = 0;
    while (pos < len) {
        size_t end = find_crlf(headers, pos, len);
        if (end == SIZE_MAX) end = len;
        size_t colon = find_colon(headers, pos, end);
        if (colon < end && ascii_ieq_n(headers + pos, colon - pos, name, name_len)) count++;
        pos = end == len ? len : end + 2;
    }
    return count;
}

/* The implementation decodes chunked transfer coding only. Accept it when it
 * is the sole coding across all repeated field lines. */
static int parse_transfer_encoding(const char *headers, size_t len,
                                   int *present, int *chunked_only) {
    size_t pos = 0;
    int codings = 0;
    *present = 0;
    *chunked_only = 0;
    while (pos < len) {
        size_t line_end = find_crlf(headers, pos, len);
        if (line_end == SIZE_MAX) line_end = len;
        size_t colon = find_colon(headers, pos, line_end);
        if (colon < line_end &&
            ascii_ieq_n(headers + pos, colon - pos,
                        "Transfer-Encoding", strlen("Transfer-Encoding"))) {
            *present = 1;
            size_t item = colon + 1;
            while (item <= line_end) {
                while (item < line_end &&
                       (headers[item] == ' ' || headers[item] == '\t')) item++;
                size_t end = item;
                while (end < line_end && headers[end] != ',') end++;
                size_t finish = end;
                while (finish > item &&
                       (headers[finish - 1] == ' ' || headers[finish - 1] == '\t'))
                    finish--;
                if (finish == item) return 0;
                codings++;
                if (!ascii_ieq_n(headers + item, finish - item,
                                 "chunked", strlen("chunked"))) return 1;
                if (end == line_end) break;
                item = end + 1;
            }
        }
        pos = line_end == len ? len : line_end + 2;
    }
    *chunked_only = codings == 1;
    return 1;
}

typedef struct HttpHead {
    uint8_t *data;
    size_t len;
    size_t marker;
    size_t continue_sent;   /* of the 100 Continue of a request read again */
    int64_t error;
} HttpHead;

typedef struct HttpMemoryTransport {
    const uint8_t *input;
    size_t input_len;
    size_t input_pos;
    uint8_t *output;
    size_t output_cap;
    size_t output_len;
    size_t write_calls;
} HttpMemoryTransport;

typedef struct HttpTransport {
    Iron_TcpSocket socket;
    Iron_TlsStream *tls;
    HttpMemoryTransport *memory;
    iron_mutex_t *send_lock;        /* of an HttpsConnection, else NULL */
} HttpTransport;

/* Bytes read past the end of a message, kept for the next read on the
 * same connection. An entry is named by the descriptor and the stamp of
 * its registration (0 for the connections this file owns by a handle), so
 * what one connection left is never read, or dropped, as another's that
 * got the number later (#1970).
 *
 * A read_request that ran out of time in the middle of a request leaves
 * what it had read here too, so that the next one reads that request from
 * its beginning (#2458): such an entry is `partial`. */
typedef struct HttpPendingInput {
    int64_t fd;
    int64_t stamp;
    uint8_t *data;
    size_t len;
    bool partial;           /* the message needs more bytes than these */
    size_t continue_sent;   /* bytes of its 100 Continue that went out */
    struct HttpPendingInput *next;
} HttpPendingInput;

static HttpPendingInput *http_pending_inputs;
#ifdef _WIN32
static SRWLOCK http_pending_lock = SRWLOCK_INIT;
static void http_pending_lock_acquire(void) {
    AcquireSRWLockExclusive(&http_pending_lock);
}
static void http_pending_lock_release(void) {
    ReleaseSRWLockExclusive(&http_pending_lock);
}
#else
static pthread_mutex_t http_pending_lock = PTHREAD_MUTEX_INITIALIZER;
static void http_pending_lock_acquire(void) {
    (void)pthread_mutex_lock(&http_pending_lock);
}
static void http_pending_lock_release(void) {
    (void)pthread_mutex_unlock(&http_pending_lock);
}
#endif

/* Takes over `data`. False when there is no memory to keep it. */
static bool http_pending_store(int64_t fd, int64_t stamp, uint8_t *data, size_t len,
                               bool partial, size_t continue_sent) {
    if (len == 0) { free(data); return true; }
    HttpPendingInput *entry = (HttpPendingInput *)malloc(sizeof(*entry));
    if (!entry) { free(data); return false; }
    entry->fd = fd;
    entry->stamp = stamp;
    entry->data = data;
    entry->len = len;
    entry->partial = partial;
    entry->continue_sent = continue_sent;
    http_pending_lock_acquire();
    entry->next = http_pending_inputs;
    http_pending_inputs = entry;
    http_pending_lock_release();
    return true;
}

static uint8_t *http_pending_take(int64_t fd, int64_t stamp, size_t *len,
                                  size_t *continue_sent) {
    uint8_t *data = NULL;
    *len = 0;
    *continue_sent = 0;
    http_pending_lock_acquire();
    HttpPendingInput **link = &http_pending_inputs;
    while (*link) {
        if ((*link)->fd == fd && (*link)->stamp == stamp) {
            HttpPendingInput *entry = *link;
            *link = entry->next;
            data = entry->data;
            *len = entry->len;
            *continue_sent = entry->continue_sent;
            free(entry);
            break;
        }
        link = &(*link)->next;
    }
    http_pending_lock_release();
    return data;
}

uint8_t *iron_http_pending_take(int64_t fd, int64_t stamp, size_t *len) {
    size_t unused = 0;
    return http_pending_take(fd, stamp, len, &unused);
}

/* Whether input read ahead on `fd` is waiting for its next reader. The
 * beginning of a request whose rest has not come is not: what is missing
 * will make the connection readable. */
static int http_pending_has(int64_t fd, int64_t stamp) {
    int found = 0;
    http_pending_lock_acquire();
    for (HttpPendingInput *entry = http_pending_inputs; entry; entry = entry->next) {
        if (entry->fd == fd && entry->stamp == stamp) { found = !entry->partial; break; }
    }
    http_pending_lock_release();
    return found;
}

static void http_pending_clear(int64_t fd, int64_t stamp) {
    size_t len = 0;
    uint8_t *data = iron_http_pending_take(fd, stamp, &len);
    (void)len;
    free(data);
}

/* Plain sockets are non-blocking: try the call first and only consult the
 * clock (for the remaining budget) when it would block, which on a busy
 * keep-alive server is rare. */
/* A TLS read or write as the count and the code of iron_errors.h, with
 * the record of a failure kept for the call that is running. */
static Iron_Result_Int_Error transport_tls_result(Iron_TlsIoResult tls) {
    Iron_Result_Int_Error out;
    memset(&out, 0, sizeof(out));
    out.v0 = tls.count;
    if (tls.error.kind != IRON_TLS_OK) out.v1.code = http_tls_failed(&tls.error);
    return out;
}

static Iron_Result_Int_Error transport_read(HttpTransport transport,
                                             uint8_t *buffer, int64_t capacity,
                                             Iron_Deadline deadline) {
    if (transport.memory) {
        Iron_Result_Int_Error out;
        memset(&out, 0, sizeof(out));
        size_t remaining = transport.memory->input_len -
                           transport.memory->input_pos;
        size_t take = remaining < (size_t)capacity ? remaining :
                      (size_t)capacity;
        if (take)
            memcpy(buffer, transport.memory->input +
                   transport.memory->input_pos, take);
        transport.memory->input_pos += take;
        out.v0 = (int64_t)take;
        return out;
    }
    if (transport.tls) {
        return transport_tls_result(
            iron_tls_read(transport.tls, buffer, capacity, deadline));
    }
#ifndef _WIN32
    if (capacity > 0) {
        ssize_t n = recv((int)transport.socket.fd, buffer, (size_t)capacity, 0);
        if (n >= 0) {
            Iron_Result_Int_Error ok;
            ok.v0 = (int64_t)n;
            ok.v1.code = 0;
            return ok;
        }
        /* A failure other than "not ready" is the answer: asking again
         * would find the error already taken and read an end of stream. */
        int e = errno;
        if (e != EAGAIN && e != EWOULDBLOCK && e != EINTR) {
            Iron_Result_Int_Error failed;
            failed.v0 = 0;
            failed.v1.code = iron_net_code_of_sys(e);
            http_last.sys = e;
            return failed;
        }
    }
#endif
    http_net_begin();
    Iron_Result_Int_Error rr = Iron_net_tcp_recv_bytes(
        transport.socket, buffer, capacity, Iron_deadline_remaining_ms(deadline));
    if (rr.v1.code != 0) http_net_failed(rr.v1.code);
    return rr;
}

static Iron_Result_Int_Error transport_write(HttpTransport transport,
                                              const uint8_t *buffer,
                                              int64_t length,
                                              Iron_Deadline deadline) {
    if (transport.memory) {
        Iron_Result_Int_Error out;
        memset(&out, 0, sizeof(out));
        if (length < 0 || (size_t)length > transport.memory->output_cap -
                                         transport.memory->output_len) {
            out.v1.code = IRON_ERR_HTTP_BODY_TOO_LARGE;
            return out;
        }
        memcpy(transport.memory->output + transport.memory->output_len,
               buffer, (size_t)length);
        transport.memory->output_len += (size_t)length;
        transport.memory->write_calls++;
        out.v0 = length;
        return out;
    }
    if (transport.tls) {
        return transport_tls_result(
            iron_tls_write(transport.tls, buffer, length, deadline));
    }
#ifndef _WIN32
    if (length > 0) {
        ssize_t n = send((int)transport.socket.fd, buffer, (size_t)length, MSG_NOSIGNAL_IF_ANY);
        if (n > 0) {
            Iron_Result_Int_Error ok;
            ok.v0 = (int64_t)n;
            ok.v1.code = 0;
            return ok;
        }
        int e = errno;
        if (n < 0 && e != EAGAIN && e != EWOULDBLOCK && e != EINTR) {
            Iron_Result_Int_Error failed;
            failed.v0 = 0;
            failed.v1.code = iron_net_code_of_sys(e);
            http_last.sys = e;
            return failed;
        }
    }
#endif
    http_net_begin();
    Iron_Result_Int_Error wr = Iron_net_tcp_send_bytes(
        transport.socket, buffer, length, Iron_deadline_remaining_ms(deadline));
    if (wr.v1.code != 0) http_net_failed(wr.v1.code);
    return wr;
}

static void transport_close(HttpTransport transport) {
    if (transport.memory) return;
    http_pending_clear(transport.socket.fd, transport.socket.stamp);
    if (transport.tls) iron_tls_stream_close(transport.tls);
    Iron_tcpsocket_close(transport.socket);
}

/* ── Handles ────────────────────────────────────────────────────────────────
 * An HttpClient, HttpsServer, HttpsPendingConnection or HttpsConnection is
 * a small record that a program copies freely: into a task, a list, a
 * second variable. Its handle field used to be the address of the native
 * state, so a close through one copy left every other copy holding the
 * address of freed memory: a second close freed it again, a request or a
 * read after the close used it (#1909, #1947).
 *
 * The field now holds the number of a registration in the table below,
 * never an address. A call acts on the native state only while it is
 * registered under that number:
 *
 *   - close ends the registration; a later close through any copy does
 *     nothing, and any other call returns IRON_ERR_NET_CLOSED;
 *   - a call in progress pins the registration, and close frees the state
 *     only after the last pin is released, so a task inside a request or
 *     a read never has the state freed under it by a close in another
 *     task. Close wakes such a call first (it shuts the socket down, or
 *     the call waits in slices and asks http_handle_closing).
 *
 * A number is (generation << 24) | (slot + 1): the slot finds the entry,
 * the generation makes every registration differ from all earlier ones.
 * The kind keeps the number of one type from naming the state of another.
 * Zero is the handle of a value that never held anything. */

enum {
    HTTP_HANDLE_CLIENT = 1,
    HTTP_HANDLE_TLS_SERVER = 2,
    HTTP_HANDLE_TLS_PENDING = 3,
    HTTP_HANDLE_TLS_CONNECTION = 4
};

#define HTTP_HANDLE_SLOT_BITS 24
#define HTTP_HANDLE_SLOT_MASK (((int64_t)1 << HTTP_HANDLE_SLOT_BITS) - 1)

typedef struct HttpHandleSlot {
    void *object;       /* NULL: the slot is free */
    int64_t id;
    int64_t users;      /* calls in progress */
    int kind;
    int closing;        /* close or a take has begun: no new pin */
    int64_t next_free;  /* slot index, -1: none */
} HttpHandleSlot;

static HttpHandleSlot *http_handle_slots;
static int64_t http_handle_count, http_handle_cap;
static int64_t http_handle_free = -1;
static int64_t http_handle_generation;
static iron_mutex_t http_handle_lock;
static iron_cond_t http_handle_idle;
static iron_once_t http_handle_once = IRON_ONCE_INIT;

static void http_handle_init(void) {
    iron_mutex_init(&http_handle_lock);
    iron_cond_init(&http_handle_idle);
}

/* The slot `id` names while it is registered as `kind` (0: any kind),
 * else NULL. Call with the lock held; the pointer is good until the lock
 * is released (the table may move when it grows). */
static HttpHandleSlot *http_handle_find_locked(int kind, int64_t id) {
    int64_t index = (id & HTTP_HANDLE_SLOT_MASK) - 1;
    if (id <= 0 || index < 0 || index >= http_handle_count) return NULL;
    HttpHandleSlot *slot = &http_handle_slots[index];
    if (!slot->object || slot->id != id) return NULL;
    if (kind != 0 && slot->kind != kind) return NULL;
    return slot;
}

/* Registers native state: its handle, or 0 when there is no memory for
 * the entry (the caller releases the state). */
static int64_t http_handle_register(int kind, void *object) {
    if (!object) return 0;
    iron_once(&http_handle_once, http_handle_init);
    int64_t id = 0;
    iron_mutex_lock(&http_handle_lock);
    int64_t index = http_handle_free;
    if (index >= 0) {
        http_handle_free = http_handle_slots[index].next_free;
    } else if (http_handle_count < HTTP_HANDLE_SLOT_MASK) {
        if (http_handle_count == http_handle_cap) {
            int64_t cap = http_handle_cap ? http_handle_cap * 2 : 64;
            HttpHandleSlot *grown = (HttpHandleSlot *)realloc(
                http_handle_slots, (size_t)cap * sizeof(*grown));
            if (grown) {
                http_handle_slots = grown;
                http_handle_cap = cap;
            }
        }
        if (http_handle_count < http_handle_cap) index = http_handle_count++;
    }
    if (index >= 0) {
        HttpHandleSlot *slot = &http_handle_slots[index];
        http_handle_generation++;
        id = (http_handle_generation << HTTP_HANDLE_SLOT_BITS) | (index + 1);
        slot->object = object;
        slot->id = id;
        slot->users = 0;
        slot->kind = kind;
        slot->closing = 0;
        slot->next_free = -1;
    }
    iron_mutex_unlock(&http_handle_lock);
    return id;
}

/* Starts a call on a handle: the native state, pinned until
 * http_handle_unpin, or NULL when the handle is closed (or being closed)
 * or never named anything of this kind. */
static void *http_handle_pin(int kind, int64_t id) {
    if (id <= 0) return NULL;
    iron_once(&http_handle_once, http_handle_init);
    void *object = NULL;
    iron_mutex_lock(&http_handle_lock);
    HttpHandleSlot *slot = http_handle_find_locked(kind, id);
    if (slot && !slot->closing) {
        slot->users++;
        object = slot->object;
    }
    iron_mutex_unlock(&http_handle_lock);
    return object;
}

static void http_handle_unpin(int64_t id) {
    iron_mutex_lock(&http_handle_lock);
    HttpHandleSlot *slot = http_handle_find_locked(0, id);
    if (slot && slot->users > 0) {
        slot->users--;
        if (slot->users == 0 && slot->closing)
            iron_cond_broadcast(&http_handle_idle);
    }
    iron_mutex_unlock(&http_handle_lock);
}

/* Whether a close of the handle has begun (or finished). A pinned call
 * that waits in slices asks this between them. */
static int http_handle_closing(int64_t id) {
    int closing = 1;
    iron_mutex_lock(&http_handle_lock);
    HttpHandleSlot *slot = http_handle_find_locked(0, id);
    if (slot) closing = slot->closing;
    iron_mutex_unlock(&http_handle_lock);
    return closing;
}

/* Begins the close of a handle, or the take of what it holds. Only the
 * first of these on a registration gets the native state; every later
 * one, through any copy of the value, gets NULL. No new call can pin the
 * handle from here on. The caller wakes the calls in progress, then ends
 * with http_handle_retire, or http_handle_restore to give the handle
 * back. */
static void *http_handle_begin_close(int kind, int64_t id) {
    if (id <= 0) return NULL;
    iron_once(&http_handle_once, http_handle_init);
    void *object = NULL;
    iron_mutex_lock(&http_handle_lock);
    HttpHandleSlot *slot = http_handle_find_locked(kind, id);
    if (slot && !slot->closing) {
        slot->closing = 1;
        object = slot->object;
    }
    iron_mutex_unlock(&http_handle_lock);
    return object;
}

/* Waits until no call is in progress on a handle whose close has begun.
 * Call with the lock held. */
static HttpHandleSlot *http_handle_wait_idle_locked(int64_t id) {
    for (;;) {
        HttpHandleSlot *slot = http_handle_find_locked(0, id);
        if (!slot || slot->users == 0) return slot;
        iron_cond_wait(&http_handle_idle, &http_handle_lock);
    }
}

/* Waits for the calls in progress to leave, without ending the
 * registration. After http_handle_begin_close. */
static void http_handle_wait_idle(int64_t id) {
    iron_mutex_lock(&http_handle_lock);
    (void)http_handle_wait_idle_locked(id);
    iron_mutex_unlock(&http_handle_lock);
}

/* Ends the registration once no call is in progress: the caller, who
 * began the close, then owns the native state alone and frees it. */
static void http_handle_retire(int64_t id) {
    iron_mutex_lock(&http_handle_lock);
    HttpHandleSlot *slot = http_handle_wait_idle_locked(id);
    if (slot) {
        int64_t index = (id & HTTP_HANDLE_SLOT_MASK) - 1;
        slot->object = NULL;
        slot->id = 0;
        slot->closing = 0;
        slot->next_free = http_handle_free;
        http_handle_free = index;
    }
    iron_mutex_unlock(&http_handle_lock);
}

/* Gives back a handle whose take did not happen: it is open again. */
static void http_handle_restore(int64_t id) {
    iron_mutex_lock(&http_handle_lock);
    HttpHandleSlot *slot = http_handle_find_locked(0, id);
    if (slot) slot->closing = 0;
    iron_mutex_unlock(&http_handle_lock);
}

static void http_shutdown_fd(int64_t fd) {
    if (fd < 0) return;
#ifdef _WIN32
    shutdown((SOCKET)fd, SD_BOTH);
#else
    shutdown((int)fd, SHUT_RDWR);
#endif
}

/* What the handles of the HTTPS types name. */
typedef struct HttpTlsServer {
    int64_t fd;
    Iron_TlsServerContext *context;
} HttpTlsServer;

typedef struct HttpTlsPending {
    int64_t fd;
    Iron_TlsServerContext *context;     /* a reference of its own */
} HttpTlsPending;

typedef struct HttpTlsConnection {
    int64_t fd;
    Iron_TlsStream *tls;
    /* Held for one whole message. A TLS write that waits has a record begun,
     * and OpenSSL takes the next write for the rest of it: two tasks that
     * send would lose bytes and repeat others (#4177). */
    iron_mutex_t send_lock;
} HttpTlsConnection;

static HttpHead receive_head(HttpTransport transport, size_t max_header,
                             Iron_Deadline deadline) {
    HttpHead h;
    memset(&h, 0, sizeof(h));
    h.marker = SIZE_MAX;
    if (max_header < 16 || max_header > (size_t)INT64_MAX) {
        h.error = http_bad_argument("max_header_bytes");
        return h;
    }
    http_last.limit = (int64_t)max_header;
    h.data = http_pending_take(transport.socket.fd, transport.socket.stamp, &h.len,
                               &h.continue_sent);
    /* Most heads fit in one small read: start with a buffer for that and
     * grow toward max_header only for the ones that do not. Pending bytes
     * from a pipelined read may already include the whole next message. */
    size_t cap = max_header < HTTP_IO_CHUNK ? max_header : HTTP_IO_CHUNK;
    if (cap < h.len) cap = h.len;
    uint8_t *grown = (uint8_t *)realloc(h.data, cap + 1);
    if (!grown) {
        free(h.data);
        h.data = NULL;
        h.error = IRON_ERR_NET_NO_MEMORY;
        return h;
    }
    h.data = grown;
    h.data[h.len] = 0;
    size_t scanned = 0;
    for (;;) {
        /* Resume the search for CRLFCRLF where the last one stopped. */
        size_t from = scanned > 3 ? scanned - 3 : 0;
        size_t found = find_header_end(h.data + from, h.len - from);
        if (found != SIZE_MAX) {
            h.marker = from + found;
            if (h.marker + 4 > max_header)
                h.error = IRON_ERR_HTTP_HEADERS_TOO_LARGE;
            return h;
        }
        scanned = h.len;
        if (h.len >= max_header) {
            h.error = IRON_ERR_HTTP_HEADERS_TOO_LARGE;
            return h;
        }
        if (h.len == cap) {
            size_t grown = cap * 2 < max_header ? cap * 2 : max_header;
            uint8_t *bigger = (uint8_t *)realloc(h.data, grown + 1);
            if (!bigger) {
                h.error = IRON_ERR_NET_NO_MEMORY;
                return h;
            }
            h.data = bigger;
            cap = grown;
        }
        size_t avail = cap - h.len;
        size_t chunk = avail < HTTP_IO_CHUNK ? avail : HTTP_IO_CHUNK;
        Iron_Result_Int_Error rr = transport_read(
            transport, h.data + h.len, (int64_t)chunk, deadline);
        if (rr.v1.code != 0) {
            h.error = rr.v1.code;
            return h;
        }
        if (rr.v0 == 0) {
            /* 0 bytes of it: the peer closed a connection it was not
             * using. More: the head was cut. */
            http_last.count = (int64_t)h.len;
            h.error = IRON_ERR_HTTP_TRUNCATED_MESSAGE;
            return h;
        }
        h.len += (size_t)rr.v0;
        h.data[h.len] = 0;
    }
}

static int64_t send_all(HttpTransport transport, const uint8_t *data,
                        size_t len, Iron_Deadline deadline) {
    size_t sent = 0;
    int64_t error = 0;
    if (transport.send_lock) iron_mutex_lock(transport.send_lock);
    while (sent < len) {
        Iron_Result_Int_Error wr = transport_write(
            transport, data + sent, (int64_t)(len - sent), deadline);
        if (wr.v1.code != 0 || wr.v0 <= 0) {
            http_last.count = (int64_t)sent;
            error = wr.v1.code != 0 ? wr.v1.code : IRON_ERR_NET_CONN_RESET;
            break;
        }
        sent += (size_t)wr.v0;
    }
    if (transport.send_lock) iron_mutex_unlock(transport.send_lock);
    return error;
}

typedef struct HttpReader {
    HttpTransport transport;
    const uint8_t *prefix;
    size_t prefix_len;
    size_t prefix_pos;
    uint8_t buf[HTTP_IO_CHUNK];
    size_t pos;
    size_t len;
    Iron_Deadline deadline;
    int64_t error;
    int eof;
    size_t base;        /* bytes of the message before the body (the head) */
    size_t taken;       /* bytes of the body handed out */
    int keeps;          /* a body cut by the time limit is kept (a request) */
    uint8_t *kept;      /* the body so far, as it can be read again */
    size_t kept_len;
} HttpReader;

/* Why a reader gave fewer bytes than asked: its transport failed, or the
 * peer closed, and then the count of the message received is kept. */
static int64_t reader_stopped(HttpReader *r) {
    if (r->error) return r->error;
    http_last.count = (int64_t)(r->base + r->taken);
    return IRON_ERR_HTTP_TRUNCATED_MESSAGE;
}

/* The task ran out of time, or was asked to stop, with the connection as
 * it was: a read may go on from there. */
static bool http_cut_short(int64_t code) {
    return code == IRON_ERR_NET_TIMEOUT || code == IRON_ERR_NET_CANCELLED;
}

/* A body ended before its last byte: when that was the time limit, keeps
 * what was read of it in `kept`, in a form that says the same to the next
 * reader: `lead` (the size line of a chunk), the decoded `body`, and
 * `tail`, the bytes after them that belong to no whole element yet. */
static int64_t reader_keep(HttpReader *r, const char *lead, const uint8_t *body,
                           size_t body_len, const char *tail, size_t tail_len) {
    int64_t error = reader_stopped(r);
    if (!r->keeps || !http_cut_short(error)) return error;
    size_t lead_len = strlen(lead);
    r->kept_len = lead_len + body_len + tail_len;
    r->kept = (uint8_t *)malloc(r->kept_len + 1);
    if (!r->kept) return IRON_ERR_NET_NO_MEMORY;
    memcpy(r->kept, lead, lead_len);
    if (body_len) memcpy(r->kept + lead_len, body, body_len);
    if (tail_len) memcpy(r->kept + lead_len + body_len, tail, tail_len);
    return error;
}

/* The same between two chunks: the `used` bytes decoded so far are one
 * chunk, and the line that was being read follows it. */
static int64_t reader_keep_chunks(HttpReader *r, const uint8_t *body, size_t used,
                                  const char *zero, const char *line, size_t line_len) {
    char lead[32] = "";
    char tail[160];
    size_t at = 0;
    if (used > 0) {
        snprintf(lead, sizeof(lead), "%zx\r\n", used);
        memcpy(tail, "\r\n", 2);
        at = 2;
    }
    size_t zero_len = strlen(zero);
    memcpy(tail + at, zero, zero_len);
    at += zero_len;
    if (line_len) memcpy(tail + at, line, line_len);
    return reader_keep(r, lead, body, used, tail, at + line_len);
}

static int reader_refill(HttpReader *r) {
    if (r->prefix_pos < r->prefix_len) return 1;
    if (r->pos < r->len) return 1;
    Iron_Result_Int_Error rr = transport_read(
        r->transport, r->buf, HTTP_IO_CHUNK, r->deadline);
    if (rr.v1.code != 0) {
        r->error = rr.v1.code;
        return 0;
    }
    if (rr.v0 == 0) {
        r->eof = 1;
        return 0;
    }
    r->pos = 0;
    r->len = (size_t)rr.v0;
    return 1;
}

static int reader_byte(HttpReader *r, uint8_t *out) {
    if (r->prefix_pos < r->prefix_len) {
        *out = r->prefix[r->prefix_pos++];
        r->taken++;
        return 1;
    }
    if (!reader_refill(r)) return 0;
    *out = r->buf[r->pos++];
    r->taken++;
    return 1;
}

static size_t reader_copy(HttpReader *r, uint8_t *out, size_t want) {
    size_t got = 0;
    while (got < want) {
        if (r->prefix_pos < r->prefix_len) {
            size_t avail = r->prefix_len - r->prefix_pos;
            size_t take = avail < want - got ? avail : want - got;
            memcpy(out + got, r->prefix + r->prefix_pos, take);
            r->prefix_pos += take;
            got += take;
            continue;
        }
        if (!reader_refill(r)) break;
        size_t avail = r->len - r->pos;
        size_t take = avail < want - got ? avail : want - got;
        memcpy(out + got, r->buf + r->pos, take);
        r->pos += take;
        got += take;
    }
    r->taken += got;
    return got;
}

static void reader_save_pending(HttpReader *r) {
    size_t prefix_left = r->prefix_len - r->prefix_pos;
    size_t buffer_left = r->len - r->pos;
    size_t total = prefix_left + buffer_left;
    if (total == 0) return;
    uint8_t *data = (uint8_t *)malloc(total);
    if (!data) return;
    if (prefix_left)
        memcpy(data, r->prefix + r->prefix_pos, prefix_left);
    if (buffer_left)
        memcpy(data + prefix_left, r->buf + r->pos, buffer_left);
    (void)http_pending_store(r->transport.socket.fd, r->transport.socket.stamp, data, total,
                             false, 0);
    r->prefix_pos = r->prefix_len;
    r->pos = r->len;
}

/* One line without its CRLF: 1. 0 when the input ended first, with what
 * there was of the line, and -1 for a line that is not one. */
static int reader_line(HttpReader *r, char *line, size_t cap, size_t *len_out) {
    size_t n = 0;
    int saw_cr = 0;
    for (;;) {
        uint8_t b = 0;
        if (!reader_byte(r, &b)) {
            if (saw_cr) line[n++] = '\r';
            *len_out = n;
            return 0;
        }
        if (saw_cr) {
            if (b != '\n') return -1;
            line[n] = 0;
            *len_out = n;
            return 1;
        }
        if (b == '\r') {
            saw_cr = 1;
            continue;
        }
        if (b == '\n' || n + 1 >= cap) return -1;
        line[n++] = (char)b;
    }
}

static int parse_hex_size(const char *line, size_t len, size_t *out) {
    size_t end = 0;
    while (end < len && line[end] != ';' && line[end] != ' ' && line[end] != '\t') end++;
    if (end == 0) return 0;
    size_t n = 0;
    for (size_t i = 0; i < end; i++) {
        unsigned char c = (unsigned char)line[i];
        unsigned digit;
        if (c >= '0' && c <= '9') digit = c - '0';
        else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
        else return 0;
        if (n > (SIZE_MAX - digit) / 16) return 0;
        n = n * 16 + digit;
    }
    size_t pos = end;
    while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) pos++;
    while (pos < len) {
        if (line[pos++] != ';') return 0;
        while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) pos++;
        size_t name = pos;
        while (pos < len && http_is_tchar((unsigned char)line[pos])) pos++;
        if (pos == name) return 0;
        while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) pos++;
        if (pos < len && line[pos] == '=') {
            pos++;
            while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) pos++;
            if (pos < len && line[pos] == '"') {
                pos++;
                int closed = 0;
                while (pos < len) {
                    unsigned char c = (unsigned char)line[pos++];
                    if (c == '"') { closed = 1; break; }
                    if (c == '\\') {
                        if (pos == len) return 0;
                        c = (unsigned char)line[pos++];
                    }
                    if ((c < 32 && c != '\t') || c == 127) return 0;
                }
                if (!closed) return 0;
            } else {
                size_t value = pos;
                while (pos < len && http_is_tchar((unsigned char)line[pos])) pos++;
                if (pos == value) return 0;
            }
            while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) pos++;
        }
    }
    *out = n;
    return 1;
}

static int read_chunked_body(HttpReader *reader, size_t max_body,
                             size_t max_trailer,
                             Iron_String *body_out, int64_t *error_out) {
    uint8_t *body = (uint8_t *)malloc(max_body + 1);
    if (!body) { *error_out = IRON_ERR_NET_NO_MEMORY; return 0; }
    size_t used = 0;
    for (;;) {
        char line[128];
        size_t line_len = 0;
        int lr = reader_line(reader, line, sizeof(line), &line_len);
        if (lr <= 0) {
            *error_out = lr < 0 ? http_malformed("chunk")
                : reader_keep_chunks(reader, body, used, "", line, line_len);
            free(body);
            return 0;
        }
        size_t chunk = 0;
        if (!parse_hex_size(line, line_len, &chunk)) {
            *error_out = http_malformed("chunk");
            free(body);
            return 0;
        }
        if (chunk == 0) {
            /* Consume and validate bounded optional trailer fields through
             * the empty line. Framing and routing fields are forbidden in
             * trailers so they cannot reinterpret the message. */
            size_t trailer_bytes = 0;
            for (;;) {
                lr = reader_line(reader, line, sizeof(line), &line_len);
                if (lr <= 0) {
                    /* (the trailers before it were valid and are handed
                     * to nobody) */
                    *error_out = lr < 0 ? http_malformed("trailer")
                        : reader_keep_chunks(reader, body, used, "0\r\n", line, line_len);
                    free(body);
                    return 0;
                }
                if (line_len == 0) break;
                if (line_len + 2 > max_trailer - trailer_bytes) {
                    http_last.limit = (int64_t)max_trailer;
                    *error_out = IRON_ERR_HTTP_HEADERS_TOO_LARGE;
                    free(body);
                    return 0;
                }
                trailer_bytes += line_len + 2;
                if (!raw_headers_valid(line, line_len) ||
                    headers_have_forbidden_framing(line, line_len)) {
                    *error_out = http_malformed("trailer");
                    free(body);
                    return 0;
                }
            }
            body[used] = 0;
            *body_out = http_slice((const char *)body, used);
            free(body);
            return 1;
        }
        if (chunk > max_body - used) {
            http_last.limit = (int64_t)max_body;
            http_last.declared = -1;
            *error_out = IRON_ERR_HTTP_BODY_TOO_LARGE;
            free(body);
            return 0;
        }
        /* Kept, the chunks so far and this one are one chunk. */
        char size_line[32];
        snprintf(size_line, sizeof(size_line), "%zx\r\n", used + chunk);
        size_t got = reader_copy(reader, body + used, chunk);
        if (got != chunk) {
            *error_out = reader_keep(reader, size_line, body, used + got, NULL, 0);
            free(body);
            return 0;
        }
        used += chunk;
        uint8_t crlf[2];
        got = reader_copy(reader, crlf, 2);
        if (got != 2) {
            *error_out = reader_keep(reader, size_line, body, used, (const char *)crlf, got);
            free(body);
            return 0;
        }
        if (crlf[0] != '\r' || crlf[1] != '\n') {
            *error_out = http_malformed("chunk");
            free(body);
            return 0;
        }
    }
}

static int read_fixed_body(HttpReader *reader, size_t len, Iron_String *body_out,
                           int64_t *error_out) {
    uint8_t *body = (uint8_t *)malloc(len + 1);
    if (!body) { *error_out = IRON_ERR_NET_NO_MEMORY; return 0; }
    size_t got = reader_copy(reader, body, len);
    if (got != len) {
        *error_out = reader_keep(reader, "", body, got, NULL, 0);
        free(body);
        return 0;
    }
    body[len] = 0;
    *body_out = http_slice((const char *)body, len);
    free(body);
    return 1;
}

static int read_close_body(HttpReader *reader, size_t max_body,
                           Iron_String *body_out, int64_t *error_out) {
    uint8_t *body = (uint8_t *)malloc(max_body + 1);
    if (!body) { *error_out = IRON_ERR_NET_NO_MEMORY; return 0; }
    size_t used = 0;
    uint8_t b;
    while (reader_byte(reader, &b)) {
        if (used == max_body) {
            http_last.limit = (int64_t)max_body;
            http_last.declared = -1;
            *error_out = IRON_ERR_HTTP_BODY_TOO_LARGE;
            free(body);
            return 0;
        }
        body[used++] = b;
    }
    if (reader->error != 0) {
        *error_out = reader->error;
        free(body);
        return 0;
    }
    body[used] = 0;
    *body_out = http_slice((const char *)body, used);
    free(body);
    return 1;
}

static int valid_method(const char *method, size_t len) {
    if (len == 0) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)method[i];
        if (!http_is_tchar(c)) return 0;
    }
    return 1;
}

static int valid_target_octets(const char *target, size_t len) {
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)target[i];
        if (c <= 32 || c >= 127 || c == '#') return 0;
        if (c == '%' &&
            (i + 2 >= len || !http_is_hex((unsigned char)target[i + 1]) ||
             !http_is_hex((unsigned char)target[i + 2]))) return 0;
        if (c == '%') i += 2;
    }
    return 1;
}

static int uri_reg_name_char(unsigned char c) {
    return isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~' ||
           c == '!' || c == '$' || c == '&' || c == '\'' || c == '(' ||
           c == ')' || c == '*' || c == '+' || c == ',' || c == ';' ||
           c == '=';
}

static int valid_authority_target(const char *target, size_t len) {
    size_t port_at = 0;
    if (target[0] == '[') {
        size_t close = 1;
        while (close < len && target[close] != ']') close++;
        if (close == 1 || close + 2 >= len || target[close + 1] != ':')
            return 0;
        size_t literal_len = close - 1;
        if ((target[1] == 'v' || target[1] == 'V') && literal_len >= 4) {
            size_t pos = 2;
            size_t hex_start = pos;
            while (pos < close && http_is_hex((unsigned char)target[pos])) pos++;
            if (pos == hex_start || pos >= close || target[pos++] != '.' ||
                pos == close) return 0;
            for (; pos < close; pos++) {
                unsigned char c = (unsigned char)target[pos];
                if (!(uri_reg_name_char(c) || c == ':')) return 0;
            }
        } else {
            if (literal_len >= 64) return 0;
            char literal[64];
            memcpy(literal, target + 1, literal_len);
            literal[literal_len] = 0;
            struct in6_addr address;
#ifdef _WIN32
            if (InetPtonA(AF_INET6, literal, &address) != 1) return 0;
#else
            if (inet_pton(AF_INET6, literal, &address) != 1) return 0;
#endif
        }
        port_at = close + 2;
    } else {
        size_t colon = 0;
        while (colon < len && target[colon] != ':') {
            unsigned char c = (unsigned char)target[colon];
            if (c == '%') colon += 3;
            else {
                if (!uri_reg_name_char(c)) return 0;
                colon++;
            }
        }
        if (colon == 0 || colon >= len) return 0;
        port_at = colon + 1;
    }
    if (port_at >= len) return 0;
    for (size_t i = port_at; i < len; i++)
        if (target[i] < '0' || target[i] > '9') return 0;
    return 1;
}

static int valid_request_target(const char *method, size_t method_len,
                                const char *target, size_t len) {
    if (len == 0 || !valid_target_octets(target, len)) return 0;
    if (len == 1 && target[0] == '*')
        return ascii_ieq_n(method, method_len, "OPTIONS", strlen("OPTIONS"));
    if (ascii_ieq_n(method, method_len, "CONNECT", strlen("CONNECT"))) {
        return valid_authority_target(target, len);
    }
    if (target[0] == '/') return 1;
    size_t scheme_end = 0;
    if (!isalpha((unsigned char)target[0])) return 0;
    while (scheme_end < len && target[scheme_end] != ':') {
        unsigned char c = (unsigned char)target[scheme_end];
        if (!(isalnum(c) || c == '+' || c == '-' || c == '.')) return 0;
        scheme_end++;
    }
    return scheme_end + 3 < len && target[scheme_end] == ':' &&
           target[scheme_end + 1] == '/' && target[scheme_end + 2] == '/' &&
           target[scheme_end + 3] != '/' && target[scheme_end + 3] != '?';
}

static void request_target_path_query(const char *method, size_t method_len,
                                      const char *target, size_t target_len,
                                      size_t *path_at, size_t *path_len,
                                      size_t *query_at, size_t *query_len) {
    size_t start = 0;
    if (target_len == 1 && target[0] == '*') {
        *path_at = 0; *path_len = 1; *query_at = 1; *query_len = 0;
        return;
    }
    if (ascii_ieq_n(method, method_len, "CONNECT", strlen("CONNECT"))) {
        *path_at = 0; *path_len = target_len;
        *query_at = target_len; *query_len = 0;
        return;
    }
    if (target[0] != '/') {
        size_t authority = 0;
        while (authority + 2 < target_len &&
               !(target[authority] == ':' && target[authority + 1] == '/' &&
                 target[authority + 2] == '/')) authority++;
        start = authority + 3;
        while (start < target_len && target[start] != '/' &&
               target[start] != '?') start++;
        if (start == target_len || target[start] == '?') {
            *path_at = target_len; *path_len = 0;
        }
    }
    size_t q = start;
    while (q < target_len && target[q] != '?') q++;
    *path_at = start;
    *path_len = q - start;
    *query_at = q < target_len ? q + 1 : target_len;
    *query_len = q < target_len ? target_len - q - 1 : 0;
}

typedef struct ParsedUrl {
    char host[HTTP_MAX_HOST + 1];   /* on IRON_ERR_HTTP_UNSUPPORTED_SCHEME: the scheme */
    char host_header[HTTP_MAX_HOST + 16];
    char target[HTTP_MAX_URL + 1];
    int64_t port;
    int secure;
    int origin_only;
    int64_t error;
    size_t error_at;                /* the byte where the text stops being a URL */
} ParsedUrl;

#define HTTP_URL_FAIL(at) \
    do { out.error = IRON_ERR_HTTP_BAD_URL; out.error_at = (at); return out; } while (0)

static ParsedUrl parse_http_url(Iron_String url) {
    ParsedUrl out;
    memset(&out, 0, sizeof(out));
    const char *s = iron_string_cstr(&url);
    size_t n = iron_string_byte_len(&url);
    if (n == 0) HTTP_URL_FAIL(0);
    if (n > HTTP_MAX_URL) HTTP_URL_FAIL(HTTP_MAX_URL);
    const char *zero = (const char *)memchr(s, '\0', n);
    if (zero != NULL) HTTP_URL_FAIL((size_t)(zero - s));

    size_t pos = 0;
    if (n >= 7 && ascii_ieq_n(s, 7, "http://", 7)) pos = 7;
    else if (n >= 8 && ascii_ieq_n(s, 8, "https://", 8)) {
        pos = 8;
        out.secure = 1;
    } else {
        const char *scheme_end = strstr(s, "://");
        if (scheme_end == NULL) HTTP_URL_FAIL(0);
        size_t scheme_len = (size_t)(scheme_end - s);
        if (scheme_len > HTTP_MAX_HOST) scheme_len = HTTP_MAX_HOST;
        memcpy(out.host, s, scheme_len);
        out.host[scheme_len] = 0;
        out.error = IRON_ERR_HTTP_UNSUPPORTED_SCHEME;
        return out;
    }

    size_t authority_end = pos;
    while (authority_end < n && s[authority_end] != '/' &&
           s[authority_end] != '?' && s[authority_end] != '#') authority_end++;
    if (authority_end == pos) HTTP_URL_FAIL(pos);
    for (size_t i = pos; i < authority_end; i++) {
        if (s[i] == '@' || (unsigned char)s[i] <= 32) HTTP_URL_FAIL(i);
    }

    size_t host_start = pos, host_end = authority_end, port_start = SIZE_MAX;
    int bracketed = 0;
    if (s[pos] == '[') {
        bracketed = 1;
        host_start = pos + 1;
        host_end = host_start;
        while (host_end < authority_end && s[host_end] != ']') host_end++;
        if (host_end == authority_end || host_end == host_start) HTTP_URL_FAIL(host_end);
        if (host_end + 1 < authority_end) {
            if (s[host_end + 1] != ':') HTTP_URL_FAIL(host_end + 1);
            port_start = host_end + 2;
        }
    } else {
        for (size_t i = pos; i < authority_end; i++) {
            if (s[i] == ':') {
                if (port_start != SIZE_MAX) HTTP_URL_FAIL(i);
                host_end = i;
                port_start = i + 1;
            }
        }
    }
    size_t host_len = host_end - host_start;
    if (host_len == 0) HTTP_URL_FAIL(host_start);
    if (host_len > HTTP_MAX_HOST) HTTP_URL_FAIL(host_start + HTTP_MAX_HOST);
    memcpy(out.host, s + host_start, host_len);
    out.host[host_len] = 0;
    out.port = out.secure ? 443 : 80;
    if (port_start != SIZE_MAX) {
        if (port_start >= authority_end) HTTP_URL_FAIL(port_start);
        int64_t port = 0;
        for (size_t i = port_start; i < authority_end; i++) {
            if (s[i] < '0' || s[i] > '9') HTTP_URL_FAIL(i);
            port = port * 10 + (s[i] - '0');
            if (port > 65535) HTTP_URL_FAIL(i);
        }
        if (port == 0) HTTP_URL_FAIL(port_start);
        out.port = port;
    }

    int default_port = (!out.secure && out.port == 80) ||
                       (out.secure && out.port == 443);
    if (bracketed) {
        if (default_port) snprintf(out.host_header, sizeof(out.host_header), "[%s]", out.host);
        else snprintf(out.host_header, sizeof(out.host_header), "[%s]:%lld", out.host, (long long)out.port);
    } else {
        if (default_port) snprintf(out.host_header, sizeof(out.host_header), "%s", out.host);
        else snprintf(out.host_header, sizeof(out.host_header), "%s:%lld", out.host, (long long)out.port);
    }

    size_t target_start = authority_end;
    out.origin_only = target_start == n ||
        (target_start + 1 == n && s[target_start] == '/');
    size_t fragment = target_start;
    while (fragment < n && s[fragment] != '#') fragment++;
    size_t target_len = fragment - target_start;
    /* Where target[0] is in the URL: one byte earlier when the "/" before
     * a query was added here. */
    size_t target_at = target_start;
    if (target_len == 0) {
        strcpy(out.target, "/");
    } else if (s[target_start] == '?') {
        if (target_len + 1 > HTTP_MAX_URL) HTTP_URL_FAIL(target_start + HTTP_MAX_URL - 1);
        out.target[0] = '/';
        memcpy(out.target + 1, s + target_start, target_len);
        out.target[target_len + 1] = 0;
        target_at = target_start - 1;
    } else {
        if (s[target_start] != '/') HTTP_URL_FAIL(target_start);
        if (target_len > HTTP_MAX_URL) HTTP_URL_FAIL(target_start + HTTP_MAX_URL);
        memcpy(out.target, s + target_start, target_len);
        out.target[target_len] = 0;
    }
    for (size_t i = 0; out.target[i]; i++) {
        unsigned char c = (unsigned char)out.target[i];
        if (c <= 32 || c == 127) HTTP_URL_FAIL(target_at + i);
    }
    return out;
}

/* A URL that did not parse: keep where it stopped being one, or the
 * scheme that is not supported. */
static int64_t http_url_failed(const ParsedUrl *parsed) {
    http_last.count = (int64_t)parsed->error_at;
    if (parsed->error == IRON_ERR_HTTP_UNSUPPORTED_SCHEME)
        http_last_host(parsed->host, 0);
    return parsed->error;
}

/* The port a listening descriptor is bound to, or -1 with the system's
 * error number in *sys (0: an address family that has no port). */
static int64_t http_local_port(int64_t fd, int *sys) {
    struct sockaddr_storage ss;
    memset(&ss, 0, sizeof(ss));
    *sys = 0;
#ifdef _WIN32
    int len = (int)sizeof(ss);
    if (getsockname((SOCKET)fd, (struct sockaddr *)&ss, &len) != 0) {
        *sys = http_sys_error();
        return -1;
    }
#else
    socklen_t len = (socklen_t)sizeof(ss);
    if (getsockname((int)fd, (struct sockaddr *)&ss, &len) != 0) {
        *sys = http_sys_error();
        return -1;
    }
#endif
    if (ss.ss_family == AF_INET) return (int64_t)ntohs(((struct sockaddr_in *)&ss)->sin_port);
    if (ss.ss_family == AF_INET6) return (int64_t)ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
    return -1;
}

/* A listen that failed in iron_net.c: an argument, the name, or the
 * system (address in use, permission), with the host and port asked for. */
static int64_t http_listen_failed(Iron_String host, int64_t port, int64_t code) {
    http_last_copy(http_last.host, sizeof(http_last.host),
                   iron_string_cstr(&host), iron_string_byte_len(&host));
    http_last.port = port;
    code = http_net_failed(code);
    if (http_last.word[0] != '\0') code = IRON_ERR_HTTP_INVALID_ARGUMENT;
    return code;
}

/* An accept that failed: the port of the listener goes with a failure of
 * the system. */
static int64_t http_accept_failed(int64_t listen_fd, int64_t code) {
    code = http_net_failed(code);
    if (code != IRON_ERR_NET_TIMEOUT && http_last.sys != 0) {
        int ignored = 0;
        int64_t port = http_local_port(listen_fd, &ignored);
        http_last.port = port > 0 ? port : 0;
    }
    return code;
}

/* ── HttpServer and HttpConnection own their socket (#1970) ────────────────
 * Both are small records a program copies freely, and both used to be the
 * descriptor number alone: a close through one copy left every other copy
 * naming a number the system hands out again, so a second close, a read
 * or a send through such a copy acted on another file or socket of the
 * program. They are now registered in iron_net.c as the sockets of the
 * net module are, and carry the stamp of the registration: close ends it,
 * a later close through any copy does nothing, and every other call
 * through such a copy is IRON_ERR_NET_CLOSED without a descriptor being
 * touched. A call holds the registration while it runs, so a close in
 * another task waits for it to leave before the number is given back. */

Iron_HttpServer Iron_http__listen(Iron_String host, int64_t port) {
    Iron_HttpServer out = { -1, 0 };
    http_last_begin(0);
    http_last.phase = "listen";
    http_net_begin();
    Iron_Result_TcpListener_Error lr = iron_net_tcp_listen_raw(host, port);
    if (lr.v1.code != 0) {
        http_last_end(http_listen_failed(host, port, lr.v1.code));
        return out;
    }
    int64_t stamp = iron_net_adopt(lr.v0.fd, false);
    if (stamp == 0) {
        Iron_tcplistener_close(lr.v0);
        http_last_end(IRON_ERR_NET_NO_MEMORY);
        return out;
    }
    out.fd = lr.v0.fd;
    out.stamp = stamp;
    return out;
}

Iron_HttpConnection Iron_httpserver__accept(Iron_HttpServer server,
                                            int64_t timeout) {
    Iron_HttpConnection out = { -1, 0 };
    if (http_last_begin_wait(timeout, "accept")) return out;
    http_last.phase = "accept";
    if (timeout < 0) {
        http_last_end(http_bad_argument("timeout"));
        return out;
    }
    /* Held here as well as inside the accept, so that the port of a
     * failure is asked of this listener and of nothing that got its
     * number. */
    void *hold = NULL;
    int refused = iron_net_hold(server.fd, server.stamp, &hold);
    if (refused) {
        http_last_end(refused);
        return out;
    }
    Iron_TcpListener listener = { server.fd, server.stamp };
    http_net_begin();
    Iron_Result_TcpSocket_Error ar = Iron_TcpListener_accept_result(listener, timeout);
    if (ar.v1.code != 0) {
        int64_t code = ar.v1.code == IRON_ERR_NET_CLOSED
            ? ar.v1.code : http_accept_failed(server.fd, ar.v1.code);
        iron_net_release(hold);
        http_last_end(code);
        return out;
    }
    iron_net_release(hold);
    iron_net_set_nodelay(ar.v0.fd);
    out.fd = ar.v0.fd;
    out.stamp = ar.v0.stamp;
    return out;
}

/* The port of a listening descriptor for the Iron side: -1 and the cause.
 * A descriptor that is not open is a server the program closed. */
static int64_t http_port_of(int64_t fd) {
    int sys = 0;
    int64_t port = http_local_port(fd, &sys);
    if (port >= 0) return port;
    http_last.phase = "listen";
#ifdef _WIN32
    int closed = sys == WSAENOTSOCK || sys == WSAEBADF;
#else
    int closed = sys == EBADF;
#endif
    if (closed) {
        http_last_end(IRON_ERR_NET_CLOSED);
    } else {
        http_last.sys = sys;
        http_last_end(sys != 0 ? iron_net_code_of_sys(sys)
                               : IRON_ERR_NET_AF_NOT_SUPPORTED);
    }
    return -1;
}

int64_t Iron_httpserver__port(Iron_HttpServer server) {
    http_last_begin(0);
    void *hold = NULL;
    int refused = iron_net_hold(server.fd, server.stamp, &hold);
    if (refused) {
        http_last.phase = "listen";
        http_last_end(refused);
        return -1;
    }
    int64_t port = http_port_of(server.fd);
    iron_net_release(hold);
    return port;
}

void Iron_httpserver_close(Iron_HttpServer server) {
    /* A value that owns nothing closes nothing. */
    if (server.stamp == 0) return;
    Iron_TcpListener l = { server.fd, server.stamp };
    Iron_tcplistener_close(l);
}

void Iron_httpconnection_close(Iron_HttpConnection connection) {
    /* A handler often closes right after answering a request it rejected
     * (too large, malformed) with part of it still unread: a plain close
     * would reset the connection and the client could lose the answer.
     * The registration ends first: a reader still inside a call drops
     * what it reads ahead once it sees the close, and what was kept
     * before is dropped here. */
    iron_net_close_lingering(connection.fd, connection.stamp, false);
    http_pending_clear(connection.fd, connection.stamp);
}

void iron_http_connection_taken(Iron_HttpConnection connection) {
    http_pending_clear(connection.fd, connection.stamp);
}

/* A call on a plain connection is over with `code`: what the socket
 * reported after another task closed the connection is that close, and
 * nothing read ahead is kept for a connection that is gone, closed or
 * taken by a WebSocket while the call ran. The one that ends the
 * connection drops what was kept after it ended it, and this asks after
 * it stored, so whichever comes last finds the bytes. */
static int64_t http_connection_end(Iron_HttpConnection connection, void *hold,
                                   int64_t code) {
    if (code != 0 && iron_net_hold_closing(hold)) code = IRON_ERR_NET_CLOSED;
    if (!iron_net_hold_names(hold, connection.stamp))
        http_pending_clear(connection.fd, connection.stamp);
    iron_net_release(hold);
    return code;
}

Iron_HttpsServer Iron_http__listen_tls(Iron_String host, int64_t port,
                                       Iron_String certificate_file,
                                       Iron_String private_key_file) {
    Iron_HttpsServer out = { -1, 0 };
    http_last_begin(0);
    http_last.phase = "tls";
    Iron_TlsContextResult tls = iron_tls_server_context_new(
        certificate_file, private_key_file);
    if (tls.error.kind != IRON_TLS_OK) {
        http_last_end(http_tls_failed(&tls.error));
        return out;
    }
    http_last.phase = "listen";
    http_net_begin();
    Iron_Result_TcpListener_Error listener = iron_net_tcp_listen_raw(host, port);
    if (listener.v1.code != 0) {
        iron_tls_server_context_free(tls.context);
        http_last_end(http_listen_failed(host, port, listener.v1.code));
        return out;
    }
    HttpTlsServer *state = (HttpTlsServer *)calloc(1, sizeof(*state));
    int64_t handle = 0;
    if (state) {
        state->fd = listener.v0.fd;
        state->context = tls.context;
        handle = http_handle_register(HTTP_HANDLE_TLS_SERVER, state);
    }
    if (handle == 0) {
        free(state);
        Iron_tcplistener_close(listener.v0);
        iron_tls_server_context_free(tls.context);
        http_last_end(IRON_ERR_NET_NO_MEMORY);
        return out;
    }
    out.fd = listener.v0.fd;
    out.context = handle;
    return out;
}

/* The work of accept_tcp; the code, with the cause recorded. */
static int64_t https_accept_tcp(Iron_HttpsServer server, int64_t timeout,
                                Iron_HttpsPendingConnection *out) {
    out->fd = -1;
    out->context = 0;
    http_last.phase = "accept";
    if (timeout < 0) return http_bad_argument("timeout");
    HttpTlsServer *state = (HttpTlsServer *)http_handle_pin(
        HTTP_HANDLE_TLS_SERVER, server.context);
    if (!state) return IRON_ERR_NET_CLOSED;
    Iron_TlsServerContext *context = state->context;
    if (!iron_tls_server_context_retain(context)) {
        http_handle_unpin(server.context);
        return http_tls_failed_kind(IRON_TLS_CONTEXT);
    }
    /* Wait in slices: a server closed by another task (the shutdown
     * pattern of the guide) is noticed within one slice even where
     * shutting the listener down does not wake the wait (macOS). The
     * descriptor stays open, and its number this server's, until this
     * call has left (http_handle_retire in close). */
    int64_t listen_fd = state->fd;
    Iron_TcpListener listener = { listen_fd, 0 };
    Iron_Deadline deadline = Iron_deadline_from_timeout_ms(timeout);
    Iron_Result_TcpSocket_Error accepted;
    int closed = 0;
    for (;;) {
        int remaining = Iron_deadline_remaining_ms(deadline);
        if (remaining < 0) remaining = 0;
        int slice = remaining > 100 ? 100 : remaining;
        http_net_begin();
        accepted = Iron_TcpListener_accept_result(listener, slice);
        if (http_handle_closing(server.context)) {
            if (accepted.v1.code == 0) Iron_tcpsocket_close(accepted.v0);
            accepted.v0.fd = -1;
            accepted.v1.code = IRON_ERR_NET_CLOSED;
            closed = 1;
            break;
        }
        if (accepted.v1.code != IRON_ERR_NET_TIMEOUT || slice == remaining) break;
    }
    if (accepted.v1.code != 0) {
        /* A server closed under the wait is closed, whatever the system
         * said of the descriptor on the way. */
        int64_t code = closed ? IRON_ERR_NET_CLOSED
                              : http_accept_failed(listen_fd, accepted.v1.code);
        http_handle_unpin(server.context);
        iron_tls_server_context_free(context);
        return code;
    }
    http_handle_unpin(server.context);
    iron_net_set_nodelay(accepted.v0.fd);
    HttpTlsPending *pending = (HttpTlsPending *)calloc(1, sizeof(*pending));
    int64_t handle = 0;
    if (pending) {
        pending->fd = accepted.v0.fd;
        pending->context = context;
        handle = http_handle_register(HTTP_HANDLE_TLS_PENDING, pending);
    }
    if (handle == 0) {
        free(pending);
        Iron_tcpsocket_close(accepted.v0);
        iron_tls_server_context_free(context);
        return IRON_ERR_NET_NO_MEMORY;
    }
    out->fd = accepted.v0.fd;
    out->context = handle;
    return 0;
}

Iron_HttpsPendingConnection Iron_httpsserver__accept_tcp(
    Iron_HttpsServer server, int64_t timeout) {
    Iron_HttpsPendingConnection out = { -1, 0 };
    if (http_last_begin_wait(timeout, "accept")) return out;
    http_last_end(https_accept_tcp(server, timeout, &out));
    return out;
}

/* Handshake and close both consume the pending connection: whichever
 * comes first takes the socket and the context reference, and the value
 * names nothing afterwards. */
static HttpTlsPending *https_pending_take(Iron_HttpsPendingConnection connection) {
    HttpTlsPending *pending = (HttpTlsPending *)http_handle_begin_close(
        HTTP_HANDLE_TLS_PENDING, connection.context);
    if (pending) http_handle_retire(connection.context);
    return pending;
}

/* The work of handshake; the code, with the cause recorded. */
static int64_t https_handshake(Iron_HttpsPendingConnection connection,
                               int64_t timeout, Iron_HttpsConnection *out) {
    out->fd = -1;
    out->tls = 0;
    http_last.phase = "tls";
    HttpTlsPending *pending = https_pending_take(connection);
    if (!pending) return IRON_ERR_NET_CLOSED;
    Iron_TcpSocket socket = { pending->fd, 0 };
    Iron_TlsServerContext *context = pending->context;
    free(pending);
    /* (the connection is consumed, whatever the handshake gives) */
    if (timeout < 0 || iron_task_cancelled()) {
        Iron_tcpsocket_close(socket);
        iron_tls_server_context_free(context);
        return timeout < 0 ? http_bad_argument("timeout") : IRON_ERR_NET_CANCELLED;
    }
    Iron_Deadline deadline = Iron_deadline_from_timeout_ms(timeout);
    Iron_TlsStreamResult tls = iron_tls_server_accept(
        context, socket, deadline);
    iron_tls_server_context_free(context);
    if (tls.error.kind != IRON_TLS_OK) {
        Iron_tcpsocket_close(socket);
        return http_tls_failed(&tls.error);
    }
    HttpTlsConnection *state = (HttpTlsConnection *)calloc(1, sizeof(*state));
    int64_t handle = 0;
    if (state) {
        state->fd = socket.fd;
        state->tls = tls.stream;
        iron_mutex_init(&state->send_lock);
        handle = http_handle_register(HTTP_HANDLE_TLS_CONNECTION, state);
    }
    if (handle == 0) {
        if (state) iron_mutex_destroy(&state->send_lock);
        free(state);
        iron_tls_stream_close(tls.stream);
        Iron_tcpsocket_close(socket);
        return IRON_ERR_NET_NO_MEMORY;
    }
    out->fd = socket.fd;
    out->tls = handle;
    return 0;
}

Iron_HttpsConnection Iron_httpspendingconnection__handshake(
    Iron_HttpsPendingConnection connection, int64_t timeout) {
    Iron_HttpsConnection out;
    http_last_begin(timeout);
    http_last_end(https_handshake(connection, timeout, &out));
    return out;
}

void Iron_httpspendingconnection_close(Iron_HttpsPendingConnection connection) {
    HttpTlsPending *pending = https_pending_take(connection);
    if (!pending) return;
    http_pending_clear(pending->fd, 0);
    Iron_TcpSocket socket = { pending->fd, 0 };
    Iron_tcpsocket_close(socket);
    iron_tls_server_context_free(pending->context);
    free(pending);
}

Iron_HttpsConnection Iron_httpsserver__accept(Iron_HttpsServer server,
                                              int64_t timeout) {
    Iron_HttpsConnection out = { -1, 0 };
    if (http_last_begin_wait(timeout, "accept")) return out;
    if (timeout < 0) {
        http_last.phase = "accept";
        http_last_end(http_bad_argument("timeout"));
        return out;
    }
    /* One budget for the connection and its handshake. */
    Iron_Deadline deadline = Iron_deadline_from_timeout_ms(timeout);
    Iron_HttpsPendingConnection pending;
    int64_t code = https_accept_tcp(server, Iron_deadline_remaining_ms(deadline),
                                    &pending);
    if (code == 0)
        code = https_handshake(pending, Iron_deadline_remaining_ms(deadline), &out);
    http_last_end(code);
    return out;
}

int64_t Iron_httpsserver__port(Iron_HttpsServer server) {
    http_last_begin(0);
    HttpTlsServer *state = (HttpTlsServer *)http_handle_pin(
        HTTP_HANDLE_TLS_SERVER, server.context);
    if (!state) {
        http_last.phase = "listen";
        http_last_end(IRON_ERR_NET_CLOSED);
        return -1;
    }
    int64_t port = http_port_of(state->fd);
    http_handle_unpin(server.context);
    return port;
}

void Iron_httpsserver_close(Iron_HttpsServer server) {
    HttpTlsServer *state = (HttpTlsServer *)http_handle_begin_close(
        HTTP_HANDLE_TLS_SERVER, server.context);
    if (!state) return;
    /* Wake a task waiting in accept on this server; the descriptor is
     * closed once that task has left. */
    http_shutdown_fd(state->fd);
    http_handle_retire(server.context);
    Iron_TcpListener listener = { state->fd, 0 };
    Iron_tcplistener_close(listener);
    iron_tls_server_context_free(state->context);
    free(state);
}

void Iron_httpsconnection_close(Iron_HttpsConnection connection) {
    HttpTlsConnection *state = (HttpTlsConnection *)http_handle_begin_close(
        HTTP_HANDLE_TLS_CONNECTION, connection.tls);
    if (!state) return;
    /* A task still reading or writing on this connection is pinned to it:
     * the shutdown makes its wait return, and the stream is freed after
     * it has left. A connection nobody else is using is closed as before,
     * with the TLS close notification. */
    iron_mutex_lock(&http_handle_lock);
    HttpHandleSlot *slot = http_handle_find_locked(0, connection.tls);
    int in_use = slot && slot->users > 0;
    iron_mutex_unlock(&http_handle_lock);
    if (in_use) http_shutdown_fd(state->fd);
    http_handle_retire(connection.tls);
    http_pending_clear(state->fd, 0);
    iron_tls_stream_close(state->tls);
    Iron_TcpSocket socket = { state->fd, 0 };
    Iron_tcpsocket_close(socket);
    iron_mutex_destroy(&state->send_lock);
    free(state);
}

/* For the WebSocket upgrade of an HTTPS connection (iron_websocket.c),
 * which on success owns the socket and the TLS stream from then on.
 * `take` gives the two exclusively: it waits for calls in progress on the
 * connection, and until `taken` or `give_back` every other call through
 * the value finds it closed. `taken` ends the registration without closing
 * anything (a later HttpsConnection.close does nothing); `give_back`
 * leaves the connection as it was. */
bool iron_http_tls_connection_take(Iron_HttpsConnection connection,
                                   int64_t *fd, Iron_TlsStream **tls) {
    HttpTlsConnection *state = (HttpTlsConnection *)http_handle_begin_close(
        HTTP_HANDLE_TLS_CONNECTION, connection.tls);
    if (!state) return false;
    http_handle_wait_idle(connection.tls);
    *fd = state->fd;
    *tls = state->tls;
    return true;
}

void iron_http_tls_connection_taken(Iron_HttpsConnection connection) {
    iron_mutex_lock(&http_handle_lock);
    HttpHandleSlot *slot = http_handle_find_locked(
        HTTP_HANDLE_TLS_CONNECTION, connection.tls);
    HttpTlsConnection *state = slot ? (HttpTlsConnection *)slot->object : NULL;
    iron_mutex_unlock(&http_handle_lock);
    if (!state) return;
    http_handle_retire(connection.tls);
    iron_mutex_destroy(&state->send_lock);
    free(state);
}

void iron_http_tls_connection_give_back(Iron_HttpsConnection connection) {
    http_handle_restore(connection.tls);
}

/* `Http.file_response` reads its file as `IO.read_file_max` does, so the
 * same paths are refused (a zero byte, a directory) and the cause is the
 * thread's last file error, which http.iron reads. */
#ifdef IRON_TASKS_VIRTUAL
static IronTaskSlot http_file_size_slot;
#define http_file_size (*(int64_t *)iron_task_slot(&http_file_size_slot, sizeof(int64_t)))
#else
static _Thread_local int64_t http_file_size;   /* of a file over the limit, -1: not known */
#endif
#ifdef IRON_TASKS_VIRTUAL
static IronTaskSlot http_file_errno_slot;
#define http_file_errno (*(int64_t *)iron_task_slot(&http_file_errno_slot, sizeof(int64_t)))
#else
static _Thread_local int64_t http_file_errno;
#endif

Iron_String Iron_http__read_file(Iron_String path, int64_t max_bytes) {
    Iron_String data = Iron_io__read(path, max_bytes);
    int64_t code = Iron_filehandle__error_code();
    http_file_size = -1;
    http_file_errno = Iron_filehandle__error_errno();
    if (code == IRON_ERR_IO_TOO_LARGE) {
        /* The limit is what `io` keeps; the size is what a caller of
         * file_response wants next to it. */
#ifdef _WIN32
        struct _stat64 st;
        if (_stat64(iron_string_cstr(&path), &st) == 0) http_file_size = (int64_t)st.st_size;
#else
        struct stat st;
        if (stat(iron_string_cstr(&path), &st) == 0) http_file_size = (int64_t)st.st_size;
#endif
    } else if (code == IRON_ERR_IO_IS_DIRECTORY && http_file_errno == 0) {
        /* Opening a directory succeeds on POSIX systems, so `io` has no
         * error number for it: this is the one reading it gives. */
        http_file_errno = EISDIR;
    }
    return data;
}

int64_t Iron_http__file_size(void) { return http_file_size; }
int64_t Iron_http__file_errno(void) { return http_file_errno; }

/* The system's text for the error number of the last file_response, or ""
 * when the failure has none. */
Iron_String Iron_http__file_text(void) {
    if (http_file_errno == 0) return http_str("");
    return http_str(strerror((int)http_file_errno));
}

/* Whether `value` can be the value of one header field: no control byte
 * but a tab, so it cannot end the line and start another field. */
bool Iron_http__field_value_ok(Iron_String value) {
    const unsigned char *p = (const unsigned char *)iron_string_cstr(&value);
    size_t n = iron_string_byte_len(&value);
    for (size_t i = 0; i < n; i++) {
        if ((p[i] < 0x20 && p[i] != '\t') || p[i] == 0x7f) return false;
    }
    return true;
}

/* Whether the last Iron_http__header found no such field: an absent field
 * and a field with an empty value both give "". */
#ifdef IRON_TASKS_VIRTUAL
static IronTaskSlot http_header_absent_slot;
#define http_header_absent (*(bool *)iron_task_slot(&http_header_absent_slot, sizeof(bool)))
#else
static _Thread_local bool http_header_absent;
#endif

Iron_String Iron_http__header(Iron_String headers, Iron_String name) {
    const char *value = NULL;
    size_t value_len = 0;
    http_header_absent = !header_value_span(
        iron_string_cstr(&headers), iron_string_byte_len(&headers),
        iron_string_cstr(&name), iron_string_byte_len(&name),
        &value, &value_len);
    if (http_header_absent) return http_str("");
    return http_slice(value, value_len);
}

bool Iron_http__header_absent(void) { return http_header_absent; }

/* A request that was cut by the time limit is given back to the
 * connection: its head, and what was read of its body in `rest`. The next
 * read_request reads it from the beginning and goes on where this one
 * stopped (#2458). Returns `error`, the reason of the cut. */
static int64_t request_give_back(HttpTransport transport, HttpHead *h, size_t head_len,
                                 const uint8_t *rest, size_t rest_len,
                                 size_t continue_sent, int64_t error) {
    uint8_t *data = h->data;
    h->data = NULL;
    if (rest_len) {
        uint8_t *grown = (uint8_t *)realloc(data, head_len + rest_len);
        if (!grown) {
            free(data);
            return IRON_ERR_NET_NO_MEMORY;
        }
        data = grown;
        memcpy(data + head_len, rest, rest_len);
    }
    return http_pending_store(transport.socket.fd, transport.socket.stamp, data,
                              head_len + rest_len, true, continue_sent)
        ? error : IRON_ERR_NET_NO_MEMORY;
}

#define HTTP_CONTINUE "HTTP/1.1 100 Continue\r\n\r\n"

/* Reads one request into *out. The code, with the cause recorded; on a
 * failure *out is left empty. */
static int64_t read_request_into(HttpTransport transport,
                                 int64_t max_header_bytes,
                                 int64_t max_body_bytes,
                                 int64_t timeout, Iron_HttpRequest *out) {
    http_last.phase = "receive";
    if (max_header_bytes < 16 ||
        (uint64_t)max_header_bytes > (uint64_t)(SIZE_MAX - 1))
        return http_bad_argument("max_header_bytes");
    if (max_body_bytes < 0 ||
        (uint64_t)max_body_bytes > (uint64_t)(SIZE_MAX - 1))
        return http_bad_argument("max_body_bytes");
    if (timeout < 0) return http_bad_argument("timeout");
    Iron_Deadline deadline = Iron_deadline_from_timeout_ms(timeout);
    HttpHead h = receive_head(transport, (size_t)max_header_bytes, deadline);
    if (h.error) {
        if (http_cut_short(h.error) && h.len > 0)
            return request_give_back(transport, &h, h.len, NULL, 0, 0, h.error);
        free(h.data);
        return h.error;
    }
    const char *data = (const char *)h.data;
    int64_t error = 0;
    /* A request read again after a cut: its 100 Continue may be out. */
    size_t continue_sent = h.continue_sent;
    /* The start line ends at the first CRLF, which is the one at the
     * marker itself when the message has no header lines. */
    size_t line_end = find_crlf(data, 0, h.marker + 2);
    if (line_end == SIZE_MAX) {
        free(h.data);
        return http_malformed("request line");
    }
    Iron_View_uint8_t line = {h.data, (int64_t)line_end};
    int64_t sp1 = 0, sp2 = 0;
    int64_t version = Iron_http_kernel_request_line(line, &sp1, &sp2);
    int version_11 = version == 11;
    if (!version) {
        free(h.data);
        return http_malformed("request line");
    }
    size_t target_len = sp2 - sp1 - 1;
    const char *target = data + sp1 + 1;
    if (!valid_request_target(data, sp1, target, target_len)) {
        free(h.data);
        return http_malformed("target");
    }
    size_t headers_start = line_end + 2;
    size_t headers_len = h.marker >= headers_start ? h.marker - headers_start : 0;
    const char *fields_c = data + headers_start;
    Iron_View_uint8_t fields = {h.data + headers_start, (int64_t)headers_len};
    int64_t host_len = 0;
    int64_t hosts = Iron_http_kernel_headers(fields, false, &host_len);
    size_t content_len = 0;
    int content_present = 0;
    int has_te = 0;
    int chunked = 0;
    if (hosts < 0) error = http_malformed("header");
    else if (hosts > 1 || (version_11 && hosts != 1) || (hosts && host_len == 0))
        error = http_malformed("host");
    else if (!parse_content_length(fields_c, headers_len,
                                   &content_len, &content_present))
        error = IRON_ERR_HTTP_BAD_CONTENT_LENGTH;
    else if (!parse_transfer_encoding(fields_c, headers_len, &has_te, &chunked))
        error = http_malformed("transfer-encoding");
    else if (has_te && content_present)
        error = http_malformed("transfer-encoding");
    else if (has_te && !chunked)
        error = IRON_ERR_HTTP_UNSUPPORTED_TRANSFER;
    else if (content_len > (size_t)max_body_bytes) {
        http_last.limit = max_body_bytes;
        http_last.declared = content_len > (size_t)INT64_MAX
            ? INT64_MAX : (int64_t)content_len;
        error = IRON_ERR_HTTP_BODY_TOO_LARGE;
    }
    const char *expect_value = NULL;
    size_t expect_len = 0;
    int expect_continue = 0;
    if (!error) {
        int expect_count = header_count(fields_c, headers_len, "Expect");
        expect_continue = expect_count == 1 &&
            header_value_span(fields_c, headers_len, "Expect", sizeof("Expect") - 1,
                              &expect_value, &expect_len) &&
            ascii_ieq_n(expect_value, expect_len,
                        "100-continue", strlen("100-continue"));
        if (expect_count > 0 && !expect_continue) error = http_malformed("expect");
    }
    if (!error && expect_continue &&
        (chunked || (content_present && content_len > 0)) &&
        continue_sent < strlen(HTTP_CONTINUE)) {
        http_last.phase = "send";
        error = send_all(
            transport, (const uint8_t *)HTTP_CONTINUE + continue_sent,
            strlen(HTTP_CONTINUE) - continue_sent, deadline);
        if (error) {
            /* The phase of the failure is the one it happened in. */
            if (http_cut_short(error))
                return request_give_back(transport, &h, h.len, NULL, 0,
                                         continue_sent + (size_t)http_last.count, error);
        } else {
            continue_sent = strlen(HTTP_CONTINUE);
            http_last.phase = "receive";
        }
    }
    if (error) {
        free(h.data);
        return error;
    }
    Iron_String body = http_str("");
    HttpReader reader;
    memset(&reader, 0, sizeof(reader));
    reader.transport = transport;
    reader.prefix = h.data + h.marker + 4;
    reader.prefix_len = h.len - (h.marker + 4);
    reader.deadline = deadline;
    reader.base = h.marker + 4;
    reader.keeps = 1;
    if (chunked) {
        iron_string_release(&body);
        if (!read_chunked_body(&reader, (size_t)max_body_bytes,
                               (size_t)max_header_bytes, &body, &error))
            body = http_str("");
    } else if (content_present && content_len > 0) {
        iron_string_release(&body);
        if (!read_fixed_body(&reader, content_len, &body, &error))
            body = http_str("");
    }
    if (error) {
        iron_string_release(&body);
        if (http_cut_short(error))
            error = request_give_back(transport, &h, h.marker + 4, reader.kept,
                                      reader.kept_len, continue_sent, error);
        free(reader.kept);
        free(h.data);
        return error;
    }
    reader_save_pending(&reader);
    Iron_httprequest_dispose(*out);
    out->method = http_slice(data, sp1);
    out->target = http_slice(target, target_len);
    out->version = http_slice(data + sp2 + 1, line_end - sp2 - 1);
    size_t path_at = 0, path_len = 0, query_at = 0, query_len = 0;
    request_target_path_query(data, sp1, target, target_len,
                              &path_at, &path_len, &query_at, &query_len);
    out->path = http_slice(target + path_at, path_len);
    out->query = http_slice(target + query_at, query_len);
    out->headers = http_slice(fields_c, headers_len);
    out->body = body;
    int requests_close = header_has_token(
        fields_c, headers_len, "Connection", "close");
    int requests_keep_alive = header_has_token(
        fields_c, headers_len, "Connection", "keep-alive");
    out->keep_alive = version_11 ? !requests_close
                                 : requests_keep_alive && !requests_close;
    free(h.data);
    return 0;
}

Iron_HttpRequest Iron_httpconnection__read_request(Iron_HttpConnection connection,
                                                    int64_t max_header_bytes,
                                                    int64_t max_body_bytes,
                                                    int64_t timeout) {
    Iron_HttpRequest out = http_request_empty();
    if (http_last_begin_wait(timeout, "receive")) return out;
    void *hold = NULL;
    int refused = iron_net_hold(connection.fd, connection.stamp, &hold);
    if (refused) {
        http_last.phase = "receive";
        http_last_end(refused);
        return out;
    }
    HttpTransport transport = { { connection.fd, connection.stamp }, NULL, NULL, NULL };
    int64_t code = read_request_into(transport, max_header_bytes,
                                     max_body_bytes, timeout, &out);
    http_last_end(http_connection_end(connection, hold, code));
    return out;
}

Iron_HttpRequest Iron_httpsconnection__read_request(Iron_HttpsConnection connection,
                                                     int64_t max_header_bytes,
                                                     int64_t max_body_bytes,
                                                     int64_t timeout) {
    Iron_HttpRequest out = http_request_empty();
    if (http_last_begin_wait(timeout, "receive")) return out;
    HttpTlsConnection *state = (HttpTlsConnection *)http_handle_pin(
        HTTP_HANDLE_TLS_CONNECTION, connection.tls);
    if (!state) {
        http_last.phase = "receive";
        http_last_end(IRON_ERR_NET_CLOSED);
        return out;
    }
    HttpTransport transport = { { state->fd, 0 }, state->tls, NULL, &state->send_lock };
    int64_t code = read_request_into(transport, max_header_bytes,
                                     max_body_bytes, timeout, &out);
    http_handle_unpin(connection.tls);
    http_last_end(code);
    return out;
}

static const char *status_reason(int64_t status) {
    switch (status) {
        case 100: return "Continue";
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 413: return "Content Too Large";
        case 415: return "Unsupported Media Type";
        case 422: return "Unprocessable Content";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default: return "Status";
    }
}

static Iron_HttpResponse http_response_owned(int64_t status,
                                              Iron_String headers,
                                              Iron_String body) {
    Iron_HttpResponse out;
    memset(&out, 0, sizeof(out));
    out.status = status;
    out.reason = http_str(status_reason(status));
    out.headers = headers;
    out.body = body;
    return out;
}

/* Strings are immutable and reference counted: a response shares the
 * caller's header and body strings (one more reference) instead of copying
 * the body. */
static Iron_String http_share(Iron_String s) {
    iron_string_retain(&s);
    return s;
}

/* `Http.response`: a status outside 100..999 or header lines that are not
 * header lines are refused here, with the cause recorded, and the answer
 * is then an empty response the wrapper does not hand out. */
Iron_HttpResponse Iron_http__response(int64_t status, Iron_String headers,
                                       Iron_String body) {
    http_last_begin(0);
    if (status < 100 || status > 999) {
        http_last_end(http_bad_argument("status"));
        return http_response_empty();
    }
    if (!raw_headers_valid(iron_string_cstr(&headers), iron_string_byte_len(&headers))) {
        http_last_end(http_bad_argument("headers"));
        return http_response_empty();
    }
    return http_response_owned(status, http_share(headers), http_share(body));
}

/* The three below are called with a status the wrapper has checked. */
Iron_HttpResponse Iron_http__json_response(int64_t status, Iron_String body) {
    return http_response_owned(
        status, http_str("Content-Type: application/json; charset=utf-8"),
        http_share(body));
}

Iron_HttpResponse Iron_http__html_response(int64_t status, Iron_String body) {
    return http_response_owned(
        status, http_str("Content-Type: text/html; charset=utf-8"),
        http_share(body));
}

Iron_HttpResponse Iron_http__text_response(int64_t status, Iron_String body) {
    return http_response_owned(
        status, http_str("Content-Type: text/plain; charset=utf-8"),
        http_share(body));
}

/* Format the generated response fields without snprintf, which showed in
 * profiles. Informational and 204 responses omit Content-Length. */
static int http_status_head(char *out, size_t cap, int64_t status,
                            const char *reason, size_t reason_len,
                            size_t body_len, bool keep_alive) {
    int include_length = !((status >= 100 && status < 200) || status == 204);
    char num[24];
    int nl = 0;
    size_t v = body_len;
    do { num[nl++] = (char)('0' + v % 10); v /= 10; } while (v && nl < 22);
    const char *conn = keep_alive ? "keep-alive" : "close";
    size_t conn_len = keep_alive ? 10 : 5;
    size_t need = 9 + 3 + 1 + reason_len +
                  (include_length ? 18 + (size_t)nl : 0) +
                  14 + conn_len + 2;
    if (need >= cap || status < 100 || status > 999) return -1;
    char *p = out;
    memcpy(p, "HTTP/1.1 ", 9); p += 9;
    *p++ = (char)('0' + status / 100);
    *p++ = (char)('0' + status / 10 % 10);
    *p++ = (char)('0' + status % 10);
    *p++ = ' ';
    memcpy(p, reason, reason_len); p += reason_len;
    if (include_length) {
        memcpy(p, "\r\nContent-Length: ", 18); p += 18;
        while (nl) *p++ = num[--nl];
    }
    memcpy(p, "\r\nConnection: ", 14); p += 14;
    memcpy(p, conn, conn_len); p += conn_len;
    *p++ = '\r';
    *p++ = '\n';
    return (int)(p - out);
}

static int64_t send_response_transport(HttpTransport transport,
                                       Iron_HttpResponse response,
                                       bool keep_alive,
                                       int64_t timeout) {
    http_last.phase = "send";
    if (timeout < 0) return http_bad_argument("timeout");
    const char *headers = iron_string_cstr(&response.headers);
    size_t headers_len = iron_string_byte_len(&response.headers);
    if (response.status < 100 || response.status > 999)
        return http_bad_argument("status");
    if (!raw_headers_valid(headers, headers_len) ||
        headers_have_forbidden_framing(headers, headers_len))
        return http_bad_argument("headers");
    const char *reason = iron_string_cstr(&response.reason);
    size_t reason_len = iron_string_byte_len(&response.reason);
    for (size_t i = 0; i < reason_len; i++) {
        if ((unsigned char)reason[i] < 32 || reason[i] == 127)
            return http_bad_argument("reason");
    }
    const char *body = iron_string_cstr(&response.body);
    size_t body_len = iron_string_byte_len(&response.body);
    int forbids_body = (response.status >= 100 && response.status < 200) ||
                       response.status == 204 || response.status == 304;
    Iron_Deadline deadline = Iron_deadline_from_timeout_ms(timeout);
    char fixed[256];
    int fixed_len = http_status_head(fixed, sizeof(fixed), response.status,
                                     reason, reason_len, body_len, keep_alive);
    /* http_status_head never writes past `fixed`; the upper bound is stated
     * here because GCC 15 does not see it through the call and rejects the
     * copy out of `fixed` below (-Warray-bounds, with _FORTIFY_SOURCE). */
    if (fixed_len < 0 || (size_t)fixed_len > sizeof(fixed))
        return http_bad_argument("reason");
    /* One write for the whole message: separate small writes for the status
     * line, headers and body meet Nagle's algorithm and the peer's delayed
     * ACK on a keep-alive connection and stall each response by ~40 ms. */
    int headers_need_crlf = headers_len &&
        (headers_len < 2 || headers[headers_len - 2] != '\r' || headers[headers_len - 1] != '\n');
    size_t sent_body_len = forbids_body ? 0 : body_len;
    size_t total = (size_t)fixed_len;
    if (headers_len > SIZE_MAX - total) return http_bad_argument("headers");
    total += headers_len;
    if (headers_need_crlf) {
        if (total > SIZE_MAX - 2) return http_bad_argument("headers");
        total += 2;
    }
    if (total > SIZE_MAX - 2) return http_bad_argument("headers");
    total += 2;
    if (sent_body_len > SIZE_MAX - total) return http_bad_argument("body");
    total += sent_body_len;
    uint8_t stack_buf[16384];
    uint8_t *msg = total <= sizeof(stack_buf) ? stack_buf : (uint8_t *)malloc(total);
    if (!msg) return IRON_ERR_NET_NO_MEMORY;
    size_t at = 0;
    memcpy(msg + at, fixed, (size_t)fixed_len);
    at += (size_t)fixed_len;
    if (headers_len) {
        memcpy(msg + at, headers, headers_len);
        at += headers_len;
        if (headers_need_crlf) {
            memcpy(msg + at, "\r\n", 2);
            at += 2;
        }
    }
    memcpy(msg + at, "\r\n", 2);
    at += 2;
    if (sent_body_len) memcpy(msg + at, body, sent_body_len);
    int64_t err = send_all(transport, msg, total, deadline);
    if (msg != stack_buf) free(msg);
    return err;
}

/* `send_response` and `send_response_keep_alive`: 0, or the code with the
 * cause recorded. */
int64_t Iron_httpconnection__send(Iron_HttpConnection connection,
                                  Iron_HttpResponse response,
                                  bool keep_alive, int64_t timeout) {
    if (http_last_begin_wait(timeout, "send")) return http_last.code;
    void *hold = NULL;
    int refused = iron_net_hold(connection.fd, connection.stamp, &hold);
    if (refused) {
        http_last.phase = "send";
        return http_last_end(refused);
    }
    HttpTransport transport = { { connection.fd, connection.stamp }, NULL, NULL, NULL };
    int64_t code = send_response_transport(transport, response, keep_alive,
                                           timeout);
    return http_last_end(http_connection_end(connection, hold, code));
}

int64_t Iron_httpsconnection__send(Iron_HttpsConnection connection,
                                   Iron_HttpResponse response,
                                   bool keep_alive, int64_t timeout) {
    if (http_last_begin_wait(timeout, "send")) return http_last.code;
    HttpTlsConnection *state = (HttpTlsConnection *)http_handle_pin(
        HTTP_HANDLE_TLS_CONNECTION, connection.tls);
    if (!state) {
        http_last.phase = "send";
        return http_last_end(IRON_ERR_NET_CLOSED);
    }
    HttpTransport transport = { { state->fd, 0 }, state->tls, NULL, &state->send_lock };
    int64_t error = send_response_transport(transport, response, keep_alive,
                                            timeout);
    http_handle_unpin(connection.tls);
    return http_last_end(error);
}

/* Reads one response message into *out. The code, with the cause
 * recorded; the status read so far is kept for a failure after the status
 * line. On a failure *out holds nothing to hand out. */
static int64_t read_one_client_response(HttpTransport transport,
                                        size_t max_body,
                                        Iron_Deadline deadline,
                                        int suppress_body,
                                        Iron_HttpResponse *out) {
    http_last.status = 0;
    HttpHead h = receive_head(transport, HTTP_DEFAULT_MAX_HEADER, deadline);
    if (h.error) {
        free(h.data);
        return h.error;
    }
    const char *data = (const char *)h.data;
    /* The start line ends at the first CRLF, which is the one at the
     * marker itself when the message has no header lines. */
    size_t line_end = find_crlf(data, 0, h.marker + 2);
    Iron_View_uint8_t line = {h.data, line_end == SIZE_MAX ? 0 : (int64_t)line_end};
    int64_t status = 0;
    int64_t version = Iron_http_kernel_status_line(line, &status);
    if (!version) {
        free(h.data);
        return http_malformed("status line");
    }
    http_last.status = status;
    int response_version_11 = version == 11;
    size_t headers_start = line_end + 2;
    size_t headers_len = h.marker >= headers_start ? h.marker - headers_start : 0;
    const char *fields = data + headers_start;
    size_t content_len = 0;
    int content_present = 0;
    int has_te = 0;
    int chunked = 0;
    int64_t error = 0;
    if (!raw_headers_valid(fields, headers_len))
        error = http_malformed("header");
    else if (!parse_content_length(fields, headers_len,
                                   &content_len, &content_present))
        error = IRON_ERR_HTTP_BAD_CONTENT_LENGTH;
    else if (!parse_transfer_encoding(fields, headers_len, &has_te, &chunked))
        error = http_malformed("transfer-encoding");
    else if (has_te && !chunked)
        error = IRON_ERR_HTTP_UNSUPPORTED_TRANSFER;
    else if (chunked && content_present)
        error = http_malformed("transfer-encoding");
    else if (((status >= 100 && status < 200) || status == 204) &&
             (content_present || has_te))
        /* A message that cannot have a body declares one. */
        error = http_malformed(content_present ? "content-length"
                                               : "transfer-encoding");
    else if (content_present && content_len > max_body) {
        http_last.limit = (int64_t)max_body;
        http_last.declared = content_len > (size_t)INT64_MAX
            ? INT64_MAX : (int64_t)content_len;
        error = IRON_ERR_HTTP_BODY_TOO_LARGE;
    }
    if (error) {
        free(h.data);
        return error;
    }
    HttpReader reader;
    memset(&reader, 0, sizeof(reader));
    reader.transport = transport;
    reader.prefix = h.data + h.marker + 4;
    reader.prefix_len = h.len - (h.marker + 4);
    reader.deadline = deadline;
    reader.base = h.marker + 4;
    int response_closes = header_has_token(
        fields, headers_len, "Connection", "close");
    int response_keeps_alive = header_has_token(
        fields, headers_len, "Connection", "keep-alive");
    int persistent = response_version_11 ? !response_closes
        : response_keeps_alive && !response_closes;
    int framed_for_reuse = suppress_body || chunked || content_present ||
        (status >= 100 && status < 200) || status == 204 || status == 304;
    Iron_String body = http_str("");
    int ok;
    if (suppress_body || (status >= 100 && status < 200) ||
        status == 204 || status == 304) ok = 1;
    else {
        iron_string_release(&body);
        if (chunked) ok = read_chunked_body(&reader, max_body,
                                            HTTP_DEFAULT_MAX_HEADER,
                                            &body, &error);
        else if (content_present) ok = read_fixed_body(&reader, content_len, &body, &error);
        else ok = read_close_body(&reader, max_body, &body, &error);
        if (!ok) body = http_str("");
    }
    if (!ok) {
        iron_string_release(&body);
        free(h.data);
        return error;
    }
    reader_save_pending(&reader);
    Iron_httpresponse_dispose(*out);
    out->status = status;
    out->reason = http_slice(data + 13, line_end - 13);
    out->headers = http_slice(fields, headers_len);
    out->body = body;
    out->keep_alive = persistent && framed_for_reuse;
    free(h.data);
    return 0;
}

static int64_t read_client_response(HttpTransport transport,
                                    size_t max_body,
                                    Iron_Deadline deadline,
                                    int suppress_body,
                                    Iron_HttpResponse *out) {
    http_last.phase = "receive";
    for (int informational = 0; informational < 16; informational++) {
        int64_t error = read_one_client_response(
            transport, max_body, deadline, suppress_body, out);
        if (error != 0 || out->status < 100 || out->status >= 200 ||
            out->status == 101) return error;
        http_response_reset(out);
    }
    /* Sixteen informational responses and no final one. */
    return http_malformed("informational");
}

/* Dials host:port for a client; the code, with the cause recorded. */
static int64_t http_dial(const char *host_text, int64_t port,
                         Iron_Deadline deadline, Iron_TcpSocket *socket) {
    http_last.phase = "connect";
    http_last_host(host_text, port);
    Iron_String host = http_str(host_text);
    http_net_begin();
    Iron_Result_TcpSocket_Error dial = iron_net_tcp_dial_raw(
        host, port, Iron_deadline_remaining_ms(deadline));
    iron_string_release(&host);
    if (dial.v1.code != 0) {
        /* The code and the error number are those of the last address
         * tried. */
        int64_t last = iron_net_last_dial_code();
        return http_net_failed(last != 0 ? last : dial.v1.code);
    }
    iron_net_set_nodelay(dial.v0.fd);
    *socket = dial.v0;
    return 0;
}

/* The TLS handshake of a client connection; the code, with the cause
 * recorded: the CA file for a trust store that did not load, the host for
 * a certificate that was not accepted. */
static int64_t http_client_tls(Iron_TcpSocket socket, const char *host_text,
                               Iron_String ca_file, bool insecure,
                               Iron_Deadline deadline, Iron_TlsStream **tls) {
    http_last.phase = "tls";
    Iron_String host = http_str(host_text);
    Iron_TlsStreamResult result = iron_tls_client_connect(
        socket, host, ca_file, insecure, deadline);
    iron_string_release(&host);
    if (result.error.kind != IRON_TLS_OK) return http_tls_failed(&result.error);
    *tls = result.stream;
    return 0;
}

/* One request on a connection of its own; the code, with the cause
 * recorded. */
static int64_t http_request_once(
    Iron_String method, Iron_String url, Iron_String headers, Iron_String body,
    int64_t max_body_bytes, int64_t timeout, Iron_String ca_file,
    bool insecure, Iron_HttpResponse *out) {
    const char *method_c = iron_string_cstr(&method);
    size_t method_len = iron_string_byte_len(&method);
    const char *headers_c = iron_string_cstr(&headers);
    size_t headers_len = iron_string_byte_len(&headers);
    size_t body_len = iron_string_byte_len(&body);
    if (max_body_bytes < 0 || (uint64_t)max_body_bytes > (uint64_t)(SIZE_MAX - 1))
        return http_bad_argument("max_body_bytes");
    if (timeout < 0) return http_bad_argument("timeout");
    if (!valid_method(method_c, method_len)) return http_bad_argument("method");
    if (!raw_headers_valid(headers_c, headers_len) ||
        headers_have_forbidden_framing(headers_c, headers_len))
        return http_bad_argument("headers");
    ParsedUrl parsed = parse_http_url(url);
    if (parsed.error) return http_url_failed(&parsed);
    Iron_Deadline deadline = Iron_deadline_from_timeout_ms(timeout);
    Iron_TcpSocket socket = { -1, 0 };
    int64_t err = http_dial(parsed.host, parsed.port, deadline, &socket);
    if (err) return err;
    HttpTransport transport = { socket, NULL, NULL, NULL };
    if (parsed.secure) {
        err = http_client_tls(socket, parsed.host, ca_file, insecure, deadline,
                              &transport.tls);
        if (err) {
            Iron_tcpsocket_close(socket);
            return err;
        }
    }
    http_last.phase = "send";
    size_t prefix_cap = method_len + strlen(parsed.target) + strlen(parsed.host_header) +
                        headers_len + 256;
    char *prefix = (char *)malloc(prefix_cap);
    if (!prefix) {
        transport_close(transport);
        return IRON_ERR_NET_NO_MEMORY;
    }
    int n = snprintf(prefix, prefix_cap,
        "%.*s %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\nContent-Length: %zu\r\n",
        (int)method_len, method_c, parsed.target, parsed.host_header, body_len);
    if (n < 0 || (size_t)n >= prefix_cap) {
        free(prefix);
        transport_close(transport);
        return http_bad_argument("method");
    }
    char *msg = NULL;
    size_t msg_len = 0;
    err = http_build_request(&msg, &msg_len, prefix, (size_t)n,
                             headers_c, headers_len,
                             iron_string_cstr(&body), body_len);
    free(prefix);
    if (!err) err = send_all(transport, (const uint8_t *)msg, msg_len, deadline);
    free(msg);
    if (err) {
        transport_close(transport);
        return err;
    }
    err = read_client_response(
        transport, (size_t)max_body_bytes, deadline,
        ascii_ieq_n(method_c, method_len, "HEAD", 4), out);
    transport_close(transport);
    return err;
}

/* `Http.request` and the calls made of it. An empty `ca_file` is the
 * system's trust roots. On a failure the answer is an empty response the
 * wrapper does not hand out. */
Iron_HttpResponse Iron_http__request(Iron_String method, Iron_String url,
                                      Iron_String headers, Iron_String body,
                                      int64_t max_body_bytes, bool insecure,
                                      int64_t timeout) {
    Iron_HttpResponse out = http_response_empty();
    if (http_last_begin_wait(timeout, "connect")) return out;
    Iron_String no_ca = http_str("");
    if (http_last_end(http_request_once(method, url, headers, body,
                                        max_body_bytes, timeout, no_ca,
                                        insecure, &out)) != 0)
        http_response_reset(&out);
    iron_string_release(&no_ca);
    return out;
}

Iron_HttpResponse Iron_http__request_with_ca(
    Iron_String method, Iron_String url, Iron_String headers, Iron_String body,
    int64_t max_body_bytes, Iron_String ca_file, int64_t timeout) {
    Iron_HttpResponse out = http_response_empty();
    if (http_last_begin_wait(timeout, "connect")) return out;
    if (http_last_end(http_request_once(method, url, headers, body,
                                        max_body_bytes, timeout, ca_file,
                                        false, &out)) != 0)
        http_response_reset(&out);
    return out;
}

typedef struct HttpClientSlot {
    HttpTransport transport;
    int connected;
    int busy;
    uint64_t last_used_ms;
} HttpClientSlot;

typedef struct HttpClientState {
    ParsedUrl origin;
    char *ca_file;
    size_t ca_file_length;
    int insecure;
    int closing;
    int64_t idle_timeout;
    int64_t slot_count;
    HttpClientSlot *slots;
#ifdef _WIN32
    CRITICAL_SECTION lock;
    CONDITION_VARIABLE available;
#elif defined(IRON_TASKS_VIRTUAL)
    iron_mutex_t lock;
    iron_cond_t available;
#else
    pthread_mutex_t lock;
    pthread_cond_t available;
#endif
} HttpClientState;

static int http_client_lock_init(HttpClientState *client) {
#ifdef _WIN32
    InitializeCriticalSection(&client->lock);
    InitializeConditionVariable(&client->available);
    return 1;
#elif defined(IRON_TASKS_VIRTUAL)
    iron_mutex_init(&client->lock);
    iron_cond_init(&client->available);
    return 1;
#else
    if (pthread_mutex_init(&client->lock, NULL) != 0) return 0;
    if (pthread_cond_init(&client->available, NULL) != 0) {
        pthread_mutex_destroy(&client->lock);
        return 0;
    }
    return 1;
#endif
}

static void http_client_lock(HttpClientState *client) {
#ifdef _WIN32
    EnterCriticalSection(&client->lock);
#elif defined(IRON_TASKS_VIRTUAL)
    iron_mutex_lock(&client->lock);
#else
    pthread_mutex_lock(&client->lock);
#endif
}

static void http_client_unlock(HttpClientState *client) {
#ifdef _WIN32
    LeaveCriticalSection(&client->lock);
#elif defined(IRON_TASKS_VIRTUAL)
    iron_mutex_unlock(&client->lock);
#else
    pthread_mutex_unlock(&client->lock);
#endif
}

/* Wakes every task that waits: for a connection, or in the close. */
static void http_client_signal(HttpClientState *client) {
#ifdef _WIN32
    WakeAllConditionVariable(&client->available);
#elif defined(IRON_TASKS_VIRTUAL)
    iron_cond_broadcast(&client->available);
#else
    pthread_cond_broadcast(&client->available);
#endif
}

/* One connection is free: only one of those that wait can have it. With
 * hundreds of them, waking all each time took more time than the requests
 * (#3701). While the client closes, the closing task waits here too, and
 * all are woken. */
static void http_client_signal_one(HttpClientState *client) {
    if (client->closing) {
        http_client_signal(client);
        return;
    }
#ifdef _WIN32
    WakeConditionVariable(&client->available);
#elif defined(IRON_TASKS_VIRTUAL)
    iron_cond_signal(&client->available);
#else
    pthread_cond_signal(&client->available);
#endif
}

static int http_client_wait(HttpClientState *client, int milliseconds) {
    iron_sched_refuse("a connection of an HTTP client");
#ifdef _WIN32
    return SleepConditionVariableCS(&client->available, &client->lock,
                                    (DWORD)milliseconds) != 0;
#elif defined(IRON_TASKS_VIRTUAL)
    return iron_cond_timedwait_ms(&client->available, &client->lock, milliseconds) == 0;
#else
    struct timespec until;
    if (clock_gettime(CLOCK_REALTIME, &until) != 0) return 0;
    until.tv_sec += milliseconds / 1000;
    until.tv_nsec += (long)(milliseconds % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) {
        until.tv_sec++;
        until.tv_nsec -= 1000000000L;
    }
    return pthread_cond_timedwait(&client->available, &client->lock,
                                  &until) == 0;
#endif
}

static void http_client_lock_destroy(HttpClientState *client) {
#ifdef _WIN32
    DeleteCriticalSection(&client->lock);
#elif defined(IRON_TASKS_VIRTUAL)
    iron_cond_destroy(&client->available);
    iron_mutex_destroy(&client->lock);
#else
    pthread_cond_destroy(&client->available);
    pthread_mutex_destroy(&client->lock);
#endif
}

static void http_client_slot_close(HttpClientSlot *slot) {
    if (!slot->connected) return;
    transport_close(slot->transport);
    memset(&slot->transport, 0, sizeof(slot->transport));
    slot->transport.socket.fd = -1;
    slot->connected = 0;
    slot->last_used_ms = 0;
}

/* Whether the connection an earlier request left open can carry the next
 * one. A server may close it at any time after its answer, and a request
 * written to a closed connection fails in a way that does not say whether
 * the server saw it (#1910). Nothing is waited for: a close that has not
 * arrived yet is not seen. Bytes that no request asked for make the
 * connection unusable too, for the next answer would begin with them. */
static bool http_client_slot_usable(const HttpClientSlot *slot) {
    Iron_TcpSocket socket = slot->transport.socket;
    if (http_pending_has(socket.fd, socket.stamp)) return false;
    if (slot->transport.tls) return iron_tls_stream_is_idle(slot->transport.tls);
    char byte;
#ifdef _WIN32
    return recv((SOCKET)socket.fd, &byte, 1, MSG_PEEK) < 0 &&
           WSAGetLastError() == WSAEWOULDBLOCK;
#else
    ssize_t got;
    do {
        got = recv((int)socket.fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
    } while (got < 0 && errno == EINTR);
    return got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
#endif
}

static HttpClientSlot *http_client_acquire(HttpClientState *client,
                                           Iron_Deadline deadline,
                                           int64_t *error) {
    http_last.phase = "pool";
    http_client_lock(client);
    for (;;) {
        if (client->closing) {
            *error = IRON_ERR_NET_CLOSED;
            http_client_unlock(client);
            return NULL;
        }
        uint64_t now = Iron_monotonic_now_ms();
        for (int64_t i = 0; i < client->slot_count; i++) {
            HttpClientSlot *slot = &client->slots[i];
            if (!slot->busy && slot->connected &&
                (client->idle_timeout == 0 ||
                 now - slot->last_used_ms >= (uint64_t)client->idle_timeout)) {
                http_client_slot_close(slot);
            }
            if (!slot->busy) {
                slot->busy = 1;
                http_client_unlock(client);
                return slot;
            }
        }
        int remaining = Iron_deadline_remaining_ms(deadline);
        int slice = iron_task_wait_slice(remaining);
        bool cancelled = iron_task_cancelled();
        if (cancelled || remaining <= 0 ||
            (!http_client_wait(client, slice) && slice == remaining)) {
            *error = cancelled ? IRON_ERR_NET_CANCELLED : IRON_ERR_NET_TIMEOUT;
            /* The wake-up may have been for this one, which does not use
             * it: it goes on to the next. */
            http_client_signal_one(client);
            http_client_unlock(client);
            return NULL;
        }
    }
}

static void http_client_release(HttpClientState *client, HttpClientSlot *slot,
                                int reusable) {
    http_client_lock(client);
    if (!reusable || client->closing) http_client_slot_close(slot);
    else slot->last_used_ms = Iron_monotonic_now_ms();
    slot->busy = 0;
    http_client_signal_one(client);
    http_client_unlock(client);
}

static int64_t http_client_connect_slot(HttpClientState *client,
                                        HttpClientSlot *slot,
                                        Iron_Deadline deadline) {
    Iron_TcpSocket socket = { -1, 0 };
    int64_t error = http_dial(client->origin.host, client->origin.port,
                              deadline, &socket);
    if (error) return error;
    slot->transport.socket = socket;
    slot->transport.tls = NULL;
    if (client->origin.secure) {
        Iron_String ca = http_slice(client->ca_file, client->ca_file_length);
        error = http_client_tls(socket, client->origin.host, ca,
                                client->insecure != 0, deadline,
                                &slot->transport.tls);
        iron_string_release(&ca);
        if (error) {
            Iron_tcpsocket_close(socket);
            slot->transport.socket.fd = -1;
            slot->transport.tls = NULL;
            return error;
        }
    }
    slot->connected = 1;
    return 0;
}

static int64_t http_client_send_request(
    HttpClientState *client, HttpClientSlot *slot,
    const char *method, size_t method_length,
    const char *target, size_t target_length,
    const char *headers, size_t headers_length,
    const char *body, size_t body_length, Iron_Deadline deadline) {
    http_last.phase = "send";
    size_t capacity = method_length + target_length +
        strlen(client->origin.host_header) + 256;
    char *fixed = (char *)malloc(capacity);
    if (!fixed) return IRON_ERR_NET_NO_MEMORY;
    int length = snprintf(fixed, capacity,
        "%.*s %.*s HTTP/1.1\r\nHost: %s\r\nConnection: keep-alive\r\n"
        "Content-Length: %zu\r\n",
        (int)method_length, method, (int)target_length, target,
        client->origin.host_header, body_length);
    if (length < 0 || (size_t)length >= capacity) {
        free(fixed);
        return http_bad_argument("target");
    }
    char *msg = NULL;
    size_t msg_len = 0;
    int64_t error = http_build_request(&msg, &msg_len, fixed, (size_t)length,
                                       headers, headers_length, body, body_length);
    free(fixed);
    if (!error) error = send_all(slot->transport, (const uint8_t *)msg, msg_len, deadline);
    free(msg);
    return error;
}

/* The work of HttpClient.open; the code, with the cause recorded. */
static int64_t http_client_open(
    Iron_String origin, Iron_String ca_file, bool insecure,
    int64_t max_connections, int64_t idle_timeout, Iron_HttpClient *out) {
    size_t ca_length = iron_string_byte_len(&ca_file);
    if (max_connections <= 0 || max_connections > 64)
        return http_bad_argument("max_connections");
    if (idle_timeout < 0) return http_bad_argument("idle_timeout");
    if (insecure && ca_length != 0) return http_bad_argument("insecure");
    ParsedUrl parsed = parse_http_url(origin);
    if (parsed.error) return http_url_failed(&parsed);
    if (!parsed.origin_only) return http_bad_argument("origin");
    if (!parsed.secure && insecure) return http_bad_argument("insecure");
    if (!parsed.secure && ca_length != 0) return http_bad_argument("ca_file");
    if (parsed.secure && !iron_tls_is_available()) {
        http_last.phase = "tls";
        return http_tls_failed_kind(IRON_TLS_UNAVAILABLE);
    }
    const char *ca_bytes = iron_string_cstr(&ca_file);
    if (memchr(ca_bytes, '\0', ca_length) != NULL)
        return http_bad_argument("ca_file");
    HttpClientState *client = (HttpClientState *)calloc(1, sizeof(*client));
    if (!client) return IRON_ERR_NET_NO_MEMORY;
    client->slots = (HttpClientSlot *)calloc(
        (size_t)max_connections, sizeof(*client->slots));
    client->ca_file = (char *)malloc(ca_length + 1);
    if (!client->slots || !client->ca_file || !http_client_lock_init(client)) {
        free(client->slots);
        free(client->ca_file);
        free(client);
        return IRON_ERR_NET_NO_MEMORY;
    }
    memcpy(client->ca_file, ca_bytes, ca_length);
    client->ca_file[ca_length] = '\0';
    client->ca_file_length = ca_length;
    client->origin = parsed;
    client->insecure = insecure;
    client->idle_timeout = idle_timeout;
    client->slot_count = max_connections;
    for (int64_t i = 0; i < max_connections; i++)
        client->slots[i].transport.socket.fd = -1;
    int64_t handle = http_handle_register(HTTP_HANDLE_CLIENT, client);
    if (handle == 0) {
        http_client_lock_destroy(client);
        free(client->slots);
        free(client->ca_file);
        free(client);
        return IRON_ERR_NET_NO_MEMORY;
    }
    out->handle = handle;
    return 0;
}

Iron_HttpClient Iron_httpclient__open(
    Iron_String origin, Iron_String ca_file, bool insecure,
    int64_t max_connections, int64_t idle_timeout) {
    Iron_HttpClient out = { 0 };
    http_last_begin(0);
    http_last_end(http_client_open(origin, ca_file, insecure, max_connections,
                                   idle_timeout, &out));
    return out;
}

static int64_t http_client_request(
    HttpClientState *client, Iron_String method_value, Iron_String target_value,
    Iron_String headers_value, Iron_String body_value,
    int64_t max_body_bytes, int64_t timeout, Iron_HttpResponse *out) {
    const char *method = iron_string_cstr(&method_value);
    size_t method_length = iron_string_byte_len(&method_value);
    const char *target = iron_string_cstr(&target_value);
    size_t target_length = iron_string_byte_len(&target_value);
    const char *headers = iron_string_cstr(&headers_value);
    size_t headers_length = iron_string_byte_len(&headers_value);
    const char *body = iron_string_cstr(&body_value);
    size_t body_length = iron_string_byte_len(&body_value);
    if (timeout < 0) return http_bad_argument("timeout");
    if (max_body_bytes < 0 || (uint64_t)max_body_bytes > (uint64_t)(SIZE_MAX - 1))
        return http_bad_argument("max_body_bytes");
    if (!valid_method(method, method_length)) return http_bad_argument("method");
    /* The pool connects to a single origin. The other target forms
     * accepted by the server do not belong on this connection (#1951). */
    if (target_length == 0 || target[0] != '/' ||
        !valid_request_target(method, method_length, target, target_length))
        return http_bad_argument("target");
    if (!raw_headers_valid(headers, headers_length) ||
        headers_have_forbidden_framing(headers, headers_length))
        return http_bad_argument("headers");
    Iron_Deadline deadline = Iron_deadline_from_timeout_ms(timeout);
    int64_t acquire_error = 0;
    HttpClientSlot *slot = http_client_acquire(client, deadline, &acquire_error);
    if (!slot) return acquire_error;
    if (slot->connected && !http_client_slot_usable(slot)) http_client_slot_close(slot);
    int retry_safe = body_length == 0 &&
        (ascii_ieq_n(method, method_length, "GET", 3) ||
         ascii_ieq_n(method, method_length, "HEAD", 4));
    int64_t error = IRON_ERR_NET_CONN_RESET;
    for (int attempt = 0; attempt < 2; attempt++) {
        int was_reused = slot->connected;
        /* A second attempt starts from a clean record: what the first one
         * knew is not the cause of what this one reports. */
        if (attempt > 0) http_last_begin(timeout);
        error = slot->connected ? 0
            : http_client_connect_slot(client, slot, deadline);
        if (!error) error = http_client_send_request(
            client, slot, method, method_length, target, target_length,
            headers, headers_length, body, body_length, deadline);
        if (error) {
            http_client_slot_close(slot);
            if (attempt == 0 && retry_safe && was_reused && error != IRON_ERR_NET_CANCELLED &&
                Iron_deadline_remaining_ms(deadline) > 0) continue;
            break;
        }
        error = read_client_response(
            slot->transport, (size_t)max_body_bytes, deadline,
            ascii_ieq_n(method, method_length, "HEAD", 4), out);
        if (error != 0) {
            http_client_slot_close(slot);
            int stale_transport =
                (error >= IRON_ERR_NET_UNKNOWN &&
                 error < IRON_ERR_HTTP_BAD_URL) ||
                error == IRON_ERR_TLS_CLOSED ||
                error == IRON_ERR_TLS_IO ||
                error == IRON_ERR_HTTP_TRUNCATED_MESSAGE;
            if (attempt == 0 && retry_safe && was_reused && stale_transport &&
                error != IRON_ERR_NET_CANCELLED &&
                Iron_deadline_remaining_ms(deadline) > 0) {
                http_response_reset(out);
                continue;
            }
            break;
        }
        http_client_release(client, slot, out->keep_alive);
        return 0;
    }
    http_client_release(client, slot, 0);
    return error;
}

Iron_HttpResponse Iron_httpclient__request(
    Iron_HttpClient handle, Iron_String method_value, Iron_String target_value,
    Iron_String headers_value, Iron_String body_value,
    int64_t max_body_bytes, int64_t timeout) {
    Iron_HttpResponse out = http_response_empty();
    if (http_last_begin_wait(timeout, "pool")) return out;
    /* Pinned for the whole request: a close in another task waits for it
     * (and makes a request waiting for a connection return at once). */
    HttpClientState *client = (HttpClientState *)http_handle_pin(
        HTTP_HANDLE_CLIENT, handle.handle);
    if (!client) {
        http_last.phase = "pool";
        http_last_end(IRON_ERR_NET_CLOSED);
        return out;
    }
    int64_t code = http_client_request(
        client, method_value, target_value, headers_value, body_value,
        max_body_bytes, timeout, &out);
    http_handle_unpin(handle.handle);
    if (http_last_end(code) != 0) http_response_reset(&out);
    return out;
}

uint64_t iron_http_bench_parse_requests(
    const uint8_t *data, size_t len, size_t message_count,
    size_t repetitions, int64_t *error_out) {
    const int64_t memory_fd = INT64_MIN + 9112;
    uint64_t checksum = 0;
    *error_out = 0;
    http_pending_clear(memory_fd, 0);
    for (size_t repetition = 0; repetition < repetitions; repetition++) {
        HttpMemoryTransport memory;
        memset(&memory, 0, sizeof(memory));
        memory.input = data;
        memory.input_len = len;
        HttpTransport transport = {{ memory_fd, 0 }, NULL, &memory, NULL};
        for (size_t message = 0; message < message_count; message++) {
            Iron_HttpRequest request = http_request_empty();
            http_last_begin(1000);
            int64_t request_error = read_request_into(
                transport, HTTP_DEFAULT_MAX_HEADER, HTTP_DEFAULT_MAX_BODY,
                1000, &request);
            if (request_error != 0) {
                *error_out = request_error;
                Iron_httprequest_dispose(request);
                http_pending_clear(memory_fd, 0);
                return checksum;
            }
            checksum += iron_string_byte_len(&request.method) * 3u +
                        iron_string_byte_len(&request.target) * 5u +
                        iron_string_byte_len(&request.headers) * 7u +
                        iron_string_byte_len(&request.body) * 11u +
                        (uint64_t)request.keep_alive;
            Iron_httprequest_dispose(request);
        }
        http_pending_clear(memory_fd, 0);
    }
    return checksum;
}

uint64_t iron_http_bench_serialize_response(
    int64_t status, const char *headers, size_t headers_len,
    const uint8_t *body, size_t body_len, size_t repetitions,
    uint64_t *bytes_out, int64_t *error_out) {
    *bytes_out = 0;
    *error_out = 0;
    if (body_len > SIZE_MAX - headers_len - 512) {
        *error_out = IRON_ERR_HTTP_INVALID_ARGUMENT;
        return 0;
    }
    size_t capacity = body_len + headers_len + 512;
    uint8_t *output = (uint8_t *)malloc(capacity);
    if (!output) {
        *error_out = IRON_ERR_NET_NO_MEMORY;
        return 0;
    }
    Iron_String header_string = http_slice(headers, headers_len);
    Iron_String body_string = http_slice((const char *)body, body_len);
    Iron_HttpResponse response = Iron_http__response(
        status, header_string, body_string);
    iron_string_release(&header_string);
    iron_string_release(&body_string);
    if (iron_http_last_code() != 0) {
        *error_out = iron_http_last_code();
        Iron_httpresponse_dispose(response);
        free(output);
        return 0;
    }
    uint64_t checksum = 0;
    for (size_t repetition = 0; repetition < repetitions; repetition++) {
        HttpMemoryTransport memory;
        memset(&memory, 0, sizeof(memory));
        memory.output = output;
        memory.output_cap = capacity;
        HttpTransport transport = {{ INT64_MIN + 9110, 0 }, NULL, &memory, NULL};
        int64_t error = send_response_transport(
            transport, response, true, 1000);
        if (error != 0) {
            *error_out = error;
            break;
        }
        if (memory.write_calls != 1) {
            *error_out = IRON_ERR_HTTP_MALFORMED_MESSAGE;
            break;
        }
        *bytes_out += memory.output_len;
        checksum += memory.output_len ? output[memory.output_len - 1] : 0;
        checksum += memory.output_len;
    }
    Iron_httpresponse_dispose(response);
    free(output);
    return checksum;
}

/* What the debugger formatters (src/debug) show for an HttpClient, whose
 * Iron object holds only a handle: the origin and the state of its
 * connections, or "closed" for a handle whose client was closed. Called by the debugger while the program is stopped, so it
 * reads without the client's lock. The text lives in a per-thread buffer
 * until the next call. */
__attribute__((used)) const char *iron_http_debug_text(int64_t h) {
    static _Thread_local char out[HTTP_MAX_HOST + 160];
    if (h == 0) return "null";
    /* No lock either on the table of handles: the program is stopped. */
    int64_t index = (h & HTTP_HANDLE_SLOT_MASK) - 1;
    HttpClientState *client = NULL;
    if (h > 0 && index >= 0 && index < http_handle_count &&
        http_handle_slots[index].id == h &&
        http_handle_slots[index].kind == HTTP_HANDLE_CLIENT)
        client = (HttpClientState *)http_handle_slots[index].object;
    if (!client) return "closed";
    int64_t open = 0, busy = 0;
    for (int64_t i = 0; i < client->slot_count && client->slots; i++) {
        if (client->slots[i].connected) open++;
        if (client->slots[i].busy) busy++;
    }
    snprintf(out, sizeof(out), "%s://%s, %lld of %lld connections open, %lld busy%s",
             client->origin.secure ? "https" : "http", client->origin.host_header,
             (long long)open, (long long)client->slot_count, (long long)busy,
             client->closing ? ", closing" : "");
    return out;
}

void Iron_httpclient_close(Iron_HttpClient handle) {
    /* Only the first close of a client gets its state; a second one,
     * through any copy of the value, does nothing. */
    HttpClientState *client = (HttpClientState *)http_handle_begin_close(
        HTTP_HANDLE_CLIENT, handle.handle);
    if (!client) return;
    http_client_lock(client);
    client->closing = 1;
    /* Requests waiting for a free connection return IRON_ERR_NET_CLOSED. */
    http_client_signal(client);
    for (;;) {
        int busy = 0;
        for (int64_t i = 0; i < client->slot_count; i++)
            if (client->slots[i].busy) busy = 1;
        if (!busy) break;
        (void)http_client_wait(client, 1000);
    }
    for (int64_t i = 0; i < client->slot_count; i++)
        http_client_slot_close(&client->slots[i]);
    http_client_unlock(client);
    /* A request that has given its connection back may still be on its
     * way out of the client's lock: wait until none is left. */
    http_handle_retire(handle.handle);
    http_client_lock_destroy(client);
    free(client->slots);
    free(client->ca_file);
    free(client);
}

/* ── HttpPoller: readiness-driven keep-alive serving ───────────────────────
 *
 * A server that hands each connection to a pool worker for its whole life
 * can serve only as many keep-alive clients as it has workers: the rest wait
 * in the queue while idle connections hold their workers in read_request.
 * The poller keeps idle connections out of the workers. It owns accepting
 * (non-blocking, TCP_NODELAY) and watches new and parked connections with
 * epoll (Linux), kqueue (macOS and the BSDs) or poll (elsewhere); next()
 * returns one connection whose request bytes have arrived. The worker reads
 * that request, answers it and parks the connection again, or closes it.
 *
 * Slot states: WAITING (accepted, no bytes yet), PARKED (between requests),
 * READY (request bytes arrived, queued for next()), ACTIVE (handed out by
 * next(), owned by a worker). Only WAITING and PARKED connections are
 * watched and expire after idle_timeout milliseconds; an ACTIVE
 * connection is the worker's to park, discard or close. Interest is
 * one-shot, so an fd is returned once per park.
 *
 * Ownership (#1970): the poller registers what it accepts in iron_net.c
 * and every slot, and every connection next() hands out, carries the
 * stamp of that registration. park() and discard() take the connection
 * value and act only while it still owns its socket; the poller closes
 * what it holds by the stamp. So a connection the program closed itself
 * while the poller held it, whose number the system then gave to another
 * file or socket, is never closed, read or handed out through the slot it
 * left behind. The listener is held only while the poller accepts from
 * it: closing the HttpServer stops the accepting, and a listener that got
 * the number later is not accepted from.
 *
 * Thread safety: any thread may park or discard, and any number of threads
 * may call next() at once: a server can run one accept loop that hands
 * connections to tasks, or several loops that each serve what they take. The state lives until the last
 * Iron reference drops (HttpPollerCore's drop calls free), so a worker that
 * parks after close() only has its connection closed. */

#if defined(__linux__)
  #define HTTP_POLLER_EPOLL 1
  #include <sys/epoll.h>
  #include <sys/eventfd.h>
  #include <netinet/tcp.h>
  #include <unistd.h>
  #include <fcntl.h>
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
  #define HTTP_POLLER_KQUEUE 1
  #include <sys/event.h>
  #include <netinet/tcp.h>
  #include <unistd.h>
  #include <fcntl.h>
#else
  #define HTTP_POLLER_POLL 1
  #ifndef _WIN32
    #include <poll.h>
    #include <netinet/tcp.h>
    #include <unistd.h>
    #include <fcntl.h>
  #endif
#endif

enum {
    HTTP_POLL_WAITING = 1,
    HTTP_POLL_PARKED = 2,
    HTTP_POLL_ACTIVE = 3,
    HTTP_POLL_READY = 4,
    HTTP_POLL_EVENTS = 256,
    HTTP_POLL_ACCEPT_BURST = 256
};

typedef struct HttpPollSlot {
    int64_t fd;
    int64_t stamp;          /* the registration of fd in iron_net.c */
    uint64_t since_ms;
    int state;
    int registered;
} HttpPollSlot;

typedef struct HttpPollerState {
    int64_t listen_fd;
    int64_t listen_stamp;
    int64_t listen_port;    /* for the failures next() reports */
    int64_t idle_timeout;
    int closed;
#if defined(HTTP_POLLER_EPOLL)
    int ep;
    int wake_fd;
#elif defined(HTTP_POLLER_KQUEUE)
    int kq;
#else
    int64_t wake_read, wake_write;
    unsigned poll_waiters;
    int wake_pending;
#endif
#ifdef _WIN32
    CRITICAL_SECTION lock;
#else
    pthread_mutex_t lock;
#endif
    HttpPollSlot *slots;
    size_t count, cap;
#ifndef _WIN32
    int32_t *pos_by_fd;     /* fd -> index in slots, -1 when absent */
    size_t pos_cap;
#endif
    Iron_HttpConnection *ready;   /* ring of connections for next() to hand out */
    size_t ready_head, ready_count, ready_cap;
    uint64_t last_sweep_ms;
    int64_t accepted, expired;
    int callers;            /* threads inside next() */
    int fail_sys;           /* errno of an accept or a wait that failed, for
                             * the next() that reports it; 0: none */
} HttpPollerState;

static void http_poller_lock(HttpPollerState *st) {
#ifdef _WIN32
    EnterCriticalSection(&st->lock);
#else
    pthread_mutex_lock(&st->lock);
#endif
}

static void http_poller_unlock(HttpPollerState *st) {
#ifdef _WIN32
    LeaveCriticalSection(&st->lock);
#else
    pthread_mutex_unlock(&st->lock);
#endif
}

/* Closes a connection the poller holds, if `stamp` still owns it, with
 * what was read ahead on it. */
static void http_poller_close_fd(int64_t fd, int64_t stamp) {
    if (stamp == 0) return;
    Iron_TcpSocket s = { fd, stamp };
    Iron_tcpsocket_close(s);
    http_pending_clear(fd, stamp);
}

#ifdef HTTP_POLLER_POLL
/* The wake sockets of the poll() backend are the poller's own and never
 * leave it. */
static void http_poller_close_wake(int64_t fd) {
    Iron_TcpSocket s = { fd, 0 };
    Iron_tcpsocket_close(s);
}
#endif

static long http_poller_find(HttpPollerState *st, int64_t fd) {
#ifdef _WIN32
    for (size_t i = 0; i < st->count; i++)
        if (st->slots[i].fd == fd) return (long)i;
    return -1;
#else
    if (fd < 0 || (size_t)fd >= st->pos_cap) return -1;
    return st->pos_by_fd[fd];
#endif
}

static HttpPollSlot *http_poller_add(HttpPollerState *st, int64_t fd, int64_t stamp,
                                     int state, uint64_t now) {
    long existing = http_poller_find(st, fd);
    if (existing >= 0) {
        /* The fd number was closed by its owner and reused by the kernel:
         * whatever registration it had went with the old descriptor. */
        HttpPollSlot *slot = &st->slots[existing];
        slot->stamp = stamp;
        slot->state = state;
        slot->since_ms = now;
        slot->registered = 0;
        return slot;
    }
    if (st->count == st->cap) {
        size_t cap = st->cap ? st->cap * 2 : 64;
        HttpPollSlot *grown = (HttpPollSlot *)realloc(st->slots, cap * sizeof(*grown));
        if (!grown) return NULL;
        st->slots = grown;
        st->cap = cap;
    }
#ifndef _WIN32
    if (fd < 0) return NULL;
    if ((size_t)fd >= st->pos_cap) {
        size_t cap = st->pos_cap ? st->pos_cap : 256;
        while (cap <= (size_t)fd) cap *= 2;
        int32_t *grown = (int32_t *)realloc(st->pos_by_fd, cap * sizeof(*grown));
        if (!grown) return NULL;
        for (size_t i = st->pos_cap; i < cap; i++) grown[i] = -1;
        st->pos_by_fd = grown;
        st->pos_cap = cap;
    }
    st->pos_by_fd[fd] = (int32_t)st->count;
#endif
    HttpPollSlot *slot = &st->slots[st->count++];
    slot->fd = fd;
    slot->stamp = stamp;
    slot->since_ms = now;
    slot->state = state;
    slot->registered = 0;
    return slot;
}

static void http_poller_remove_at(HttpPollerState *st, size_t i) {
#ifndef _WIN32
    st->pos_by_fd[st->slots[i].fd] = -1;
#endif
    st->count--;
    if (i != st->count) {
        st->slots[i] = st->slots[st->count];
#ifndef _WIN32
        st->pos_by_fd[st->slots[i].fd] = (int32_t)i;
#endif
    }
}

static int http_poller_push_ready(HttpPollerState *st, int64_t fd, int64_t stamp) {
    if (st->ready_count == st->ready_cap) {
        size_t cap = st->ready_cap ? st->ready_cap * 2 : 64;
        Iron_HttpConnection *grown = (Iron_HttpConnection *)malloc(cap * sizeof(*grown));
        if (!grown) return 0;
        for (size_t i = 0; i < st->ready_count; i++)
            grown[i] = st->ready[(st->ready_head + i) % st->ready_cap];
        free(st->ready);
        st->ready = grown;
        st->ready_cap = cap;
        st->ready_head = 0;
    }
    Iron_HttpConnection *entry =
        &st->ready[(st->ready_head + st->ready_count) % st->ready_cap];
    entry->fd = fd;
    entry->stamp = stamp;
    st->ready_count++;
    return 1;
}

#ifdef HTTP_POLLER_POLL
/* WSAPoll accepts only sockets. A connected loopback datagram pair also
 * works on POSIX poll, including when no client sockets are ready. */
static int http_poller_wake_socket(int64_t *fd) {
    *fd = (int64_t)socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (*fd < 0) return 0;
#ifdef _WIN32
    u_long nonblocking = 1;
    return ioctlsocket((SOCKET)*fd, FIONBIO, &nonblocking) == 0 &&
           SetHandleInformation((HANDLE)(uintptr_t)*fd, HANDLE_FLAG_INHERIT, 0);
#else
    int flags = fcntl((int)*fd, F_GETFL, 0);
    return flags >= 0 && fcntl((int)*fd, F_SETFL, flags | O_NONBLOCK) == 0 &&
           fcntl((int)*fd, F_SETFD, FD_CLOEXEC) == 0;
#endif
}

static int http_poller_open_wake(HttpPollerState *st) {
    st->wake_read = st->wake_write = -1;
    if (!http_poller_wake_socket(&st->wake_read) || !http_poller_wake_socket(&st->wake_write))
        return 0;
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#ifdef _WIN32
    int len = sizeof(addr);
#else
    socklen_t len = sizeof(addr);
#endif
    return bind(st->wake_read, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
           getsockname(st->wake_read, (struct sockaddr *)&addr, &len) == 0 &&
           connect(st->wake_write, (struct sockaddr *)&addr, len) == 0 &&
           getsockname(st->wake_write, (struct sockaddr *)&addr, &len) == 0 &&
           connect(st->wake_read, (struct sockaddr *)&addr, len) == 0;
}

static void http_poller_signal_snapshot(HttpPollerState *st) {
    /* Coalesce parks made while one or more threads wait on an older set. */
    if (st->poll_waiters && !st->wake_pending && send(st->wake_write, "w", 1, 0) == 1)
        st->wake_pending = 1;
}
#endif

/* Watch the slot's fd for one readable event. 0 on failure. */
static int http_poller_arm(HttpPollerState *st, HttpPollSlot *slot) {
#if defined(HTTP_POLLER_EPOLL)
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLRDHUP | EPOLLONESHOT;
    ev.data.fd = (int)slot->fd;
    if (slot->registered) {
        if (epoll_ctl(st->ep, EPOLL_CTL_MOD, (int)slot->fd, &ev) == 0) return 1;
        if (errno != ENOENT) return 0;
    }
    if (epoll_ctl(st->ep, EPOLL_CTL_ADD, (int)slot->fd, &ev) != 0) {
        if (errno != EEXIST ||
            epoll_ctl(st->ep, EPOLL_CTL_MOD, (int)slot->fd, &ev) != 0) return 0;
    }
    slot->registered = 1;
    return 1;
#elif defined(HTTP_POLLER_KQUEUE)
    struct kevent ev;
    EV_SET(&ev, (uintptr_t)slot->fd, EVFILT_READ, EV_ADD | EV_ENABLE | EV_ONESHOT,
           0, 0, NULL);
    if (kevent(st->kq, &ev, 1, NULL, 0, NULL) != 0) return 0;
    slot->registered = 1;
    return 1;
#else
    slot->registered = 1;   /* the poll set is rebuilt from the slots */
    http_poller_signal_snapshot(st);
    return 1;
#endif
}

static void http_poller_forget(HttpPollerState *st, HttpPollSlot *slot) {
#if defined(HTTP_POLLER_EPOLL)
    if (slot->registered) epoll_ctl(st->ep, EPOLL_CTL_DEL, (int)slot->fd, NULL);
#else
    (void)st;
#endif
    slot->registered = 0;
}

static void http_poller_wake(HttpPollerState *st) {
#if defined(HTTP_POLLER_EPOLL)
    uint64_t one = 1;
    ssize_t w = write(st->wake_fd, &one, sizeof(one));
    (void)w;
#elif defined(HTTP_POLLER_KQUEUE)
    struct kevent ev;
    EV_SET(&ev, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
    kevent(st->kq, &ev, 1, NULL, 0, NULL);
#else
    http_poller_signal_snapshot(st);
#endif
}

/* The next connection of the listen queue, or -1: *sys is 0 when the
 * queue is empty (or the connection went away before it was taken) and
 * the system's error number when accept failed (no descriptor left, no
 * memory) or when the connection could not be made non-blocking: a read
 * of it would then not keep its time limit, so it is closed (#1907). */
static int64_t http_poller_accept_one(int64_t listen_fd, int *sys) {
    *sys = 0;
#if defined(_WIN32)
    SOCKET fd = accept((SOCKET)listen_fd, NULL, NULL);
    if (fd == INVALID_SOCKET) {
        int e = (int)WSAGetLastError();
        if (e != WSAEWOULDBLOCK && e != WSAECONNRESET && e != WSAECONNABORTED &&
            e != WSAEINTR) *sys = e;
        return -1;
    }
    u_long mode = 1;
    if (ioctlsocket(fd, FIONBIO, &mode) != 0) {
        *sys = (int)WSAGetLastError();
        closesocket(fd);
        return -1;
    }
    return (int64_t)fd;
#else
    int fd = accept((int)listen_fd, NULL, NULL);
    if (fd < 0) {
        int e = errno;
        if (e != EAGAIN && e != EWOULDBLOCK && e != ECONNABORTED && e != EINTR
#ifdef EPROTO
            && e != EPROTO
#endif
            ) *sys = e;
        return -1;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0 ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        *sys = errno;
        close(fd);
        return -1;
    }
    return fd;
#endif
}

/* Accept what the listen queue holds (bounded per wakeup) and watch each.
 * An accept the system refused is kept for next() to report: the listener
 * stays ready, so swallowing it made next() spin until its timeout and
 * then say "timed out". */
static int http_poller_accept_burst(HttpPollerState *st, uint64_t now) {
    /* Accept only from the listener the poller was opened on: once the
     * program closed the HttpServer its number may be another socket's,
     * also one of this poller's connections. The number is forgotten
     * then, and 0 tells the caller that an event on it is not the
     * listener's. */
    void *listener = NULL;
    if (iron_net_hold(st->listen_fd, st->listen_stamp, &listener) != 0) {
        st->listen_fd = -1;
        return 0;
    }
    for (int i = 0; i < HTTP_POLL_ACCEPT_BURST; i++) {
        int sys = 0;
        int64_t fd = http_poller_accept_one(st->listen_fd, &sys);
        if (fd < 0) {
            /* What accept reports of a listener being closed by another
             * task is that close, not a refusal of the system. */
            if (sys != 0 && !iron_net_hold_closing(listener)) st->fail_sys = sys;
            break;
        }
        iron_net_set_nodelay(fd);
        int64_t stamp = iron_net_adopt(fd, true);
        if (stamp == 0) {
            /* No memory for the registration: the descriptor was never
             * anybody's but this function's. */
            Iron_TcpSocket unowned = { fd, 0 };
            Iron_tcpsocket_close(unowned);
            continue;
        }
        HttpPollSlot *slot = http_poller_add(st, fd, stamp, HTTP_POLL_WAITING, now);
        if (!slot || !http_poller_arm(st, slot)) {
            long at = http_poller_find(st, fd);
            if (at >= 0) http_poller_remove_at(st, (size_t)at);
            http_poller_close_fd(fd, stamp);
            continue;
        }
        st->accepted++;
    }
    iron_net_release(listener);
    return 1;
}

/* True when a peer that signalled hang-up has nothing left to read. */
static int http_poller_peer_gone(int64_t fd) {
    char b;
#ifdef _WIN32
    int n = recv((SOCKET)fd, &b, 1, MSG_PEEK);
    return n == 0;
#else
    ssize_t n = recv((int)fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
    return n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR);
#endif
}

/* A watched connection became readable (or hung up). */
static void http_poller_on_ready(HttpPollerState *st, int64_t fd, int hangup) {
    long at = http_poller_find(st, fd);
    if (at < 0) return;
    HttpPollSlot *slot = &st->slots[at];
    if (slot->state != HTTP_POLL_WAITING && slot->state != HTTP_POLL_PARKED) return;
    int64_t stamp = slot->stamp;
    /* The program may have closed the connection itself while it was
     * watched: the slot then names a number that is no longer this
     * connection's, and is only forgotten. */
    void *hold = NULL;
    if (iron_net_hold(fd, stamp, &hold) != 0) {
        slot->registered = 0;
        http_poller_remove_at(st, (size_t)at);
        http_pending_clear(fd, stamp);
        return;
    }
    int gone = hangup && http_poller_peer_gone(fd);
    iron_net_release(hold);
    if (gone) {
        http_poller_forget(st, slot);
        http_poller_remove_at(st, (size_t)at);
        http_poller_close_fd(fd, stamp);
        return;
    }
    slot->state = HTTP_POLL_READY;
    if (!http_poller_push_ready(st, fd, stamp)) {
        http_poller_forget(st, slot);
        http_poller_remove_at(st, (size_t)at);
        http_poller_close_fd(fd, stamp);
    }
}

/* Takes slot `i` out of the poller and closes its connection. The watch
 * is removed only while the number is still that connection's: the
 * program may have closed it itself, and the number may be another
 * descriptor's since. */
static void http_poller_drop_slot(HttpPollerState *st, size_t i) {
    HttpPollSlot *slot = &st->slots[i];
    int64_t fd = slot->fd;
    int64_t stamp = slot->stamp;
    void *hold = NULL;
    if (iron_net_hold(fd, stamp, &hold) == 0) {
        http_poller_forget(st, slot);
        iron_net_release(hold);
    }
    http_poller_remove_at(st, i);
    http_poller_close_fd(fd, stamp);
}

static void http_poller_sweep(HttpPollerState *st, uint64_t now) {
    st->last_sweep_ms = now;
    if (st->idle_timeout <= 0) return;
    size_t i = st->count;
    while (i > 0) {
        i--;
        HttpPollSlot *slot = &st->slots[i];
        if ((slot->state == HTTP_POLL_WAITING || slot->state == HTTP_POLL_PARKED) &&
            now - slot->since_ms >= (uint64_t)st->idle_timeout) {
            http_poller_drop_slot(st, i);
            st->expired++;
        }
    }
}

/* `Http.poller`: the handle, or 0 with the cause recorded. */
int64_t Iron_httppollernative_open(Iron_HttpServer server, int64_t idle_timeout) {
    int64_t listen_fd = server.fd;
    http_last_begin(0);
    http_last.phase = "listen";
    if (listen_fd < 0) {
        http_last_end(http_bad_argument("server"));
        return 0;
    }
    if (idle_timeout < 0) {
        http_last_end(http_bad_argument("idle_timeout"));
        return 0;
    }
    /* A server the program closed fails here; the listener is held until
     * the poller watches it, so the number stays this server's. */
    void *listener = NULL;
    int refused = iron_net_hold(listen_fd, server.stamp, &listener);
    if (refused) {
        http_last_end(refused);
        return 0;
    }
    HttpPollerState *st = (HttpPollerState *)calloc(1, sizeof(*st));
    if (!st) {
        iron_net_release(listener);
        http_last_end(IRON_ERR_NET_NO_MEMORY);
        return 0;
    }
    int fail_sys = 0;
    st->listen_stamp = server.stamp;
    {
        int ignored = 0;
        int64_t port = http_local_port(listen_fd, &ignored);
        st->listen_port = port > 0 ? port : 0;
    }
#if defined(HTTP_POLLER_EPOLL)
    st->ep = st->wake_fd = -1;
#elif defined(HTTP_POLLER_KQUEUE)
    st->kq = -1;
#endif
    st->listen_fd = listen_fd;
    st->idle_timeout = idle_timeout;
    st->last_sweep_ms = Iron_monotonic_now_ms();
#if defined(HTTP_POLLER_EPOLL)
    st->ep = epoll_create1(EPOLL_CLOEXEC);
    if (st->ep < 0) { fail_sys = errno; goto fail; }
    st->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (st->wake_fd < 0) { fail_sys = errno; goto fail; }
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = (int)listen_fd;
    if (epoll_ctl(st->ep, EPOLL_CTL_ADD, (int)listen_fd, &ev) != 0) { fail_sys = errno; goto fail; }
    ev.data.fd = st->wake_fd;
    if (epoll_ctl(st->ep, EPOLL_CTL_ADD, st->wake_fd, &ev) != 0) { fail_sys = errno; goto fail; }
#elif defined(HTTP_POLLER_KQUEUE)
    st->kq = kqueue();
    if (st->kq < 0) { fail_sys = errno; goto fail; }
    fcntl(st->kq, F_SETFD, FD_CLOEXEC);
    struct kevent evs[2];
    EV_SET(&evs[0], (uintptr_t)listen_fd, EVFILT_READ, EV_ADD, 0, 0, NULL);
    EV_SET(&evs[1], 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
    if (kevent(st->kq, evs, 2, NULL, 0, NULL) != 0) { fail_sys = errno; goto fail; }
#else
    if (!http_poller_open_wake(st)) { fail_sys = http_sys_error(); goto fail; }
#endif
#ifdef _WIN32
    InitializeCriticalSection(&st->lock);
#else
    {
        int lock_error = pthread_mutex_init(&st->lock, NULL);
        if (lock_error != 0) { fail_sys = lock_error; goto fail; }
    }
#endif
    iron_net_release(listener);
    return (int64_t)(intptr_t)st;
fail:
    /* A descriptor that is not open is a server the program closed; what
     * else the system refused (no descriptor left, no memory) is reported
     * with its error number and the port of the listener. */
#ifndef _WIN32
    if (fail_sys == EBADF) {
        fail_sys = 0;
        http_last_end(IRON_ERR_NET_CLOSED);
    } else
#endif
    {
        http_last.port = st->listen_port;
        http_last.sys = fail_sys;
        http_last_end(fail_sys != 0 ? iron_net_code_of_sys(fail_sys)
                                    : IRON_ERR_NET_UNKNOWN);
    }
    iron_net_release(listener);
#if defined(HTTP_POLLER_EPOLL)
    if (st->ep >= 0) close(st->ep);
    if (st->wake_fd >= 0) close(st->wake_fd);
#elif defined(HTTP_POLLER_KQUEUE)
    if (st->kq >= 0) close(st->kq);
#else
    http_poller_close_wake(st->wake_read);
    http_poller_close_wake(st->wake_write);
#endif
    free(st);
    return 0;
}

/* Wait for readiness for at most `wait_ms` with the lock released, then
 * process the events with the lock held again. */
static void http_poller_wait(HttpPollerState *st, int wait_ms) {
    uint64_t now;
    if (wait_ms != 0) iron_sched_refuse("a socket");
#if defined(HTTP_POLLER_EPOLL)
    struct epoll_event evs[HTTP_POLL_EVENTS];
    /* With several threads in next(), each takes one event: the kernel hands
     * every ready connection to exactly one waiter, and none sits in the
     * ready queue while its taker is busy serving another. */
    int max_events = st->callers > 1 ? 1 : HTTP_POLL_EVENTS;
    http_poller_unlock(st);
#ifdef IRON_TASKS_VIRTUAL
    int n = iron_task_epoll_wait(st->ep, evs, max_events, wait_ms);
#else
    int n = epoll_wait(st->ep, evs, max_events, wait_ms);
#endif
    int wait_sys = n < 0 ? errno : 0;
    http_poller_lock(st);
    if (n < 0 && wait_sys != EINTR && !st->closed) st->fail_sys = wait_sys;
    if (n <= 0 || st->closed) return;
    now = Iron_monotonic_now_ms();
    for (int i = 0; i < n; i++) {
        int fd = evs[i].data.fd;
        if (fd == st->wake_fd) {
            uint64_t v;
            ssize_t r = read(st->wake_fd, &v, sizeof(v));
            (void)r;
        } else if (st->listen_fd >= 0 && fd == (int)st->listen_fd &&
                   http_poller_accept_burst(st, now)) {
            /* accepted from the listener */
        } else {
            int hangup = (evs[i].events & (EPOLLRDHUP | EPOLLHUP | EPOLLERR)) != 0;
            http_poller_on_ready(st, fd, hangup);
        }
    }
#elif defined(HTTP_POLLER_KQUEUE)
    struct kevent evs[HTTP_POLL_EVENTS];
    struct timespec ts;
    ts.tv_sec = wait_ms / 1000;
    ts.tv_nsec = (long)(wait_ms % 1000) * 1000000L;
    int max_events = st->callers > 1 ? 1 : HTTP_POLL_EVENTS;
    http_poller_unlock(st);
    int n = kevent(st->kq, NULL, 0, evs, max_events, wait_ms < 0 ? NULL : &ts);
    int wait_sys = n < 0 ? errno : 0;
    http_poller_lock(st);
    if (n < 0 && wait_sys != EINTR && !st->closed) st->fail_sys = wait_sys;
    if (n <= 0 || st->closed) return;
    now = Iron_monotonic_now_ms();
    for (int i = 0; i < n; i++) {
        if (evs[i].filter == EVFILT_USER) continue;
        int64_t fd = (int64_t)evs[i].ident;
        if (st->listen_fd >= 0 && fd == st->listen_fd &&
            http_poller_accept_burst(st, now)) {
            /* accepted from the listener */
        } else {
            int hangup = (evs[i].flags & (EV_EOF | EV_ERROR)) != 0;
            http_poller_on_ready(st, fd, hangup);
        }
    }
#else
    /* poll() snapshots the watched slots. Include the wake socket so a
     * worker parking a just-served connection immediately rebuilds the set. */
    size_t watched = 0;
    for (size_t i = 0; i < st->count; i++)
        if (st->slots[i].state == HTTP_POLL_WAITING || st->slots[i].state == HTTP_POLL_PARKED)
            watched++;
#ifdef _WIN32
    WSAPOLLFD *pfds = (WSAPOLLFD *)malloc((watched + 2) * sizeof(*pfds));
#else
    struct pollfd *pfds = (struct pollfd *)malloc((watched + 2) * sizeof(*pfds));
#endif
    if (!pfds) return;
    size_t np = 0;
    pfds[np].fd = st->wake_read;
    pfds[np].events = POLLIN;
    pfds[np].revents = 0;
    np++;
    /* The listener is watched by its number, so it is held for the wait:
     * a server the program closed is not watched, and one closed during
     * the wait keeps its number until the wait is over. */
    void *listener = NULL;
    size_t first_slot = 1;
    if (iron_net_hold(st->listen_fd, st->listen_stamp, &listener) == 0) {
        pfds[np].fd = st->listen_fd;
        pfds[np].events = POLLIN;
        pfds[np].revents = 0;
        np++;
        first_slot = 2;
    }
    for (size_t i = 0; i < st->count; i++) {
        if (st->slots[i].state != HTTP_POLL_WAITING && st->slots[i].state != HTTP_POLL_PARKED) continue;
        pfds[np].fd = st->slots[i].fd;
        pfds[np].events = POLLIN;
        pfds[np].revents = 0;
        np++;
    }
    int slice = wait_ms < 0 || wait_ms > 50 ? 50 : wait_ms;
    st->poll_waiters++;
    http_poller_unlock(st);
#ifdef _WIN32
    int n = WSAPoll(pfds, (ULONG)np, slice);
    int wait_sys = n < 0 ? (int)WSAGetLastError() : 0;
    if (wait_sys == WSAEINTR) wait_sys = 0;
#else
    int n = poll(pfds, (nfds_t)np, slice);
    int wait_sys = n < 0 && errno != EINTR ? errno : 0;
#endif
    http_poller_lock(st);
    st->poll_waiters--;
    int listener_ready = first_slot == 2 && n > 0 && pfds[1].revents;
    iron_net_release(listener);
    if (wait_sys != 0 && !st->closed) st->fail_sys = wait_sys;
    /* Retry a notification if a local datagram was dropped under load. */
    if (n == 0) st->wake_pending = 0;
    if (n > 0 && !st->closed) {
        if (pfds[0].revents & POLLIN) {
            char byte;
            if (recv(st->wake_read, &byte, 1, 0) == 1) st->wake_pending = 0;
        }
        now = Iron_monotonic_now_ms();
        for (size_t i = first_slot; i < np; i++) {
            if (!pfds[i].revents) continue;
            int hangup = (pfds[i].revents & (POLLHUP | POLLERR)) != 0;
            http_poller_on_ready(st, (int64_t)pfds[i].fd, hangup);
        }
        if (listener_ready) (void)http_poller_accept_burst(st, now);
    }
    free(pfds);
#endif
    (void)now;
}

/* `HttpPoller.next`: a connection with request bytes waiting, or one
 * that names nothing with the cause recorded. */
Iron_HttpConnection Iron_httppollernative_next(int64_t h, int64_t timeout) {
    HttpPollerState *st = (HttpPollerState *)(intptr_t)h;
    Iron_HttpConnection out = { -1, 0 };
    if (http_last_begin_wait(timeout, "accept")) return out;
    http_last.phase = "accept";
    if (!st) {
        http_last_end(IRON_ERR_NET_CLOSED);
        return out;
    }
    if (timeout < 0) {
        http_last_end(http_bad_argument("timeout"));
        return out;
    }
    Iron_Deadline deadline = Iron_deadline_from_timeout_ms(timeout);
    http_poller_lock(st);
    st->callers++;
    int64_t code = 0;
    for (;;) {
        if (st->closed) {
            code = IRON_ERR_NET_CLOSED;
            break;
        }
        if (st->ready_count) {
            Iron_HttpConnection ready = st->ready[st->ready_head];
            st->ready_head = (st->ready_head + 1) % st->ready_cap;
            st->ready_count--;
            long at = http_poller_find(st, ready.fd);
            int queued = at >= 0 && st->slots[at].stamp == ready.stamp &&
                         st->slots[at].state == HTTP_POLL_READY;
            /* A connection the program closed through a copy while it
             * waited here is not handed out. */
            void *hold = NULL;
            if (!queued || iron_net_hold(ready.fd, ready.stamp, &hold) != 0) {
                if (queued) http_poller_remove_at(st, (size_t)at);
                http_pending_clear(ready.fd, ready.stamp);
                continue;
            }
            iron_net_release(hold);
            st->slots[at].state = HTTP_POLL_ACTIVE;
            out = ready;
            break;
        }
        /* Nothing to hand out, and the system refused an accept or the
         * wait itself: that is the answer, once. */
        if (st->fail_sys != 0) {
            http_last.port = st->listen_port;
            http_last.sys = st->fail_sys;
            code = iron_net_code_of_sys(st->fail_sys);
            /* An error number the table does not know still fails. */
            if (code == 0 || code == IRON_ERR_NET_TIMEOUT ||
                code == IRON_ERR_NET_CLOSED || code == IRON_ERR_NET_BAD_FD ||
                code == IRON_ERR_NET_NO_MEMORY)
                code = IRON_ERR_NET_UNKNOWN;
            st->fail_sys = 0;
            break;
        }
        uint64_t now = Iron_monotonic_now_ms();
        uint64_t sweep_every = st->idle_timeout > 0 && st->idle_timeout < 2000
            ? (uint64_t)st->idle_timeout / 2 + 1 : 1000;
        if (now - st->last_sweep_ms >= sweep_every) http_poller_sweep(st, now);
        int remaining = Iron_deadline_remaining_ms(deadline);
        if (remaining <= 0 && timeout > 0) {
            code = IRON_ERR_NET_TIMEOUT;
            break;
        }
        if (iron_task_cancelled()) {
            code = IRON_ERR_NET_CANCELLED;
            break;
        }
        int wait = remaining;
        if ((uint64_t)wait > sweep_every) wait = (int)sweep_every;
        wait = iron_task_wait_slice(wait);
        http_poller_wait(st, wait);
        if (timeout == 0 && !st->ready_count && !st->closed && st->fail_sys == 0) {
            code = IRON_ERR_NET_TIMEOUT;
            break;
        }
    }
    st->callers--;
    http_poller_unlock(st);
    http_last_end(code);
    return out;
}

/* `HttpPoller.park`: 0, or the code with the cause recorded. A connection
 * that cannot be watched is closed, as before, and now the caller is
 * told. */
int64_t Iron_httppollernative_park(int64_t h, Iron_HttpConnection connection) {
    HttpPollerState *st = (HttpPollerState *)(intptr_t)h;
    int64_t fd = connection.fd;
    int64_t stamp = connection.stamp;
    http_last_begin(0);
    http_last.phase = "accept";
    if (fd < 0) return http_last_end(http_bad_argument("connection"));
    /* The connection is held while the poller takes it: a value whose
     * connection was closed is refused here and nothing is watched or
     * closed in its name. */
    void *hold = NULL;
    int refused = iron_net_hold(fd, stamp, &hold);
    if (refused) return http_last_end(refused);
    if (!st) {
        iron_net_release(hold);
        http_poller_close_fd(fd, stamp);
        return http_last_end(IRON_ERR_NET_CLOSED);
    }
    http_poller_lock(st);
    if (st->closed) {
        long at = http_poller_find(st, fd);
        if (at >= 0) http_poller_remove_at(st, (size_t)at);
        http_poller_unlock(st);
        iron_net_release(hold);
        http_poller_close_fd(fd, stamp);
        return http_last_end(IRON_ERR_NET_CLOSED);
    }
    uint64_t now = Iron_monotonic_now_ms();
    long at = http_poller_find(st, fd);
    HttpPollSlot *slot;
    int64_t code = 0;
    if (at >= 0 && st->slots[at].stamp == stamp) {
        slot = &st->slots[at];
        if (slot->state != HTTP_POLL_ACTIVE) {
            /* Parked twice, by two copies of the value: it is watched
             * already, or waits in the queue of next() (READY). */
            http_poller_unlock(st);
            iron_net_release(hold);
            return 0;
        }
        slot->state = HTTP_POLL_PARKED;
        slot->since_ms = now;
    } else {
        /* A connection the poller did not hand out (HttpServer.accept),
         * or one whose number an earlier connection left a slot for. */
        iron_net_set_nodelay(fd);
        slot = http_poller_add(st, fd, stamp, HTTP_POLL_PARKED, now);
    }
    if (!slot) {
        code = IRON_ERR_NET_NO_MEMORY;
    } else if (http_pending_has(fd, stamp)) {
        /* The next request was read ahead with the last one (the client
         * sent both at once): nothing more will arrive to announce it, so
         * the connection is ready now. */
        http_poller_forget(st, slot);
        slot->state = HTTP_POLL_READY;
        if (http_poller_push_ready(st, fd, stamp)) http_poller_wake(st);
        else code = IRON_ERR_NET_NO_MEMORY;
    } else {
        errno = 0;
        if (!http_poller_arm(st, slot)) {
            http_last.sys = http_sys_error();
            code = IRON_ERR_NET_UNKNOWN;
        }
    }
    if (code != 0) {
        at = http_poller_find(st, fd);
        if (at >= 0) http_poller_remove_at(st, (size_t)at);
        http_poller_unlock(st);
        iron_net_release(hold);
        http_poller_close_fd(fd, stamp);
        return http_last_end(code);
    }
    http_poller_unlock(st);
    iron_net_release(hold);
    return 0;
}

/* `HttpPoller.discard`: close a connection taken from next(). Its peer
 * may still be sending (a request rejected before it was read: too large,
 * malformed). Closing with unread input makes the kernel reset the
 * connection, and the reset can destroy the answer before the client
 * reads it; so when input is waiting, stop sending, read and drop what
 * arrives for a short while, then close (iron_net_close_lingering). The
 * usual discard closes at once. A value whose connection was closed
 * already discards nothing. */
void Iron_httppollernative_discard(int64_t h, Iron_HttpConnection connection) {
    HttpPollerState *st = (HttpPollerState *)(intptr_t)h;
    int64_t fd = connection.fd;
    int64_t stamp = connection.stamp;
    if (fd < 0 || stamp == 0) return;
    if (st) {
        http_poller_lock(st);
        long at = http_poller_find(st, fd);
        if (at >= 0 && st->slots[at].stamp == stamp) {
            /* The watch is removed only while the descriptor is still
             * this connection's. */
            void *hold = NULL;
            if (iron_net_hold(fd, stamp, &hold) == 0) {
                http_poller_forget(st, &st->slots[at]);
                iron_net_release(hold);
            }
            http_poller_remove_at(st, (size_t)at);
        }
        http_poller_unlock(st);
    }
    iron_net_close_lingering(fd, stamp, true);
    http_pending_clear(fd, stamp);
}

void Iron_httppollernative_close(int64_t h) {
    HttpPollerState *st = (HttpPollerState *)(intptr_t)h;
    if (!st) return;
    http_poller_lock(st);
    if (!st->closed) {
        __atomic_store_n(&st->closed, 1, __ATOMIC_RELEASE);
        size_t i = st->count;
        while (i > 0) {
            i--;
            HttpPollSlot *slot = &st->slots[i];
            if (slot->state == HTTP_POLL_ACTIVE) continue;
            /* Watched, or queued for a next() that will not come. */
            http_poller_drop_slot(st, i);
        }
        st->ready_count = 0;
        http_poller_wake(st);
    }
    http_poller_unlock(st);
}

void Iron_httppollernative_free(int64_t h) {
    HttpPollerState *st = (HttpPollerState *)(intptr_t)h;
    if (!st) return;
    Iron_httppollernative_close(h);
    /* Connections still ACTIVE belong to their workers; only forget them. */
#if defined(HTTP_POLLER_EPOLL)
    close(st->ep);
    close(st->wake_fd);
#elif defined(HTTP_POLLER_KQUEUE)
    close(st->kq);
#else
    http_poller_close_wake(st->wake_read);
    http_poller_close_wake(st->wake_write);
#endif
#ifdef _WIN32
    DeleteCriticalSection(&st->lock);
#else
    pthread_mutex_destroy(&st->lock);
    free(st->pos_by_fd);
#endif
    free(st->slots);
    free(st->ready);
    free(st);
}

/* 0 parked, 1 waiting for a first request, 2 handed out (active),
 * 3 accepted in total, 4 closed for idleness in total. */
int64_t Iron_httppollernative_count(int64_t h, int64_t what) {
    HttpPollerState *st = (HttpPollerState *)(intptr_t)h;
    if (!st) return 0;
    int64_t n = 0;
    http_poller_lock(st);
    if (what == 3) n = st->accepted;
    else if (what == 4) n = st->expired;
    else {
        int want = what == 0 ? HTTP_POLL_PARKED : what == 1 ? HTTP_POLL_WAITING : HTTP_POLL_ACTIVE;
        for (size_t i = 0; i < st->count; i++)
            if (st->slots[i].state == want) n++;
    }
    http_poller_unlock(st);
    return n;
}

/* Whether close() has run: a lock-free read, cheap enough to ask on every
 * request (to answer with Connection: close while draining). */
bool Iron_httppollernative_closed(int64_t h) {
    HttpPollerState *st = (HttpPollerState *)(intptr_t)h;
    if (!st) return true;
    return __atomic_load_n(&st->closed, __ATOMIC_ACQUIRE) != 0;
}

/* The kernel's initialization stays in this file (iron_runtime.h). */
#undef IRON_LIBRARY_INIT_LINKAGE
#define IRON_LIBRARY_INIT_LINKAGE static __attribute__((unused))
#include "kernels/http_head.generated.h"
