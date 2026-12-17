/* src/stdlib/iron_crypto.c built without OpenSSL 3, as it is for a compiler
 * that was configured without it: every operation that returns a Result in
 * crypto.iron fails with IRON_CRYPTO_UNAVAILABLE (CryptoError.Unavailable)
 * and returns nothing, and the two helpers that need no OpenSSL work. The
 * hashing and random calls panic in this build and are not called here. */
#include "unity.h"
#include "runtime/iron_runtime.h"
#include "stdlib/iron_crypto.h"

#include <string.h>

void setUp(void) { iron_runtime_init(0, NULL); }
void tearDown(void) { iron_runtime_shutdown(); }

static Iron_String text(const char *s) { return iron_string_from_cstr(s, strlen(s)); }

static void assert_unavailable(Iron_String *result) {
    TEST_ASSERT_EQUAL_INT64(IRON_CRYPTO_UNAVAILABLE, Iron_crypto__error_kind());
    TEST_ASSERT_EQUAL_UINT64(0, iron_string_byte_len(result));
    iron_string_release(result);
    Iron_String name = Iron_crypto__error_text(0);
    TEST_ASSERT_EQUAL_UINT64(0, iron_string_byte_len(&name));
    iron_string_release(&name);
}

static void test_every_fallible_call_is_unavailable(void) {
    Iron_String key = text("0123456789abcdef0123456789abcdef"), nonce = text("0123456789ab");
    Iron_String data = text("data"), empty = text("");
    Iron_String r = Iron_crypto__hkdf(3, key, empty, empty, 32);
    assert_unavailable(&r);
    r = Iron_crypto__pbkdf2(3, data, data, 10, 32);
    assert_unavailable(&r);
    r = Iron_crypto__scrypt(data, data, 4, 8, 1, 32);
    assert_unavailable(&r);
    r = Iron_crypto__hash_password_scrypt(data, 15, 8, 3);
    assert_unavailable(&r);
    r = Iron_crypto__hash_password_pbkdf2(data, 3, 1000);
    assert_unavailable(&r);
    r = Iron_crypto__seal(1, key, nonce, data, empty);
    assert_unavailable(&r);
    r = Iron_crypto__open(1, key, nonce, data, empty);
    assert_unavailable(&r);
    r = Iron_crypto__encrypt(2, key, data, empty);
    assert_unavailable(&r);
    r = Iron_crypto__decrypt(2, key, data, empty);
    assert_unavailable(&r);
    r = Iron_crypto__rsa_encrypt_oaep(data, 3, data);
    assert_unavailable(&r);
    r = Iron_crypto__rsa_decrypt_oaep(data, 3, data);
    assert_unavailable(&r);
    /* arguments are not looked at: a wrong key size is Unavailable too */
    r = Iron_crypto__seal(1, data, data, data, empty);
    assert_unavailable(&r);
    /* not a wrong password and not a panic */
    Iron_String stored = text("$scrypt$ln=4,r=8,p=1$c2FsdA$AAAAAAAAAAAAAAAAAAAAAA");
    TEST_ASSERT_FALSE(Iron_crypto__verify_password(data, stored));
    TEST_ASSERT_EQUAL_INT64(IRON_CRYPTO_UNAVAILABLE, Iron_crypto__error_kind());
    iron_string_release(&stored);
    iron_string_release(&key);
    iron_string_release(&nonce);
    iron_string_release(&data);
    iron_string_release(&empty);
}

static void test_compare_and_xor_need_no_openssl(void) {
    Iron_String a = text("secret"), b = text("secreT"), k = text("\x01");
    TEST_ASSERT_TRUE(Iron_crypto_constant_time_equal(a, a));
    TEST_ASSERT_FALSE(Iron_crypto_constant_time_equal(a, b));
    Iron_String x = Iron_crypto_xor(a, k);
    Iron_String back = Iron_crypto_xor(x, k);
    TEST_ASSERT_TRUE(iron_string_equals(&back, &a));
    iron_string_release(&x);
    iron_string_release(&back);
    iron_string_release(&a);
    iron_string_release(&b);
    iron_string_release(&k);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_every_fallible_call_is_unavailable);
    RUN_TEST(test_compare_and_xor_need_no_openssl);
    return UNITY_END();
}
