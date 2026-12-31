#include "iron_websocket.h"

#include "iron_net.h"
#include "iron_tls.h"
#include "runtime/iron_errors.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>
#else
#include <sys/socket.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#endif

enum {
    WS_MAX_HEADER = 16 * 1024,
    WS_MAX_URL = 8192,
    WS_MAX_HOST = 1024,
    WS_MAX_REASON = 123,     /* a close frame holds 125 bytes: code + reason */
    WS_WAIT_SLICE_MS = 100,  /* a call that waits asks this often whether
                              * the socket is being closed under it */
    WS_ERROR_TEXT = 160
};

typedef struct WsTransport {
    Iron_TcpSocket socket;
    Iron_TlsStream *tls;
} WsTransport;

typedef struct WsSession {
    WsTransport transport;
    size_t max_message;
    int is_client;
    int open;
    /* Who is inside a call on the session ("Handles" below), under
     * ws_slots_lock. */
    int64_t users;       /* calls in progress */
    int receiving;       /* one of them is reading frames */
    atomic_int closing;  /* a close or an abort waits for those calls to
                          * leave: a call that would wait returns */
    /* What the two directions know of each other, under state_lock: a
     * sender reads what the receiving task wrote and the reverse. */
    iron_mutex_t state_lock;
    int close_sent;
    int close_received;
    int failed;      /* a receive or a frame write failed part way: the
                      * stream is out of step */
    int send_broken; /* part of a frame was written: nothing more may be */
    uint16_t peer_code;          /* the peer's close frame, once received */
    size_t peer_reason_len;
    uint8_t peer_reason[WS_MAX_REASON];
    size_t bytes_read;   /* frame bytes consumed so far (to tell a timeout
                          * between frames from one inside a frame) */
    char *protocol;      /* the subprotocol selected, NULL: none */
    size_t protocol_len;
    uint8_t *fragment;
    size_t fragment_len;
    size_t fragment_cap;
    uint8_t fragment_opcode;
    uint8_t *prefetch;
    size_t prefetch_pos;
    size_t prefetch_len;
#ifdef _WIN32
    CRITICAL_SECTION send_lock;
#else
#ifdef IRON_TASKS_VIRTUAL
    iron_mutex_t send_lock;     /* held while a write waits, which leaves the OS thread */
#else
    pthread_mutex_t send_lock;
#endif
#endif
} WsSession;

typedef struct WsUrl {
    char host[WS_MAX_HOST + 1];
    char host_header[WS_MAX_HOST + 16];
    char target[WS_MAX_URL + 1];
    int64_t port;
    int secure;
    int bad;            /* not a ws or wss URL ... */
    size_t bad_at;      /* ... from this byte on */
} WsUrl;

static Iron_String ws_string(const char *text, size_t length) {
    return iron_string_from_cstr(text ? text : "", text ? length : 0);
}

static Iron_String ws_cstr(const char *text) {
    return ws_string(text, text ? strlen(text) : 0);
}

#define WS_TLS_NAME 1024

/* ── The last error of this thread (see iron_websocket.h) ───────────────────
 * Every operation clears it on entry; a failure fills it where the cause is
 * known and the function returns its kind up the calls. */
typedef struct WsLast {
    int64_t kind;
    int64_t number;
    int64_t extra;
    bool flag;
    size_t text_len;
    char text[WS_ERROR_TEXT];
    int64_t received_kind;
    int64_t received_code;
    /* IRON_WS_ERROR_TLS: the record of the TLS layer for the failure and
     * the name it concerns, taken when it failed. */
    Iron_TlsError tls;
    char tls_name[WS_TLS_NAME];
} WsLast;

#ifdef IRON_TASKS_VIRTUAL
static IronTaskSlot ws_last_slot;
#define ws_last (*(WsLast *)iron_task_slot(&ws_last_slot, sizeof(WsLast)))
#else
static _Thread_local WsLast ws_last;
#endif

static void ws_last_clear(void) {
    ws_last.kind = 0;
    ws_last.number = 0;
    ws_last.extra = 0;
    ws_last.flag = false;
    ws_last.text_len = 0;
    ws_last.received_kind = 0;
    ws_last.received_code = 0;
}

static int64_t ws_fail_full(int64_t kind, int64_t number, int64_t extra,
                            bool flag, const char *text, size_t length) {
    ws_last.kind = kind;
    ws_last.number = number;
    ws_last.extra = extra;
    ws_last.flag = flag;
    if (length > sizeof(ws_last.text)) length = sizeof(ws_last.text);
    if (length) memcpy(ws_last.text, text, length);
    ws_last.text_len = length;
    return kind;
}

static int64_t ws_fail(int64_t kind) {
    return ws_fail_full(kind, 0, 0, false, NULL, 0);
}

static int64_t ws_fail_text(int64_t kind, int64_t number, const char *text) {
    return ws_fail_full(kind, number, 0, false, text, strlen(text));
}

/* TLS failed. What it knows is the TLS layer's last error of this thread;
 * it is copied here because this module may do more TLS work (a close
 * frame, the shutdown) before the Iron side reads it. `inside` says
 * whether a frame was cut. */
static int64_t ws_fail_tls(bool inside) {
    ws_last.tls = *iron_tls_last_error();
    snprintf(ws_last.tls_name, sizeof(ws_last.tls_name), "%s",
             iron_tls_last_error_name());
    return ws_fail_full(IRON_WS_ERROR_TLS, 0, 0, inside, NULL, 0);
}

/* An argument the call cannot use: `name` is the parameter. */
static int64_t ws_fail_argument(const char *name) {
    return ws_fail_text(IRON_WS_ERROR_INVALID_ARGUMENT, 0, name);
}

/* The peer broke the protocol; `code` is the close code sent back. */
static int64_t ws_fail_protocol(const char *what, uint16_t code) {
    return ws_fail_text(IRON_WS_ERROR_PROTOCOL, code, what);
}

static int64_t ws_fail_handshake(int64_t status, const char *what) {
    return ws_fail_text(IRON_WS_ERROR_HANDSHAKE, status, what);
}

/* The system's error number of the call that just failed on this thread. */
static int64_t ws_system_error(void) {
#ifdef _WIN32
    return (int64_t)WSAGetLastError();
#else
    return (int64_t)errno;
#endif
}

/* The connection failed or ended without a close frame. `system` is the
 * error number (0 for a plain end of stream), `inside` whether a frame or
 * a fragmented message was cut. */
static int64_t ws_fail_transport(int64_t system, bool inside) {
    char text[WS_ERROR_TEXT];
    if (system == 0) {
        snprintf(text, sizeof(text), "end of stream");
    } else {
#ifdef _WIN32
        text[0] = '\0';
        DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                 NULL, (DWORD)system, 0, text, (DWORD)sizeof(text), NULL);
        while (n > 0 && (text[n - 1] == '\r' || text[n - 1] == '\n' ||
                         text[n - 1] == ' ' || text[n - 1] == '.')) text[--n] = '\0';
        if (n == 0) snprintf(text, sizeof(text), "system error %lld", (long long)system);
#else
        snprintf(text, sizeof(text), "%s", strerror((int)system));
#endif
    }
    return ws_fail_full(IRON_WS_ERROR_TRANSPORT, system, 0, inside, text, strlen(text));
}

/* The deadline passed; `usable` says the socket can still be used (no
 * frame was cut). */
static int64_t ws_fail_timeout(bool usable) {
    return ws_fail_full(IRON_WS_ERROR_TIMED_OUT, 0, 0, usable, NULL, 0);
}

/* The task was asked to stop (#3348); `usable` as for a timeout. */
static int64_t ws_fail_cancelled(bool usable) {
    return ws_fail_full(IRON_WS_ERROR_CANCELLED, 0, 0, usable, NULL, 0);
}

/* The call ended before its work was done, by its deadline or because the
 * task was asked to stop: the flag of the error says whether a frame was
 * cut. */
static bool ws_cut_short(int64_t error) {
    return error == IRON_WS_ERROR_TIMED_OUT || error == IRON_WS_ERROR_CANCELLED;
}

/* Begins a call that may wait. True when the task was asked to stop before
 * it: the call then ends as Cancelled without having touched the
 * connection. One under way ends at its next wait. */
static bool ws_begin_wait(bool usable) {
    ws_last_clear();
    if (!iron_task_cancelled()) return false;
    ws_fail_cancelled(usable);
    return true;
}

/* The system gave no random bytes for the key of a handshake or the mask
 * of a frame. Nothing was sent. */
static int64_t ws_fail_random(void) {
    static const char text[] = "no random bytes from the system";
    return ws_fail_full(IRON_WS_ERROR_TRANSPORT, ws_system_error(), 0, false,
                        text, sizeof(text) - 1);
}

/* A read or write of the transport answered with `code` of iron_errors.h.
 * `system` is the error number taken right after the call. */
static int64_t ws_fail_io(int64_t code, int64_t system, bool tls,
                          bool inside) {
    if (code == IRON_ERR_NET_TIMEOUT) return ws_fail_timeout(!inside);
    if (code == IRON_ERR_NET_CANCELLED) return ws_fail_cancelled(!inside);
    if (code == IRON_ERR_NET_NO_MEMORY) return ws_fail(IRON_WS_ERROR_OUT_OF_MEMORY);
    /* The descriptor was closed under the call: this program closed or
     * aborted the socket from another task. */
    if (code == IRON_ERR_NET_CLOSED || code == IRON_ERR_NET_BAD_FD)
        return ws_fail(IRON_WS_ERROR_CLOSED);
    if (tls) {
        /* The peer ended the TLS stream: an end of stream like any other. */
        if (code == IRON_ERR_TLS_CLOSED) return ws_fail_transport(0, inside);
        return ws_fail_tls(inside);
    }
    return ws_fail_transport(system, inside);
}

int64_t Iron_websocket__error_kind(void) {
    /* The Iron side builds the TlsError from the TLS layer's last error
     * (`__tls_error`, tls.iron): make it the one of this failure again. */
    if (ws_last.kind == IRON_WS_ERROR_TLS)
        iron_tls_remember_error(&ws_last.tls, ws_last.tls_name);
    return ws_last.kind;
}
int64_t Iron_websocket__error_number(void) { return ws_last.number; }
int64_t Iron_websocket__error_extra(void) { return ws_last.extra; }
bool Iron_websocket__error_flag(void) { return ws_last.flag; }
Iron_String Iron_websocket__error_text(void) {
    return ws_string(ws_last.text, ws_last.text_len);
}
int64_t Iron_websocket__received_kind(void) { return ws_last.received_kind; }
int64_t Iron_websocket__received_code(void) { return ws_last.received_code; }

static int ascii_equal(const char *left, size_t left_len,
                       const char *right, size_t right_len) {
    if (left_len != right_len) return 0;
    for (size_t i = 0; i < left_len; i++) {
        if (tolower((unsigned char)left[i]) !=
            tolower((unsigned char)right[i])) return 0;
    }
    return 1;
}

static int header_span(const char *headers, size_t length, const char *name,
                       const char **value, size_t *value_length) {
    size_t name_length = strlen(name);
    size_t pos = 0;
    while (pos < length) {
        size_t end = pos;
        while (end + 1 < length &&
               !(headers[end] == '\r' && headers[end + 1] == '\n')) end++;
        size_t line_end = end + 1 < length ? end : length;
        size_t colon = pos;
        while (colon < line_end && headers[colon] != ':') colon++;
        if (colon < line_end && ascii_equal(headers + pos, colon - pos,
                                             name, name_length)) {
            size_t start = colon + 1;
            while (start < line_end &&
                   (headers[start] == ' ' || headers[start] == '\t')) start++;
            size_t finish = line_end;
            while (finish > start &&
                   (headers[finish - 1] == ' ' || headers[finish - 1] == '\t')) finish--;
            *value = headers + start;
            *value_length = finish - start;
            return 1;
        }
        pos = line_end < length ? line_end + 2 : length;
    }
    return 0;
}

static size_t header_count(const char *headers, size_t length, const char *name) {
    size_t name_length = strlen(name), count = 0, pos = 0;
    while (pos < length) {
        size_t end = pos;
        while (end + 1 < length &&
               !(headers[end] == '\r' && headers[end + 1] == '\n')) end++;
        size_t line_end = end + 1 < length ? end : length;
        size_t colon = pos;
        while (colon < line_end && headers[colon] != ':') colon++;
        if (colon < line_end && ascii_equal(headers + pos, colon - pos,
                                             name, name_length)) count++;
        pos = line_end < length ? line_end + 2 : length;
    }
    return count;
}

static int protocol_char(unsigned char byte) {
    return isalnum(byte) || byte == '!' || byte == '#' || byte == '$' ||
           byte == '%' || byte == '&' || byte == '\'' || byte == '*' ||
           byte == '+' || byte == '-' || byte == '.' || byte == '^' ||
           byte == '_' || byte == '`' || byte == '|' || byte == '~';
}

static int protocol_token_valid(const char *bytes, size_t length) {
    if (!bytes || length == 0 || length > WS_MAX_HEADER) return 0;
    for (size_t i = 0; i < length; i++) {
        if (!protocol_char((unsigned char)bytes[i])) return 0;
    }
    return 1;
}

/* Build the single Sec-WebSocket-Protocol request field while preserving the
 * caller's list order. */
static int protocol_list_build(Iron_List_Iron_String protocols,
                               char *header, size_t capacity,
                               size_t *header_length) {
    *header_length = 0;
    if (protocols.count < 0 || protocols.capacity < protocols.count ||
        (protocols.count > 0 && !protocols.items)) return 0;
    size_t total = 0;
    for (int64_t i = 0; i < protocols.count; i++) {
        const char *token = iron_string_cstr(&protocols.items[i]);
        size_t length = iron_string_byte_len(&protocols.items[i]);
        size_t separator = i ? 2u : 0u;
        if (!protocol_token_valid(token, length) ||
            total > WS_MAX_HEADER - separator ||
            length > WS_MAX_HEADER - total - separator) return 0;
        for (int64_t prior = 0; prior < i; prior++) {
            size_t prior_length = iron_string_byte_len(&protocols.items[prior]);
            if (prior_length == length &&
                memcmp(iron_string_cstr(&protocols.items[prior]), token,
                       length) == 0) return 0;
        }
        total += length + (i ? 2u : 0u);
    }
    if (total + 1 > capacity) return 0;
    size_t used = 0;
    for (int64_t i = 0; i < protocols.count; i++) {
        if (i) { header[used++] = ','; header[used++] = ' '; }
        size_t length = iron_string_byte_len(&protocols.items[i]);
        memcpy(header + used, iron_string_cstr(&protocols.items[i]), length);
        used += length;
    }
    header[used] = '\0';
    *header_length = used;
    return 1;
}

static int protocol_list_contains(Iron_List_Iron_String protocols,
                                  const char *token, size_t length) {
    for (int64_t i = 0; i < protocols.count; i++) {
        size_t candidate_length = iron_string_byte_len(&protocols.items[i]);
        if (candidate_length == length &&
            memcmp(iron_string_cstr(&protocols.items[i]), token, length) == 0)
            return 1;
    }
    return 0;
}

/* Validate a client's comma-separated offer and, when selected is non-empty,
 * prove the exact case-sensitive token was offered. */
static int request_protocol_allows(const char *headers, size_t headers_length,
                                   const char *selected,
                                   size_t selected_length) {
    size_t count = header_count(headers, headers_length,
                                "Sec-WebSocket-Protocol");
    if (count == 0) return selected_length == 0;
    if (count != 1) return 0;
    const char *value = NULL;
    size_t value_length = 0;
    if (!header_span(headers, headers_length, "Sec-WebSocket-Protocol",
                     &value, &value_length)) return 0;
    size_t pos = 0;
    int found = 0;
    while (pos < value_length) {
        while (pos < value_length &&
               (value[pos] == ' ' || value[pos] == '\t')) pos++;
        size_t end = pos;
        while (end < value_length && value[end] != ',') end++;
        size_t finish = end;
        while (finish > pos &&
               (value[finish - 1] == ' ' || value[finish - 1] == '\t'))
            finish--;
        if (!protocol_token_valid(value + pos, finish - pos)) return 0;
        if (selected_length == finish - pos &&
            memcmp(value + pos, selected, selected_length) == 0) found = 1;
        if (end == value_length) break;
        pos = end + 1;
        if (pos == value_length) return 0;
    }
    return selected_length == 0 || found;
}

static int header_has_token(const char *headers, size_t length,
                            const char *name, const char *wanted) {
    const char *value = NULL;
    size_t value_length = 0;
    if (!header_span(headers, length, name, &value, &value_length)) return 0;
    size_t wanted_length = strlen(wanted);
    size_t pos = 0;
    while (pos < value_length) {
        while (pos < value_length &&
               (value[pos] == ' ' || value[pos] == '\t' || value[pos] == ',')) pos++;
        size_t end = pos;
        while (end < value_length && value[end] != ',') end++;
        size_t trimmed = end;
        while (trimmed > pos &&
               (value[trimmed - 1] == ' ' || value[trimmed - 1] == '\t')) trimmed--;
        if (ascii_equal(value + pos, trimmed - pos, wanted, wanted_length)) return 1;
        pos = end + (end < value_length);
    }
    return 0;
}

static int utf8_valid(const uint8_t *bytes, size_t length) {
    size_t i = 0;
    while (i < length) {
        uint8_t first = bytes[i++];
        if (first <= 0x7f) continue;
        uint32_t codepoint;
        int continuation;
        if (first >= 0xc2 && first <= 0xdf) {
            codepoint = first & 0x1f; continuation = 1;
        } else if (first >= 0xe0 && first <= 0xef) {
            codepoint = first & 0x0f; continuation = 2;
        } else if (first >= 0xf0 && first <= 0xf4) {
            codepoint = first & 0x07; continuation = 3;
        } else return 0;
        if (i + (size_t)continuation > length) return 0;
        for (int j = 0; j < continuation; j++) {
            uint8_t next = bytes[i++];
            if ((next & 0xc0) != 0x80) return 0;
            codepoint = (codepoint << 6) | (next & 0x3f);
        }
        if ((continuation == 2 && codepoint < 0x800) ||
            (continuation == 3 && codepoint < 0x10000) ||
            codepoint > 0x10ffff ||
            (codepoint >= 0xd800 && codepoint <= 0xdfff)) return 0;
    }
    return 1;
}

static int secure_random(uint8_t *bytes, size_t length) {
#ifdef _WIN32
    if (length > ULONG_MAX) return 0;
    return BCryptGenRandom(NULL, bytes, (ULONG)length,
                           BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#else
    int fd;
    do { fd = open("/dev/urandom", O_RDONLY); } while (fd < 0 && errno == EINTR);
    if (fd < 0) return 0;
    size_t used = 0;
    while (used < length) {
        ssize_t count = read(fd, bytes + used, length - used);
        if (count > 0) used += (size_t)count;
        else if (count < 0 && errno == EINTR) continue;
        else { close(fd); return 0; }
    }
    close(fd);
    return 1;
#endif
}

static const char base64_table[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static size_t base64_encode(const uint8_t *input, size_t length, char *output) {
    size_t in = 0, out = 0;
    while (in + 3 <= length) {
        uint32_t value = ((uint32_t)input[in] << 16) |
                         ((uint32_t)input[in + 1] << 8) | input[in + 2];
        output[out++] = base64_table[(value >> 18) & 63];
        output[out++] = base64_table[(value >> 12) & 63];
        output[out++] = base64_table[(value >> 6) & 63];
        output[out++] = base64_table[value & 63];
        in += 3;
    }
    if (in < length) {
        uint32_t value = (uint32_t)input[in] << 16;
        output[out++] = base64_table[(value >> 18) & 63];
        if (in + 1 < length) {
            value |= (uint32_t)input[in + 1] << 8;
            output[out++] = base64_table[(value >> 12) & 63];
            output[out++] = base64_table[(value >> 6) & 63];
            output[out++] = '=';
        } else {
            output[out++] = base64_table[(value >> 12) & 63];
            output[out++] = '=';
            output[out++] = '=';
        }
    }
    output[out] = '\0';
    return out;
}

static int base64_value(unsigned char byte) {
    if (byte >= 'A' && byte <= 'Z') return byte - 'A';
    if (byte >= 'a' && byte <= 'z') return byte - 'a' + 26;
    if (byte >= '0' && byte <= '9') return byte - '0' + 52;
    if (byte == '+') return 62;
    if (byte == '/') return 63;
    return -1;
}

static int websocket_key_valid(const char *key, size_t length) {
    if (length != 24 || key[22] != '=' || key[23] != '=') return 0;
    for (size_t i = 0; i < 22; i++) {
        if (base64_value((unsigned char)key[i]) < 0) return 0;
    }
    /* A 16-byte nonce leaves four padding bits in the final Base64 digit. */
    return (base64_value((unsigned char)key[21]) & 0x0f) == 0;
}

typedef struct Sha1State {
    uint32_t hash[5];
    uint64_t length;
    uint8_t block[64];
    size_t used;
} Sha1State;

static uint32_t rotate_left(uint32_t value, unsigned bits) {
    return (value << bits) | (value >> (32 - bits));
}

static void sha1_block(Sha1State *state, const uint8_t *block) {
    uint32_t words[80];
    for (int i = 0; i < 16; i++) {
        words[i] = ((uint32_t)block[i * 4] << 24) |
                   ((uint32_t)block[i * 4 + 1] << 16) |
                   ((uint32_t)block[i * 4 + 2] << 8) |
                   block[i * 4 + 3];
    }
    for (int i = 16; i < 80; i++)
        words[i] = rotate_left(words[i - 3] ^ words[i - 8] ^
                               words[i - 14] ^ words[i - 16], 1);
    uint32_t a = state->hash[0], b = state->hash[1], c = state->hash[2];
    uint32_t d = state->hash[3], e = state->hash[4];
    for (int i = 0; i < 80; i++) {
        uint32_t function, constant;
        if (i < 20) { function = (b & c) | ((~b) & d); constant = 0x5a827999; }
        else if (i < 40) { function = b ^ c ^ d; constant = 0x6ed9eba1; }
        else if (i < 60) { function = (b & c) | (b & d) | (c & d); constant = 0x8f1bbcdc; }
        else { function = b ^ c ^ d; constant = 0xca62c1d6; }
        uint32_t temporary = rotate_left(a, 5) + function + e +
                             constant + words[i];
        e = d; d = c; c = rotate_left(b, 30); b = a; a = temporary;
    }
    state->hash[0] += a; state->hash[1] += b; state->hash[2] += c;
    state->hash[3] += d; state->hash[4] += e;
}

static void sha1_update(Sha1State *state, const uint8_t *bytes, size_t length) {
    state->length += (uint64_t)length * 8;
    while (length > 0) {
        size_t count = 64 - state->used;
        if (count > length) count = length;
        memcpy(state->block + state->used, bytes, count);
        state->used += count; bytes += count; length -= count;
        if (state->used == 64) { sha1_block(state, state->block); state->used = 0; }
    }
}

static void sha1_digest(const uint8_t *bytes, size_t length, uint8_t output[20]) {
    Sha1State state = { { 0x67452301, 0xefcdab89, 0x98badcfe,
                          0x10325476, 0xc3d2e1f0 }, 0, {0}, 0 };
    sha1_update(&state, bytes, length);
    uint64_t bit_length = state.length;
    uint8_t marker = 0x80;
    sha1_update(&state, &marker, 1);
    uint8_t zero = 0;
    while (state.used != 56) sha1_update(&state, &zero, 1);
    uint8_t encoded_length[8];
    for (int i = 0; i < 8; i++)
        encoded_length[7 - i] = (uint8_t)(bit_length >> (i * 8));
    sha1_update(&state, encoded_length, 8);
    for (int i = 0; i < 5; i++) {
        output[i * 4] = (uint8_t)(state.hash[i] >> 24);
        output[i * 4 + 1] = (uint8_t)(state.hash[i] >> 16);
        output[i * 4 + 2] = (uint8_t)(state.hash[i] >> 8);
        output[i * 4 + 3] = (uint8_t)state.hash[i];
    }
}

static void websocket_accept(const char *key, size_t key_length, char output[29]) {
    static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    uint8_t input[24 + sizeof(guid) - 1];
    memcpy(input, key, key_length);
    memcpy(input + key_length, guid, sizeof(guid) - 1);
    uint8_t digest[20];
    sha1_digest(input, key_length + sizeof(guid) - 1, digest);
    base64_encode(digest, sizeof(digest), output);
}

/* A TLS read or write as the count and the code of iron_errors.h this
 * module reports (the record itself stays the thread's last TLS error). */
static Iron_Result_Int_Error transport_tls_result(Iron_TlsIoResult tls) {
    Iron_Result_Int_Error out;
    out.v0 = tls.count;
    out.v1.code = iron_tls_error_code(&tls.error);
    return out;
}

static Iron_Result_Int_Error transport_read(WsTransport transport,
                                             uint8_t *buffer, int64_t capacity,
                                             Iron_Deadline deadline) {
    if (transport.tls)
        return transport_tls_result(
            iron_tls_read(transport.tls, buffer, capacity, deadline));
    return Iron_net_tcp_recv_bytes(transport.socket, buffer, capacity,
                                    Iron_deadline_remaining_ms(deadline));
}

static Iron_Result_Int_Error transport_write(WsTransport transport,
                                              const uint8_t *buffer,
                                              int64_t length,
                                              Iron_Deadline deadline) {
    if (transport.tls)
        return transport_tls_result(
            iron_tls_write(transport.tls, buffer, length, deadline));
    return Iron_net_tcp_send_bytes(transport.socket, buffer, length,
                                    Iron_deadline_remaining_ms(deadline));
}

/* A close or an abort in another task waits for this call to leave. */
static bool session_closing(WsSession *session) {
    return session && atomic_load_explicit(&session->closing,
                                           memory_order_acquire) != 0;
}

/* The next piece of a wait that runs until `deadline`. */
static Iron_Deadline wait_slice(Iron_Deadline deadline) {
    int remaining = Iron_deadline_remaining_ms(deadline);
    return Iron_deadline_from_timeout_ms(
        remaining > WS_WAIT_SLICE_MS ? WS_WAIT_SLICE_MS : remaining);
}

/* transport_read and transport_write for a call on a session. The call
 * holds the session and its descriptor for as long as it runs (it is
 * pinned), so a close or an abort in another task has to get it out: the
 * wait runs in slices, and once the socket is being closed a read or a
 * write that could not finish answers IRON_ERR_NET_CLOSED. A write with
 * part of its frame out (`inside`) is the exception: it goes on, since the
 * close frame can only follow a whole frame, until the close cuts the
 * connection at its own deadline (ws_wait_idle). An abort shuts the socket
 * down at once, and what the call then sees (an end of stream,
 * a reset) is that abort, not something the peer did. `session` NULL (the
 * opening handshake, before a session exists) is a plain read or write. */
static Iron_Result_Int_Error session_read(WsSession *session,
                                           WsTransport transport,
                                           uint8_t *buffer, int64_t capacity,
                                           Iron_Deadline deadline) {
    if (!session) return transport_read(transport, buffer, capacity, deadline);
    for (;;) {
        Iron_Result_Int_Error read = transport_read(
            transport, buffer, capacity, wait_slice(deadline));
        if (read.v1.code == 0 && read.v0 > 0) return read;
        if (session_closing(session)) {
            read.v0 = 0;
            read.v1.code = IRON_ERR_NET_CLOSED;
            return read;
        }
        if (read.v1.code != IRON_ERR_NET_TIMEOUT ||
            Iron_deadline_remaining_ms(deadline) <= 0) return read;
    }
}

static Iron_Result_Int_Error session_write(WsSession *session,
                                            WsTransport transport,
                                            const uint8_t *buffer,
                                            int64_t length, bool inside,
                                            Iron_Deadline deadline) {
    if (!session) return transport_write(transport, buffer, length, deadline);
    for (;;) {
        Iron_Result_Int_Error write = transport_write(
            transport, buffer, length, wait_slice(deadline));
        /* What went out is reported with the error, as the transport
         * does. */
        if (write.v1.code == 0 || write.v0 > 0) return write;
        bool over = write.v1.code != IRON_ERR_NET_TIMEOUT ||
                    Iron_deadline_remaining_ms(deadline) <= 0;
        if (session_closing(session) && (over || !inside)) {
            write.v1.code = IRON_ERR_NET_CLOSED;
            return write;
        }
        if (over) return write;
    }
}

static void transport_close(WsTransport transport) {
    if (transport.tls) iron_tls_stream_close(transport.tls);
    Iron_tcpsocket_close(transport.socket);
}

/* Reads exactly `length` bytes of a frame. `inside` says bytes of the
 * frame were consumed before this read; a failure inside a frame, or
 * between the fragments of a message, leaves the stream out of step.
 *
 * A read cut short because the socket is being closed by another task
 * fails as closed. When no byte of a frame was consumed (also between
 * the fragments of a message: what was gathered stays in the session)
 * the stream is in step, and the flag of the error says so: the closing
 * handshake of that close reads on from here. */
static int64_t read_exact(WsSession *session, uint8_t *buffer, size_t length,
                          bool inside, Iron_Deadline deadline) {
    size_t used = 0;
    bool in_frame = inside;
    if (session->fragment_opcode != 0) inside = true;
    if (session->prefetch_pos < session->prefetch_len) {
        size_t available = session->prefetch_len - session->prefetch_pos;
        size_t count = available < length ? available : length;
        memcpy(buffer, session->prefetch + session->prefetch_pos, count);
        session->prefetch_pos += count;
        used += count;
        session->bytes_read += count;
        if (session->prefetch_pos == session->prefetch_len) {
            free(session->prefetch);
            session->prefetch = NULL;
            session->prefetch_pos = session->prefetch_len = 0;
        }
    }
    while (used < length) {
        size_t remaining = length - used;
        int64_t request = remaining > INT_MAX ? INT_MAX : (int64_t)remaining;
        Iron_Result_Int_Error read = session_read(
            session, session->transport, buffer + used, request, deadline);
        if (read.v1.code == IRON_ERR_NET_CLOSED && session_closing(session))
            return ws_fail_full(IRON_WS_ERROR_CLOSED, 0, 0,
                                !in_frame && used == 0, NULL, 0);
        if (read.v1.code != 0)
            return ws_fail_io(read.v1.code, ws_system_error(),
                              session->transport.tls != NULL,
                              inside || used > 0);
        if (read.v0 <= 0) return ws_fail_transport(0, inside || used > 0);
        used += (size_t)read.v0;
        session->bytes_read += (size_t)read.v0;
    }
    return 0;
}

/* Writes all of `bytes`; *written grows by what went out, also on a
 * failure. `session` is the session the call is on, NULL before one
 * exists (see session_write). */
static int64_t write_all(WsSession *session, WsTransport transport,
                         const uint8_t *bytes,
                         size_t length, Iron_Deadline deadline,
                         size_t *written) {
    size_t sent = 0;
    while (sent < length) {
        size_t remaining = length - sent;
        int64_t request = remaining > INT_MAX ? INT_MAX : (int64_t)remaining;
        /* A TLS record that could not go out whole may be part on the
         * wire: nothing tells, so the stream counts as cut. */
        bool inside = transport.tls || (written ? *written > 0 : sent > 0);
        Iron_Result_Int_Error write = session_write(
            session, transport, bytes + sent, request, inside, deadline);
        if (write.v0 > 0) {
            sent += (size_t)write.v0;
            if (written) *written += (size_t)write.v0;
        }
        if (write.v1.code != 0) {
            if (write.v0 > 0) inside = true;
            /* Stopped because the socket is being closed by another
             * task: the flag says nothing of the frame went out, so the
             * stream is in step for the close frame of that close. */
            if (write.v1.code == IRON_ERR_NET_CLOSED && session_closing(session))
                return ws_fail_full(IRON_WS_ERROR_CLOSED, 0, 0, !inside,
                                    NULL, 0);
            return ws_fail_io(write.v1.code, ws_system_error(),
                              transport.tls != NULL, inside);
        }
        if (write.v0 <= 0)
            return ws_fail_transport(0, written ? *written > 0 : sent > 0);
    }
    return 0;
}

static void lock_send(WsSession *session) {
#ifdef _WIN32
    EnterCriticalSection(&session->send_lock);
#else
#ifdef IRON_TASKS_VIRTUAL
    iron_mutex_lock(&session->send_lock);
#else
    pthread_mutex_lock(&session->send_lock);
#endif
#endif
}

static void unlock_send(WsSession *session) {
#ifdef _WIN32
    LeaveCriticalSection(&session->send_lock);
#else
#ifdef IRON_TASKS_VIRTUAL
    iron_mutex_unlock(&session->send_lock);
#else
    pthread_mutex_unlock(&session->send_lock);
#endif
#endif
}

static WsSession *session_new(WsTransport transport, int is_client,
                              size_t max_message) {
    WsSession *session = (WsSession *)calloc(1, sizeof(*session));
    if (!session) return NULL;
    session->transport = transport;
    session->is_client = is_client;
    session->max_message = max_message;
    session->open = 1;
#ifdef _WIN32
    InitializeCriticalSection(&session->send_lock);
#elif defined(IRON_TASKS_VIRTUAL)
    iron_mutex_init(&session->send_lock);
#else
    if (pthread_mutex_init(&session->send_lock, NULL) != 0) {
        free(session);
        return NULL;
    }
#endif
    iron_mutex_init(&session->state_lock);
    return session;
}

static void session_free(WsSession *session) {
    if (!session) return;
    free(session->fragment);
    free(session->prefetch);
    free(session->protocol);
    iron_mutex_destroy(&session->state_lock);
#ifdef _WIN32
    DeleteCriticalSection(&session->send_lock);
#elif defined(IRON_TASKS_VIRTUAL)
    iron_mutex_destroy(&session->send_lock);
#else
    pthread_mutex_destroy(&session->send_lock);
#endif
    free(session);
}

/* ── Handles ────────────────────────────────────────────────────────────────
 * A WebSocket value holds a slot index and a generation, never the session
 * pointer: close and abort free the session, and a later call through a
 * copy of the old value (is_open after close, a second close) found freed
 * memory (#607). A stale handle now resolves to no session: is_open is
 * false and the other calls fail as closed.
 *
 * A program copies the value into tasks, and closing or aborting the
 * socket in one task is how it stops another that waits in receive. The
 * session used to be freed, and its descriptor closed, under that call,
 * which went on reading both (#1980). So:
 *
 *   - a call pins the session for as long as it runs (ws_pin, ws_unpin);
 *   - close and abort take the session out of the table (ws_begin_close:
 *     no later call finds it, and of two closes one does nothing), make
 *     the calls in progress leave and wait until the last has left
 *     (ws_wait_idle). Only then is anything sent for the close, the
 *     descriptor closed or the session freed. Such a call fails as
 *     closed: within one slice of its wait after a close, at once after
 *     an abort, which also shuts the socket down. A call stopped before
 *     it consumed or sent any byte of a frame leaves the stream in step
 *     for the closing handshake. A send that has part of its frame out
 *     finishes the frame first, and succeeds (#3086); a receive that
 *     stalls inside a frame fails the session. A call that is still
 *     inside a frame when the time limit of the close has passed is cut
 *     off the same way as by an abort;
 *   - one call at a time reads frames (ws_receive_enter): a second
 *     receive waits for the first, within its own deadline, instead of
 *     reading the same bytes into the same buffers. */
typedef struct WsSlot { WsSession *session; uint32_t generation; } WsSlot;
static WsSlot *ws_slots;
static uint32_t ws_slot_count, ws_slot_cap;
static iron_mutex_t ws_slots_lock;
/* A call left a session that is being closed, or a receive ended. */
static iron_cond_t ws_slots_changed;
static iron_once_t ws_slots_once = IRON_ONCE_INIT;

static void ws_slots_init(void) {
    iron_mutex_init(&ws_slots_lock);
    iron_cond_init(&ws_slots_changed);
}

static int64_t ws_register(WsSession *session) {
    iron_once(&ws_slots_once, ws_slots_init);
    iron_mutex_lock(&ws_slots_lock);
    uint32_t index = 0;
    while (index < ws_slot_count && ws_slots[index].session) index++;
    if (index == ws_slot_count) {
        if (ws_slot_count == ws_slot_cap) {
            uint32_t cap = ws_slot_cap ? ws_slot_cap * 2 : 16;
            WsSlot *grown = (WsSlot *)realloc(ws_slots, (size_t)cap * sizeof(WsSlot));
            if (!grown) {
                iron_mutex_unlock(&ws_slots_lock);
                return 0;
            }
            memset(grown + ws_slot_cap, 0, (size_t)(cap - ws_slot_cap) * sizeof(WsSlot));
            ws_slots = grown;
            ws_slot_cap = cap;
        }
        ws_slot_count++;
    }
    ws_slots[index].session = session;
    int64_t handle = ((int64_t)(ws_slots[index].generation & 0x7fffffffu) << 32) |
                     (int64_t)(index + 1);
    iron_mutex_unlock(&ws_slots_lock);
    return handle;
}

/* The slot a handle names while its session is registered, else NULL.
 * Call with the lock held. */
static WsSlot *ws_slot_locked(int64_t handle) {
    if (handle <= 0) return NULL;
    uint32_t index = (uint32_t)(handle & 0xffffffff);
    uint32_t generation = (uint32_t)(handle >> 32);
    if (index == 0 || index > ws_slot_count) return NULL;
    WsSlot *slot = &ws_slots[index - 1];
    if (!slot->session || (slot->generation & 0x7fffffffu) != generation)
        return NULL;
    return slot;
}

/* Starts a call on a socket: its session, which stays whole and keeps
 * its descriptor until ws_unpin, or NULL when the socket was closed or
 * aborted (or never was one). */
static WsSession *ws_pin(int64_t handle) {
    if (handle <= 0) return NULL;
    iron_once(&ws_slots_once, ws_slots_init);
    iron_mutex_lock(&ws_slots_lock);
    WsSlot *slot = ws_slot_locked(handle);
    WsSession *session = slot ? slot->session : NULL;
    if (session) session->users++;
    iron_mutex_unlock(&ws_slots_lock);
    return session;
}

static void ws_unpin(WsSession *session) {
    iron_mutex_lock(&ws_slots_lock);
    session->users--;
    if (session->users == 0 && session_closing(session))
        iron_cond_broadcast(&ws_slots_changed);
    iron_mutex_unlock(&ws_slots_lock);
}

/* Ends a call that answers with an error kind (0: none). Whatever a call
 * met on a socket that another task was closing under it, what it
 * reports is that close. */
static int64_t ws_unpin_with(WsSession *session, int64_t error) {
    if (error != 0 && session_closing(session))
        error = ws_fail(IRON_WS_ERROR_CLOSED);
    ws_unpin(session);
    return error;
}

/* Begins the close of a socket: takes the session out of the table, so
 * the caller is the one that frees it. NULL when the handle is stale, so
 * of two closes one does nothing. The calls in progress still hold the
 * session: ws_wait_idle comes next. */
static WsSession *ws_begin_close(int64_t handle) {
    if (handle <= 0) return NULL;
    iron_once(&ws_slots_once, ws_slots_init);
    iron_mutex_lock(&ws_slots_lock);
    WsSlot *slot = ws_slot_locked(handle);
    WsSession *session = NULL;
    if (slot) {
        session = slot->session;
        slot->session = NULL;
        slot->generation++;
        atomic_store_explicit(&session->closing, 1, memory_order_release);
        /* A receive that waits for its turn. */
        iron_cond_broadcast(&ws_slots_changed);
    }
    iron_mutex_unlock(&ws_slots_lock);
    return session;
}

/* Waits until no call is in progress on a session ws_begin_close gave:
 * from then on it is the caller's alone, to use, close and free.
 *
 * `wake` shuts the socket down when a call is in progress, so that one
 * blocked in a read or a write returns at once (abort). A close that goes
 * on to send its close frame cannot do that: the calls leave on their
 * own, within a slice of their wait when nothing moves. One inside a
 * frame (a send that finishes it, a large message from a slow peer)
 * could stay for as long as its own deadline allows, so the wait is
 * bounded by `deadline`, the close's, and by two slices at least: then
 * the socket is shut down all the same. True when that happened: the
 * connection is cut and there is no closing handshake to do. */
static bool ws_wait_idle(WsSession *session, int wake, Iron_Deadline deadline) {
    bool cut = false;
    Iron_Deadline floor = Iron_deadline_from_timeout_ms(2 * WS_WAIT_SLICE_MS);
    iron_mutex_lock(&ws_slots_lock);
    while (session->users > 0) {
        int remaining = Iron_deadline_remaining_ms(deadline);
        int least = Iron_deadline_remaining_ms(floor);
        /* (a task asked to stop gives them the two slices, no more) */
        if (iron_task_cancelled()) remaining = 0;
        if (least > remaining) remaining = least;
        if ((wake || remaining <= 0) && !cut) {
            int64_t fd = session->transport.socket.fd;
#ifdef _WIN32
            shutdown((SOCKET)fd, SD_BOTH);
#else
            shutdown((int)fd, SHUT_RDWR);
#endif
            cut = true;
        }
        if (cut) {
            iron_cond_wait(&ws_slots_changed, &ws_slots_lock);
        } else {
            (void)iron_cond_timedwait_ms(
                &ws_slots_changed, &ws_slots_lock,
                remaining > WS_WAIT_SLICE_MS ? WS_WAIT_SLICE_MS : remaining);
        }
    }
    /* Nothing is left to wake: the caller's own reads and writes on the
     * session run to their deadlines. */
    atomic_store_explicit(&session->closing, 0, memory_order_release);
    iron_mutex_unlock(&ws_slots_lock);
    return cut;
}

/* Takes the turn to read frames from the session, waiting until
 * `deadline` for a receive in progress in another task. 0, or the error
 * kind: the deadline passed (the socket is as it was), or the socket is
 * being closed. */
static int64_t ws_receive_enter(WsSession *session, Iron_Deadline deadline) {
    int64_t error = 0;
    iron_mutex_lock(&ws_slots_lock);
    while (session->receiving && !error) {
        int remaining = Iron_deadline_remaining_ms(deadline);
        if (session_closing(session)) {
            error = ws_fail(IRON_WS_ERROR_CLOSED);
        } else if (remaining <= 0) {
            error = ws_fail_timeout(true);
        } else if (iron_task_cancelled()) {
            error = ws_fail_cancelled(true);
        } else {
            (void)iron_cond_timedwait_ms(
                &ws_slots_changed, &ws_slots_lock,
                iron_task_wait_slice(remaining > WS_WAIT_SLICE_MS ? WS_WAIT_SLICE_MS : remaining));
        }
    }
    if (!error) session->receiving = 1;
    iron_mutex_unlock(&ws_slots_lock);
    return error;
}

static void ws_receive_leave(WsSession *session) {
    iron_mutex_lock(&ws_slots_lock);
    session->receiving = 0;
    iron_cond_broadcast(&ws_slots_changed);
    iron_mutex_unlock(&ws_slots_lock);
}

/* Why nothing can be sent or received on the session, 0 when it can.
 * `sending` is 1 for a data frame or a ping, 2 for a close frame (which a
 * failed receive still allows, and the answer to the peer's close). */
static int64_t session_refusal(WsSession *session, int sending) {
    int64_t kind = 0;
    iron_mutex_lock(&session->state_lock);
    if (session->send_broken && sending) {
        kind = ws_fail(IRON_WS_ERROR_FAILED);
    } else if (session->failed && sending != 2) {
        kind = ws_fail(IRON_WS_ERROR_FAILED);
    } else if (session->close_received && sending != 2) {
        kind = ws_fail_full(IRON_WS_ERROR_CLOSED_BY_PEER, session->peer_code, 0,
                            false, (const char *)session->peer_reason,
                            session->peer_reason_len);
    } else if (session->close_sent && sending) {
        /* After its close frame an endpoint sends nothing more (RFC 6455
         * section 5.5.1). */
        kind = ws_fail(IRON_WS_ERROR_CLOSED);
    }
    iron_mutex_unlock(&session->state_lock);
    return kind;
}

static void session_fail(WsSession *session, int send_broken) {
    iron_mutex_lock(&session->state_lock);
    session->failed = 1;
    if (send_broken) session->send_broken = 1;
    iron_mutex_unlock(&session->state_lock);
}

static int session_close_sent(WsSession *session) {
    iron_mutex_lock(&session->state_lock);
    int sent = session->close_sent;
    iron_mutex_unlock(&session->state_lock);
    return sent;
}

static int session_close_received(WsSession *session) {
    iron_mutex_lock(&session->state_lock);
    int received = session->close_received;
    iron_mutex_unlock(&session->state_lock);
    return received;
}

/* Sends one frame. Frame writes are serialized, and what may be sent is
 * decided inside the same section, so nothing follows a close frame.
 *
 * The header goes out in the same write as the payload: in a write of its
 * own the payload would be a second packet, and a second TLS record
 * (#1948). A frame of up to WS_FRAME_PIECE bytes is one write; a longer
 * one goes out in pieces of that size, so that sending a large message
 * does not take a second buffer of its size.
 *
 * A write that fails after part of the frame went out leaves the peer in
 * the middle of a frame: the session is failed and every later send
 * reports that, instead of starting a new frame inside the old one. A
 * deadline that passed before any byte went out leaves the socket usable. */
#define WS_FRAME_SMALL 4096
#define WS_FRAME_PIECE ((size_t)64 * 1024)

static int64_t send_frame(WsSession *session, uint8_t opcode,
                          const uint8_t *payload, size_t length,
                          Iron_Deadline deadline) {
    if (!session || !session->open) return ws_fail(IRON_WS_ERROR_CLOSED);
    if ((opcode & 0x08) && length > 125) return ws_fail_argument("data");
    if (!(opcode & 0x08) && length > session->max_message)
        return ws_fail_full(IRON_WS_ERROR_MESSAGE_TOO_LARGE,
                            (int64_t)session->max_message, (int64_t)length,
                            false, NULL, 0);
    uint8_t header[14];
    size_t header_length = 2;
    header[0] = (uint8_t)(0x80 | opcode);
    uint8_t masked = session->is_client ? 0x80 : 0;
    if (length < 126) header[1] = (uint8_t)(masked | length);
    else if (length <= 0xffff) {
        header[1] = (uint8_t)(masked | 126);
        header[2] = (uint8_t)(length >> 8);
        header[3] = (uint8_t)length;
        header_length = 4;
    } else {
        header[1] = (uint8_t)(masked | 127);
        uint64_t encoded = (uint64_t)length;
        for (int i = 0; i < 8; i++) header[2 + i] = (uint8_t)(encoded >> (56 - i * 8));
        header_length = 10;
    }
    uint8_t mask[4];
    if (session->is_client) {
        if (!secure_random(mask, sizeof(mask))) return ws_fail_random();
        memcpy(header + header_length, mask, sizeof(mask));
        header_length += sizeof(mask);
    }
    lock_send(session);
    int64_t error = session_refusal(session, opcode == 8 ? 2 : 1);
    /* A frame that waited for its turn while another task began to close
     * the socket is not started. */
    if (!error && session_closing(session))
        error = ws_fail_full(IRON_WS_ERROR_CLOSED, 0, 0, true, NULL, 0);
    if (error) {
        unlock_send(session);
        return error;
    }
    /* Without memory for the larger buffer the small one does, in more
     * writes. */
    uint8_t inline_piece[WS_FRAME_SMALL];
    uint8_t *piece = inline_piece;
    size_t piece_size = sizeof(inline_piece);
    size_t total = header_length + length;
    if (total > sizeof(inline_piece)) {
        size_t wanted = total < WS_FRAME_PIECE ? total : WS_FRAME_PIECE;
        uint8_t *larger = (uint8_t *)malloc(wanted);
        if (larger) { piece = larger; piece_size = wanted; }
    }
    memcpy(piece, header, header_length);
    size_t filled = header_length;
    size_t written = 0;
    size_t offset = 0;
    do {
        size_t count = length - offset;
        if (count > piece_size - filled) count = piece_size - filled;
        if (session->is_client) {
            for (size_t i = 0; i < count; i++)
                piece[filled + i] = payload[offset + i] ^ mask[(offset + i) & 3];
        } else if (count > 0) {
            memcpy(piece + filled, payload + offset, count);
        }
        offset += count;
        error = write_all(session, session->transport, piece, filled + count, deadline, &written);
        filled = 0;
    } while (!error && offset < length);
    if (piece != inline_piece) free(piece);
    if (error) {
        /* Only a deadline that cut nothing leaves the socket as it was,
         * and a close in another task that stopped this send before any
         * byte of the frame went out (write_all). */
        if (!((ws_cut_short(error) ||
               error == IRON_WS_ERROR_CLOSED) && ws_last.flag))
            session_fail(session, written > 0 || session->transport.tls != NULL);
    } else if (opcode == 8) {
        iron_mutex_lock(&session->state_lock);
        session->close_sent = 1;
        iron_mutex_unlock(&session->state_lock);
    }
    unlock_send(session);
    return error;
}

static int close_code_valid(uint16_t code) {
    if (code >= 3000 && code <= 4999) return 1;
    switch (code) {
        case 1000: case 1001: case 1002: case 1003: case 1007:
        case 1008: case 1009: case 1010: case 1011: case 1012:
        case 1013: case 1014: return 1;
        default: return 0;
    }
}

static int fragment_append(WsSession *session, const uint8_t *bytes,
                           size_t length) {
    if (length > session->max_message - session->fragment_len) return 0;
    size_t required = session->fragment_len + length;
    if (required > session->fragment_cap) {
        size_t capacity = session->fragment_cap ? session->fragment_cap : 256;
        while (capacity < required) {
            if (capacity > session->max_message / 2) { capacity = session->max_message; break; }
            capacity *= 2;
        }
        uint8_t *grown = (uint8_t *)realloc(session->fragment, capacity);
        if (!grown) return -1;
        session->fragment = grown;
        session->fragment_cap = capacity;
    }
    if (length) memcpy(session->fragment + session->fragment_len, bytes, length);
    session->fragment_len = required;
    return 1;
}

/* Tells the peer why the connection is being failed, when a close frame
 * can still go out. What the caller reports is its own error, not what
 * became of this frame. */
static void best_effort_close(WsSession *session, uint16_t code,
                              Iron_Deadline deadline) {
    WsLast saved = ws_last;
    uint8_t payload[2] = { (uint8_t)(code >> 8), (uint8_t)code };
    (void)send_frame(session, 8, payload, sizeof(payload), deadline);
    ws_last = saved;
}

/* The peer broke the protocol: close 1002 goes back and the error names
 * the violation. */
static int64_t protocol_violation(WsSession *session, const char *what,
                                  Iron_Deadline deadline) {
    best_effort_close(session, 1002, deadline);
    return ws_fail_protocol(what, 1002);
}

static int64_t message_too_large(WsSession *session, uint64_t length,
                                 Iron_Deadline deadline) {
    best_effort_close(session, 1009, deadline);
    int64_t announced = length > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)length;
    return ws_fail_full(IRON_WS_ERROR_MESSAGE_TOO_LARGE,
                        (int64_t)session->max_message, announced, false, NULL, 0);
}

static int64_t invalid_utf8(WsSession *session, Iron_Deadline deadline) {
    best_effort_close(session, 1007, deadline);
    return ws_fail(IRON_WS_ERROR_INVALID_UTF8);
}

static int64_t ws_receive_frames(WsSession *session, Iron_Deadline deadline,
                                 Iron_String *data);

/* One message of the session: 0 with *data, the kind and the close code
 * set, or the error kind. */
static int64_t session_receive(WsSession *session, int64_t timeout,
                               Iron_String *data) {
    ws_last_clear();
    if (timeout < 0) return ws_fail_argument("timeout");
    if (!session->open) return ws_fail(IRON_WS_ERROR_CLOSED);
    Iron_Deadline deadline = Iron_deadline_from_timeout_ms(timeout);
    int64_t waited = ws_receive_enter(session, deadline);
    if (waited) return waited;
    int64_t error = session_refusal(session, 0);
    if (!error) {
        error = ws_receive_frames(session, deadline, data);
        /* A failed receive (a protocol error, a message too large,
         * invalid UTF-8, a transport error or a deadline part way through
         * a frame) leaves the byte stream out of step: the connection is
         * failed and later receives say so instead of reading frame data
         * as headers. A deadline before any byte of a frame arrived keeps
         * it usable, and so does a close in another task that stopped
         * this receive between two frames (read_exact). */
        if (error != 0 &&
            !((ws_cut_short(error) ||
               error == IRON_WS_ERROR_CLOSED) && ws_last.flag))
            session_fail(session, 0);
    }
    ws_receive_leave(session);
    return error;
}

Iron_String Iron_websocket__receive(Iron_WebSocket socket, int64_t timeout) {
    if (ws_begin_wait(true)) return ws_cstr("");
    Iron_String data = ws_cstr("");
    WsSession *session = ws_pin(socket.handle);
    if (!session) {
        ws_fail(IRON_WS_ERROR_CLOSED);
        return data;
    }
    (void)ws_unpin_with(session, session_receive(session, timeout, &data));
    return data;
}

static int64_t ws_receive_frames(WsSession *session, Iron_Deadline deadline,
                                 Iron_String *data) {
next_frame: ;
    /* Between two frames a close in another task stops a receive without
     * a wait, however much the peer goes on sending. */
    if (session_closing(session))
        return ws_fail_full(IRON_WS_ERROR_CLOSED, 0, 0, true, NULL, 0);
    uint8_t head[2];
    int64_t error = read_exact(session, head, sizeof(head), false, deadline);
    if (error) return error;
    int fin = (head[0] & 0x80) != 0;
    uint8_t opcode = head[0] & 0x0f;
    int masked = (head[1] & 0x80) != 0;
    uint64_t length = head[1] & 0x7f;
    int control = (opcode & 0x08) != 0;
    if ((head[0] & 0x70) != 0)
        return protocol_violation(session, "reserved bits", deadline);
    if (masked != !session->is_client)
        return protocol_violation(session, "masking", deadline);
    if (!(opcode == 0 || opcode == 1 || opcode == 2 || opcode == 8 ||
          opcode == 9 || opcode == 10))
        return protocol_violation(session, "opcode", deadline);
    if (control && !fin)
        return protocol_violation(session, "control frame fragmented", deadline);
    if (control && length > 125)
        return protocol_violation(session, "control frame too long", deadline);
    if (opcode == 0 && session->fragment_opcode == 0)
        return protocol_violation(session, "unexpected continuation", deadline);
    if ((opcode == 1 || opcode == 2) && session->fragment_opcode != 0)
        return protocol_violation(session, "message inside message", deadline);
    if (length == 126) {
        uint8_t extended[2];
        error = read_exact(session, extended, sizeof(extended), true, deadline);
        if (error) return error;
        length = ((uint64_t)extended[0] << 8) | extended[1];
        if (length < 126)
            return protocol_violation(session, "length encoding", deadline);
    } else if (length == 127) {
        uint8_t extended[8];
        error = read_exact(session, extended, sizeof(extended), true, deadline);
        if (error) return error;
        if ((extended[0] & 0x80) != 0)
            return protocol_violation(session, "length encoding", deadline);
        length = 0;
        for (int i = 0; i < 8; i++) length = (length << 8) | extended[i];
        if (length <= 0xffff)
            return protocol_violation(session, "length encoding", deadline);
    }
    if (length > SIZE_MAX || (!control && length > session->max_message) ||
        (!control && length > session->max_message - session->fragment_len)) {
        /* The length of the whole message as far as it is announced. */
        uint64_t announced = length;
        if (!control && announced <= UINT64_MAX - session->fragment_len)
            announced += session->fragment_len;
        return message_too_large(session, announced, deadline);
    }
    uint8_t mask[4] = {0};
    if (masked) {
        error = read_exact(session, mask, sizeof(mask), true, deadline);
        if (error) return error;
    }
    uint8_t *payload = NULL;
    if (length > 0) {
        payload = (uint8_t *)malloc((size_t)length);
        if (!payload) return ws_fail(IRON_WS_ERROR_OUT_OF_MEMORY);
        error = read_exact(session, payload, (size_t)length, true, deadline);
        if (error) { free(payload); return error; }
        if (masked) {
            for (size_t i = 0; i < (size_t)length; i++) payload[i] ^= mask[i & 3];
        }
    }

    if (control) {
        if (opcode == 8) {
            if (length == 1) {
                free(payload);
                return protocol_violation(session, "close payload", deadline);
            }
            uint16_t code = 1005;
            const uint8_t *reason = payload;
            size_t reason_length = (size_t)length;
            if (length >= 2) {
                code = (uint16_t)(((uint16_t)payload[0] << 8) | payload[1]);
                reason = payload + 2;
                reason_length -= 2;
                if (!close_code_valid(code)) {
                    free(payload);
                    return protocol_violation(session, "close code", deadline);
                }
            }
            if (!utf8_valid(reason, reason_length)) {
                free(payload);
                return invalid_utf8(session, deadline);
            }
            /* Kept for the calls that come after: they report that the
             * peer closed, with this code and reason. */
            iron_mutex_lock(&session->state_lock);
            session->close_received = 1;
            session->peer_code = code;
            session->peer_reason_len = reason_length;
            if (reason_length) memcpy(session->peer_reason, reason, reason_length);
            iron_mutex_unlock(&session->state_lock);
            iron_string_release(data);
            *data = ws_string((const char *)reason, reason_length);
            if (!session_close_sent(session)) {
                /* The answer is owed, but the message is the peer's close
                 * whether or not it can still be sent. */
                WsLast saved = ws_last;
                (void)send_frame(session, 8, payload, (size_t)length, deadline);
                ws_last = saved;
            }
            ws_last.received_kind = IRON_WEBSOCKET_CLOSE;
            ws_last.received_code = code;
        } else {
            if (opcode == 9 && !session_close_sent(session)) {
                error = send_frame(session, 10, payload, (size_t)length, deadline);
                if (error) {
                    /* The ping is not handed over without its pong, so
                     * the session does not go on from here. Unless the
                     * socket is being closed by another task and nothing
                     * of the pong went out: the stream is in step, and
                     * that close sends its close frame next. */
                    if (!(error == IRON_WS_ERROR_CLOSED && ws_last.flag))
                        ws_last.flag = false;
                    free(payload);
                    return error;
                }
            }
            iron_string_release(data);
            *data = ws_string((const char *)payload, (size_t)length);
            ws_last.received_kind = opcode;
        }
        free(payload);
        return 0;
    }

    if (opcode == 1 || opcode == 2) {
        if (fin) {
            if (opcode == 1 && !utf8_valid(payload, (size_t)length)) {
                free(payload);
                return invalid_utf8(session, deadline);
            }
            iron_string_release(data);
            *data = ws_string((const char *)payload, (size_t)length);
            ws_last.received_kind = opcode;
            free(payload);
            return 0;
        }
        session->fragment_opcode = opcode;
    }
    int append = fragment_append(session, payload, (size_t)length);
    free(payload);
    if (append == 0)
        return message_too_large(session, (uint64_t)session->fragment_len + length, deadline);
    if (append < 0) return ws_fail(IRON_WS_ERROR_OUT_OF_MEMORY);
    if (!fin) goto next_frame;

    uint8_t message_opcode = session->fragment_opcode;
    if (message_opcode == 1 &&
        !utf8_valid(session->fragment, session->fragment_len)) {
        session->fragment_len = 0;
        session->fragment_opcode = 0;
        return invalid_utf8(session, deadline);
    }
    iron_string_release(data);
    *data = ws_string((const char *)session->fragment, session->fragment_len);
    ws_last.received_kind = message_opcode;
    session->fragment_len = 0;
    session->fragment_opcode = 0;
    return 0;
}

static int custom_headers_valid(Iron_String headers) {
    const char *bytes = iron_string_cstr(&headers);
    size_t length = iron_string_byte_len(&headers);
    if (length > WS_MAX_HEADER) return 0;
    size_t pos = 0;
    while (pos < length) {
        size_t end = pos;
        while (end + 1 < length && !(bytes[end] == '\r' && bytes[end + 1] == '\n')) end++;
        size_t line_end = end + 1 < length ? end : length;
        /* every byte of the line, the last one included */
        for (size_t i = pos; i < line_end; i++) {
            unsigned char byte = (unsigned char)bytes[i];
            if ((byte < 32 && byte != '\t') || byte == 127) return 0;
        }
        size_t colon = pos;
        while (colon < line_end && bytes[colon] != ':') colon++;
        if (colon == pos || colon == line_end) return 0;
        if (ascii_equal(bytes + pos, colon - pos, "Host", 4) ||
            ascii_equal(bytes + pos, colon - pos, "Connection", 10) ||
            ascii_equal(bytes + pos, colon - pos, "Upgrade", 7) ||
            ascii_equal(bytes + pos, colon - pos, "Sec-WebSocket-Key", 17) ||
            ascii_equal(bytes + pos, colon - pos, "Sec-WebSocket-Version", 21) ||
            ascii_equal(bytes + pos, colon - pos, "Sec-WebSocket-Extensions", 24) ||
            ascii_equal(bytes + pos, colon - pos, "Sec-WebSocket-Protocol", 22)) return 0;
        pos = line_end < length ? line_end + 2 : length;
    }
    return 1;
}

static int response_headers_valid(const char *headers, size_t length) {
    size_t pos = 0;
    while (pos < length) {
        size_t end = pos;
        while (end + 1 < length && !(headers[end] == '\r' && headers[end + 1] == '\n')) end++;
        size_t line_end = end + 1 < length ? end : length;
        /* every byte of the line, the last one included */
        for (size_t i = pos; i < line_end; i++) {
            unsigned char byte = (unsigned char)headers[i];
            if ((byte < 32 && byte != '\t') || byte == 127) return 0;
        }
        size_t colon = pos;
        while (colon < line_end && headers[colon] != ':') {
            unsigned char byte = (unsigned char)headers[colon];
            if (!(isalnum(byte) || byte == '!' || byte == '#' || byte == '$' ||
                  byte == '%' || byte == '&' || byte == '\'' || byte == '*' ||
                  byte == '+' || byte == '-' || byte == '.' || byte == '^' ||
                  byte == '_' || byte == '`' || byte == '|' || byte == '~')) return 0;
            colon++;
        }
        if (colon == pos || colon == line_end) return 0;
        pos = line_end < length ? line_end + 2 : length;
    }
    return 1;
}

/* `at` is the byte where the text stops being a ws or wss URL. */
static WsUrl ws_url_bad(WsUrl parsed, size_t at) {
    parsed.bad = 1;
    parsed.bad_at = at;
    return parsed;
}

static WsUrl parse_ws_url(Iron_String url) {
    WsUrl parsed;
    memset(&parsed, 0, sizeof(parsed));
    const char *bytes = iron_string_cstr(&url);
    size_t length = iron_string_byte_len(&url);
    if (length == 0) return ws_url_bad(parsed, 0);
    if (length > WS_MAX_URL) return ws_url_bad(parsed, WS_MAX_URL);
    const char *zero = (const char *)memchr(bytes, '\0', length);
    if (zero) return ws_url_bad(parsed, (size_t)(zero - bytes));
    size_t pos;
    if (length >= 5 && ascii_equal(bytes, 5, "ws://", 5)) pos = 5;
    else if (length >= 6 && ascii_equal(bytes, 6, "wss://", 6)) {
        pos = 6; parsed.secure = 1;
    } else {
        /* The first byte that fits neither of the two schemes. */
        size_t plain = 0, secure = 0;
        while (plain < length && plain < 5 &&
               tolower((unsigned char)bytes[plain]) == "ws://"[plain]) plain++;
        while (secure < length && secure < 6 &&
               tolower((unsigned char)bytes[secure]) == "wss://"[secure]) secure++;
        return ws_url_bad(parsed, plain > secure ? plain : secure);
    }
    size_t authority_end = pos;
    while (authority_end < length && bytes[authority_end] != '/' &&
           bytes[authority_end] != '?' && bytes[authority_end] != '#') authority_end++;
    if (authority_end == pos) return ws_url_bad(parsed, pos);
    if (authority_end < length && bytes[authority_end] == '#')
        return ws_url_bad(parsed, authority_end);
    size_t host_start = pos, host_end = authority_end, port_start = SIZE_MAX;
    int bracketed = 0;
    if (bytes[pos] == '[') {
        bracketed = 1; host_start = ++pos; host_end = pos;
        while (host_end < authority_end && bytes[host_end] != ']') host_end++;
        if (host_end == authority_end || host_end == host_start)
            return ws_url_bad(parsed, host_end);
        if (host_end + 1 < authority_end) {
            if (bytes[host_end + 1] != ':') return ws_url_bad(parsed, host_end + 1);
            port_start = host_end + 2;
        }
    } else {
        int colon_seen = 0;
        for (size_t i = pos; i < authority_end; i++) {
            if (bytes[i] == '@' || (unsigned char)bytes[i] <= 32)
                return ws_url_bad(parsed, i);
            if (bytes[i] == ':') {
                if (colon_seen) return ws_url_bad(parsed, i);
                colon_seen = 1; host_end = i; port_start = i + 1;
            }
        }
    }
    size_t host_length = host_end - host_start;
    if (host_length == 0) return ws_url_bad(parsed, host_start);
    if (host_length > WS_MAX_HOST) return ws_url_bad(parsed, host_start + WS_MAX_HOST);
    memcpy(parsed.host, bytes + host_start, host_length);
    parsed.host[host_length] = '\0';
    parsed.port = parsed.secure ? 443 : 80;
    if (port_start != SIZE_MAX) {
        if (port_start >= authority_end) return ws_url_bad(parsed, port_start);
        int64_t port = 0;
        for (size_t i = port_start; i < authority_end; i++) {
            if (!isdigit((unsigned char)bytes[i])) return ws_url_bad(parsed, i);
            port = port * 10 + bytes[i] - '0';
            if (port > 65535) return ws_url_bad(parsed, i);
        }
        if (port == 0) return ws_url_bad(parsed, port_start);
        parsed.port = port;
    }
    int default_port = (!parsed.secure && parsed.port == 80) ||
                       (parsed.secure && parsed.port == 443);
    if (bracketed) snprintf(parsed.host_header, sizeof(parsed.host_header),
        default_port ? "[%s]" : "[%s]:%lld", parsed.host, (long long)parsed.port);
    else snprintf(parsed.host_header, sizeof(parsed.host_header),
        default_port ? "%s" : "%s:%lld", parsed.host, (long long)parsed.port);
    size_t target_length = length - authority_end;
    if (target_length == 0) strcpy(parsed.target, "/");
    else {
        const char *fragment = (const char *)memchr(bytes + authority_end, '#', target_length);
        if (fragment) return ws_url_bad(parsed, (size_t)(fragment - bytes));
        if (bytes[authority_end] == '?') {
            parsed.target[0] = '/';
            memcpy(parsed.target + 1, bytes + authority_end, target_length);
            parsed.target[target_length + 1] = '\0';
        } else {
            memcpy(parsed.target, bytes + authority_end, target_length);
            parsed.target[target_length] = '\0';
        }
    }
    return parsed;
}

/* Reads the head of the answer to the opening handshake. */
static int64_t receive_http_head(WsTransport transport, uint8_t **bytes_out,
                                 size_t *length_out, size_t *marker_out,
                                 Iron_Deadline deadline) {
    size_t capacity = 1024, used = 0;
    uint8_t *bytes = (uint8_t *)malloc(capacity);
    if (!bytes) return ws_fail(IRON_WS_ERROR_OUT_OF_MEMORY);
    for (;;) {
        for (size_t i = 0; i + 3 < used; i++) {
            if (memcmp(bytes + i, "\r\n\r\n", 4) == 0) {
                *bytes_out = bytes; *length_out = used; *marker_out = i;
                return 0;
            }
        }
        if (used == WS_MAX_HEADER) {
            free(bytes);
            return ws_fail_handshake(0, "head too large");
        }
        if (used == capacity) {
            size_t next = capacity * 2;
            if (next > WS_MAX_HEADER) next = WS_MAX_HEADER;
            uint8_t *grown = (uint8_t *)realloc(bytes, next);
            if (!grown) { free(bytes); return ws_fail(IRON_WS_ERROR_OUT_OF_MEMORY); }
            bytes = grown; capacity = next;
        }
        Iron_Result_Int_Error read = transport_read(
            transport, bytes + used, (int64_t)(capacity - used), deadline);
        if (read.v1.code != 0) {
            int64_t system = ws_system_error();
            free(bytes);
            /* No session exists yet, so a deadline here leaves nothing
             * usable. */
            return ws_fail_io(read.v1.code, system, transport.tls != NULL,
                              true);
        }
        if (read.v0 <= 0) {
            free(bytes);
            return ws_fail_handshake(0, "closed");
        }
        used += (size_t)read.v0;
    }
}

/* The status of an HTTP/1.x status line, 0 when the line is not one. */
static int64_t status_of(const uint8_t *line, size_t length) {
    if (length < 12 || memcmp(line, "HTTP/1.", 7) != 0 ||
        !isdigit(line[7]) || line[8] != ' ' ||
        !isdigit(line[9]) || !isdigit(line[10]) || !isdigit(line[11]) ||
        (length > 12 && line[12] != ' ')) return 0;
    return (line[9] - '0') * 100 + (line[10] - '0') * 10 + (line[11] - '0');
}

static Iron_WebSocket ws_none(void) {
    Iron_WebSocket none = { 0 };
    return none;
}

Iron_WebSocket Iron_websocket__connect(
    Iron_String url, Iron_String headers, Iron_String ca_file, int64_t verify,
    Iron_List_Iron_String protocols, int64_t max_message_bytes,
    int64_t timeout) {
    if (ws_begin_wait(false)) return ws_none();
    char protocol_header[WS_MAX_HEADER + 1];
    size_t protocol_header_length = 0;
    if (max_message_bytes <= 0 || max_message_bytes > UINT32_MAX) {
        ws_fail_argument("max_message_bytes");
        return ws_none();
    }
    if (timeout < 0) { ws_fail_argument("timeout"); return ws_none(); }
    if (!custom_headers_valid(headers)) { ws_fail_argument("headers"); return ws_none(); }
    if (!protocol_list_build(protocols, protocol_header, sizeof(protocol_header),
                             &protocol_header_length)) {
        ws_fail_argument("protocols");
        return ws_none();
    }
    WsUrl parsed = parse_ws_url(url);
    if (parsed.bad) {
        ws_fail_full(IRON_WS_ERROR_BAD_URL, (int64_t)parsed.bad_at, 0, false, NULL, 0);
        return ws_none();
    }
    Iron_Deadline deadline = Iron_deadline_from_timeout_ms(timeout);
    Iron_String host = ws_cstr(parsed.host);
    /* A failed connect is reported as the NetError of the dial: the net
     * module's last error of this thread says why, and the Iron side
     * builds the error from it with this host and port. */
    Iron_Result_TcpSocket_Error dial = iron_net_tcp_dial_raw_reported(
        host, parsed.port, Iron_deadline_remaining_ms(deadline));
    if (dial.v1.code != 0) {
        iron_string_release(&host);
        if (dial.v1.code == IRON_ERR_NET_CANCELLED) ws_fail_cancelled(false);
        else ws_fail_full(IRON_WS_ERROR_CONNECT, 0, parsed.port, false,
                     parsed.host, strlen(parsed.host));
        return ws_none();
    }
    iron_net_set_nodelay(dial.v0.fd);
    WsTransport transport = { dial.v0, NULL };
    if (parsed.secure) {
        Iron_TlsStreamResult tls = iron_tls_client_connect(
            dial.v0, host, ca_file, verify == IRON_WEBSOCKET_INSECURE, deadline);
        if (tls.error.kind != IRON_TLS_OK) {
            iron_string_release(&host);
            Iron_tcpsocket_close(dial.v0);
            /* The budget is the connect's: a handshake that runs out of
             * it is this module's TimedOut, like every other deadline. */
            if (tls.error.kind == IRON_TLS_TIMED_OUT) ws_fail_timeout(false);
            else if (tls.error.kind == IRON_TLS_CANCELLED) ws_fail_cancelled(false);
            else if (tls.error.kind == IRON_TLS_OUT_OF_MEMORY) ws_fail(IRON_WS_ERROR_OUT_OF_MEMORY);
            else ws_fail_tls(false);
            return ws_none();
        }
        transport.tls = tls.stream;
    }
    iron_string_release(&host);
    uint8_t nonce[16];
    if (!secure_random(nonce, sizeof(nonce))) {
        ws_fail_random();
        transport_close(transport);
        return ws_none();
    }
    char key[25], expected_accept[29];
    base64_encode(nonce, sizeof(nonce), key);
    websocket_accept(key, strlen(key), expected_accept);
    const char *custom = iron_string_cstr(&headers);
    size_t custom_length = iron_string_byte_len(&headers);
    size_t capacity = strlen(parsed.target) + strlen(parsed.host_header) +
                      custom_length + protocol_header_length + 544;
    char *request = (char *)malloc(capacity);
    if (!request) {
        transport_close(transport);
        ws_fail(IRON_WS_ERROR_OUT_OF_MEMORY);
        return ws_none();
    }
    int request_length = snprintf(request, capacity,
        "GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n",
        parsed.target, parsed.host_header, key);
    if (request_length < 0 || (size_t)request_length >= capacity) {
        /* The buffer is sized for the request: not reached. */
        free(request); transport_close(transport);
        ws_fail(IRON_WS_ERROR_OUT_OF_MEMORY);
        return ws_none();
    }
    size_t used = (size_t)request_length;
    if (protocol_header_length) {
        static const char protocol_prefix[] = "Sec-WebSocket-Protocol: ";
        memcpy(request + used, protocol_prefix, sizeof(protocol_prefix) - 1);
        used += sizeof(protocol_prefix) - 1;
        memcpy(request + used, protocol_header, protocol_header_length);
        used += protocol_header_length;
        memcpy(request + used, "\r\n", 2);
        used += 2;
    }
    if (custom_length) {
        memcpy(request + used, custom, custom_length); used += custom_length;
        if (custom_length < 2 || custom[custom_length - 2] != '\r' ||
            custom[custom_length - 1] != '\n') {
            memcpy(request + used, "\r\n", 2); used += 2;
        }
    }
    memcpy(request + used, "\r\n", 2); used += 2;
    size_t written = 0;
    int64_t error = write_all(NULL, transport, (const uint8_t *)request, used, deadline, &written);
    free(request);
    if (error) {
        /* Nothing of the connection is left to use, whatever was sent. */
        if (ws_cut_short(error)) ws_last.flag = false;
        transport_close(transport);
        return ws_none();
    }

    uint8_t *response = NULL;
    size_t response_length = 0, marker = 0;
    error = receive_http_head(transport, &response, &response_length, &marker, deadline);
    if (error) { transport_close(transport); return ws_none(); }
    size_t line_end = 0;
    while (line_end + 1 < marker &&
           !(response[line_end] == '\r' && response[line_end + 1] == '\n')) line_end++;
    if (line_end + 1 >= marker) line_end = marker;   /* a head of one line */
    const char *header_bytes = line_end < marker ? (const char *)response + line_end + 2
                                                 : (const char *)response + marker;
    size_t header_length = line_end < marker ? marker - (line_end + 2) : 0;
    const char *accept = NULL;
    size_t accept_length = 0;
    const char *selected_protocol = NULL;
    size_t selected_protocol_length = 0;
    size_t protocol_response_count = header_count(
        header_bytes, header_length, "Sec-WebSocket-Protocol");
    int protocol_response_valid = protocol_response_count == 0 ||
        (protocol_response_count == 1 &&
         header_span(header_bytes, header_length, "Sec-WebSocket-Protocol",
                     &selected_protocol, &selected_protocol_length) &&
         protocol_token_valid(selected_protocol, selected_protocol_length) &&
         protocol_list_contains(protocols, selected_protocol,
                                selected_protocol_length));
    /* What was wrong with the answer, in the order a reader of the answer
     * meets it; the status is reported with each. */
    int64_t status = status_of(response, line_end);
    const char *wrong = NULL;
    if (!(line_end >= 13 && memcmp(response, "HTTP/1.1 101", 12) == 0 &&
          response[12] == ' ')) wrong = "status";
    else if (!response_headers_valid(header_bytes, header_length)) wrong = "headers";
    else if (!header_has_token(header_bytes, header_length, "Upgrade", "websocket"))
        wrong = "upgrade";
    else if (!header_has_token(header_bytes, header_length, "Connection", "Upgrade"))
        wrong = "connection";
    else if (!header_span(header_bytes, header_length, "Sec-WebSocket-Accept",
                          &accept, &accept_length) ||
             header_count(header_bytes, header_length, "Sec-WebSocket-Accept") != 1 ||
             accept_length != strlen(expected_accept) ||
             memcmp(accept, expected_accept, accept_length) != 0) wrong = "accept";
    else if (header_count(header_bytes, header_length, "Sec-WebSocket-Extensions") != 0)
        wrong = "extensions";
    else if (!protocol_response_valid) wrong = "protocol";
    else if (header_count(header_bytes, header_length, "Content-Length") != 0 ||
             header_count(header_bytes, header_length, "Transfer-Encoding") != 0)
        wrong = "body";
    if (wrong) {
        free(response); transport_close(transport);
        ws_fail_handshake(status, wrong);
        return ws_none();
    }
    WsSession *session = session_new(transport, 1, (size_t)max_message_bytes);
    if (!session) {
        free(response); transport_close(transport);
        ws_fail(IRON_WS_ERROR_OUT_OF_MEMORY);
        return ws_none();
    }
    size_t extra_start = marker + 4;
    if (response_length > extra_start) {
        session->prefetch_len = response_length - extra_start;
        session->prefetch = (uint8_t *)malloc(session->prefetch_len);
        if (!session->prefetch) {
            free(response); transport_close(transport); session_free(session);
            ws_fail(IRON_WS_ERROR_OUT_OF_MEMORY);
            return ws_none();
        }
        memcpy(session->prefetch, response + extra_start, session->prefetch_len);
    }
    if (selected_protocol && selected_protocol_length) {
        session->protocol = (char *)malloc(selected_protocol_length);
        if (!session->protocol) {
            free(response); transport_close(transport); session_free(session);
            ws_fail(IRON_WS_ERROR_OUT_OF_MEMORY);
            return ws_none();
        }
        memcpy(session->protocol, selected_protocol, selected_protocol_length);
        session->protocol_len = selected_protocol_length;
    }
    free(response);
    Iron_WebSocket socket = { ws_register(session) };
    if (socket.handle == 0) {
        transport_close(transport);
        session_free(session);
        ws_fail(IRON_WS_ERROR_OUT_OF_MEMORY);
        return ws_none();
    }
    return socket;
}

/* Answers an upgrade request on `transport`. On a failure the connection
 * stays the caller's. `owned`: the socket is registered in iron_net.c
 * under the stamp of the transport (a plain HttpConnection); once the
 * answer is out the session takes it under a new stamp. */
static Iron_WebSocket upgrade_server(WsTransport transport,
                                     Iron_HttpRequest request,
                                     Iron_String protocol,
                                     int64_t max_message_bytes,
                                     int64_t timeout, bool owned) {
    ws_last_clear();
    if (max_message_bytes <= 0 || max_message_bytes > UINT32_MAX) {
        ws_fail_argument("max_message_bytes");
        return ws_none();
    }
    if (timeout < 0) { ws_fail_argument("timeout"); return ws_none(); }
    const char *method = iron_string_cstr(&request.method);
    size_t method_length = iron_string_byte_len(&request.method);
    const char *version = iron_string_cstr(&request.version);
    size_t version_length = iron_string_byte_len(&request.version);
    size_t body_length = iron_string_byte_len(&request.body);
    const char *headers = iron_string_cstr(&request.headers);
    size_t headers_length = iron_string_byte_len(&request.headers);
    const char *selected_protocol = iron_string_cstr(&protocol);
    size_t selected_protocol_length = iron_string_byte_len(&protocol);
    const char *key = NULL, *ws_version = NULL;
    size_t key_length = 0, ws_version_length = 0;
    if (selected_protocol_length > 0 &&
        !protocol_token_valid(selected_protocol, selected_protocol_length)) {
        ws_fail_argument("protocol");
        return ws_none();
    }
    /* What makes the request no upgrade request. The status is 0: on
     * this side none was received. */
    const char *wrong = NULL;
    if (!ascii_equal(method, method_length, "GET", 3)) wrong = "method";
    else if (!ascii_equal(version, version_length, "HTTP/1.1", 8)) wrong = "http version";
    else if (body_length != 0) wrong = "body";
    else if (!header_has_token(headers, headers_length, "Upgrade", "websocket"))
        wrong = "upgrade";
    else if (!header_has_token(headers, headers_length, "Connection", "Upgrade"))
        wrong = "connection";
    else if (!header_span(headers, headers_length, "Sec-WebSocket-Version",
                          &ws_version, &ws_version_length) ||
             header_count(headers, headers_length, "Sec-WebSocket-Version") != 1 ||
             !ascii_equal(ws_version, ws_version_length, "13", 2)) wrong = "version";
    else if (!header_span(headers, headers_length, "Sec-WebSocket-Key",
                          &key, &key_length) ||
             header_count(headers, headers_length, "Sec-WebSocket-Key") != 1 ||
             !websocket_key_valid(key, key_length)) wrong = "key";
    else if (!request_protocol_allows(headers, headers_length, selected_protocol,
                                      selected_protocol_length)) wrong = "protocol";
    if (wrong) {
        ws_fail_handshake(0, wrong);
        return ws_none();
    }
    char accept[29];
    websocket_accept(key, key_length, accept);
    size_t response_capacity = selected_protocol_length + 320;
    char *response = (char *)malloc(response_capacity);
    if (!response) { ws_fail(IRON_WS_ERROR_OUT_OF_MEMORY); return ws_none(); }
    int length = snprintf(response, response_capacity,
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n%s%s%s",
        accept,
        selected_protocol_length ? "Sec-WebSocket-Protocol: " : "",
        selected_protocol_length ? selected_protocol : "",
        selected_protocol_length ? "\r\n\r\n" : "\r\n");
    if (length < 0 || (size_t)length >= response_capacity) {
        /* The buffer is sized for the response: not reached. */
        free(response);
        ws_fail(IRON_WS_ERROR_OUT_OF_MEMORY);
        return ws_none();
    }
    WsSession *session = session_new(transport, 0, (size_t)max_message_bytes);
    if (session && selected_protocol_length) {
        session->protocol = (char *)malloc(selected_protocol_length);
        if (session->protocol) {
            memcpy(session->protocol, selected_protocol, selected_protocol_length);
            session->protocol_len = selected_protocol_length;
        } else {
            session_free(session);
            session = NULL;
        }
    }
    if (!session) {
        free(response);
        ws_fail(IRON_WS_ERROR_OUT_OF_MEMORY);
        return ws_none();
    }
    /* The slot is taken before the answer goes out, so that nothing can
     * fail once the peer has been told the upgrade happened. */
    Iron_WebSocket socket = { ws_register(session) };
    if (socket.handle == 0) {
        free(response);
        session_free(session);
        ws_fail(IRON_WS_ERROR_OUT_OF_MEMORY);
        return ws_none();
    }
    Iron_Deadline deadline = Iron_deadline_from_timeout_ms(timeout);
    size_t written = 0;
    int64_t error = write_all(NULL, transport, (const uint8_t *)response,
                              (size_t)length, deadline, &written);
    free(response);
    if (error) {
        /* The connection goes back to the caller, with part of an answer
         * on it when the deadline cut the write. */
        if (ws_cut_short(error)) ws_last.flag = written == 0 && !transport.tls;
        /* Nobody was given the handle, so no call is in progress. */
        WsSession *taken = ws_begin_close(socket.handle);
        session_free(taken);
        return ws_none();
    }
    /* The answer is out. Bytes following the request are the beginning
     * of the first frame, even when only part of it arrived (#2511).
     * Take them before changing the stamp. If a close wins the race,
     * session_free below releases them. HTTPS uses stamp zero. */
    session->prefetch = iron_http_pending_take(transport.socket.fd,
                                               transport.socket.stamp,
                                               &session->prefetch_len);
    if (owned) {
        /* The handle has not left this function, so the session is still
         * this call's alone. The new stamp cannot fail for want of memory;
         * it is refused only when another task closed the connection
         * during the upgrade, and that close stands. */
        int64_t stamp = iron_net_restamp(transport.socket.fd, transport.socket.stamp);
        if (stamp == 0) {
            WsSession *taken = ws_begin_close(socket.handle);
            session_free(taken);
            ws_fail(IRON_WS_ERROR_CLOSED);
            return ws_none();
        }
        session->transport.socket.stamp = stamp;
    }
    return socket;
}

/* The HttpsConnection holds a handle, not the stream (iron_http.c,
 * "Handles"). A successful upgrade takes the socket and the stream out of
 * it, so a later HttpsConnection.close through any copy of the value does
 * nothing to the session's transport; a failed one leaves the connection
 * with the caller, and a connection already closed fails as closed. */
Iron_WebSocket Iron_httpsconnection__upgrade_websocket(
    Iron_HttpsConnection connection, Iron_HttpRequest request,
    Iron_String protocol, int64_t max_message_bytes, int64_t timeout) {
    if (ws_begin_wait(true)) return ws_none();
    Iron_TlsStream *tls = NULL;
    int64_t fd = -1;
    if (!iron_http_tls_connection_take(connection, &fd, &tls)) {
        ws_fail(IRON_WS_ERROR_CLOSED);
        return ws_none();
    }
    WsTransport transport = { { fd, 0 }, tls };
    Iron_WebSocket socket = upgrade_server(
        transport, request, protocol, max_message_bytes, timeout, false);
    if (socket.handle != 0) iron_http_tls_connection_taken(connection);
    else iron_http_tls_connection_give_back(connection);
    return socket;
}

/* An HttpConnection owns its socket through a registration of iron_net.c
 * (iron_http.c, "HttpServer and HttpConnection own their socket"). The
 * connection is held for the upgrade, so its descriptor stays its own
 * while the answer is written, and a close in another task during the
 * upgrade is not lost: the upgrade then fails as closed and the socket is
 * closed when the hold is released. Once the answer is out the session
 * takes the socket under a new stamp, which its transport keeps: from
 * then on every copy of the HttpConnection names a closed connection, so
 * a later HttpConnection.close, read or send through one does nothing to
 * the session's socket, and the session's close ends the one
 * registration. A failed upgrade leaves the connection as it was; a
 * connection already closed fails as closed. */
Iron_WebSocket Iron_httpconnection__upgrade_websocket(
    Iron_HttpConnection connection, Iron_HttpRequest request,
    Iron_String protocol, int64_t max_message_bytes, int64_t timeout) {
    if (ws_begin_wait(true)) return ws_none();
    void *hold = NULL;
    if (iron_net_hold(connection.fd, connection.stamp, &hold) != 0) {
        ws_fail(IRON_WS_ERROR_CLOSED);
        return ws_none();
    }
    WsTransport transport = { { connection.fd, connection.stamp }, NULL };
    Iron_WebSocket socket = upgrade_server(transport, request, protocol,
                                           max_message_bytes, timeout, true);
    if (socket.handle != 0) iron_http_connection_taken(connection);
    iron_net_release(hold);
    return socket;
}

int64_t Iron_websocket__send_text(Iron_WebSocket socket, Iron_String data,
                                  int64_t timeout) {
    if (ws_begin_wait(true)) return ws_last.kind;
    WsSession *session = ws_pin(socket.handle);
    const uint8_t *bytes = (const uint8_t *)iron_string_cstr(&data);
    size_t length = iron_string_byte_len(&data);
    if (!session) return ws_fail(IRON_WS_ERROR_CLOSED);
    int64_t error;
    if (timeout < 0) error = ws_fail_argument("timeout");
    else if (!utf8_valid(bytes, length)) error = ws_fail(IRON_WS_ERROR_INVALID_UTF8);
    else error = send_frame(session, 1, bytes, length,
                            Iron_deadline_from_timeout_ms(timeout));
    return ws_unpin_with(session, error);
}

int64_t Iron_websocket__send_bytes(Iron_WebSocket socket, Iron_String data,
                                   int64_t timeout) {
    if (ws_begin_wait(true)) return ws_last.kind;
    WsSession *session = ws_pin(socket.handle);
    if (!session) return ws_fail(IRON_WS_ERROR_CLOSED);
    int64_t error;
    if (timeout < 0) error = ws_fail_argument("timeout");
    else error = send_frame(session, 2,
        (const uint8_t *)iron_string_cstr(&data), iron_string_byte_len(&data),
        Iron_deadline_from_timeout_ms(timeout));
    return ws_unpin_with(session, error);
}

int64_t Iron_websocket__ping(Iron_WebSocket socket, Iron_String data,
                             int64_t timeout) {
    if (ws_begin_wait(true)) return ws_last.kind;
    WsSession *session = ws_pin(socket.handle);
    size_t length = iron_string_byte_len(&data);
    if (!session) return ws_fail(IRON_WS_ERROR_CLOSED);
    int64_t error;
    if (timeout < 0) error = ws_fail_argument("timeout");
    else if (length > 125) error = ws_fail_argument("data");
    else error = send_frame(session, 9,
        (const uint8_t *)iron_string_cstr(&data), length,
        Iron_deadline_from_timeout_ms(timeout));
    return ws_unpin_with(session, error);
}

/* Closes the transport and frees the session, which is the caller's
 * alone (ws_wait_idle); `drain` says our close frame went out and the
 * peer may still be sending. */
static void session_end(WsSession *session, Iron_Deadline deadline, int drain) {
    /* Closing a socket that still has unread input sends a reset, which
     * can destroy the close frame (and data) the peer has not read yet.
     * After our close frame, stop sending and drain what the peer still
     * sends until it closes or the deadline (at most a second) passes. */
    if (drain && !session->transport.tls) {
        int64_t fd = session->transport.socket.fd;
#ifdef _WIN32
        shutdown((SOCKET)fd, SD_SEND);
#else
        shutdown((int)fd, SHUT_WR);
#endif
        Iron_Deadline linger = Iron_deadline_from_timeout_ms(1000);
        uint8_t scratch[4096];
        for (;;) {
            int rem = Iron_deadline_remaining_ms(linger);
            int left = Iron_deadline_remaining_ms(deadline);
            if (left < rem) rem = left;
            if (rem <= 0) break;
            Iron_Result_Int_Error got = Iron_net_tcp_recv_bytes(
                session->transport.socket, scratch, sizeof(scratch), rem);
            if (got.v1.code != 0 || got.v0 <= 0) break;
        }
    }
    session->open = 0;
    transport_close(session->transport);
    session_free(session);
}

int64_t Iron_websocket__close(Iron_WebSocket socket, int64_t code,
                              Iron_String reason, int64_t timeout) {
    ws_last_clear();
    /* From here the socket is this call's: a second close, or an abort,
     * through a copy of the value finds nothing. */
    WsSession *session = ws_begin_close(socket.handle);
    const uint8_t *reason_bytes = (const uint8_t *)iron_string_cstr(&reason);
    size_t reason_length = iron_string_byte_len(&reason);
    if (!session) return ws_fail(IRON_WS_ERROR_CLOSED);
    /* An argument that cannot be used is reported, and the transport is
     * closed all the same: close always closes. No close frame is sent,
     * since there is no valid one to send. */
    const char *argument = NULL;
    if (timeout < 0) argument = "timeout";
    else if (code < 0 || code > UINT16_MAX || !close_code_valid((uint16_t)code))
        argument = "code";
    else if (reason_length > WS_MAX_REASON) argument = "reason";
    if (argument || !utf8_valid(reason_bytes, reason_length)) {
        (void)ws_wait_idle(session, 1, Iron_deadline_from_timeout_ms(0));
        session_end(session, Iron_deadline_from_timeout_ms(0), 0);
        return argument ? ws_fail_argument(argument)
                        : ws_fail(IRON_WS_ERROR_INVALID_UTF8);
    }
    /* A task inside a receive or a send on a copy of the value leaves
     * first, failing as closed: a receive between two frames, so the
     * handshake below reads on where it stopped; a send once it would
     * wait, or once the frame it has begun is out. The socket is not shut down for it, since the close frame
     * still has to go out. */
    Iron_Deadline deadline = Iron_deadline_from_timeout_ms(timeout);
    if (ws_wait_idle(session, 0, deadline)) {
        /* A call was still inside a frame when the budget ran out: the
         * connection had to be cut to get it out, and no close frame
         * can follow half a frame. */
        session_end(session, deadline, 0);
        return ws_fail_timeout(false);
    }
    int64_t error = 0;
    if (!session_close_sent(session)) {
        uint8_t payload[125];
        payload[0] = (uint8_t)((uint16_t)code >> 8);
        payload[1] = (uint8_t)code;
        if (reason_length) memcpy(payload + 2, reason_bytes, reason_length);
        error = send_frame(session, 8, payload, reason_length + 2, deadline);
        /* The transport is closed next either way. */
        if (ws_cut_short(error)) ws_last.flag = false;
    }
    /* Wait for the peer's close frame; what else arrives is dropped. */
    while (!error && !session_close_received(session) &&
           Iron_deadline_remaining_ms(deadline) > 0) {
        Iron_String data = ws_cstr("");
        error = session_receive(session, Iron_deadline_remaining_ms(deadline), &data);
        iron_string_release(&data);
        if (ws_cut_short(error)) ws_last.flag = false;
    }
    WsLast verdict = ws_last;
    session_end(session, deadline, session_close_sent(session));
    ws_last = verdict;
    if (!error) ws_last_clear();
    return error;
}

void Iron_websocket_abort(Iron_WebSocket socket) {
    WsSession *session = ws_begin_close(socket.handle);
    if (!session) return;
    /* A task inside a call on a copy of the value is woken and leaves
     * before the descriptor is closed and the session freed. */
    (void)ws_wait_idle(session, 1, Iron_deadline_from_timeout_ms(0));
    if (session->open) transport_close(session->transport);
    session->open = 0;
    session_free(session);
}

bool Iron_websocket_is_open(Iron_WebSocket socket) {
    WsSession *session = ws_pin(socket.handle);
    if (!session) return false;
    iron_mutex_lock(&session->state_lock);
    bool open = session->open && !session->failed && !session->close_received;
    iron_mutex_unlock(&session->state_lock);
    ws_unpin(session);
    return open;
}

Iron_String Iron_websocket_protocol(Iron_WebSocket socket) {
    WsSession *session = ws_pin(socket.handle);
    if (!session) return ws_cstr("");
    Iron_String protocol = session->protocol
        ? ws_string(session->protocol, session->protocol_len) : ws_cstr("");
    ws_unpin(session);
    return protocol;
}

int64_t iron_websocket_fuzz_frames(const uint8_t *data, size_t length,
                                   int is_client, size_t max_message) {
#ifdef _WIN32
    (void)data; (void)length; (void)is_client; (void)max_message;
    return -1;
#else
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) return -1;
    close(pair[1]);   /* the peer: reads past the input see the end */
    fcntl(pair[0], F_SETFL, fcntl(pair[0], F_GETFL, 0) | O_NONBLOCK);
    Iron_TcpSocket sock;
    sock.fd = pair[0];
    sock.stamp = 0;
    WsTransport transport = { sock, NULL };
    WsSession *session = session_new(transport, is_client, max_message ? max_message : 1);
    if (!session) { close(pair[0]); return -1; }
    if (length) {
        session->prefetch = (uint8_t *)malloc(length);
        if (!session->prefetch) { session_free(session); close(pair[0]); return -1; }
        memcpy(session->prefetch, data, length);
        session->prefetch_len = length;
    }
    int64_t handle = ws_register(session);
    if (handle == 0) { session_free(session); close(pair[0]); return -1; }
    Iron_WebSocket socket = { handle };
    int64_t received = 0;
    for (int i = 0; i < 4096; i++) {
        Iron_String m = Iron_websocket__receive(socket, 0);
        iron_string_release(&m);
        if (Iron_websocket__error_kind() != 0) break;
        received++;
    }
    Iron_websocket_abort(socket);
    return received;
#endif
}
