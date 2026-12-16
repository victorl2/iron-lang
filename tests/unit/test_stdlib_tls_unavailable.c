/* iron_tls.c built without OpenSSL (#1880): every operation reports
 * IRON_TLS_UNAVAILABLE, as a record, as the thread's last error and as the
 * code 3000. This program compiles iron_tls.c itself, without
 * IRON_HAVE_OPENSSL, whatever the rest of the build found. */
#include "unity.h"
#include "runtime/iron_runtime.h"
#include "stdlib/iron_tls.h"

#include <string.h>

void setUp(void) { iron_runtime_init(0, NULL); }
void tearDown(void) { iron_runtime_shutdown(); }

static Iron_String istr(const char *text) {
    return iron_string_from_literal(text, strlen(text));
}

static void assert_unavailable(const Iron_TlsError *error) {
    TEST_ASSERT_EQUAL_INT(IRON_TLS_UNAVAILABLE, error->kind);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_TLS_UNAVAILABLE, iron_tls_error_code(error));
    TEST_ASSERT_EQUAL_INT(IRON_TLS_UNAVAILABLE, iron_tls_last_error()->kind);
    TEST_ASSERT_EQUAL_INT64(1, Iron_tlsnative__error_kind());
    TEST_ASSERT_EQUAL_STRING("", iron_tls_last_error_name());
}

static void forget(void) {
    Iron_TlsError none = iron_tls_error_of_kind(IRON_TLS_OK);
    iron_tls_remember_error(&none, "");
    TEST_ASSERT_EQUAL_INT64(0, Iron_tlsnative__error_kind());
}

void test_every_operation_is_unavailable(void) {
    TEST_ASSERT_FALSE(iron_tls_is_available());
    Iron_TcpSocket socket_value = { 3, 0 };
    Iron_Deadline deadline = Iron_deadline_from_timeout_ms(100);

    forget();
    Iron_TlsStreamResult stream = iron_tls_client_connect(
        socket_value, istr("localhost"), istr(""), false, deadline);
    TEST_ASSERT_NULL(stream.stream);
    assert_unavailable(&stream.error);

    forget();
    stream = iron_tls_client_connect_mode(
        socket_value, istr("localhost"), istr(""), IRON_TLS_VERIFY_CA, deadline);
    TEST_ASSERT_NULL(stream.stream);
    assert_unavailable(&stream.error);

    forget();
    Iron_TlsContextResult context = iron_tls_server_context_new(
        istr("cert.pem"), istr("key.pem"));
    TEST_ASSERT_NULL(context.context);
    assert_unavailable(&context.error);

    forget();
    stream = iron_tls_server_accept(NULL, socket_value, deadline);
    TEST_ASSERT_NULL(stream.stream);
    assert_unavailable(&stream.error);

    uint8_t buffer[8];
    forget();
    Iron_TlsIoResult io = iron_tls_read(NULL, buffer, sizeof(buffer), deadline);
    TEST_ASSERT_EQUAL_INT64(0, io.count);
    assert_unavailable(&io.error);

    forget();
    io = iron_tls_write(NULL, buffer, sizeof(buffer), deadline);
    TEST_ASSERT_EQUAL_INT64(0, io.count);
    assert_unavailable(&io.error);

    TEST_ASSERT_FALSE(iron_tls_server_context_retain(NULL));
    iron_tls_stream_close(NULL);
    iron_tls_server_context_free(NULL);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_every_operation_is_unavailable);
    return UNITY_END();
}
