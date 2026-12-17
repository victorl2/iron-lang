/* What iron_tls.c reports for each cause of a TLS failure (#1880): the
 * record of iron_tls.h, the name kept with the thread's last error, and the
 * code of iron_errors.h the modules built on TLS still report.
 *
 * Every peer is a stand-in on the loopback interface, written with OpenSSL
 * directly so that it can misbehave; the certificates are made here. */
#include "unity.h"
#include "runtime/iron_runtime.h"
#include "stdlib/iron_tls.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

/* The limit of every wait that is meant to end: it ends a hang and is far
 * from what any machine takes (#1825). A wait that is meant to run out is
 * short, and the peer it waits for is held until it is released. */
#define IO_TIMEOUT_MS 120000

/* macOS has no MSG_NOSIGNAL; main() ignores SIGPIPE for every send. */
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static char dir[256];
static char ca_pem[320], good_pem[320], good_key[320], expired_pem[320], expired_key[320];
static char selfsigned_pem[320], selfsigned_key[320], otherca_pem[320], otherca_key[320];
static char othername_pem[320], othername_key[320], notpem_pem[320], missing_pem[320];

void setUp(void) { iron_runtime_init(0, NULL); }
void tearDown(void) { iron_runtime_shutdown(); }

static Iron_String istr(const char *text) {
    return iron_string_from_literal(text, strlen(text));
}

/* ── Certificates ───────────────────────────────────────────────────────── */

static EVP_PKEY *make_key(void) {
    EVP_PKEY *key = NULL;
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, NULL);
    if (!ctx || EVP_PKEY_keygen_init(ctx) != 1 ||
        EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx, NID_X9_62_prime256v1) != 1 ||
        EVP_PKEY_keygen(ctx, &key) != 1) {
        fprintf(stderr, "key generation failed\n");
        exit(2);
    }
    EVP_PKEY_CTX_free(ctx);
    return key;
}

static void add_extension(X509 *cert, X509 *issuer, int nid, const char *value) {
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    X509V3_set_ctx(&ctx, issuer, cert, NULL, NULL, 0);
    X509_EXTENSION *ext = X509V3_EXT_conf_nid(NULL, &ctx, nid, value);
    if (!ext || X509_add_ext(cert, ext, -1) != 1) {
        fprintf(stderr, "extension %s failed\n", value);
        exit(2);
    }
    X509_EXTENSION_free(ext);
}

/* A certificate for `name`, valid from now+from_s to now+to_s, signed by
 * `issuer` with `issuer_key` (itself when issuer is NULL). */
static X509 *make_cert(const char *name, const char *alt_names, int is_ca,
                       EVP_PKEY *key, X509 *issuer, EVP_PKEY *issuer_key,
                       long from_s, long to_s) {
    static long serial = 1;
    X509 *cert = X509_new();
    X509_set_version(cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert), serial++);
    X509_gmtime_adj(X509_getm_notBefore(cert), from_s);
    X509_gmtime_adj(X509_getm_notAfter(cert), to_s);
    X509_set_pubkey(cert, key);
    X509_NAME *subject = X509_get_subject_name(cert);
    X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
                               (const unsigned char *)name, -1, -1, 0);
    X509_set_issuer_name(cert, issuer ? X509_get_subject_name(issuer) : subject);
    add_extension(cert, issuer ? issuer : cert, NID_basic_constraints,
                  is_ca ? "critical,CA:TRUE" : "critical,CA:FALSE");
    if (alt_names) add_extension(cert, issuer ? issuer : cert, NID_subject_alt_name, alt_names);
    if (X509_sign(cert, issuer ? issuer_key : key, EVP_sha256()) == 0) {
        fprintf(stderr, "signing failed\n");
        exit(2);
    }
    return cert;
}

static void write_pem(const char *cert_path, X509 *cert, const char *key_path, EVP_PKEY *key) {
    FILE *f = fopen(cert_path, "w");
    if (!f || PEM_write_X509(f, cert) != 1) { fprintf(stderr, "cannot write %s\n", cert_path); exit(2); }
    fclose(f);
    if (!key_path) return;
    f = fopen(key_path, "w");
    if (!f || PEM_write_PrivateKey(f, key, NULL, NULL, 0, NULL, NULL) != 1) {
        fprintf(stderr, "cannot write %s\n", key_path);
        exit(2);
    }
    fclose(f);
}

static void make_certificates(void) {
    const long day = 86400;
    snprintf(ca_pem, sizeof(ca_pem), "%s/ca.pem", dir);
    snprintf(good_pem, sizeof(good_pem), "%s/good.pem", dir);
    snprintf(good_key, sizeof(good_key), "%s/good.key", dir);
    snprintf(expired_pem, sizeof(expired_pem), "%s/expired.pem", dir);
    snprintf(expired_key, sizeof(expired_key), "%s/expired.key", dir);
    snprintf(selfsigned_pem, sizeof(selfsigned_pem), "%s/selfsigned.pem", dir);
    snprintf(selfsigned_key, sizeof(selfsigned_key), "%s/selfsigned.key", dir);
    snprintf(otherca_pem, sizeof(otherca_pem), "%s/otherca.pem", dir);
    snprintf(otherca_key, sizeof(otherca_key), "%s/otherca.key", dir);
    snprintf(othername_pem, sizeof(othername_pem), "%s/othername.pem", dir);
    snprintf(othername_key, sizeof(othername_key), "%s/othername.key", dir);
    snprintf(notpem_pem, sizeof(notpem_pem), "%s/notpem.pem", dir);
    snprintf(missing_pem, sizeof(missing_pem), "%s/missing.pem", dir);

    EVP_PKEY *ca_key = make_key();
    X509 *ca = make_cert("Iron test CA", NULL, 1, ca_key, NULL, NULL, -day, day);
    write_pem(ca_pem, ca, NULL, NULL);

    EVP_PKEY *other_ca_key = make_key();
    X509 *other_ca = make_cert("Iron other CA", NULL, 1, other_ca_key, NULL, NULL, -day, day);

    EVP_PKEY *key = make_key();
    X509 *cert = make_cert("localhost", "DNS:localhost,IP:127.0.0.1", 0, key, ca, ca_key, -day, day);
    write_pem(good_pem, cert, good_key, key);
    X509_free(cert); EVP_PKEY_free(key);

    key = make_key();
    cert = make_cert("localhost", "DNS:localhost,IP:127.0.0.1", 0, key, ca, ca_key, -2 * day, -day);
    write_pem(expired_pem, cert, expired_key, key);
    X509_free(cert); EVP_PKEY_free(key);

    key = make_key();
    cert = make_cert("localhost", "DNS:localhost,IP:127.0.0.1", 0, key, NULL, NULL, -day, day);
    write_pem(selfsigned_pem, cert, selfsigned_key, key);
    X509_free(cert); EVP_PKEY_free(key);

    key = make_key();
    cert = make_cert("localhost", "DNS:localhost,IP:127.0.0.1", 0, key, other_ca, other_ca_key, -day, day);
    write_pem(otherca_pem, cert, otherca_key, key);
    X509_free(cert); EVP_PKEY_free(key);

    key = make_key();
    cert = make_cert("other.test", "DNS:other.test", 0, key, ca, ca_key, -day, day);
    write_pem(othername_pem, cert, othername_key, key);
    X509_free(cert); EVP_PKEY_free(key);

    FILE *f = fopen(notpem_pem, "w");
    if (!f) exit(2);
    fputs("this is not a certificate\n", f);
    fclose(f);

    X509_free(ca); EVP_PKEY_free(ca_key);
    X509_free(other_ca); EVP_PKEY_free(other_ca_key);
}

/* ── Stand-in peers ─────────────────────────────────────────────────────── */

enum {
    PEER_SILENT,              /* accepts, says nothing, holds the connection */
    PEER_PLAIN_REPLY,         /* answers the ClientHello with an HTTP error */
    PEER_RESET_IN_HANDSHAKE,  /* reads the ClientHello, resets the connection */
    PEER_CLOSE_IN_HANDSHAKE,  /* reads the ClientHello, closes the connection */
    PEER_TLS_HOLD,            /* handshake, then holds without reading */
    PEER_TLS_DROP,            /* handshake, then closes without close_notify */
    PEER_TLS_RESET,           /* handshake, then resets the connection */
    PEER_TLS_SHUTDOWN,        /* handshake, close_notify, close */
    PEER_TLS_READ_TO_END,     /* handshake, reads until the stream ends */
    PEER_TLS_COUNT_RAW        /* handshake, holds, then counts the bytes that arrive */
};

typedef struct Peer {
    int mode;
    const char *certificate;
    const char *key;
    int listener;             /* -1 for a peer that was given its connection */
    int connected;            /* that connection: one end of a local pair */
    int port;
    pthread_t thread;
    atomic_int release;       /* set by the test: stop holding */
    atomic_int handshake;     /* 1 done, -1 failed */
    int end_error;            /* READ_TO_END: SSL_get_error of the read that ended it */
    long raw_bytes;           /* COUNT_RAW */
} Peer;

static void hold(Peer *peer) {
    for (int i = 0; i < IO_TIMEOUT_MS / 5 && !atomic_load(&peer->release); i++) usleep(5000);
}

static void reset_and_close(int fd) {
    struct linger linger = { 1, 0 };
    setsockopt(fd, SOL_SOCKET, SO_LINGER, &linger, sizeof(linger));
    close(fd);
}

static void *peer_main(void *pointer) {
    Peer *peer = (Peer *)pointer;
    int fd = peer->listener >= 0 ? accept(peer->listener, NULL, NULL) : peer->connected;
    if (fd < 0) return NULL;
    char scratch[4096];
    if (peer->mode == PEER_SILENT) {
        hold(peer);
        close(fd);
        return NULL;
    }
    if (peer->mode == PEER_PLAIN_REPLY || peer->mode == PEER_RESET_IN_HANDSHAKE ||
        peer->mode == PEER_CLOSE_IN_HANDSHAKE) {
        ssize_t got = recv(fd, scratch, sizeof(scratch), 0);
        (void)got;
        if (peer->mode == PEER_PLAIN_REPLY) {
            const char *reply = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n";
            ssize_t sent = send(fd, reply, strlen(reply), MSG_NOSIGNAL);
            (void)sent;
            hold(peer);
            close(fd);
        } else if (peer->mode == PEER_RESET_IN_HANDSHAKE) {
            reset_and_close(fd);
        } else {
            close(fd);
        }
        return NULL;
    }
    SSL_CTX *context = SSL_CTX_new(TLS_server_method());
    SSL *ssl = NULL;
    if (context &&
        SSL_CTX_use_certificate_chain_file(context, peer->certificate) == 1 &&
        SSL_CTX_use_PrivateKey_file(context, peer->key, SSL_FILETYPE_PEM) == 1) {
        ssl = SSL_new(context);
    }
    if (!ssl || SSL_set_fd(ssl, fd) != 1 || SSL_accept(ssl) != 1) {
        atomic_store(&peer->handshake, -1);
        if (ssl) SSL_free(ssl);
        if (context) SSL_CTX_free(context);
        close(fd);
        return NULL;
    }
    atomic_store(&peer->handshake, 1);
    switch (peer->mode) {
        case PEER_TLS_HOLD:
            hold(peer);
            close(fd);
            break;
        case PEER_TLS_DROP:
            close(fd);
            break;
        case PEER_TLS_RESET:
            reset_and_close(fd);
            break;
        case PEER_TLS_SHUTDOWN:
            SSL_shutdown(ssl);
            hold(peer);
            close(fd);
            break;
        case PEER_TLS_READ_TO_END:
            for (;;) {
                int n = SSL_read(ssl, scratch, sizeof(scratch));
                if (n > 0) continue;
                peer->end_error = SSL_get_error(ssl, n);
                break;
            }
            close(fd);
            break;
        case PEER_TLS_COUNT_RAW:
            hold(peer);
            for (;;) {
                ssize_t n = recv(fd, scratch, sizeof(scratch), 0);
                if (n <= 0) break;
                peer->raw_bytes += n;
            }
            close(fd);
            break;
        default:
            close(fd);
            break;
    }
    SSL_free(ssl);
    SSL_CTX_free(context);
    ERR_clear_error();
    return NULL;
}

static void peer_start(Peer *peer, int mode, const char *certificate, const char *key) {
    memset(peer, 0, sizeof(*peer));
    peer->mode = mode;
    peer->certificate = certificate;
    peer->key = key;
    atomic_init(&peer->release, 0);
    atomic_init(&peer->handshake, 0);
    peer->listener = socket(AF_INET, SOCK_STREAM, 0);
    TEST_ASSERT_TRUE(peer->listener >= 0);
    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    TEST_ASSERT_EQUAL_INT(0, bind(peer->listener, (struct sockaddr *)&address, sizeof(address)));
    TEST_ASSERT_EQUAL_INT(0, listen(peer->listener, 4));
    socklen_t length = sizeof(address);
    TEST_ASSERT_EQUAL_INT(0, getsockname(peer->listener, (struct sockaddr *)&address, &length));
    peer->port = ntohs(address.sin_port);
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&peer->thread, NULL, peer_main, peer));
}

/* A peer on one end of a pair of connected local sockets; the other end,
 * non-blocking, is the client's. For the tests that need a socket that
 * takes no more: on a local pair the bytes sent are in the peer's buffer
 * when send returns, so a send that is refused stays refused until the peer
 * reads, on every system. A TCP connection does not promise that: Linux
 * delivers on the loopback interface inside send, so there a connection
 * that refused a byte was full for good, and macOS delivers later, so the
 * connection that refused a byte takes the next ones as the peer's system
 * acknowledges. On macOS the alert of a close "without a wait" left in one
 * run of three, and the two others did not end within the test's limit
 * (#2243). */
static Iron_TcpSocket peer_start_pair(Peer *peer, int mode, const char *certificate,
                                      const char *key) {
    memset(peer, 0, sizeof(*peer));
    peer->mode = mode;
    peer->certificate = certificate;
    peer->key = key;
    atomic_init(&peer->release, 0);
    atomic_init(&peer->handshake, 0);
    int pair[2];
    TEST_ASSERT_EQUAL_INT(0, socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    TEST_ASSERT_EQUAL_INT(0, fcntl(pair[0], F_SETFL, fcntl(pair[0], F_GETFL, 0) | O_NONBLOCK));
    peer->listener = -1;
    peer->connected = pair[1];
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&peer->thread, NULL, peer_main, peer));
    Iron_TcpSocket socket_value = { pair[0], 0 };
    return socket_value;
}

static void peer_finish(Peer *peer) {
    atomic_store(&peer->release, 1);
    pthread_join(peer->thread, NULL);
    if (peer->listener >= 0) close(peer->listener);
}

/* A connected, non-blocking socket to the peer. */
static Iron_TcpSocket dial(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    TEST_ASSERT_TRUE(fd >= 0);
    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons((uint16_t)port);
    TEST_ASSERT_EQUAL_INT(0, connect(fd, (struct sockaddr *)&address, sizeof(address)));
    TEST_ASSERT_EQUAL_INT(0, fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK));
    Iron_TcpSocket socket_value = { fd, 0 };
    return socket_value;
}

static Iron_TlsStreamResult connect_to(Iron_TcpSocket socket_value, const char *host,
                                       const char *ca, int mode, int timeout_ms) {
    return iron_tls_client_connect_mode(socket_value, istr(host), istr(ca), mode,
                                        Iron_deadline_from_timeout_ms(timeout_ms));
}

/* The record a function returned is also the thread's last error. */
static void assert_remembered(const Iron_TlsError *error, const char *name) {
    const Iron_TlsError *last = iron_tls_last_error();
    TEST_ASSERT_EQUAL_INT(error->kind, last->kind);
    TEST_ASSERT_EQUAL_UINT64(error->openssl_code, last->openssl_code);
    TEST_ASSERT_EQUAL_INT64(error->verify_result, last->verify_result);
    TEST_ASSERT_EQUAL_INT64(error->system_error, last->system_error);
    TEST_ASSERT_EQUAL_STRING(error->text, last->text);
    TEST_ASSERT_EQUAL_STRING(error->detail, last->detail);
    TEST_ASSERT_EQUAL_STRING(name, iron_tls_last_error_name());
    TEST_ASSERT_EQUAL_INT64(error->kind, Iron_tlsnative__error_kind());
}

/* ── Server context: the certificate and the key ────────────────────────── */

static Iron_TlsError context_error(const char *certificate, const char *key) {
    Iron_TlsContextResult result = iron_tls_server_context_new(istr(certificate), istr(key));
    TEST_ASSERT_NULL(result.context);
    return result.error;
}

void test_certificate_file_missing(void) {
    Iron_TlsError error = context_error(missing_pem, good_key);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_CERTIFICATE, error.kind);
    TEST_ASSERT_NOT_EQUAL(0, error.openssl_code);
    TEST_ASSERT_NOT_NULL(strstr(error.text, "No such file"));
    assert_remembered(&error, missing_pem);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_CERTIFICATE, iron_tls_error_code(&error));
}

void test_certificate_file_not_pem(void) {
    Iron_TlsError missing = context_error(missing_pem, good_key);
    Iron_TlsError error = context_error(notpem_pem, good_key);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_CERTIFICATE, error.kind);
    TEST_ASSERT_NOT_EQUAL(0, error.openssl_code);
    TEST_ASSERT_TRUE(error.openssl_code != missing.openssl_code);
    TEST_ASSERT_NOT_NULL(strstr(error.text, "no start line"));
    assert_remembered(&error, notpem_pem);
}

void test_key_file_missing(void) {
    Iron_TlsError error = context_error(good_pem, missing_pem);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_PRIVATE_KEY, error.kind);
    TEST_ASSERT_NOT_EQUAL(0, error.openssl_code);
    TEST_ASSERT_NOT_NULL(strstr(error.text, "No such file"));
    assert_remembered(&error, missing_pem);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_PRIVATE_KEY, iron_tls_error_code(&error));
}

void test_key_does_not_match_certificate(void) {
    Iron_TlsError missing = context_error(good_pem, missing_pem);
    Iron_TlsError error = context_error(good_pem, expired_key);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_PRIVATE_KEY, error.kind);
    TEST_ASSERT_NOT_EQUAL(0, error.openssl_code);
    TEST_ASSERT_TRUE(error.openssl_code != missing.openssl_code);
    TEST_ASSERT_NOT_NULL(strstr(error.text, "mismatch"));
    assert_remembered(&error, expired_key);
}

void test_context_arguments(void) {
    Iron_TlsError error = context_error("", good_key);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_INVALID_ARGUMENT, error.kind);
    TEST_ASSERT_EQUAL_STRING("certificate_file", error.detail);
    assert_remembered(&error, "");
    error = context_error(good_pem, "");
    TEST_ASSERT_EQUAL_INT(IRON_TLS_INVALID_ARGUMENT, error.kind);
    TEST_ASSERT_EQUAL_STRING("private_key_file", error.detail);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_INVALID_ARGUMENT, iron_tls_error_code(&error));

    Iron_TlsContextResult good = iron_tls_server_context_new(istr(good_pem), istr(good_key));
    TEST_ASSERT_NOT_NULL(good.context);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_OK, good.error.kind);
    /* A success leaves the thread's last error as it was. */
    TEST_ASSERT_EQUAL_INT(IRON_TLS_INVALID_ARGUMENT, iron_tls_last_error()->kind);
    iron_tls_server_context_free(good.context);
}

/* ── Client: arguments and trust roots ──────────────────────────────────── */

void test_client_arguments(void) {
    Peer peer;
    peer_start(&peer, PEER_SILENT, NULL, NULL);
    Iron_TcpSocket socket_value = dial(peer.port);

    Iron_TlsStreamResult result = connect_to(socket_value, "", ca_pem, IRON_TLS_VERIFY_FULL, 200);
    TEST_ASSERT_NULL(result.stream);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_INVALID_ARGUMENT, result.error.kind);
    TEST_ASSERT_EQUAL_STRING("host", result.error.detail);
    assert_remembered(&result.error, "");

    result = connect_to(socket_value, "localhost", ca_pem, 7, 200);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_INVALID_ARGUMENT, result.error.kind);
    TEST_ASSERT_EQUAL_STRING("mode", result.error.detail);

    Iron_String with_zero = iron_string_from_literal("ca\0.pem", 7);
    result = iron_tls_client_connect_mode(socket_value, istr("localhost"), with_zero,
                                          IRON_TLS_VERIFY_FULL,
                                          Iron_deadline_from_timeout_ms(200));
    TEST_ASSERT_EQUAL_INT(IRON_TLS_INVALID_ARGUMENT, result.error.kind);
    TEST_ASSERT_EQUAL_STRING("ca_file", result.error.detail);

    Iron_TcpSocket closed = { -1, 0 };
    result = connect_to(closed, "localhost", ca_pem, IRON_TLS_VERIFY_FULL, 200);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_INVALID_ARGUMENT, result.error.kind);
    TEST_ASSERT_EQUAL_STRING("socket", result.error.detail);

    close((int)socket_value.fd);
    peer_finish(&peer);
}

void test_ca_file_missing(void) {
    Peer peer;
    peer_start(&peer, PEER_SILENT, NULL, NULL);
    Iron_TcpSocket socket_value = dial(peer.port);
    Iron_TlsStreamResult result = connect_to(socket_value, "localhost", missing_pem,
                                             IRON_TLS_VERIFY_FULL, IO_TIMEOUT_MS);
    TEST_ASSERT_NULL(result.stream);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_TRUST_STORE, result.error.kind);
    TEST_ASSERT_NOT_EQUAL(0, result.error.openssl_code);
    TEST_ASSERT_NOT_NULL(strstr(result.error.text, "No such file"));
    assert_remembered(&result.error, missing_pem);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_TRUST_STORE, iron_tls_error_code(&result.error));
    close((int)socket_value.fd);
    peer_finish(&peer);
}

/* ── Verification: each refusal has its own X509 result ─────────────────── */

static void expect_verify(const char *certificate, const char *key, const char *host,
                          int mode, long expected, const char *expected_name) {
    Peer peer;
    peer_start(&peer, PEER_TLS_HOLD, certificate, key);
    Iron_TcpSocket socket_value = dial(peer.port);
    Iron_TlsStreamResult result = connect_to(socket_value, host, ca_pem, mode, IO_TIMEOUT_MS);
    TEST_ASSERT_NULL(result.stream);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_VERIFY, result.error.kind);
    TEST_ASSERT_EQUAL_INT64(expected, result.error.verify_result);
    TEST_ASSERT_EQUAL_STRING(X509_verify_cert_error_string(expected), result.error.text);
    TEST_ASSERT_EQUAL_INT64(0, result.error.system_error);
    assert_remembered(&result.error, expected_name);
    TEST_ASSERT_EQUAL_INT64(expected, Iron_tlsnative__error_code());
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_VERIFY, iron_tls_error_code(&result.error));
    close((int)socket_value.fd);
    peer_finish(&peer);
}

void test_verify_expired(void) {
    expect_verify(expired_pem, expired_key, "localhost", IRON_TLS_VERIFY_FULL,
                  X509_V_ERR_CERT_HAS_EXPIRED, "localhost");
}

void test_verify_self_signed(void) {
    expect_verify(selfsigned_pem, selfsigned_key, "localhost", IRON_TLS_VERIFY_FULL,
                  X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT, "localhost");
}

void test_verify_unknown_ca(void) {
    expect_verify(otherca_pem, otherca_key, "localhost", IRON_TLS_VERIFY_FULL,
                  X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY, "localhost");
}

void test_verify_other_host_name(void) {
    expect_verify(othername_pem, othername_key, "localhost", IRON_TLS_VERIFY_FULL,
                  X509_V_ERR_HOSTNAME_MISMATCH, "localhost");
}

void test_verify_other_address(void) {
    expect_verify(othername_pem, othername_key, "127.0.0.1", IRON_TLS_VERIFY_FULL,
                  X509_V_ERR_IP_ADDRESS_MISMATCH, "127.0.0.1");
}

void test_verify_chain_only_names_no_host(void) {
    /* IRON_TLS_VERIFY_CA checks no name: the record names none. */
    expect_verify(expired_pem, expired_key, "localhost", IRON_TLS_VERIFY_CA,
                  X509_V_ERR_CERT_HAS_EXPIRED, "");
}

/* A stream to a peer with the good certificate: over TCP, or over a local
 * pair for the tests that fill the socket (see peer_start_pair). */
static Iron_TlsStream *connect_good(Peer *peer, int mode, int local_pair,
                                    Iron_TcpSocket *socket_out) {
    if (local_pair) {
        *socket_out = peer_start_pair(peer, mode, good_pem, good_key);
    } else {
        peer_start(peer, mode, good_pem, good_key);
        *socket_out = dial(peer->port);
    }
    Iron_TlsStreamResult result = connect_to(*socket_out, "localhost", ca_pem,
                                             IRON_TLS_VERIFY_FULL, IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT_MESSAGE(IRON_TLS_OK, result.error.kind, result.error.text);
    TEST_ASSERT_NOT_NULL(result.stream);
    return result.stream;
}

void test_verify_accepts_good_certificate_by_name_and_address(void) {
    Peer peer;
    Iron_TcpSocket socket_value;
    Iron_TlsStream *stream = connect_good(&peer, PEER_TLS_HOLD, 0, &socket_value);
    iron_tls_stream_close(stream);
    close((int)socket_value.fd);
    peer_finish(&peer);

    peer_start(&peer, PEER_TLS_HOLD, good_pem, good_key);
    socket_value = dial(peer.port);
    Iron_TlsStreamResult result = connect_to(socket_value, "127.0.0.1", ca_pem,
                                             IRON_TLS_VERIFY_FULL, IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT_MESSAGE(IRON_TLS_OK, result.error.kind, result.error.text);
    iron_tls_stream_close(result.stream);
    close((int)socket_value.fd);
    peer_finish(&peer);

    /* The other name is fine when only the chain is checked. */
    peer_start(&peer, PEER_TLS_HOLD, othername_pem, othername_key);
    socket_value = dial(peer.port);
    result = connect_to(socket_value, "localhost", ca_pem, IRON_TLS_VERIFY_CA, IO_TIMEOUT_MS);
    TEST_ASSERT_EQUAL_INT_MESSAGE(IRON_TLS_OK, result.error.kind, result.error.text);
    iron_tls_stream_close(result.stream);
    close((int)socket_value.fd);
    peer_finish(&peer);
}

/* ── The handshake ──────────────────────────────────────────────────────── */

void test_handshake_with_a_peer_that_speaks_no_tls(void) {
    Peer peer;
    peer_start(&peer, PEER_PLAIN_REPLY, NULL, NULL);
    Iron_TcpSocket socket_value = dial(peer.port);
    Iron_TlsStreamResult result = connect_to(socket_value, "localhost", ca_pem,
                                             IRON_TLS_VERIFY_FULL, IO_TIMEOUT_MS);
    TEST_ASSERT_NULL(result.stream);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_HANDSHAKE, result.error.kind);
    TEST_ASSERT_NOT_EQUAL(0, result.error.openssl_code);
    TEST_ASSERT_EQUAL_INT(ERR_LIB_SSL, ERR_GET_LIB((unsigned long)result.error.openssl_code));
    char expected[256];
    ERR_error_string_n((unsigned long)result.error.openssl_code, expected, sizeof(expected));
    TEST_ASSERT_EQUAL_STRING(expected, result.error.text);
    TEST_ASSERT_NOT_NULL(strstr(result.error.text, "SSL routines"));
    TEST_ASSERT_EQUAL_INT64(0, result.error.system_error);
    assert_remembered(&result.error, "");
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_HANDSHAKE, iron_tls_error_code(&result.error));
    close((int)socket_value.fd);
    peer_finish(&peer);
}

void test_handshake_reset_by_peer_keeps_errno(void) {
    Peer peer;
    peer_start(&peer, PEER_RESET_IN_HANDSHAKE, NULL, NULL);
    Iron_TcpSocket socket_value = dial(peer.port);
    Iron_TlsStreamResult result = connect_to(socket_value, "localhost", ca_pem,
                                             IRON_TLS_VERIFY_FULL, IO_TIMEOUT_MS);
    TEST_ASSERT_NULL(result.stream);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_HANDSHAKE, result.error.kind);
    TEST_ASSERT_EQUAL_INT64(ECONNRESET, result.error.system_error);
    TEST_ASSERT_TRUE(result.error.text[0] != '\0');
    assert_remembered(&result.error, "");
    TEST_ASSERT_EQUAL_INT64(ECONNRESET, Iron_tlsnative__error_errno());
    close((int)socket_value.fd);
    peer_finish(&peer);
}

void test_handshake_closed_by_peer(void) {
    Peer peer;
    peer_start(&peer, PEER_CLOSE_IN_HANDSHAKE, NULL, NULL);
    Iron_TcpSocket socket_value = dial(peer.port);
    Iron_TlsStreamResult result = connect_to(socket_value, "localhost", ca_pem,
                                             IRON_TLS_VERIFY_FULL, IO_TIMEOUT_MS);
    TEST_ASSERT_NULL(result.stream);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_CLOSED_BY_PEER, result.error.kind);
    TEST_ASSERT_EQUAL_STRING("handshake", result.error.detail);
    assert_remembered(&result.error, "");
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_CLOSED, iron_tls_error_code(&result.error));
    close((int)socket_value.fd);
    peer_finish(&peer);
}

void test_handshake_timeout(void) {
    Peer peer;
    peer_start(&peer, PEER_SILENT, NULL, NULL);
    Iron_TcpSocket socket_value = dial(peer.port);
    Iron_TlsStreamResult result = connect_to(socket_value, "localhost", ca_pem,
                                             IRON_TLS_VERIFY_FULL, 150);
    TEST_ASSERT_NULL(result.stream);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_TIMED_OUT, result.error.kind);
    TEST_ASSERT_EQUAL_STRING("handshake", result.error.detail);
    assert_remembered(&result.error, "");
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_TIMEOUT, iron_tls_error_code(&result.error));
    close((int)socket_value.fd);
    peer_finish(&peer);
}

/* The server's side of a handshake, against clients that are no TLS
 * clients: a pair of connected sockets, one end given to the server. */
static void server_pair(int *server_end, int *client_end) {
    int pair[2];
    TEST_ASSERT_EQUAL_INT(0, socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    TEST_ASSERT_EQUAL_INT(0, fcntl(pair[0], F_SETFL, fcntl(pair[0], F_GETFL, 0) | O_NONBLOCK));
    *server_end = pair[0];
    *client_end = pair[1];
}

void test_server_handshake_causes(void) {
    Iron_TlsContextResult context = iron_tls_server_context_new(istr(good_pem), istr(good_key));
    TEST_ASSERT_NOT_NULL(context.context);
    int server_end, client_end;

    /* A client that says nothing. */
    server_pair(&server_end, &client_end);
    Iron_TcpSocket socket_value = { server_end, 0 };
    Iron_TlsStreamResult result = iron_tls_server_accept(
        context.context, socket_value, Iron_deadline_from_timeout_ms(150));
    TEST_ASSERT_NULL(result.stream);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_TIMED_OUT, result.error.kind);
    TEST_ASSERT_EQUAL_STRING("handshake", result.error.detail);
    assert_remembered(&result.error, "");
    close(server_end); close(client_end);

    /* A client that speaks HTTP. */
    server_pair(&server_end, &client_end);
    const char *request = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
    TEST_ASSERT_EQUAL_INT((int)strlen(request), (int)write(client_end, request, strlen(request)));
    socket_value.fd = server_end;
    result = iron_tls_server_accept(context.context, socket_value,
                                    Iron_deadline_from_timeout_ms(IO_TIMEOUT_MS));
    TEST_ASSERT_NULL(result.stream);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_HANDSHAKE, result.error.kind);
    TEST_ASSERT_NOT_EQUAL(0, result.error.openssl_code);
    TEST_ASSERT_NOT_NULL(strstr(result.error.text, "SSL routines"));
    assert_remembered(&result.error, "");
    close(server_end); close(client_end);

    /* A client that goes away. */
    server_pair(&server_end, &client_end);
    close(client_end);
    socket_value.fd = server_end;
    result = iron_tls_server_accept(context.context, socket_value,
                                    Iron_deadline_from_timeout_ms(IO_TIMEOUT_MS));
    TEST_ASSERT_NULL(result.stream);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_CLOSED_BY_PEER, result.error.kind);
    TEST_ASSERT_EQUAL_STRING("handshake", result.error.detail);
    close(server_end);

    result = iron_tls_server_accept(NULL, socket_value, Iron_deadline_from_timeout_ms(100));
    TEST_ASSERT_EQUAL_INT(IRON_TLS_INVALID_ARGUMENT, result.error.kind);
    TEST_ASSERT_EQUAL_STRING("context", result.error.detail);

    iron_tls_server_context_free(context.context);
}

/* ── After the handshake ────────────────────────────────────────────────── */

void test_read_timeout(void) {
    Peer peer;
    Iron_TcpSocket socket_value;
    Iron_TlsStream *stream = connect_good(&peer, PEER_TLS_HOLD, 0, &socket_value);
    uint8_t buffer[64];
    Iron_TlsIoResult result = iron_tls_read(stream, buffer, sizeof(buffer),
                                            Iron_deadline_from_timeout_ms(150));
    TEST_ASSERT_EQUAL_INT64(0, result.count);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_TIMED_OUT, result.error.kind);
    TEST_ASSERT_EQUAL_STRING("read", result.error.detail);
    assert_remembered(&result.error, "");
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_TIMEOUT, iron_tls_error_code(&result.error));
    iron_tls_stream_close(stream);
    close((int)socket_value.fd);
    peer_finish(&peer);
}

void test_write_timeout(void) {
    Peer peer;
    Iron_TcpSocket socket_value;
    Iron_TlsStream *stream = connect_good(&peer, PEER_TLS_HOLD, 1, &socket_value);
    static uint8_t chunk[16384];
    Iron_TlsIoResult result;
    memset(&result, 0, sizeof(result));
    /* Each write is taken, whole or in part, until the peer's buffer is
     * full; the one that finds it full runs out. The peer reads nothing,
     * so what a buffer holds bounds the loop. */
    for (int i = 0; i < 20000; i++) {
        result = iron_tls_write(stream, chunk, sizeof(chunk),
                                Iron_deadline_from_timeout_ms(200));
        if (result.error.kind != IRON_TLS_OK) break;
    }
    TEST_ASSERT_EQUAL_INT(IRON_TLS_TIMED_OUT, result.error.kind);
    TEST_ASSERT_EQUAL_STRING("write", result.error.detail);
    assert_remembered(&result.error, "");
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_TIMEOUT, iron_tls_error_code(&result.error));
    iron_tls_stream_close(stream);
    close((int)socket_value.fd);
    peer_finish(&peer);
}

void test_read_at_the_end_of_the_stream(void) {
    Peer peer;
    Iron_TcpSocket socket_value;
    Iron_TlsStream *stream = connect_good(&peer, PEER_TLS_SHUTDOWN, 0, &socket_value);
    uint8_t buffer[64];
    Iron_TlsIoResult result = iron_tls_read(stream, buffer, sizeof(buffer),
                                            Iron_deadline_from_timeout_ms(IO_TIMEOUT_MS));
    TEST_ASSERT_EQUAL_INT64(0, result.count);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_OK, result.error.kind);
    TEST_ASSERT_EQUAL_INT64(0, iron_tls_error_code(&result.error));
    iron_tls_stream_close(stream);
    close((int)socket_value.fd);
    peer_finish(&peer);
}

void test_read_from_a_peer_that_dropped_the_connection(void) {
    Peer peer;
    Iron_TcpSocket socket_value;
    Iron_TlsStream *stream = connect_good(&peer, PEER_TLS_DROP, 0, &socket_value);
    uint8_t buffer[64];
    Iron_TlsIoResult result = iron_tls_read(stream, buffer, sizeof(buffer),
                                            Iron_deadline_from_timeout_ms(IO_TIMEOUT_MS));
    /* No close_notify: not the end of the stream, an error. */
    TEST_ASSERT_EQUAL_INT64(0, result.count);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_READ, result.error.kind);
    TEST_ASSERT_EQUAL_INT64(0, result.error.system_error);
    TEST_ASSERT_TRUE(result.error.text[0] != '\0');
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    TEST_ASSERT_NOT_EQUAL(0, result.error.openssl_code);
    TEST_ASSERT_NOT_NULL(strstr(result.error.text, "unexpected eof"));
#endif
    assert_remembered(&result.error, "");
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_IO, iron_tls_error_code(&result.error));
    iron_tls_stream_close(stream);
    close((int)socket_value.fd);
    peer_finish(&peer);
}

void test_read_from_a_peer_that_reset_the_connection(void) {
    Peer peer;
    Iron_TcpSocket socket_value;
    Iron_TlsStream *stream = connect_good(&peer, PEER_TLS_RESET, 0, &socket_value);
    uint8_t buffer[64];
    Iron_TlsIoResult result = iron_tls_read(stream, buffer, sizeof(buffer),
                                            Iron_deadline_from_timeout_ms(IO_TIMEOUT_MS));
    TEST_ASSERT_EQUAL_INT(IRON_TLS_READ, result.error.kind);
    TEST_ASSERT_EQUAL_INT64(ECONNRESET, result.error.system_error);
    TEST_ASSERT_TRUE(result.error.text[0] != '\0');
    assert_remembered(&result.error, "");
    iron_tls_stream_close(stream);
    close((int)socket_value.fd);
    peer_finish(&peer);
}

void test_write_to_a_peer_that_dropped_the_connection(void) {
    Peer peer;
    Iron_TcpSocket socket_value;
    Iron_TlsStream *stream = connect_good(&peer, PEER_TLS_DROP, 0, &socket_value);
    static uint8_t chunk[1024];
    Iron_TlsIoResult result;
    memset(&result, 0, sizeof(result));
    /* Until the peer's close has arrived, however long its thread takes. */
    for (int i = 0; i < IO_TIMEOUT_MS / 2; i++) {
        result = iron_tls_write(stream, chunk, sizeof(chunk),
                                Iron_deadline_from_timeout_ms(IO_TIMEOUT_MS));
        if (result.error.kind != IRON_TLS_OK) break;
        usleep(2000);
    }
    TEST_ASSERT_EQUAL_INT(IRON_TLS_WRITE, result.error.kind);
    TEST_ASSERT_TRUE(result.error.system_error == EPIPE ||
                     result.error.system_error == ECONNRESET);
    TEST_ASSERT_TRUE(result.error.text[0] != '\0');
    assert_remembered(&result.error, "");
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_IO, iron_tls_error_code(&result.error));
    iron_tls_stream_close(stream);
    close((int)socket_value.fd);
    peer_finish(&peer);
}

void test_io_arguments(void) {
    uint8_t buffer[8];
    Iron_TlsIoResult result = iron_tls_read(NULL, buffer, sizeof(buffer),
                                            Iron_deadline_from_timeout_ms(100));
    TEST_ASSERT_EQUAL_INT(IRON_TLS_INVALID_ARGUMENT, result.error.kind);
    TEST_ASSERT_EQUAL_STRING("stream", result.error.detail);
    result = iron_tls_write(NULL, buffer, sizeof(buffer), Iron_deadline_from_timeout_ms(100));
    TEST_ASSERT_EQUAL_INT(IRON_TLS_INVALID_ARGUMENT, result.error.kind);
    TEST_ASSERT_EQUAL_STRING("stream", result.error.detail);
}

/* ── Close ──────────────────────────────────────────────────────────────── */

void test_close_sends_close_notify(void) {
    Peer peer;
    Iron_TcpSocket socket_value;
    Iron_TlsStream *stream = connect_good(&peer, PEER_TLS_READ_TO_END, 0, &socket_value);
    const uint8_t hello[] = "hello";
    Iron_TlsIoResult written = iron_tls_write(stream, hello, sizeof(hello),
                                              Iron_deadline_from_timeout_ms(IO_TIMEOUT_MS));
    TEST_ASSERT_EQUAL_INT(IRON_TLS_OK, written.error.kind);
    iron_tls_stream_close(stream);
    close((int)socket_value.fd);
    peer_finish(&peer);
    TEST_ASSERT_EQUAL_INT(SSL_ERROR_ZERO_RETURN, peer.end_error);
}

static void *release_soon(void *pointer) {
    Peer *peer = (Peer *)pointer;
    usleep(30000);
    atomic_store(&peer->release, 1);
    return NULL;
}

/* Fills the socket behind the stream's back until it takes no more, then
 * closes the stream while the peer starts to read: the bytes the peer
 * counts beyond the filling are the close_notify record. */
static long alert_bytes_after_a_full_socket(int wait_ms) {
    Peer peer;
    Iron_TcpSocket socket_value;
    Iron_TlsStream *stream = connect_good(&peer, PEER_TLS_COUNT_RAW, 1, &socket_value);
    for (int i = 0; i < IO_TIMEOUT_MS / 2 && atomic_load(&peer.handshake) == 0; i++) usleep(2000);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&peer.handshake));
    static char zeros[4096];
    long filled = 0;
    static const size_t sizes[] = { sizeof(zeros), 1 };
    for (size_t i = 0; i < 2; i++) {
        for (;;) {
            ssize_t n = send((int)socket_value.fd, zeros, sizes[i], MSG_NOSIGNAL);
            if (n < 0) {
                TEST_ASSERT_TRUE(errno == EAGAIN || errno == EWOULDBLOCK);
                break;
            }
            filled += n;
        }
    }
    /* Without a wait the peer is released after the close, by
     * peer_finish: the one attempt finds the socket full however slowly
     * this thread runs. With one, the peer starts to read while the close
     * waits, or before it: the alert leaves either way. */
    pthread_t releaser;
    if (wait_ms > 0) {
        TEST_ASSERT_EQUAL_INT(0, pthread_create(&releaser, NULL, release_soon, &peer));
    }
    iron_tls_stream_close_within(stream, wait_ms);
    if (wait_ms > 0) pthread_join(releaser, NULL);
    close((int)socket_value.fd);
    peer_finish(&peer);
    return peer.raw_bytes - filled;
}

void test_close_retries_the_alert_a_full_socket_did_not_take(void) {
    /* Without a wait the one attempt finds the socket full: no alert. */
    TEST_ASSERT_EQUAL_INT64(0, alert_bytes_after_a_full_socket(0));
    /* With one, the alert leaves once the peer reads. */
    TEST_ASSERT_GREATER_THAN_INT64(0, alert_bytes_after_a_full_socket(IO_TIMEOUT_MS));
}

void test_close_after_a_failure_sends_nothing_and_leaves_the_record(void) {
    Peer peer;
    Iron_TcpSocket socket_value;
    Iron_TlsStream *stream = connect_good(&peer, PEER_TLS_DROP, 0, &socket_value);
    uint8_t buffer[64];
    Iron_TlsIoResult result = iron_tls_read(stream, buffer, sizeof(buffer),
                                            Iron_deadline_from_timeout_ms(IO_TIMEOUT_MS));
    TEST_ASSERT_EQUAL_INT(IRON_TLS_READ, result.error.kind);
    iron_tls_stream_close(stream);
    /* What the caller reads after closing is still the failed read, and
     * the close left nothing in OpenSSL's queue. */
    assert_remembered(&result.error, "");
    TEST_ASSERT_EQUAL_UINT64(0, (uint64_t)ERR_peek_error());
    close((int)socket_value.fd);
    peer_finish(&peer);
}

/* ── The record itself ──────────────────────────────────────────────────── */

void test_error_codes(void) {
    static const struct { int kind; int64_t code; } table[] = {
        { IRON_TLS_OK, 0 },
        { IRON_TLS_UNAVAILABLE, IRON_ERR_TLS_UNAVAILABLE },
        { IRON_TLS_INVALID_ARGUMENT, IRON_ERR_TLS_INVALID_ARGUMENT },
        { IRON_TLS_CONTEXT, IRON_ERR_TLS_CONTEXT },
        { IRON_TLS_TRUST_STORE, IRON_ERR_TLS_TRUST_STORE },
        { IRON_TLS_CERTIFICATE, IRON_ERR_TLS_CERTIFICATE },
        { IRON_TLS_PRIVATE_KEY, IRON_ERR_TLS_PRIVATE_KEY },
        { IRON_TLS_HANDSHAKE, IRON_ERR_TLS_HANDSHAKE },
        { IRON_TLS_VERIFY, IRON_ERR_TLS_VERIFY },
        { IRON_TLS_READ, IRON_ERR_TLS_IO },
        { IRON_TLS_WRITE, IRON_ERR_TLS_IO },
        { IRON_TLS_CLOSED_BY_PEER, IRON_ERR_TLS_CLOSED },
        { IRON_TLS_TIMED_OUT, IRON_ERR_NET_TIMEOUT },
        { IRON_TLS_OUT_OF_MEMORY, IRON_ERR_NET_NO_MEMORY },
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        Iron_TlsError error = iron_tls_error_of_kind(table[i].kind);
        TEST_ASSERT_EQUAL_INT64(table[i].code, iron_tls_error_code(&error));
    }
    TEST_ASSERT_TRUE(iron_tls_is_available());
}

void test_remember_error(void) {
    Iron_TlsError error = iron_tls_error_of_kind(IRON_TLS_VERIFY);
    error.verify_result = X509_V_ERR_CERT_HAS_EXPIRED;
    snprintf(error.text, sizeof(error.text), "%s", "certificate has expired");
    iron_tls_remember_error(&error, "example.test");
    assert_remembered(&error, "example.test");
    Iron_String name = Iron_tlsnative__error_name();
    Iron_String text = Iron_tlsnative__error_text();
    TEST_ASSERT_EQUAL_STRING("example.test", iron_string_cstr(&name));
    TEST_ASSERT_EQUAL_STRING("certificate has expired", iron_string_cstr(&text));
    TEST_ASSERT_EQUAL_INT64(X509_V_ERR_CERT_HAS_EXPIRED, Iron_tlsnative__error_code());
    iron_string_release(&name);
    iron_string_release(&text);

    /* A name longer than a path can be is cut, not overrun. */
    static char long_name[10000];
    memset(long_name, 'a', sizeof(long_name) - 1);
    iron_tls_remember_error(&error, long_name);
    TEST_ASSERT_EQUAL_INT(4096, (int)strlen(iron_tls_last_error_name()));
    iron_tls_remember_error(&error, NULL);
    TEST_ASSERT_EQUAL_STRING("", iron_tls_last_error_name());
}

static void *read_last_error_on_another_thread(void *pointer) {
    *(int *)pointer = iron_tls_last_error()->kind;
    return NULL;
}

void test_last_error_is_per_thread(void) {
    Iron_TlsError error = iron_tls_error_of_kind(IRON_TLS_OUT_OF_MEMORY);
    iron_tls_remember_error(&error, "");
    int other = -1;
    pthread_t thread;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&thread, NULL, read_last_error_on_another_thread, &other));
    pthread_join(thread, NULL);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_OK, other);
    TEST_ASSERT_EQUAL_INT(IRON_TLS_OUT_OF_MEMORY, iron_tls_last_error()->kind);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    snprintf(dir, sizeof(dir), "/tmp/iron_tls_errors_XXXXXX");
    if (!mkdtemp(dir)) {
        fprintf(stderr, "cannot create a directory for the certificates\n");
        return 2;
    }
    make_certificates();
    /* A run that is stopped at its limit shows the tests that passed
     * before the one that did not end (#2243: it showed nothing). */
    setvbuf(stdout, NULL, _IONBF, 0);
    UNITY_BEGIN();
    RUN_TEST(test_certificate_file_missing);
    RUN_TEST(test_certificate_file_not_pem);
    RUN_TEST(test_key_file_missing);
    RUN_TEST(test_key_does_not_match_certificate);
    RUN_TEST(test_context_arguments);
    RUN_TEST(test_client_arguments);
    RUN_TEST(test_ca_file_missing);
    RUN_TEST(test_verify_expired);
    RUN_TEST(test_verify_self_signed);
    RUN_TEST(test_verify_unknown_ca);
    RUN_TEST(test_verify_other_host_name);
    RUN_TEST(test_verify_other_address);
    RUN_TEST(test_verify_chain_only_names_no_host);
    RUN_TEST(test_verify_accepts_good_certificate_by_name_and_address);
    RUN_TEST(test_handshake_with_a_peer_that_speaks_no_tls);
    RUN_TEST(test_handshake_reset_by_peer_keeps_errno);
    RUN_TEST(test_handshake_closed_by_peer);
    RUN_TEST(test_handshake_timeout);
    RUN_TEST(test_server_handshake_causes);
    RUN_TEST(test_read_timeout);
    RUN_TEST(test_write_timeout);
    RUN_TEST(test_read_at_the_end_of_the_stream);
    RUN_TEST(test_read_from_a_peer_that_dropped_the_connection);
    RUN_TEST(test_read_from_a_peer_that_reset_the_connection);
    RUN_TEST(test_write_to_a_peer_that_dropped_the_connection);
    RUN_TEST(test_io_arguments);
    RUN_TEST(test_close_sends_close_notify);
    RUN_TEST(test_close_retries_the_alert_a_full_socket_did_not_take);
    RUN_TEST(test_close_after_a_failure_sends_nothing_and_leaves_the_record);
    RUN_TEST(test_error_codes);
    RUN_TEST(test_remember_error);
    RUN_TEST(test_last_error_is_per_thread);
    int failures = UNITY_END();
    const char *files[] = { ca_pem, good_pem, good_key, expired_pem, expired_key,
                            selfsigned_pem, selfsigned_key, otherca_pem, otherca_key,
                            othername_pem, othername_key, notpem_pem };
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) unlink(files[i]);
    rmdir(dir);
    return failures;
}
