/* Unit tests for src/stdlib/iron_crypto.c and iron_encoding.c through their
 * C entry points, so the sanitizer jobs (ASan, LeakSanitizer) see every
 * allocation and release path: results, errors, forged messages, the
 * streaming hasher and the in-place string helpers. The Iron-level known
 * answers live in tests/integration/v4/7.5-stdlib/crypto_*.iron. */
#include "unity.h"
#include "runtime/iron_runtime.h"
#include "runtime/iron_errors.h"
#include "stdlib/iron_crypto.h"
#include "stdlib/iron_encoding.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void setUp(void) { iron_runtime_init(0, NULL); }
void tearDown(void) { iron_runtime_shutdown(); }

static Iron_String bytes(const void *p, size_t n) { return iron_string_from_cstr((const char *)p, n); }
static Iron_String text(const char *s) { return bytes(s, strlen(s)); }
static Iron_String repeat(const char *s, int64_t n) {
    Iron_String unit = text(s);
    Iron_String out = Iron_string_repeat(unit, n);
    iron_string_release(&unit);
    return out;
}

static void test_alloc_and_seal_bytes(void) {
    /* inline */
    Iron_String s;
    char *p;
    iron_string_alloc_bytes(&s, 5, &p);
    memcpy(p, "hello", 5);
    iron_string_seal_bytes(&s, 5);
    TEST_ASSERT_EQUAL_UINT64(5, iron_string_byte_len(&s));
    TEST_ASSERT_EQUAL_STRING("hello", iron_string_cstr(&s));
    iron_string_release(&s);
    /* heap, kept */
    iron_string_alloc_bytes(&s, 100, &p);
    memset(p, 'x', 100);
    iron_string_seal_bytes(&s, 100);
    TEST_ASSERT_EQUAL_UINT64(100, iron_string_byte_len(&s));
    TEST_ASSERT_EQUAL_UINT64(100, iron_string_codepoint_count(&s));
    TEST_ASSERT_EQUAL_CHAR(0, iron_string_cstr(&s)[100]);
    iron_string_release(&s);
    /* heap, shrunk to the inline size (moves inline, frees the block) */
    iron_string_alloc_bytes(&s, 100, &p);
    memcpy(p, "short", 5);
    iron_string_seal_bytes(&s, 5);
    TEST_ASSERT_EQUAL_UINT64(5, iron_string_byte_len(&s));
    TEST_ASSERT_EQUAL_STRING("short", iron_string_cstr(&s));
    iron_string_release(&s);
    /* heap, shrunk but still heap */
    iron_string_alloc_bytes(&s, 100, &p);
    memset(p, 'y', 100);
    iron_string_seal_bytes(&s, 40);
    TEST_ASSERT_EQUAL_UINT64(40, iron_string_byte_len(&s));
    TEST_ASSERT_EQUAL_CHAR(0, iron_string_cstr(&s)[40]);
    iron_string_release(&s);
    /* byte_slice: up to the end, and an empty range at the end (a range
     * outside the string is a panic: tests/integration/string_bounds) */
    Iron_String src = text("abcdef");
    Iron_String sl = Iron_string_byte_slice(src, 2, 6);
    TEST_ASSERT_EQUAL_STRING("cdef", iron_string_cstr(&sl));
    iron_string_release(&sl);
    sl = Iron_string_byte_slice(src, 6, 6);
    TEST_ASSERT_EQUAL_UINT64(0, iron_string_byte_len(&sl));
    iron_string_release(&sl);
    iron_string_release(&src);
}

static void test_encoding(void) {
    Iron_String in = bytes("\x00\xff\x10", 3);
    Iron_String h = Iron_hex_encode(in);
    TEST_ASSERT_EQUAL_STRING("00ff10", iron_string_cstr(&h));
    Iron_String d = Iron_hex__decode(h);
    TEST_ASSERT_EQUAL_INT64(0, Iron_hex__error_kind());
    TEST_ASSERT_TRUE(iron_string_equals(&d, &in));
    iron_string_release(&d);
    iron_string_release(&h);

    Iron_String b = Iron_base64_encode(in);
    TEST_ASSERT_EQUAL_STRING("AP8Q", iron_string_cstr(&b));
    iron_string_release(&b);
    Iron_String big = repeat("\xfb\xff", 100);
    Iron_String bu = Iron_base64_url_encode(big);
    d = Iron_base64__url_decode(bu);
    TEST_ASSERT_EQUAL_INT64(0, Iron_hex__error_kind());
    TEST_ASSERT_TRUE(iron_string_equals(&d, &big));
    iron_string_release(&d);
    iron_string_release(&bu);
    iron_string_release(&big);
    iron_string_release(&in);

    /* kind 1: invalid character, with its byte offset */
    Iron_String bad = text("ab!d");
    d = Iron_base64__decode(bad);
    TEST_ASSERT_EQUAL_INT64(1, Iron_hex__error_kind());
    TEST_ASSERT_EQUAL_INT64(2, Iron_hex__error_at());
    TEST_ASSERT_EQUAL_INT64(0, iron_string_byte_len(&d));
    iron_string_release(&d);
    d = Iron_hex__decode(bad);
    TEST_ASSERT_EQUAL_INT64(1, Iron_hex__error_kind());
    TEST_ASSERT_EQUAL_INT64(2, Iron_hex__error_at());
    iron_string_release(&d);
    iron_string_release(&bad);
    /* kind 2: truncated, with the number of data bytes */
    Iron_String odd = text("abc");
    d = Iron_hex__decode(odd);
    TEST_ASSERT_EQUAL_INT64(2, Iron_hex__error_kind());
    TEST_ASSERT_EQUAL_INT64(3, Iron_hex__error_at());
    iron_string_release(&d);
    iron_string_release(&odd);
    /* a success after a failure clears the record */
    Iron_String good = text("00");
    d = Iron_hex__decode(good);
    TEST_ASSERT_EQUAL_INT64(0, Iron_hex__error_kind());
    TEST_ASSERT_EQUAL_INT64(0, Iron_hex__error_at());
    iron_string_release(&d);
    iron_string_release(&good);
    /* kind 3, on a long invalid input: the output buffer is released on
     * the error path */
    Iron_String long_bad = repeat("QUJD", 500);
    Iron_String tail = text("Q=Q=");
    Iron_String joined = iron_string_concat(&long_bad, &tail);
    d = Iron_base64__decode(joined);
    TEST_ASSERT_EQUAL_INT64(3, Iron_hex__error_kind());
    TEST_ASSERT_EQUAL_INT64(2001, Iron_hex__error_at());
    iron_string_release(&d);
    iron_string_release(&joined);
    iron_string_release(&tail);
    iron_string_release(&long_bad);
}

#ifdef IRON_HAVE_OPENSSL
#include <openssl/err.h>
#include <openssl/evp.h>

/* Hex of a string, released by the caller with free(). */
static char *hex_of(Iron_String s) {
    Iron_String h = Iron_hex_encode(s);
    size_t n = iron_string_byte_len(&h);
    char *out = (char *)malloc(n + 1);
    memcpy(out, iron_string_cstr(&h), n);
    out[n] = 0;
    iron_string_release(&h);
    return out;
}

static void assert_hex(const char *want, Iron_String got) {
    char *h = hex_of(got);
    TEST_ASSERT_EQUAL_STRING(want, h);
    free(h);
}

/* The failure the last fallible call recorded: its kind, numbers and texts. */
static void assert_failed(int64_t kind, int64_t a, int64_t b, int64_t c, const char *name,
                          Iron_String *result) {
    TEST_ASSERT_EQUAL_INT64(kind, Iron_crypto__error_kind());
    TEST_ASSERT_EQUAL_INT64(a, Iron_crypto__error_int(0));
    TEST_ASSERT_EQUAL_INT64(b, Iron_crypto__error_int(1));
    TEST_ASSERT_EQUAL_INT64(c, Iron_crypto__error_int(2));
    TEST_ASSERT_EQUAL_INT64(0, Iron_crypto__error_int(3));
    Iron_String got = Iron_crypto__error_text(0);
    TEST_ASSERT_EQUAL_STRING(name, iron_string_cstr(&got));
    iron_string_release(&got);
    /* a failed call returns nothing to read */
    TEST_ASSERT_EQUAL_UINT64(0, iron_string_byte_len(result));
    iron_string_release(result);
}

static void assert_ok(void) {
    TEST_ASSERT_EQUAL_INT64(IRON_CRYPTO_OK, Iron_crypto__error_kind());
}

static void test_digests(void) {
    Iron_String abc = text("abc");
    Iron_String d = Iron_crypto__digest(3, abc);
    assert_hex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", d);
    iron_string_release(&d);
    d = Iron_crypto__digest(7, abc);
    assert_hex("b751850b1a57168a5693cd924b6b096e08f621827444f70d884f5d0240d2712e"
               "10e116e9192af3c91a7ec57647e3934057340b4cf408d5a56592f8274eec53f0", d);
    iron_string_release(&d);
    Iron_String key = text("key");
    Iron_String fox = text("The quick brown fox jumps over the lazy dog");
    d = Iron_crypto__hmac(3, key, fox);
    assert_hex("f7bc83f430538424b13298e6aa6fb143ef4d59a14946175997479dbc2d1a3cd8", d);
    iron_string_release(&d);

    int64_t h = Iron_crypto__hasher_new(3);
    Iron_String a = text("a"), bc = text("bc");
    Iron_crypto__hasher_update(h, a);
    Iron_crypto__hasher_update(h, bc);
    d = Iron_crypto__hasher_finish(h);
    assert_hex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", d);
    iron_string_release(&d);
    Iron_crypto__hasher_update(h, abc);
    d = Iron_crypto__hasher_finish(h);
    assert_hex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", d);
    iron_string_release(&d);
    Iron_crypto__hasher_free(h);
    Iron_crypto__hasher_free(0);

    h = Iron_crypto__hmac_new(3, key);
    Iron_crypto__hasher_update(h, fox);
    d = Iron_crypto__hasher_finish(h);
    assert_hex("f7bc83f430538424b13298e6aa6fb143ef4d59a14946175997479dbc2d1a3cd8", d);
    iron_string_release(&d);
    Iron_crypto__hasher_update(h, fox);
    d = Iron_crypto__hasher_finish(h);
    assert_hex("f7bc83f430538424b13298e6aa6fb143ef4d59a14946175997479dbc2d1a3cd8", d);
    iron_string_release(&d);
    Iron_crypto__hasher_free(h);
    iron_string_release(&a);
    iron_string_release(&bc);
    iron_string_release(&key);
    iron_string_release(&fox);
    iron_string_release(&abc);
}

static void test_kdfs(void) {
    Iron_String pw = text("password"), salt = text("salt"), empty = text("");
    Iron_String r = Iron_crypto__pbkdf2(1, pw, salt, 2, 20);
    assert_ok();
    assert_hex("ea6c014dc72d6f8ccd1ed92ace1d41f0d8de8957", r);
    iron_string_release(&r);
    r = Iron_crypto__pbkdf2(1, pw, salt, 0, 20);
    assert_failed(IRON_CRYPTO_COST_PARAMETER, 0, 0, 0, "iterations", &r);
    r = Iron_crypto__pbkdf2(1, pw, salt, 2, 1048577);
    assert_failed(IRON_CRYPTO_OUTPUT_LENGTH, 1048577, 1, 1048576, "", &r);
    r = Iron_crypto__pbkdf2(99, pw, salt, 2, 20);
    assert_failed(IRON_CRYPTO_UNSUPPORTED_ALGORITHM, 0, 0, 0, "(unknown)", &r);
    r = Iron_crypto__hkdf(3, pw, empty, empty, 42);
    assert_ok();  /* a success after a failure clears the record */
    TEST_ASSERT_EQUAL_UINT64(42, iron_string_byte_len(&r));
    iron_string_release(&r);
    r = Iron_crypto__hkdf(3, pw, salt, empty, 255 * 32 + 1);
    assert_failed(IRON_CRYPTO_OUTPUT_LENGTH, 255 * 32 + 1, 1, 255 * 32, "", &r);
    r = Iron_crypto__hkdf(3, empty, salt, empty, 32);
    assert_failed(IRON_CRYPTO_EMPTY_KEY, 0, 0, 0, "", &r);
    r = Iron_crypto__scrypt(empty, empty, 4, 1, 1, 64);
    assert_ok();
    assert_hex("77d6576238657b203b19ca42c18a0497f16b4844e3074ae8dfdffa3fede21442"
               "fcd0069ded0948f8326a753a0fc81f17e8d3e0fb2e0d3628cf35e20c38d18906", r);
    iron_string_release(&r);
    /* each cost limit by name */
    r = Iron_crypto__scrypt(pw, salt, 0, 8, 1, 32);
    assert_failed(IRON_CRYPTO_COST_PARAMETER, 0, 0, 0, "log_n", &r);
    r = Iron_crypto__scrypt(pw, salt, 31, 8, 1, 32);
    assert_failed(IRON_CRYPTO_COST_PARAMETER, 31, 0, 0, "log_n", &r);
    r = Iron_crypto__scrypt(pw, salt, 4, 0, 1, 32);
    assert_failed(IRON_CRYPTO_COST_PARAMETER, 0, 0, 0, "r", &r);
    r = Iron_crypto__scrypt(pw, salt, 4, (int64_t)1 << 30, 1, 32);
    assert_failed(IRON_CRYPTO_COST_PARAMETER, (int64_t)1 << 30, 0, 0, "r", &r);
    r = Iron_crypto__scrypt(pw, salt, 4, 8, 0, 32);
    assert_failed(IRON_CRYPTO_COST_PARAMETER, 0, 0, 0, "p", &r);
    r = Iron_crypto__scrypt(pw, salt, 4, 1 << 15, 1 << 15, 32);
    assert_failed(IRON_CRYPTO_COST_PARAMETER, 1 << 15, 0, 0, "p", &r);
    r = Iron_crypto__scrypt(pw, salt, 25, 8, 1, 32);  /* 128 * 8 * (2^25 + 1): 32 GiB */
    assert_failed(IRON_CRYPTO_COST_PARAMETER, ((int64_t)1 << 35) + 1024, 0, 0, "memory", &r);
    /* the p blocks count too: 128 * 8 * (2^4 + 2^20) is just over 1 GiB */
    r = Iron_crypto__scrypt(pw, salt, 4, 8, 1 << 20, 32);
    assert_failed(IRON_CRYPTO_COST_PARAMETER, ((int64_t)1 << 30) + (1 << 14), 0, 0, "memory", &r);
    /* N must be below 2^(128 * r / 8): with r = 1 that is log_n 15 */
    r = Iron_crypto__scrypt(pw, salt, 16, 1, 1, 32);
    assert_failed(IRON_CRYPTO_COST_PARAMETER, 16, 0, 0, "log_n", &r);
    r = Iron_crypto__scrypt(pw, salt, 15, 1, 1, 32);
    assert_ok();
    iron_string_release(&r);
    r = Iron_crypto__scrypt(pw, salt, 16, 2, 1, 32);
    assert_ok();
    iron_string_release(&r);
    /* 128 * r * N does not fit an Int here: the value reported stops at
     * the largest one */
    r = Iron_crypto__scrypt(pw, salt, 30, ((int64_t)1 << 30) - 1, 1, 32);
    assert_failed(IRON_CRYPTO_COST_PARAMETER, INT64_MAX, 0, 0, "memory", &r);
    r = Iron_crypto__scrypt(pw, salt, 4, 8, 1, 0);
    assert_failed(IRON_CRYPTO_OUTPUT_LENGTH, 0, 1, 1048576, "", &r);

    r = Iron_crypto__hash_password_scrypt(pw, 4, 8, 1);
    assert_ok();
    TEST_ASSERT_TRUE(Iron_crypto__verify_password(pw, r));
    assert_ok();
    TEST_ASSERT_FALSE(Iron_crypto__verify_password(salt, r));
    assert_ok();  /* a wrong password is not a failure */
    iron_string_release(&r);
    r = Iron_crypto__hash_password_scrypt(pw, 4, 0, 1);
    assert_failed(IRON_CRYPTO_COST_PARAMETER, 0, 0, 0, "r", &r);
    r = Iron_crypto__hash_password_pbkdf2(pw, 3, 10);
    assert_ok();
    TEST_ASSERT_TRUE(Iron_crypto__verify_password(pw, r));
    iron_string_release(&r);
    r = Iron_crypto__hash_password_pbkdf2(pw, 6, 10);
    assert_failed(IRON_CRYPTO_UNSUPPORTED_ALGORITHM, 0, 0, 0, "SHA3-256", &r);
    r = Iron_crypto__hash_password_pbkdf2(pw, 3, 0);
    assert_failed(IRON_CRYPTO_COST_PARAMETER, 0, 0, 0, "iterations", &r);

    /* hash strings that are not hashes: where parsing stopped */
    static const struct { const char *encoded; int64_t at; } k_malformed[] = {
        { "", 0 },
        { "plain", 0 },
        { "$argon2id$v=19$m=65536,t=3,p=4$c2FsdA$aGFzaA", 0 },
        { "$scrypt$", 8 },
        { "$scrypt$ln=x", 11 },
        { "$scrypt$ln=04,r=8,p=1$c2FsdA$AAAAAAAAAAAAAAAAAAAAAA", 11 },
        { "$scrypt$ln=4,r=8", 16 },
        { "$scrypt$ln=4,r=8,p=1$$", 21 },                             /* empty salt */
        { "$scrypt$ln=4,r=8,p=1$c2FsdA", 27 },                        /* no hash field */
        { "$scrypt$ln=4,r=8,p=1$c2F!dA$AAAAAAAAAAAAAAAAAAAAAA", 24 }, /* not base64 */
        { "$scrypt$ln=4,r=8,p=1$c2FsdA$AAAA", 28 },                   /* hash under 16 bytes */
        { "$scrypt$ln=4,r=8,p=1$c2FsdA$AAAAAAAAAAAAAAAAAAAAAA$x", 50 },
        { "$scrypt$ln=1234567890123456789,r=8,p=1$c2FsdA$AAAAAAAAAAAAAAAAAAAAAA", 29 },
        { "$pbkdf2-md5$i=10$c2FsdA$AAAAAAAAAAAAAAAAAAAAAA", 8 },
        { "$pbkdf2-sha256$j=10$c2FsdA$AAAAAAAAAAAAAAAAAAAAAA", 15 },
    };
    for (size_t i = 0; i < sizeof(k_malformed) / sizeof(k_malformed[0]); i++) {
        Iron_String encoded = text(k_malformed[i].encoded);
        TEST_ASSERT_FALSE_MESSAGE(Iron_crypto__verify_password(pw, encoded), k_malformed[i].encoded);
        TEST_ASSERT_EQUAL_INT64_MESSAGE(IRON_CRYPTO_MALFORMED_HASH, Iron_crypto__error_kind(),
                                        k_malformed[i].encoded);
        TEST_ASSERT_EQUAL_INT64_MESSAGE(k_malformed[i].at, Iron_crypto__error_int(0),
                                        k_malformed[i].encoded);
        iron_string_release(&encoded);
    }
    /* well formed, with costs outside the limits */
    static const struct { const char *encoded; const char *name; int64_t value; } k_costs[] = {
        { "$scrypt$ln=31,r=8,p=1$c2FsdA$AAAAAAAAAAAAAAAAAAAAAA", "log_n", 31 },
        { "$scrypt$ln=0,r=8,p=1$c2FsdA$AAAAAAAAAAAAAAAAAAAAAA", "log_n", 0 },
        { "$scrypt$ln=4,r=0,p=1$c2FsdA$AAAAAAAAAAAAAAAAAAAAAA", "r", 0 },
        { "$scrypt$ln=4,r=8,p=0$c2FsdA$AAAAAAAAAAAAAAAAAAAAAA", "p", 0 },
        { "$scrypt$ln=25,r=8,p=1$c2FsdA$AAAAAAAAAAAAAAAAAAAAAA", "memory", ((int64_t)1 << 35) + 1024 },
        { "$scrypt$ln=16,r=1,p=1$c2FsdA$AAAAAAAAAAAAAAAAAAAAAA", "log_n", 16 },
        { "$scrypt$ln=1,r=1,p=1000000000$c2FsdA$AAAAAAAAAAAAAAAAAAAAAA", "memory", 128000000256 },
        { "$pbkdf2-sha256$i=0$c2FsdA$AAAAAAAAAAAAAAAAAAAAAA", "iterations", 0 },
        { "$pbkdf2-sha256$i=2147483648$c2FsdA$AAAAAAAAAAAAAAAAAAAAAA", "iterations", 2147483648 },
    };
    for (size_t i = 0; i < sizeof(k_costs) / sizeof(k_costs[0]); i++) {
        Iron_String encoded = text(k_costs[i].encoded);
        TEST_ASSERT_FALSE_MESSAGE(Iron_crypto__verify_password(pw, encoded), k_costs[i].encoded);
        TEST_ASSERT_EQUAL_INT64_MESSAGE(IRON_CRYPTO_COST_PARAMETER, Iron_crypto__error_kind(),
                                        k_costs[i].encoded);
        TEST_ASSERT_EQUAL_INT64_MESSAGE(k_costs[i].value, Iron_crypto__error_int(0), k_costs[i].encoded);
        Iron_String name = Iron_crypto__error_text(0);
        TEST_ASSERT_EQUAL_STRING_MESSAGE(k_costs[i].name, iron_string_cstr(&name), k_costs[i].encoded);
        iron_string_release(&name);
        iron_string_release(&encoded);
    }
    /* well formed and in range, but not this password's hash */
    Iron_String other = text("$scrypt$ln=4,r=8,p=1$c2FsdA$AAAAAAAAAAAAAAAAAAAAAA");
    TEST_ASSERT_FALSE(Iron_crypto__verify_password(pw, other));
    assert_ok();
    iron_string_release(&other);
    iron_string_release(&pw);
    iron_string_release(&salt);
    iron_string_release(&empty);
}

static void test_aead(void) {
    for (int64_t alg = 1; alg <= 2; alg++) {
        Iron_String key = Iron_crypto__random_bytes(32);
        Iron_String nonce = Iron_crypto__random_bytes(12);
        Iron_String pt = repeat("plaintext ", 50);
        Iron_String aad = text("aad");
        Iron_String s = Iron_crypto__seal(alg, key, nonce, pt, aad);
        assert_ok();
        TEST_ASSERT_EQUAL_UINT64(iron_string_byte_len(&pt) + 16, iron_string_byte_len(&s));
        Iron_String o = Iron_crypto__open(alg, key, nonce, s, aad);
        assert_ok();
        TEST_ASSERT_TRUE(iron_string_equals(&o, &pt));
        iron_string_release(&o);
        /* forged: flip the last tag byte */
        Iron_String forged = iron_string_from_cstr(iron_string_cstr(&s), iron_string_byte_len(&s));
        ((char *)iron_string_cstr(&forged))[iron_string_byte_len(&forged) - 1] ^= 1;
        o = Iron_crypto__open(alg, key, nonce, forged, aad);
        assert_failed(IRON_CRYPTO_AUTHENTICATION_FAILED, 0, 0, 0, "", &o);
        iron_string_release(&forged);
        /* shorter than the tag */
        Iron_String stub = text("fifteen bytes..");
        o = Iron_crypto__open(alg, key, nonce, stub, aad);
        assert_failed(IRON_CRYPTO_MESSAGE_TOO_SHORT, 15, 16, 0, "", &o);
        iron_string_release(&s);

        Iron_String e = Iron_crypto__encrypt(alg, key, pt, aad);
        assert_ok();
        Iron_String dr = Iron_crypto__decrypt(alg, key, e, aad);
        assert_ok();
        TEST_ASSERT_TRUE(iron_string_equals(&dr, &pt));
        iron_string_release(&dr);
        dr = Iron_crypto__decrypt(alg, key, e, pt);
        assert_failed(IRON_CRYPTO_AUTHENTICATION_FAILED, 0, 0, 0, "", &dr);
        dr = Iron_crypto__decrypt(alg, key, stub, aad);
        assert_failed(IRON_CRYPTO_MESSAGE_TOO_SHORT, 15, 28, 0, "", &dr);
        iron_string_release(&stub);
        iron_string_release(&e);

        Iron_String short_key = text("short");
        s = Iron_crypto__seal(alg, short_key, nonce, pt, aad);
        assert_failed(IRON_CRYPTO_KEY_SIZE, 32, 5, 0, "", &s);
        s = Iron_crypto__seal(alg, key, short_key, pt, aad);
        assert_failed(IRON_CRYPTO_NONCE_SIZE, 12, 5, 0, "", &s);
        s = Iron_crypto__open(alg, short_key, nonce, pt, aad);
        assert_failed(IRON_CRYPTO_KEY_SIZE, 32, 5, 0, "", &s);
        s = Iron_crypto__encrypt(alg, short_key, pt, aad);
        assert_failed(IRON_CRYPTO_KEY_SIZE, 32, 5, 0, "", &s);
        s = Iron_crypto__decrypt(alg, short_key, pt, aad);
        assert_failed(IRON_CRYPTO_KEY_SIZE, 32, 5, 0, "", &s);
        iron_string_release(&short_key);
        iron_string_release(&key);
        iron_string_release(&nonce);
        iron_string_release(&pt);
        iron_string_release(&aad);
    }
    Iron_String k = text("k");
    Iron_String s = Iron_crypto__seal(3, k, k, k, k);
    assert_failed(IRON_CRYPTO_UNSUPPORTED_ALGORITHM, 0, 0, 0, "(unknown)", &s);
    iron_string_release(&k);
    TEST_ASSERT_EQUAL_INT64(0, Iron_crypto__random_int(0, 1));
    int64_t r = Iron_crypto__random_int(INT64_MIN, INT64_MAX);
    (void)r;
    Iron_String tok = Iron_crypto__random_token(300);
    TEST_ASSERT_EQUAL_UINT64(400, iron_string_byte_len(&tok));
    iron_string_release(&tok);
}

static void test_rsa_errors(void) {
    Iron_String junk = text("-----BEGIN PUBLIC KEY-----\nAAAA\n-----END PUBLIC KEY-----\n");
    Iron_String msg = text("m");
    Iron_String r = Iron_crypto__rsa_encrypt_oaep(junk, 1, msg);
    assert_failed(IRON_CRYPTO_INVALID_KEY, 0, 0, 0, "RSA public key", &r);
    r = Iron_crypto__rsa_decrypt_oaep(junk, 3, msg);
    assert_failed(IRON_CRYPTO_INVALID_KEY, 0, 0, 0, "RSA private key", &r);
    r = Iron_crypto__rsa_decrypt_oaep(junk, 0, msg);
    assert_failed(IRON_CRYPTO_UNSUPPORTED_ALGORITHM, 0, 0, 0, "(unknown)", &r);
    iron_string_release(&junk);
    iron_string_release(&msg);
}

/* A failure inside libcrypto keeps the operation, OpenSSL's code and its
 * text. PBKDF2 and scrypt look their implementation up at each call, so a
 * property query that no provider answers makes them fail there, after
 * every argument passed this module's own checks. Run last: the hashes
 * are fetched already, and the default properties are put back. */
static void test_library_failure(void) {
    TEST_ASSERT_EQUAL_INT64(0, Iron_crypto__error_int(-1));
    Iron_String t = Iron_crypto__error_text(2);
    TEST_ASSERT_EQUAL_UINT64(0, iron_string_byte_len(&t));
    iron_string_release(&t);

    Iron_String pw = text("password"), salt = text("salt");
    Iron_String r = Iron_crypto__pbkdf2(3, pw, salt, 2, 20);  /* fetches SHA-256 */
    assert_ok();
    iron_string_release(&r);
    TEST_ASSERT_EQUAL_INT(1, EVP_set_default_properties(NULL, "provider=none"));
    static const char *const k_operations[2] = { "PBKDF2", "scrypt" };
    for (int i = 0; i < 2; i++) {
        r = i == 0 ? Iron_crypto__pbkdf2(3, pw, salt, 2, 20)
                   : Iron_crypto__scrypt(pw, salt, 4, 8, 1, 32);
        TEST_ASSERT_EQUAL_INT64(IRON_CRYPTO_LIBRARY, Iron_crypto__error_kind());
        TEST_ASSERT_EQUAL_UINT64(0, iron_string_byte_len(&r));
        iron_string_release(&r);
        Iron_String operation = Iron_crypto__error_text(0);
        TEST_ASSERT_EQUAL_STRING(k_operations[i], iron_string_cstr(&operation));
        iron_string_release(&operation);
        TEST_ASSERT_NOT_EQUAL_INT64(0, Iron_crypto__error_int(0));
        Iron_String detail = Iron_crypto__error_text(1);
        TEST_ASSERT_NOT_NULL(strstr(iron_string_cstr(&detail), "error:"));
        iron_string_release(&detail);
        /* the queue is left empty for the next call and for TLS */
        TEST_ASSERT_EQUAL_UINT64(0, ERR_peek_error());
    }
    /* a password check that libcrypto could not do is not a wrong password */
    Iron_String stored = text("$pbkdf2-sha256$i=10$c2FsdA$AAAAAAAAAAAAAAAAAAAAAA");
    TEST_ASSERT_FALSE(Iron_crypto__verify_password(pw, stored));
    TEST_ASSERT_EQUAL_INT64(IRON_CRYPTO_LIBRARY, Iron_crypto__error_kind());
    iron_string_release(&stored);
    TEST_ASSERT_EQUAL_INT(1, EVP_set_default_properties(NULL, ""));
    r = Iron_crypto__pbkdf2(3, pw, salt, 2, 20);
    assert_ok();  /* a success clears the record */
    iron_string_release(&r);
    iron_string_release(&pw);
    iron_string_release(&salt);
}

#endif /* IRON_HAVE_OPENSSL */

static void test_compare_and_xor(void) {
    Iron_String a = text("secret"), b = text("secreT"), c = text("secret");
    TEST_ASSERT_TRUE(Iron_crypto_constant_time_equal(a, c));
    TEST_ASSERT_FALSE(Iron_crypto_constant_time_equal(a, b));
    Iron_String k = text("\x01");
    Iron_String x = Iron_crypto_xor(a, k);
    Iron_String back = Iron_crypto_xor(x, k);
    TEST_ASSERT_TRUE(iron_string_equals(&back, &a));
    iron_string_release(&x);
    iron_string_release(&back);
    iron_string_release(&k);
    iron_string_release(&a);
    iron_string_release(&b);
    iron_string_release(&c);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_alloc_and_seal_bytes);
    RUN_TEST(test_encoding);
    RUN_TEST(test_compare_and_xor);
#ifdef IRON_HAVE_OPENSSL
    RUN_TEST(test_digests);
    RUN_TEST(test_kdfs);
    RUN_TEST(test_aead);
    RUN_TEST(test_rsa_errors);
    RUN_TEST(test_library_failure);
#endif
    return UNITY_END();
}
