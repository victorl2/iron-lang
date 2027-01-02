#include "runtime/iron_sched.h"
#include "iron_tls.h"
#include "runtime/iron_errors.h"

#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── The error record, on every build ──────────────────────────────────── */

/* Room for any path the system accepts (PATH_MAX on Linux is 4096). */
#define IRON_TLS_NAME_MAX 4097

#ifdef IRON_TASKS_VIRTUAL
static IronTaskSlot tls_last_slot;
#define tls_last (*(Iron_TlsError *)iron_task_slot(&tls_last_slot, sizeof(Iron_TlsError)))
#else
static _Thread_local Iron_TlsError tls_last;
#endif
#ifdef IRON_TASKS_VIRTUAL
typedef struct { char text[IRON_TLS_NAME_MAX]; } TlsLastName;
static IronTaskSlot tls_last_name_slot;
#define tls_last_name (((TlsLastName *)iron_task_slot(&tls_last_name_slot, sizeof(TlsLastName)))->text)
#else
static _Thread_local char tls_last_name[IRON_TLS_NAME_MAX];
#endif

Iron_TlsError iron_tls_error_of_kind(int kind) {
    Iron_TlsError error;
    memset(&error, 0, sizeof(error));
    error.kind = kind;
    error.detail = "";
    return error;
}

void iron_tls_remember_error(const Iron_TlsError *error, const char *name) {
    if (!error) return;
    tls_last = *error;
    if (!tls_last.detail) tls_last.detail = "";
    tls_last.text[sizeof(tls_last.text) - 1] = '\0';
    if (!name) name = "";
    size_t length = strlen(name);
    if (length >= sizeof(tls_last_name)) length = sizeof(tls_last_name) - 1;
    memcpy(tls_last_name, name, length);
    tls_last_name[length] = '\0';
}

const Iron_TlsError *iron_tls_last_error(void) {
    if (!tls_last.detail) tls_last.detail = "";
    return &tls_last;
}

const char *iron_tls_last_error_name(void) { return tls_last_name; }

int64_t iron_tls_error_code(const Iron_TlsError *error) {
    if (!error) return 0;
    switch (error->kind) {
        case IRON_TLS_OK:               return 0;
        case IRON_TLS_UNAVAILABLE:      return IRON_ERR_TLS_UNAVAILABLE;
        case IRON_TLS_INVALID_ARGUMENT: return IRON_ERR_TLS_INVALID_ARGUMENT;
        case IRON_TLS_CONTEXT:          return IRON_ERR_TLS_CONTEXT;
        case IRON_TLS_TRUST_STORE:      return IRON_ERR_TLS_TRUST_STORE;
        case IRON_TLS_CERTIFICATE:      return IRON_ERR_TLS_CERTIFICATE;
        case IRON_TLS_PRIVATE_KEY:      return IRON_ERR_TLS_PRIVATE_KEY;
        case IRON_TLS_HANDSHAKE:        return IRON_ERR_TLS_HANDSHAKE;
        case IRON_TLS_VERIFY:           return IRON_ERR_TLS_VERIFY;
        case IRON_TLS_READ:
        case IRON_TLS_WRITE:            return IRON_ERR_TLS_IO;
        case IRON_TLS_CLOSED_BY_PEER:   return IRON_ERR_TLS_CLOSED;
        case IRON_TLS_TIMED_OUT:        return IRON_ERR_NET_TIMEOUT;
        case IRON_TLS_CANCELLED:        return IRON_ERR_NET_CANCELLED;
        case IRON_TLS_OUT_OF_MEMORY:    return IRON_ERR_NET_NO_MEMORY;
        default:                        return IRON_ERR_TLS_IO;
    }
}

int64_t Iron_tlsnative__error_kind(void) { return tls_last.kind; }

Iron_String Iron_tlsnative__error_detail(void) {
    const char *detail = tls_last.detail ? tls_last.detail : "";
    return iron_string_from_cstr(detail, strlen(detail));
}

Iron_String Iron_tlsnative__error_name(void) {
    return iron_string_from_cstr(tls_last_name, strlen(tls_last_name));
}

/* The X509 verify result of a VERIFY, the OpenSSL code of anything else. */
int64_t Iron_tlsnative__error_code(void) {
    return tls_last.kind == IRON_TLS_VERIFY ? tls_last.verify_result
                                            : (int64_t)tls_last.openssl_code;
}

int64_t Iron_tlsnative__error_errno(void) { return tls_last.system_error; }

Iron_String Iron_tlsnative__error_text(void) {
    return iron_string_from_cstr(tls_last.text, strlen(tls_last.text));
}

/* An error that names a parameter or a phase and knows nothing else. */
static Iron_TlsError tls_error_detail(int kind, const char *detail) {
    Iron_TlsError error = iron_tls_error_of_kind(kind);
    error.detail = detail;
    return error;
}

#ifdef IRON_HAVE_OPENSSL
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincrypt.h>
#ifndef POLLIN
#define POLLIN 0x0100
#endif
#ifndef POLLOUT
#define POLLOUT 0x0010
#endif
#else
#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#endif

/* Verification against the system's trust, used unless the caller names a
 * CA file.
 *
 * OpenSSL only knows its own build-time OPENSSLDIR, which is right for a
 * distribution's OpenSSL but not for the static one in a runtime bundle.
 * On Linux and macOS the default paths (which honour SSL_CERT_FILE and
 * SSL_CERT_DIR) are kept and the first CA bundle found at the locations
 * the common distributions and macOS use is added.
 *
 * Windows keeps only part of its trusted roots on disk and fetches the
 * rest while CryptoAPI builds a chain, so importing the ROOT store into
 * OpenSSL misses roots a browser would accept. There the server's chain
 * is handed to CertGetCertificateChain and checked with the SSL policy
 * (trust, server-auth usage, validity and the host name or IP address),
 * as Schannel would. Returns 1 when system trust is in place. */
#ifdef _WIN32
/* The X509 verify result that says what the SSL chain policy said, so a
 * failure reads the same on every system. A policy error with no
 * counterpart, and a chain that could not be built, is CERT_UNTRUSTED. */
static int tls_windows_verify_result(DWORD policy_error, int by_address) {
    switch ((HRESULT)policy_error) {
        case CERT_E_EXPIRED:         return X509_V_ERR_CERT_HAS_EXPIRED;
        case CERT_E_CN_NO_MATCH:     return by_address ? X509_V_ERR_IP_ADDRESS_MISMATCH
                                                       : X509_V_ERR_HOSTNAME_MISMATCH;
        case CERT_E_UNTRUSTEDROOT:
        case CERT_E_CHAINING:        return X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY;
        case CERT_E_WRONG_USAGE:     return X509_V_ERR_INVALID_PURPOSE;
        case CERT_E_REVOKED:         return X509_V_ERR_CERT_REVOKED;
        case TRUST_E_CERT_SIGNATURE: return X509_V_ERR_CERT_SIGNATURE_FAILURE;
        default:                     return X509_V_ERR_CERT_UNTRUSTED;
    }
}

static int tls_windows_verify(X509_STORE_CTX *store_ctx, void *arg) {
    (void)arg;
    SSL *ssl = (SSL *)X509_STORE_CTX_get_ex_data(store_ctx, SSL_get_ex_data_X509_STORE_CTX_idx());
    X509 *leaf = X509_STORE_CTX_get0_cert(store_ctx);
    STACK_OF(X509) *untrusted = X509_STORE_CTX_get0_untrusted(store_ctx);
    if (!ssl || !leaf) return 0;

    int ok = 0;
    DWORD policy_error = 0;   /* what the SSL policy said; 0 when it never ran */
    HCERTSTORE extra = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, NULL);
    for (int i = 0; extra && untrusted && i < sk_X509_num(untrusted); i++) {
        unsigned char *der = NULL;
        int len = i2d_X509(sk_X509_value(untrusted, i), &der);
        if (len > 0)
            CertAddEncodedCertificateToStore(extra, X509_ASN_ENCODING, der, (DWORD)len,
                                             CERT_STORE_ADD_ALWAYS, NULL);
        OPENSSL_free(der);
    }
    unsigned char *leaf_der = NULL;
    int leaf_len = i2d_X509(leaf, &leaf_der);
    PCCERT_CONTEXT leaf_ctx = leaf_len > 0
        ? CertCreateCertificateContext(X509_ASN_ENCODING, leaf_der, (DWORD)leaf_len) : NULL;
    OPENSSL_free(leaf_der);

    X509_VERIFY_PARAM *param = SSL_get0_param(ssl);
    const char *host = X509_VERIFY_PARAM_get0_host(param, 0);
    char *ip = host ? NULL : X509_VERIFY_PARAM_get1_ip_asc(param);
    wchar_t name[512];
    /* No host and no IP configured: IRON_TLS_VERIFY_CA, which checks the
     * chain only, so the SSL policy runs without a server name. */
    int chain_only = !host && !ip;
    int named = chain_only || ((host || ip) &&
        MultiByteToWideChar(CP_UTF8, 0, host ? host : ip, -1, name, 512) > 0);

    if (leaf_ctx && named) {
        LPSTR usage[] = { (LPSTR)szOID_PKIX_KP_SERVER_AUTH };
        CERT_CHAIN_PARA chain_para;
        memset(&chain_para, 0, sizeof(chain_para));
        chain_para.cbSize = sizeof(chain_para);
        chain_para.RequestedUsage.dwType = USAGE_MATCH_TYPE_AND;
        chain_para.RequestedUsage.Usage.cUsageIdentifier = 1;
        chain_para.RequestedUsage.Usage.rgpszUsageIdentifier = usage;
        PCCERT_CHAIN_CONTEXT chain = NULL;
        if (CertGetCertificateChain(NULL, leaf_ctx, NULL, extra, &chain_para, 0, NULL, &chain)) {
            SSL_EXTRA_CERT_CHAIN_POLICY_PARA ssl_para;
            memset(&ssl_para, 0, sizeof(ssl_para));
            ssl_para.cbSize = sizeof(ssl_para);
            ssl_para.dwAuthType = AUTHTYPE_SERVER;
            ssl_para.pwszServerName = chain_only ? NULL : name;
            CERT_CHAIN_POLICY_PARA policy;
            memset(&policy, 0, sizeof(policy));
            policy.cbSize = sizeof(policy);
            policy.pvExtraPolicyPara = &ssl_para;
            CERT_CHAIN_POLICY_STATUS status;
            memset(&status, 0, sizeof(status));
            status.cbSize = sizeof(status);
            ok = CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, chain, &policy, &status) &&
                 status.dwError == 0;
            policy_error = status.dwError;
            CertFreeCertificateChain(chain);
        }
    }
    if (leaf_ctx) CertFreeCertificateContext(leaf_ctx);
    if (extra) CertCloseStore(extra, 0);
    X509_STORE_CTX_set_error(store_ctx, ok ? X509_V_OK
                                           : tls_windows_verify_result(policy_error, ip != NULL));
    OPENSSL_free(ip);
    return ok;
}
#endif

static int tls_use_system_trust(SSL_CTX *context) {
#ifdef _WIN32
    SSL_CTX_set_cert_verify_callback(context, tls_windows_verify, NULL);
    return 1;
#else
    static const char *const bundles[] = {
        "/etc/ssl/certs/ca-certificates.crt",                /* Debian, Ubuntu, Alpine, Arch */
        "/etc/pki/tls/certs/ca-bundle.crt",                  /* Fedora, RHEL */
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem", /* RHEL, CentOS */
        "/etc/ssl/ca-bundle.pem",                            /* openSUSE */
        "/etc/pki/tls/cacert.pem",                           /* OpenELEC */
        "/etc/ssl/cert.pem",                                 /* macOS, Alpine */
    };
    int ok = SSL_CTX_set_default_verify_paths(context) == 1;
    if (getenv("SSL_CERT_FILE") || getenv("SSL_CERT_DIR")) return ok;
    for (size_t i = 0; i < sizeof(bundles) / sizeof(bundles[0]); i++) {
        FILE *probe = fopen(bundles[i], "r");
        if (!probe) continue;
        fclose(probe);
        if (SSL_CTX_load_verify_locations(context, bundles[i], NULL) == 1) return 1;
    }
    /* The bundles that did not load are no failure when the default paths
     * are in place. When they are not, the queue keeps why, first. */
    if (ok) ERR_clear_error();
    return ok;
#endif
}

struct Iron_TlsStream {
    SSL_CTX *context;
    SSL *ssl;
    int64_t fd;
#ifdef _WIN32
    CRITICAL_SECTION io_lock;
#else
    pthread_mutex_t io_lock;
#endif
    int lock_initialized;
    /* Set once a call failed with a protocol or socket error: OpenSSL
     * forbids SSL_shutdown on such a connection. */
    atomic_int failed;
};

struct Iron_TlsServerContext {
    SSL_CTX *context;
    atomic_uint_fast64_t reference_count;
};

static int tls_lock_init(Iron_TlsStream *stream) {
#ifdef _WIN32
    InitializeCriticalSection(&stream->io_lock);
    stream->lock_initialized = 1;
    return 1;
#else
    if (pthread_mutex_init(&stream->io_lock, NULL) != 0) return 0;
    stream->lock_initialized = 1;
    return 1;
#endif
}

static void tls_lock(Iron_TlsStream *stream) {
#ifdef _WIN32
    EnterCriticalSection(&stream->io_lock);
#else
    pthread_mutex_lock(&stream->io_lock);
#endif
}

static void tls_unlock(Iron_TlsStream *stream) {
#ifdef _WIN32
    LeaveCriticalSection(&stream->io_lock);
#else
    pthread_mutex_unlock(&stream->io_lock);
#endif
}

static void tls_lock_destroy(Iron_TlsStream *stream) {
    if (!stream->lock_initialized) return;
#ifdef _WIN32
    DeleteCriticalSection(&stream->io_lock);
#else
    pthread_mutex_destroy(&stream->io_lock);
#endif
    stream->lock_initialized = 0;
}

/* The socket error of the call that just failed on this thread. */
static int64_t tls_system_error(void) {
#ifdef _WIN32
    return (int64_t)WSAGetLastError();
#else
    return (int64_t)errno;
#endif
}

/* Before a call whose socket error is read afterwards: OpenSSL 1.1.1
 * reports a peer that went away as a socket failure with no error number. */
static void tls_system_error_clear(void) {
#ifdef _WIN32
    WSASetLastError(0);
#else
    errno = 0;
#endif
}

/* The system's message for a socket error number. */
static void tls_system_text(int64_t code, char *out, size_t size) {
#ifdef _WIN32
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             NULL, (DWORD)code, 0, out, (DWORD)size, NULL);
    while (n > 0 && (out[n - 1] == '\r' || out[n - 1] == '\n' || out[n - 1] == ' ')) n--;
    out[n] = '\0';
    if (n == 0) snprintf(out, size, "system error %lld", (long long)code);
#else
    snprintf(out, size, "%s", strerror((int)code));
#endif
}

/* The error of the OpenSSL call that just failed on this thread: the first
 * entry of its queue (the cause; the later ones are the callers that
 * passed it on) and its text. The queue is left empty. `system_error` is
 * the socket error taken right after the call, 0 when the call touched no
 * socket; it gives the text when OpenSSL queued nothing, and `otherwise`
 * does when there is neither. */
static Iron_TlsError tls_error_take(int kind, int64_t system_error,
                                    const char *otherwise) {
    Iron_TlsError error = iron_tls_error_of_kind(kind);
    unsigned long code = ERR_get_error();
    ERR_clear_error();
    error.openssl_code = (uint64_t)code;
    error.system_error = system_error;
    if (code != 0) {
        ERR_error_string_n(code, error.text, sizeof(error.text));
    } else if (system_error != 0) {
        tls_system_text(system_error, error.text, sizeof(error.text));
    } else {
        snprintf(error.text, sizeof(error.text), "%s", otherwise);
    }
    return error;
}

/* Is the queue's first entry OpenSSL 3's report of a peer that closed the
 * connection without close_notify? (OpenSSL 1.1.1 reports it as
 * SSL_ERROR_SYSCALL with nothing queued and errno 0.) */
static int tls_queue_is_unexpected_eof(void) {
#ifdef SSL_R_UNEXPECTED_EOF_WHILE_READING
    unsigned long code = ERR_peek_error();
    return code != 0 && ERR_GET_LIB(code) == ERR_LIB_SSL &&
           ERR_GET_REASON(code) == SSL_R_UNEXPECTED_EOF_WHILE_READING;
#else
    return 0;
#endif
}

enum { TLS_WAIT_READY = 0, TLS_WAIT_TIMEOUT = 1, TLS_WAIT_FAILED = 2, TLS_WAIT_CANCELLED = 3 };

/* Waits until the socket can be read (or written). On TLS_WAIT_FAILED
 * *system_error is why poll failed. */
static int tls_wait(int64_t fd, int want_write, Iron_Deadline deadline,
                    int64_t *system_error) {
    for (;;) {
        int remaining = Iron_deadline_remaining_ms(deadline);
        if (remaining <= 0) return TLS_WAIT_TIMEOUT;
        if (iron_task_cancelled()) return TLS_WAIT_CANCELLED;
        int slice = iron_task_wait_slice(remaining);
        iron_sched_refuse("a socket");
#ifdef _WIN32
        WSAPOLLFD descriptor;
        descriptor.fd = (SOCKET)fd;
        descriptor.events = want_write ? POLLOUT : POLLIN;
        descriptor.revents = 0;
        int result = WSAPoll(&descriptor, 1, slice);
        if (result == SOCKET_ERROR) {
            *system_error = tls_system_error();
            return TLS_WAIT_FAILED;
        }
#else
#ifdef IRON_TASKS_VIRTUAL
        /* (what follows then finds it ready, or the time over, or goes on) */
        if (iron_task_wait_fd((int)fd, want_write ? POLLOUT : POLLIN, remaining, NULL, NULL) != IRON_FD_SYSTEM)
            slice = 0;
#endif
        struct pollfd descriptor;
        descriptor.fd = (int)fd;
        descriptor.events = want_write ? POLLOUT : POLLIN;
        descriptor.revents = 0;
        int result = poll(&descriptor, 1, slice);
        if (result < 0) {
            if (errno == EINTR) continue;
            *system_error = tls_system_error();
            return TLS_WAIT_FAILED;
        }
#endif
        if (result == 0) {
            if (slice < remaining) continue;
            return TLS_WAIT_TIMEOUT;
        }
        return TLS_WAIT_READY;
    }
}

/* The error of a wait that did not end ready, in the phase it was in. */
static Iron_TlsError tls_wait_error(int waited, int kind, const char *phase,
                                    int64_t system_error) {
    if (waited == TLS_WAIT_TIMEOUT)
        return tls_error_detail(IRON_TLS_TIMED_OUT, phase);
    if (waited == TLS_WAIT_CANCELLED)
        return tls_error_detail(IRON_TLS_CANCELLED, phase);
    ERR_clear_error();
    return tls_error_take(kind, system_error, "waiting for the socket failed");
}

/* The handshake. A failure is one of: TIMED_OUT("handshake"),
 * CLOSED_BY_PEER("handshake") when the peer closed the connection in the
 * middle of it, HANDSHAKE with the OpenSSL error (a protocol failure, an
 * alert from the peer, a certificate that was refused) or the socket's
 * error number (a reset). */
static Iron_TlsError tls_handshake(Iron_TlsStream *stream, int server,
                                   Iron_Deadline deadline) {
    for (;;) {
        ERR_clear_error();
        tls_system_error_clear();
        int result = server ? SSL_accept(stream->ssl) : SSL_connect(stream->ssl);
        if (result == 1) return iron_tls_error_of_kind(IRON_TLS_OK);
        int error = SSL_get_error(stream->ssl, result);
        int64_t system_error = tls_system_error();
        if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
            int64_t wait_errno = 0;
            int waited = tls_wait(stream->fd, error == SSL_ERROR_WANT_WRITE,
                                  deadline, &wait_errno);
            if (waited == TLS_WAIT_READY) continue;
            atomic_store(&stream->failed, 1);
            return tls_wait_error(waited, IRON_TLS_HANDSHAKE, "handshake", wait_errno);
        }
        atomic_store(&stream->failed, 1);
        if (error == SSL_ERROR_ZERO_RETURN) {
            ERR_clear_error();
            return tls_error_detail(IRON_TLS_CLOSED_BY_PEER, "handshake");
        }
        if (error == SSL_ERROR_SYSCALL) {
            if (ERR_peek_error() == 0 && system_error == 0) {
                return tls_error_detail(IRON_TLS_CLOSED_BY_PEER, "handshake");
            }
            return tls_error_take(IRON_TLS_HANDSHAKE, system_error, "");
        }
        if (tls_queue_is_unexpected_eof()) {
            ERR_clear_error();
            return tls_error_detail(IRON_TLS_CLOSED_BY_PEER, "handshake");
        }
        return tls_error_take(IRON_TLS_HANDSHAKE, 0, "the handshake failed");
    }
}

/* A NUL-terminated copy of a String that is not empty and holds no zero
 * byte: 1 and the copy, 0 for a string that is not such, -1 when memory
 * ran out. */
static int string_to_cstr(Iron_String input, char **output) {
    size_t length = iron_string_byte_len(&input);
    const char *bytes = iron_string_cstr(&input);
    if (length == 0 || memchr(bytes, '\0', length) != NULL) return 0;
    char *copy = (char *)malloc(length + 1);
    if (!copy) return -1;
    memcpy(copy, bytes, length);
    copy[length] = '\0';
    *output = copy;
    return 1;
}

/* A failed connect or accept: records the error with its name. */
static Iron_TlsStreamResult tls_stream_failure(Iron_TlsError error, const char *name) {
    Iron_TlsStreamResult out;
    out.stream = NULL;
    out.error = error;
    iron_tls_remember_error(&error, name);
    return out;
}

Iron_TlsStreamResult iron_tls_client_connect(Iron_TcpSocket socket,
                                              Iron_String host,
                                              Iron_String ca_file,
                                              bool insecure,
                                              Iron_Deadline deadline) {
    return iron_tls_client_connect_mode(socket, host, ca_file,
                                        insecure ? IRON_TLS_VERIFY_NONE
                                                 : IRON_TLS_VERIFY_FULL,
                                        deadline);
}

Iron_TlsStreamResult iron_tls_client_connect_mode(Iron_TcpSocket socket,
                                                   Iron_String host,
                                                   Iron_String ca_file,
                                                   int mode,
                                                   Iron_Deadline deadline) {
    bool insecure = mode == IRON_TLS_VERIFY_NONE;
    bool check_name = mode == IRON_TLS_VERIFY_FULL;
    if (mode != IRON_TLS_VERIFY_FULL && mode != IRON_TLS_VERIFY_CA &&
        mode != IRON_TLS_VERIFY_NONE) {
        return tls_stream_failure(
            tls_error_detail(IRON_TLS_INVALID_ARGUMENT, "mode"), "");
    }
    if (socket.fd < 0) {
        return tls_stream_failure(
            tls_error_detail(IRON_TLS_INVALID_ARGUMENT, "socket"), "");
    }
    char *host_text = NULL;
    int host_status = string_to_cstr(host, &host_text);
    if (host_status == 0) {
        return tls_stream_failure(
            tls_error_detail(IRON_TLS_INVALID_ARGUMENT, "host"), "");
    }
    if (host_status < 0) {
        return tls_stream_failure(
            iron_tls_error_of_kind(IRON_TLS_OUT_OF_MEMORY), "");
    }

    Iron_TlsStreamResult out;
    ERR_clear_error();
    SSL_CTX *context = SSL_CTX_new(TLS_client_method());
    if (!context) {
        out = tls_stream_failure(tls_error_take(
            IRON_TLS_CONTEXT, 0, "the TLS context could not be created"), "");
        free(host_text);
        return out;
    }
    if (SSL_CTX_set_min_proto_version(context, TLS1_2_VERSION) != 1) {
        out = tls_stream_failure(tls_error_take(
            IRON_TLS_CONTEXT, 0, "TLS 1.2 could not be set as the lowest version"), "");
        free(host_text);
        SSL_CTX_free(context);
        return out;
    }
    SSL_CTX_set_options(context, SSL_OP_NO_COMPRESSION);
    SSL_CTX_set_mode(context, SSL_MODE_ENABLE_PARTIAL_WRITE |
                              SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);

    if (!insecure) {
        SSL_CTX_set_verify(context, SSL_VERIFY_PEER, NULL);
        size_t ca_length = iron_string_byte_len(&ca_file);
        if (ca_length > 0) {
            char *ca_text = NULL;
            int ca_status = string_to_cstr(ca_file, &ca_text);
            if (ca_status <= 0) {
                out = tls_stream_failure(
                    ca_status < 0 ? iron_tls_error_of_kind(IRON_TLS_OUT_OF_MEMORY)
                                  : tls_error_detail(IRON_TLS_INVALID_ARGUMENT, "ca_file"),
                    "");
                free(host_text);
                SSL_CTX_free(context);
                return out;
            }
            ERR_clear_error();
            if (SSL_CTX_load_verify_locations(context, ca_text, NULL) != 1) {
                out = tls_stream_failure(tls_error_take(
                    IRON_TLS_TRUST_STORE, 0, "the CA file could not be loaded"), ca_text);
                free(ca_text);
                free(host_text);
                SSL_CTX_free(context);
                return out;
            }
            free(ca_text);
        } else {
            ERR_clear_error();
            if (!tls_use_system_trust(context)) {
                out = tls_stream_failure(tls_error_take(
                    IRON_TLS_TRUST_STORE, 0,
                    "the system's trust roots could not be loaded"), "");
                free(host_text);
                SSL_CTX_free(context);
                return out;
            }
        }
    } else {
        SSL_CTX_set_verify(context, SSL_VERIFY_NONE, NULL);
    }

    ERR_clear_error();
    SSL *ssl = SSL_new(context);
    Iron_TlsStream *stream = (Iron_TlsStream *)calloc(1, sizeof(*stream));
    if (!ssl || !stream) {
        /* SSL_new fails for want of memory or of a usable context; only
         * the second leaves a reason. */
        Iron_TlsError error = (stream && ERR_peek_error() != 0)
            ? tls_error_take(IRON_TLS_CONTEXT, 0, "")
            : iron_tls_error_of_kind(IRON_TLS_OUT_OF_MEMORY);
        ERR_clear_error();
        out = tls_stream_failure(error, "");
        SSL_free(ssl);
        SSL_CTX_free(context);
        free(stream);
        free(host_text);
        return out;
    }
    stream->context = context;
    stream->ssl = ssl;
    stream->fd = socket.fd;
    atomic_init(&stream->failed, 0);
    if (!tls_lock_init(stream)) {
        out = tls_stream_failure(iron_tls_error_of_kind(IRON_TLS_OUT_OF_MEMORY), "");
        SSL_free(ssl);
        SSL_CTX_free(context);
        free(stream);
        free(host_text);
        return out;
    }
    if (SSL_set_fd(ssl, (int)socket.fd) != 1) {
        out = tls_stream_failure(tls_error_take(
            IRON_TLS_CONTEXT, 0, "the socket could not be given to TLS"), "");
        iron_tls_stream_close(stream);
        free(host_text);
        return out;
    }

    unsigned char raw[16];
    bool host_is_address = inet_pton(AF_INET, host_text, raw) == 1 ||
                           inet_pton(AF_INET6, host_text, raw) == 1;
    int configured = 1;
    if (check_name) {
        X509_VERIFY_PARAM *verify = SSL_get0_param(ssl);
        if (host_is_address) {
            configured = X509_VERIFY_PARAM_set1_ip_asc(verify, host_text) == 1;
        } else {
            configured = X509_VERIFY_PARAM_set1_host(verify, host_text, 0) == 1 &&
                         SSL_set_tlsext_host_name(ssl, host_text) == 1;
        }
    } else if (!host_is_address) {
        configured = SSL_set_tlsext_host_name(ssl, host_text) == 1;
    }
    if (!configured) {
        out = tls_stream_failure(tls_error_take(
            IRON_TLS_CONTEXT, 0, "the host name could not be set"), "");
        iron_tls_stream_close(stream);
        free(host_text);
        return out;
    }

    Iron_TlsError error = tls_handshake(stream, 0, deadline);
    long verify_result = insecure ? X509_V_OK : SSL_get_verify_result(ssl);
    if (verify_result != X509_V_OK &&
        (error.kind == IRON_TLS_OK || error.kind == IRON_TLS_HANDSHAKE)) {
        /* The certificate was refused: say which check failed. The
         * OpenSSL code of the handshake stays in the record. */
        error.kind = IRON_TLS_VERIFY;
        error.verify_result = (int64_t)verify_result;
        snprintf(error.text, sizeof(error.text), "%s",
                 X509_verify_cert_error_string(verify_result));
        atomic_store(&stream->failed, 1);
    }
    if (error.kind != IRON_TLS_OK) {
        out = tls_stream_failure(
            error, error.kind == IRON_TLS_VERIFY && check_name ? host_text : "");
        iron_tls_stream_close(stream);
        free(host_text);
        return out;
    }
    free(host_text);
    out.stream = stream;
    out.error = error;
    return out;
}

static Iron_TlsContextResult tls_context_failure(Iron_TlsError error, const char *name) {
    Iron_TlsContextResult out;
    out.context = NULL;
    out.error = error;
    iron_tls_remember_error(&error, name);
    return out;
}

Iron_TlsContextResult iron_tls_server_context_new(Iron_String certificate_file,
                                                   Iron_String private_key_file) {
    char *certificate = NULL;
    char *private_key = NULL;
    int cert_status = string_to_cstr(certificate_file, &certificate);
    int key_status = string_to_cstr(private_key_file, &private_key);
    if (cert_status <= 0 || key_status <= 0) {
        Iron_TlsError error;
        if (cert_status < 0 || key_status < 0) {
            error = iron_tls_error_of_kind(IRON_TLS_OUT_OF_MEMORY);
        } else {
            error = tls_error_detail(IRON_TLS_INVALID_ARGUMENT,
                cert_status == 0 ? "certificate_file" : "private_key_file");
        }
        free(certificate);
        free(private_key);
        return tls_context_failure(error, "");
    }
    Iron_TlsContextResult out;
    ERR_clear_error();
    SSL_CTX *ssl_context = SSL_CTX_new(TLS_server_method());
    Iron_TlsServerContext *context =
        (Iron_TlsServerContext *)calloc(1, sizeof(*context));
    if (!ssl_context || !context) {
        Iron_TlsError error = (context && ERR_peek_error() != 0)
            ? tls_error_take(IRON_TLS_CONTEXT, 0, "")
            : iron_tls_error_of_kind(IRON_TLS_OUT_OF_MEMORY);
        ERR_clear_error();
        SSL_CTX_free(ssl_context);
        free(context);
        free(certificate);
        free(private_key);
        return tls_context_failure(error, "");
    }
    context->context = ssl_context;
    atomic_init(&context->reference_count, 1);
    if (SSL_CTX_set_min_proto_version(ssl_context, TLS1_2_VERSION) != 1) {
        out = tls_context_failure(tls_error_take(
            IRON_TLS_CONTEXT, 0, "TLS 1.2 could not be set as the lowest version"), "");
        free(certificate);
        free(private_key);
        iron_tls_server_context_free(context);
        return out;
    }
    SSL_CTX_set_options(ssl_context, SSL_OP_NO_COMPRESSION);
    SSL_CTX_set_mode(ssl_context, SSL_MODE_ENABLE_PARTIAL_WRITE |
                                  SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    /* Three steps, each with its own reason: the chain, the key file, and
     * whether the key is the certificate's. */
    Iron_TlsError error = iron_tls_error_of_kind(IRON_TLS_OK);
    const char *name = "";
    ERR_clear_error();
    if (SSL_CTX_use_certificate_chain_file(ssl_context, certificate) != 1) {
        error = tls_error_take(IRON_TLS_CERTIFICATE, 0,
                               "the certificate chain could not be loaded");
        name = certificate;
    } else if (SSL_CTX_use_PrivateKey_file(ssl_context, private_key,
                                           SSL_FILETYPE_PEM) != 1) {
        error = tls_error_take(IRON_TLS_PRIVATE_KEY, 0,
                               "the private key could not be loaded");
        name = private_key;
    } else if (SSL_CTX_check_private_key(ssl_context) != 1) {
        error = tls_error_take(IRON_TLS_PRIVATE_KEY, 0,
                               "the private key does not match the certificate");
        name = private_key;
    }
    ERR_clear_error();
    if (error.kind != IRON_TLS_OK) {
        out = tls_context_failure(error, name);
        free(certificate);
        free(private_key);
        iron_tls_server_context_free(context);
        return out;
    }
    free(certificate);
    free(private_key);
    out.context = context;
    out.error = error;
    return out;
}

Iron_TlsStreamResult iron_tls_server_accept(Iron_TlsServerContext *context,
                                             Iron_TcpSocket socket,
                                             Iron_Deadline deadline) {
    Iron_TlsStreamResult out;
    if (!context || !context->context) {
        return tls_stream_failure(
            tls_error_detail(IRON_TLS_INVALID_ARGUMENT, "context"), "");
    }
    if (socket.fd < 0) {
        return tls_stream_failure(
            tls_error_detail(IRON_TLS_INVALID_ARGUMENT, "socket"), "");
    }
    ERR_clear_error();
    Iron_TlsStream *stream = (Iron_TlsStream *)calloc(1, sizeof(*stream));
    SSL *ssl = SSL_new(context->context);
    if (!stream || !ssl) {
        Iron_TlsError error = (stream && ERR_peek_error() != 0)
            ? tls_error_take(IRON_TLS_CONTEXT, 0, "")
            : iron_tls_error_of_kind(IRON_TLS_OUT_OF_MEMORY);
        ERR_clear_error();
        free(stream);
        SSL_free(ssl);
        return tls_stream_failure(error, "");
    }
    stream->ssl = ssl;
    stream->fd = socket.fd;
    atomic_init(&stream->failed, 0);
    if (!tls_lock_init(stream)) {
        free(stream);
        SSL_free(ssl);
        return tls_stream_failure(iron_tls_error_of_kind(IRON_TLS_OUT_OF_MEMORY), "");
    }
    if (SSL_set_fd(ssl, (int)socket.fd) != 1) {
        out = tls_stream_failure(tls_error_take(
            IRON_TLS_CONTEXT, 0, "the socket could not be given to TLS"), "");
        iron_tls_stream_close(stream);
        return out;
    }
    Iron_TlsError error = tls_handshake(stream, 1, deadline);
    if (error.kind != IRON_TLS_OK) {
        out = tls_stream_failure(error, "");
        iron_tls_stream_close(stream);
        return out;
    }
    out.stream = stream;
    out.error = error;
    return out;
}

static Iron_TlsIoResult tls_io_failure(Iron_TlsError error) {
    Iron_TlsIoResult out;
    out.count = 0;
    out.error = error;
    iron_tls_remember_error(&error, "");
    return out;
}

/* One read of up to `capacity` bytes. The end of the stream (the peer's
 * close_notify) is 0 bytes with no error. A peer that closes the
 * connection without close_notify is a READ error, with OpenSSL's
 * "unexpected eof" where it reports one: the data may have been cut. */
Iron_TlsIoResult iron_tls_read(Iron_TlsStream *stream, uint8_t *buffer,
                                int64_t capacity, Iron_Deadline deadline) {
    Iron_TlsIoResult out;
    out.count = 0;
    out.error = iron_tls_error_of_kind(IRON_TLS_OK);
    if (!stream || !stream->ssl) {
        return tls_io_failure(tls_error_detail(IRON_TLS_INVALID_ARGUMENT, "stream"));
    }
    if (!buffer || capacity <= 0 || capacity > INT_MAX) {
        return tls_io_failure(tls_error_detail(IRON_TLS_INVALID_ARGUMENT, "buffer"));
    }
    for (;;) {
        size_t count = 0;
        tls_lock(stream);
        ERR_clear_error();
        tls_system_error_clear();
        int result = SSL_read_ex(stream->ssl, buffer, (size_t)capacity, &count);
        if (result == 1) {
            tls_unlock(stream);
            out.count = (int64_t)count;
            return out;
        }
        int error = SSL_get_error(stream->ssl, result);
        int64_t system_error = tls_system_error();
        if (error == SSL_ERROR_SSL || error == SSL_ERROR_SYSCALL)
            atomic_store(&stream->failed, 1);
        tls_unlock(stream);
        if (error == SSL_ERROR_ZERO_RETURN) {
            ERR_clear_error();
            return out;
        }
        if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
            int64_t wait_errno = 0;
            int waited = tls_wait(stream->fd, error == SSL_ERROR_WANT_WRITE,
                                  deadline, &wait_errno);
            if (waited == TLS_WAIT_READY) continue;
            return tls_io_failure(tls_wait_error(waited, IRON_TLS_READ, "read", wait_errno));
        }
        return tls_io_failure(tls_error_take(
            IRON_TLS_READ, error == SSL_ERROR_SYSCALL ? system_error : 0,
            "the peer closed the connection without close_notify"));
    }
}

bool iron_tls_stream_is_idle(Iron_TlsStream *stream) {
    if (!stream || !stream->ssl) return false;
    uint8_t byte;
    size_t count = 0;
    tls_lock(stream);
    ERR_clear_error();
    int result = SSL_peek_ex(stream->ssl, &byte, 1, &count);
    int error = result == 1 ? SSL_ERROR_NONE : SSL_get_error(stream->ssl, result);
    if (error == SSL_ERROR_SSL || error == SSL_ERROR_SYSCALL)
        atomic_store(&stream->failed, 1);
    ERR_clear_error();
    tls_unlock(stream);
    return error == SSL_ERROR_WANT_READ;
}

/* One write; with partial writes enabled the count may be less than
 * `length`. */
Iron_TlsIoResult iron_tls_write(Iron_TlsStream *stream,
                                 const uint8_t *buffer, int64_t length,
                                 Iron_Deadline deadline) {
    Iron_TlsIoResult out;
    out.count = 0;
    out.error = iron_tls_error_of_kind(IRON_TLS_OK);
    if (!stream || !stream->ssl) {
        return tls_io_failure(tls_error_detail(IRON_TLS_INVALID_ARGUMENT, "stream"));
    }
    if ((!buffer && length != 0) || length < 0 || length > INT_MAX) {
        return tls_io_failure(tls_error_detail(IRON_TLS_INVALID_ARGUMENT, "buffer"));
    }
    if (length == 0) return out;
    for (;;) {
        size_t count = 0;
        tls_lock(stream);
        ERR_clear_error();
        tls_system_error_clear();
        int result = SSL_write_ex(stream->ssl, buffer, (size_t)length, &count);
        if (result == 1) {
            tls_unlock(stream);
            out.count = (int64_t)count;
            return out;
        }
        int error = SSL_get_error(stream->ssl, result);
        int64_t system_error = tls_system_error();
        if (error == SSL_ERROR_SSL || error == SSL_ERROR_SYSCALL)
            atomic_store(&stream->failed, 1);
        tls_unlock(stream);
        if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
            int64_t wait_errno = 0;
            int waited = tls_wait(stream->fd, error == SSL_ERROR_WANT_WRITE,
                                  deadline, &wait_errno);
            if (waited == TLS_WAIT_READY) continue;
            return tls_io_failure(tls_wait_error(waited, IRON_TLS_WRITE, "write", wait_errno));
        }
        if (error == SSL_ERROR_ZERO_RETURN) {
            ERR_clear_error();
            return tls_io_failure(tls_error_detail(IRON_TLS_CLOSED_BY_PEER, "write"));
        }
        return tls_io_failure(tls_error_take(
            IRON_TLS_WRITE, error == SSL_ERROR_SYSCALL ? system_error : 0,
            "the connection is closed"));
    }
}

void iron_tls_stream_close(Iron_TlsStream *stream) {
    iron_tls_stream_close_within(stream, IRON_TLS_CLOSE_WAIT_MS);
}

void iron_tls_stream_close_within(Iron_TlsStream *stream, int wait_ms) {
    if (!stream) return;
    if (stream->ssl) {
        /* close_notify, on a connection that is still one. The socket is
         * non-blocking: an alert it cannot take now is retried while it
         * becomes writable, for a short time only, since the caller is
         * closing. Whether the alert left is not reported. */
        if (!atomic_load(&stream->failed) && SSL_is_init_finished(stream->ssl)) {
            Iron_Deadline deadline = Iron_deadline_from_timeout_ms(wait_ms);
            for (;;) {
                ERR_clear_error();
                int result = SSL_shutdown(stream->ssl);
                if (result >= 0) break;
                if (SSL_get_error(stream->ssl, result) != SSL_ERROR_WANT_WRITE) break;
                int64_t ignored = 0;
                if (tls_wait(stream->fd, 1, deadline, &ignored) != TLS_WAIT_READY) break;
            }
            ERR_clear_error();
        }
        SSL_free(stream->ssl);
    }
    if (stream->context) SSL_CTX_free(stream->context);
    tls_lock_destroy(stream);
    free(stream);
}

void iron_tls_server_context_free(Iron_TlsServerContext *context) {
    if (!context) return;
    if (atomic_fetch_sub_explicit(&context->reference_count, 1,
                                  memory_order_acq_rel) != 1) return;
    SSL_CTX_free(context->context);
    free(context);
}

bool iron_tls_server_context_retain(Iron_TlsServerContext *context) {
    if (!context || !context->context) return false;
    atomic_fetch_add_explicit(&context->reference_count, 1,
                              memory_order_relaxed);
    return true;
}

bool iron_tls_is_available(void) { return true; }

#else

struct Iron_TlsStream { int unused; };
struct Iron_TlsServerContext { int unused; };

/* Built without OpenSSL: every operation is IRON_TLS_UNAVAILABLE. */
static Iron_TlsError unavailable(void) {
    Iron_TlsError error = tls_error_detail(IRON_TLS_UNAVAILABLE, "");
    snprintf(error.text, sizeof(error.text), "%s", "built without OpenSSL");
    iron_tls_remember_error(&error, "");
    return error;
}

Iron_TlsStreamResult iron_tls_client_connect(Iron_TcpSocket socket,
                                              Iron_String host,
                                              Iron_String ca_file,
                                              bool insecure,
                                              Iron_Deadline deadline) {
    (void)socket; (void)host; (void)ca_file; (void)insecure; (void)deadline;
    Iron_TlsStreamResult out = { NULL, unavailable() };
    return out;
}

Iron_TlsStreamResult iron_tls_client_connect_mode(Iron_TcpSocket socket,
                                                   Iron_String host,
                                                   Iron_String ca_file,
                                                   int mode,
                                                   Iron_Deadline deadline) {
    (void)socket; (void)host; (void)ca_file; (void)mode; (void)deadline;
    Iron_TlsStreamResult out = { NULL, unavailable() };
    return out;
}

Iron_TlsContextResult iron_tls_server_context_new(Iron_String certificate_file,
                                                   Iron_String private_key_file) {
    (void)certificate_file; (void)private_key_file;
    Iron_TlsContextResult out = { NULL, unavailable() };
    return out;
}

Iron_TlsStreamResult iron_tls_server_accept(Iron_TlsServerContext *context,
                                             Iron_TcpSocket socket,
                                             Iron_Deadline deadline) {
    (void)context; (void)socket; (void)deadline;
    Iron_TlsStreamResult out = { NULL, unavailable() };
    return out;
}

Iron_TlsIoResult iron_tls_read(Iron_TlsStream *stream, uint8_t *buffer,
                                int64_t capacity, Iron_Deadline deadline) {
    (void)stream; (void)buffer; (void)capacity; (void)deadline;
    Iron_TlsIoResult out = { 0, unavailable() };
    return out;
}

Iron_TlsIoResult iron_tls_write(Iron_TlsStream *stream,
                                 const uint8_t *buffer, int64_t length,
                                 Iron_Deadline deadline) {
    (void)stream; (void)buffer; (void)length; (void)deadline;
    Iron_TlsIoResult out = { 0, unavailable() };
    return out;
}

bool iron_tls_stream_is_idle(Iron_TlsStream *stream) { (void)stream; return false; }
void iron_tls_stream_close(Iron_TlsStream *stream) { (void)stream; }
void iron_tls_stream_close_within(Iron_TlsStream *stream, int wait_ms) {
    (void)stream; (void)wait_ms;
}
void iron_tls_server_context_free(Iron_TlsServerContext *context) { (void)context; }
bool iron_tls_server_context_retain(Iron_TlsServerContext *context) {
    (void)context;
    return false;
}
bool iron_tls_is_available(void) { return false; }

#endif
