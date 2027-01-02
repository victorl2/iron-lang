#ifndef IRON_TLS_H
#define IRON_TLS_H

#include <stdbool.h>
#include <stdint.h>

#include "iron_net.h"

typedef struct Iron_TlsStream Iron_TlsStream;
typedef struct Iron_TlsServerContext Iron_TlsServerContext;

/* Why a TLS operation failed (#1880). The kind is the variant of the Iron
 * enum TlsError (tls.iron); the numbers are those `__tls_error` goes by. */
typedef enum {
    IRON_TLS_OK = 0,
    IRON_TLS_UNAVAILABLE = 1,       /* built without OpenSSL */
    IRON_TLS_INVALID_ARGUMENT = 2,  /* detail: the parameter's name */
    IRON_TLS_CONTEXT = 3,           /* creating or configuring the context */
    IRON_TLS_TRUST_STORE = 4,       /* loading trust roots */
    IRON_TLS_CERTIFICATE = 5,       /* loading the server certificate chain */
    IRON_TLS_PRIVATE_KEY = 6,       /* loading the key, or key and certificate differ */
    IRON_TLS_HANDSHAKE = 7,         /* the handshake failed */
    IRON_TLS_VERIFY = 8,            /* the peer certificate was not accepted */
    IRON_TLS_READ = 9,              /* after the handshake */
    IRON_TLS_WRITE = 10,
    IRON_TLS_CLOSED_BY_PEER = 11,   /* detail: the phase, "handshake" or "write" */
    IRON_TLS_TIMED_OUT = 12,        /* detail: the phase, "handshake", "read" or "write" */
    IRON_TLS_OUT_OF_MEMORY = 13,
    IRON_TLS_CANCELLED = 14         /* the task was asked to stop (#3348); detail: as TIMED_OUT.
                                     * The modules built on TLS report their own Cancelled. */
} Iron_TlsErrorKind;

/* What a failed TLS operation knows. A plain value: it owns nothing and
 * needs no release.
 *
 *   detail          a string literal: the parameter of an INVALID_ARGUMENT
 *                   ("host", "ca_file", "certificate_file",
 *                   "private_key_file", "mode", "socket", "context",
 *                   "stream", "buffer"), the phase of a CLOSED_BY_PEER or
 *                   a TIMED_OUT, "" otherwise.
 *   openssl_code    the packed code of ERR_get_error for the failing call
 *                   (the first entry of its queue), 0 when OpenSSL queued
 *                   nothing (a socket error, a timeout).
 *   verify_result   VERIFY: the X509_V_ERR_* value of
 *                   SSL_get_verify_result. 0 otherwise.
 *   system_error    errno (the Winsock error on Windows) when the socket
 *                   failed, 0 otherwise.
 *   text            VERIFY: X509_verify_cert_error_string of the result.
 *                   Otherwise ERR_error_string_n of openssl_code, or, when
 *                   that is 0, the system's message for system_error, or
 *                   a description of a failure that has neither.
 *
 * The file or host name the failure concerns is not in the record: the
 * caller gave it. iron_tls.c also keeps it with the thread's last error
 * (below), which is what the Iron side reads. */
typedef struct Iron_TlsError {
    int kind;                 /* Iron_TlsErrorKind */
    const char *detail;
    uint64_t openssl_code;
    int64_t verify_result;
    int64_t system_error;
    char text[256];
} Iron_TlsError;

typedef struct {
    Iron_TlsStream *stream;   /* NULL on failure */
    Iron_TlsError error;
} Iron_TlsStreamResult;

typedef struct {
    Iron_TlsServerContext *context;   /* NULL on failure */
    Iron_TlsError error;
} Iron_TlsContextResult;

/* A read or a write: the bytes moved and the error. A read of 0 bytes
 * with kind IRON_TLS_OK is the end of the stream (the peer sent
 * close_notify). */
typedef struct {
    int64_t count;
    Iron_TlsError error;
} Iron_TlsIoResult;

/* The code of iron_errors.h the modules built on TLS still report until
 * they carry the record themselves (#1881, #1882, #1885): 0 for
 * IRON_TLS_OK, IRON_ERR_NET_TIMEOUT for a TIMED_OUT, IRON_ERR_NET_NO_MEMORY
 * for an OUT_OF_MEMORY, IRON_ERR_NET_CANCELLED for a CANCELLED, an IRON_ERR_TLS_* otherwise. */
int64_t iron_tls_error_code(const Iron_TlsError *error);

/* The thread's last TLS error. Every function below that fails records its
 * error here, with the name it concerns, before it returns; a success
 * leaves what is there. So it is read at once after a failure, by the
 * operation that failed: `__tls_error` of tls.iron builds the TlsError of
 * the Iron side from it through the Iron_tlsnative__error_* functions.
 *
 * The name is the host a VERIFY checked ("" when only the chain is
 * checked), the CA file of a TRUST_STORE ("" for the system's roots), the
 * file of a CERTIFICATE or a PRIVATE_KEY. */
const Iron_TlsError *iron_tls_last_error(void);
const char *iron_tls_last_error_name(void);
/* Makes `error` the thread's last error: for a caller that did other TLS
 * work between the failure and handing it to the Iron side, and for one
 * that reports IRON_TLS_UNAVAILABLE without calling in here. A NULL name
 * is "". */
void iron_tls_remember_error(const Iron_TlsError *error, const char *name);
/* An error of the given kind with nothing else known. */
Iron_TlsError iron_tls_error_of_kind(int kind);

/* The Iron side (`TlsNative._error_kind()` and the rest, tls.iron). */
int64_t Iron_tlsnative__error_kind(void);
Iron_String Iron_tlsnative__error_detail(void);
Iron_String Iron_tlsnative__error_name(void);
int64_t Iron_tlsnative__error_code(void);
int64_t Iron_tlsnative__error_errno(void);
Iron_String Iron_tlsnative__error_text(void);

/* Wrap an already-connected nonblocking TCP socket. `ca_file == ""` uses the
 * platform/OpenSSL default trust roots. Hostname/IP verification is mandatory
 * unless `insecure` is explicitly true. */
Iron_TlsStreamResult iron_tls_client_connect(Iron_TcpSocket socket,
                                              Iron_String host,
                                              Iron_String ca_file,
                                              bool insecure,
                                              Iron_Deadline deadline);

/* Verification modes for iron_tls_client_connect_mode. FULL checks the
 * chain and the host name or IP address (what iron_tls_client_connect does
 * unless insecure), CA checks the chain only, NONE checks nothing. */
#define IRON_TLS_VERIFY_FULL 0
#define IRON_TLS_VERIFY_CA   1
#define IRON_TLS_VERIFY_NONE 2

Iron_TlsStreamResult iron_tls_client_connect_mode(Iron_TcpSocket socket,
                                                   Iron_String host,
                                                   Iron_String ca_file,
                                                   int mode,
                                                   Iron_Deadline deadline);

Iron_TlsContextResult iron_tls_server_context_new(Iron_String certificate_file,
                                                   Iron_String private_key_file);
Iron_TlsStreamResult iron_tls_server_accept(Iron_TlsServerContext *context,
                                             Iron_TcpSocket socket,
                                             Iron_Deadline deadline);
bool iron_tls_server_context_retain(Iron_TlsServerContext *context);

Iron_TlsIoResult iron_tls_read(Iron_TlsStream *stream, uint8_t *buffer,
                                int64_t capacity, Iron_Deadline deadline);
Iron_TlsIoResult iron_tls_write(Iron_TlsStream *stream,
                                 const uint8_t *buffer, int64_t length,
                                 Iron_Deadline deadline);
/* Sends close_notify and frees the stream; the socket stays the caller's.
 * An alert the socket cannot take at once is retried for at most
 * IRON_TLS_CLOSE_WAIT_MS, and a failure to send it is not reported. No
 * alert is sent on a stream whose handshake did not complete or that
 * failed with a protocol or socket error. */
#define IRON_TLS_CLOSE_WAIT_MS 50
void iron_tls_stream_close(Iron_TlsStream *stream);
/* The same with the wait for the alert chosen by the caller. */
void iron_tls_stream_close_within(Iron_TlsStream *stream, int wait_ms);
/* Whether a stream nobody is reading can be used again: the peer has
 * neither ended it nor sent data that belongs to no answer. Does not wait;
 * a session ticket that has arrived is taken in. */
bool iron_tls_stream_is_idle(Iron_TlsStream *stream);
void iron_tls_server_context_free(Iron_TlsServerContext *context);
bool iron_tls_is_available(void);

#endif
