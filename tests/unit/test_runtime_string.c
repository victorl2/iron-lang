#include "unity.h"
#include "runtime/iron_runtime.h"

#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdio.h>

/* ── Unity boilerplate ───────────────────────────────────────────────────── */

void setUp(void)    { iron_runtime_init(0, NULL); }
void tearDown(void) { iron_runtime_shutdown(); }

/* ── Iron_String tests ───────────────────────────────────────────────────── */

void test_sso_short_string(void) {
    const char *s = "hello";
    Iron_String is = iron_string_from_cstr(s, 5);
    /* SSO: flags bit 0 should be 0 (not heap) */
    TEST_ASSERT_EQUAL_UINT8(0, is.heap.flags & 0x01);
    TEST_ASSERT_EQUAL_STRING("hello", iron_string_cstr(&is));
    TEST_ASSERT_EQUAL_size_t(5, iron_string_byte_len(&is));
}

void test_sso_boundary(void) {
    /* Exactly 23 bytes — should stay SSO */
    const char *s = "12345678901234567890123"; /* 23 chars */
    Iron_String is = iron_string_from_cstr(s, 23);
    TEST_ASSERT_EQUAL_UINT8(0, is.heap.flags & 0x01);
    TEST_ASSERT_EQUAL_STRING(s, iron_string_cstr(&is));
    TEST_ASSERT_EQUAL_size_t(23, iron_string_byte_len(&is));
}

void test_heap_long_string(void) {
    /* 24 bytes — should go to heap */
    const char *s = "123456789012345678901234"; /* 24 chars */
    Iron_String is = iron_string_from_cstr(s, 24);
    TEST_ASSERT_EQUAL_UINT8(1, is.heap.flags & 0x01);
    TEST_ASSERT_EQUAL_STRING(s, iron_string_cstr(&is));
    TEST_ASSERT_EQUAL_size_t(24, iron_string_byte_len(&is));
    iron_string_release(&is);
}

void test_empty_string(void) {
    Iron_String is = iron_string_from_cstr("", 0);
    TEST_ASSERT_EQUAL_UINT8(0, is.heap.flags & 0x01);
    TEST_ASSERT_EQUAL_STRING("", iron_string_cstr(&is));
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&is));
}

void test_codepoint_count_ascii(void) {
    Iron_String is = iron_string_from_cstr("hello", 5);
    TEST_ASSERT_EQUAL_size_t(5, iron_string_codepoint_count(&is));
}

void test_codepoint_count_utf8(void) {
    /* "café" = 4 codepoints, 5 bytes (é is 2 bytes: 0xC3 0xA9) */
    const char *s = "caf\xC3\xA9";
    Iron_String is = iron_string_from_cstr(s, 5);
    TEST_ASSERT_EQUAL_size_t(4, iron_string_codepoint_count(&is));
}

void test_string_equals_same(void) {
    Iron_String a = iron_string_from_cstr("hello", 5);
    Iron_String b = iron_string_from_cstr("hello", 5);
    TEST_ASSERT_TRUE(iron_string_equals(&a, &b));
}

void test_string_equals_different(void) {
    Iron_String a = iron_string_from_cstr("hello", 5);
    Iron_String b = iron_string_from_cstr("world", 5);
    TEST_ASSERT_FALSE(iron_string_equals(&a, &b));
}

void test_string_equals_different_length(void) {
    Iron_String a = iron_string_from_cstr("hi", 2);
    Iron_String b = iron_string_from_cstr("hello", 5);
    TEST_ASSERT_FALSE(iron_string_equals(&a, &b));
}

/* The lengths are compared where the texts are (#3457): the answer is that of
 * the function for every pair of lengths around the inline limit, for texts
 * that differ in the first or the last byte, and for an empty text whose
 * other bytes are not zero. */
void test_string_equals_inline_is_the_function(void) {
    static const size_t lens[] = { 0, 1, 22, 23, 24, 25, 60 };
    char bytes[64];
    memset(bytes, 'a', sizeof bytes);
    for (size_t i = 0; i < sizeof lens / sizeof *lens; i++) {
        for (size_t j = 0; j < sizeof lens / sizeof *lens; j++) {
            Iron_String a = iron_string_from_cstr(bytes, lens[i]);
            Iron_String b = iron_string_from_cstr(bytes, lens[j]);
            TEST_ASSERT_EQUAL(lens[i] == lens[j], iron_string_equals(&a, &b));
            TEST_ASSERT_EQUAL((iron_string_equals)(&a, &b), iron_string_equals(&a, &b));
            iron_string_release(&b);
            if (lens[j] == 0) {
                memset(&b, 0x7e, sizeof b);
                b.sso.len = 0;
                b.heap.flags = 0;
                TEST_ASSERT_EQUAL(lens[i] == 0, iron_string_equals(&a, &b));
            } else {
                size_t at[2] = { 0, lens[j] - 1 };
                for (int k = 0; k < 2; k++) {
                    bytes[at[k]] = 'b';
                    b = iron_string_from_cstr(bytes, lens[j]);
                    bytes[at[k]] = 'a';
                    TEST_ASSERT_FALSE(iron_string_equals(&a, &b));
                    iron_string_release(&b);
                }
            }
            iron_string_release(&a);
        }
    }
}

void test_concat_sso(void) {
    Iron_String a   = iron_string_from_cstr("hello", 5);
    Iron_String b   = iron_string_from_cstr(" world", 6);
    Iron_String cat = iron_string_concat(&a, &b);
    TEST_ASSERT_EQUAL_STRING("hello world", iron_string_cstr(&cat));
    TEST_ASSERT_EQUAL_size_t(11, iron_string_byte_len(&cat));
    /* 11 bytes fits in SSO */
    TEST_ASSERT_EQUAL_UINT8(0, cat.heap.flags & 0x01);
}

void test_concat_heap(void) {
    /* Two strings whose combined length exceeds SSO_MAX */
    const char *sa = "abcdefghijklmno"; /* 15 */
    const char *sb = "pqrstuvwxyz123"; /* 14 = total 29 */
    Iron_String a   = iron_string_from_cstr(sa, 15);
    Iron_String b   = iron_string_from_cstr(sb, 14);
    Iron_String cat = iron_string_concat(&a, &b);
    TEST_ASSERT_EQUAL_STRING("abcdefghijklmnopqrstuvwxyz123", iron_string_cstr(&cat));
    TEST_ASSERT_EQUAL_size_t(29, iron_string_byte_len(&cat));
    TEST_ASSERT_EQUAL_UINT8(1, cat.heap.flags & 0x01);
    iron_string_release(&cat);
}

void test_intern_deduplicates(void) {
    /* Use a long string (> SSO_MAX) so it heap-allocates; then the interned
     * copy shares the same heap pointer for both lookups.
     * For SSO strings, interning guarantees content equality, not pointer
     * identity (SSO data is embedded in the struct, not on the heap).
     */
    const char *long_str = "This string is definitely longer than 23 bytes!";
    size_t len = strlen(long_str);
    Iron_String a = iron_string_from_literal(long_str, len);
    Iron_String b = iron_string_from_literal(long_str, len);
    /* Both must share the same heap buffer pointer */
    TEST_ASSERT_EQUAL_PTR(iron_string_cstr(&a), iron_string_cstr(&b));
    /* Also verify SSO interning gives content equality */
    Iron_String s1 = iron_string_from_literal("hello", 5);
    Iron_String s2 = iron_string_from_literal("hello", 5);
    TEST_ASSERT_TRUE(iron_string_equals(&s1, &s2));
}

/* Interned text contributes one owning reference to its bounded page. A
 * separate counted alias can outlive both the parser and the intern table. */
void test_paged_intern_preserves_embedded_nul_and_aliases(void) {
    static const char plain[] = "two strings share a parser allocation page";
    static const char binary[] = "two strings share a parser\0allocation page";
    IronRcPage *page = NULL;
    Iron_String survivors[2];
    for (int i = 0; i < 2; ++i) {
        const char *bytes = i == 0 ? plain : binary;
        size_t len = i == 0 ? sizeof(plain) - 1 : sizeof(binary) - 1;
        Iron_String s;
        char *out;
        iron_string_alloc_paged(&s, len, &out, &page);
        memcpy(out, bytes, len);
        survivors[i] = s;
        iron_string_retain(&survivors[i]);
        Iron_String interned = iron_string_intern(s);
        Iron_String duplicate = iron_string_intern(iron_string_from_cstr(bytes, len));
        TEST_ASSERT_EQUAL_PTR(iron_string_cstr(&interned), iron_string_cstr(&duplicate));
        TEST_ASSERT_EQUAL_MEMORY(bytes, iron_string_cstr(&interned), len);
    }
    iron_rc_page_seal(&page);
    iron_runtime_shutdown();
    TEST_ASSERT_EQUAL_MEMORY(plain, iron_string_cstr(&survivors[0]), sizeof(plain));
    iron_string_release(&survivors[0]);
    TEST_ASSERT_EQUAL_MEMORY(binary, iron_string_cstr(&survivors[1]), sizeof(binary));
    iron_string_release(&survivors[1]);
    iron_runtime_init(0, NULL);
}

void test_intern_different_strings(void) {
    Iron_String a = iron_string_from_literal("alpha", 5);
    Iron_String b = iron_string_from_literal("beta",  4);
    TEST_ASSERT_FALSE(iron_string_equals(&a, &b));
}

void test_string_release_consumes_owned_but_not_interned_storage(void) {
    const char *owned_text =
        "owned string storage longer than the SSO boundary";
    Iron_String owned = iron_string_from_cstr(
        owned_text, strlen(owned_text));
    TEST_ASSERT_EQUAL_UINT8(1, owned.heap.flags & 0x01);
    iron_string_release(&owned);
    TEST_ASSERT_EQUAL_UINT8(0, owned.heap.flags & 0x01);
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&owned));

    const char *literal_text =
        "interned string storage longer than the SSO boundary";
    Iron_String literal = iron_string_from_literal(
        literal_text, strlen(literal_text));
    const char *interned_data = iron_string_cstr(&literal);
    iron_string_release(&literal);
    Iron_String again = iron_string_from_literal(
        literal_text, strlen(literal_text));
    TEST_ASSERT_EQUAL_PTR(interned_data, iron_string_cstr(&again));
}

/* ── Iron_Rc tests ───────────────────────────────────────────────────────── */
/*
 * Phase 26 Plan 26-01: the pre-v4 Iron_Rc + Iron_Weak control-block-plus-value
 * API was REMOVED entirely (Task 1 commit 50b3399 + Task 2 GREEN rewrite of
 * iron_rc.c). The legacy API:
 *   - Iron_Rc { ctrl, value }, Iron_RcControl { strong_count, weak_count,
 *     destructor }, Iron_Weak
 *   - iron_rc_create, iron_rc_downgrade, iron_weak_upgrade
 * predated Phase 19's atomic-ordering convention (relaxed-inc / acquire-load)
 * and had zero codegen call sites (verified via
 *   grep iron_rc_retain\|iron_rc_release src/lir/ src/hir/ src/cli/
 *   → zero hits).
 *
 * The Phase 26 surface (iron_rc_alloc(size, drop_fn) /
 * iron_rc_retain(void *) / iron_rc_release(void *) +
 * iron_rc_header_of) is covered by:
 *   tests/unit/test_rc_layout.c            — sizeof/offsetof + balanced lifecycle
 *   tests/unit/test_rc_atomic_ordering.c   — single-thread atomic-ordering proof
 *   tests/unit/test_runtime_rc_concurrent.c — Linux+TSan 8-thread stress
 *
 * Weak rc support is deferred to Phase 27.
 */

/* ── Built-in function tests ─────────────────────────────────────────────── */

void test_Iron_print_no_crash(void) {
    Iron_String s = iron_string_from_cstr("test", 4);
    Iron_print(s);   /* just verify no crash */
}

void test_Iron_println_no_crash(void) {
    Iron_String s = iron_string_from_cstr("line", 4);
    Iron_println(s); /* just verify no crash */
}

void test_Iron_len(void) {
    Iron_String s = iron_string_from_cstr("hello", 5);
    TEST_ASSERT_EQUAL_INT64(5, Iron_len(s));
}

void test_Iron_len_utf8(void) {
    /* "café" = 4 codepoints */
    const char *raw = "caf\xC3\xA9";
    Iron_String s = iron_string_from_cstr(raw, 5);
    TEST_ASSERT_EQUAL_INT64(4, Iron_len(s));
}

void test_Iron_min(void) {
    TEST_ASSERT_EQUAL_INT64(3,  Iron_min(3, 7));
    TEST_ASSERT_EQUAL_INT64(-5, Iron_min(-5, 0));
    TEST_ASSERT_EQUAL_INT64(0,  Iron_min(0, 0));
}

void test_Iron_max(void) {
    TEST_ASSERT_EQUAL_INT64(7,   Iron_max(3, 7));
    TEST_ASSERT_EQUAL_INT64(0,   Iron_max(-5, 0));
    TEST_ASSERT_EQUAL_INT64(100, Iron_max(100, 100));
}

void test_Iron_clamp(void) {
    TEST_ASSERT_EQUAL_INT64(5,  Iron_clamp(5,  0, 10));
    TEST_ASSERT_EQUAL_INT64(0,  Iron_clamp(-3, 0, 10));
    TEST_ASSERT_EQUAL_INT64(10, Iron_clamp(15, 0, 10));
}

void test_Iron_abs(void) {
    TEST_ASSERT_EQUAL_INT64(5, Iron_abs(5));
    TEST_ASSERT_EQUAL_INT64(5, Iron_abs(-5));
    TEST_ASSERT_EQUAL_INT64(0, Iron_abs(0));
}

/* ── UTF-16 for foreign boundaries (#1454) ───────────────────────────────── */

/* Reference encoders, written apart from the runtime's. */
static int ref_utf8(uint32_t cp, uint8_t *o) {
    if (cp < 0x80) { o[0] = (uint8_t)cp; return 1; }
    if (cp < 0x800) { o[0] = (uint8_t)(0xC0 | (cp >> 6)); o[1] = (uint8_t)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) {
        o[0] = (uint8_t)(0xE0 | (cp >> 12)); o[1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        o[2] = (uint8_t)(0x80 | (cp & 0x3F)); return 3;
    }
    o[0] = (uint8_t)(0xF0 | (cp >> 18)); o[1] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
    o[2] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F)); o[3] = (uint8_t)(0x80 | (cp & 0x3F)); return 4;
}

static int ref_utf16(uint32_t cp, uint16_t *o) {
    if (cp < 0x10000) { o[0] = (uint16_t)cp; return 1; }
    o[0] = (uint16_t)(0xD800 | ((cp - 0x10000) >> 10));
    o[1] = (uint16_t)(0xDC00 | ((cp - 0x10000) & 0x3FF));
    return 2;
}

static int is_empty_string(const Iron_String *s) {
    Iron_String empty = iron_string_from_cstr("", 0);
    return memcmp(s, &empty, sizeof empty) == 0;
}

static void fill_aa(uint16_t *b, size_t n) {
    for (size_t i = 0; i < n; i++) b[i] = 0xAAAA;
}

static int all_aa(const uint16_t *b, size_t n) {
    for (size_t i = 0; i < n; i++) if (b[i] != 0xAAAA) return 0;
    return 1;
}

/* Every scalar value, both directions, against the reference encoders. */
void test_utf16_every_scalar_both_ways(void) {
    long bad = 0;
    uint32_t first_bad = 0;
    for (uint32_t cp = 0; cp <= 0x10FFFF; cp++) {
        if (cp >= 0xD800 && cp <= 0xDFFF) continue;
        uint8_t u8[4]; uint16_t want[2], got[3];
        int n8 = ref_utf8(cp, u8), n16 = ref_utf16(cp, want);
        got[0] = got[1] = got[2] = 0xAAAA;
        int64_t n = iron_utf16_from_utf8((const char *)u8, n8, false, got, 3);
        int ok = n == n16 && got[0] == want[0] && (n16 == 1 || got[1] == want[1])
                 && got[n16] == 0xAAAA;
        Iron_String s;
        ok = ok && iron_string_from_utf16(&s, want, n16);
        ok = ok && iron_string_byte_len(&s) == (size_t)n8
                && memcmp(iron_string_cstr(&s), u8, (size_t)n8) == 0
                && iron_string_codepoint_count(&s) == 1;
        iron_string_release(&s);
        if (!ok && bad++ == 0) first_bad = cp;
    }
    if (bad) {
        char msg[80];
        snprintf(msg, sizeof msg, "%ld scalars wrong, first U+%04X", bad, (unsigned)first_bad);
        TEST_FAIL_MESSAGE(msg);
    }
}

void test_utf16_unpaired_surrogates_are_errors(void) {
    for (uint32_t u = 0xD800; u <= 0xDFFF; u++) {
        uint16_t alone[1] = { (uint16_t)u };
        uint16_t first[2] = { (uint16_t)u, 'a' };
        uint16_t last[2] = { 'a', (uint16_t)u };
        uint16_t middle[3] = { 'a', (uint16_t)u, 'b' };
        const uint16_t *cases[4] = { alone, first, last, middle };
        int64_t counts[4] = { 1, 2, 2, 3 };
        for (int c = 0; c < 4; c++) {
            Iron_String s = iron_string_from_cstr("not empty", 9);
            TEST_ASSERT_FALSE(iron_string_from_utf16(&s, cases[c], counts[c]));
            TEST_ASSERT_TRUE(is_empty_string(&s));
            iron_string_release(&s);
        }
    }
    Iron_String s;
    uint16_t low_high[2] = { 0xDC00, 0xD800 };
    TEST_ASSERT_FALSE(iron_string_from_utf16(&s, low_high, 2));
    uint16_t high_high[3] = { 0xD800, 0xD800, 0xDC00 };
    TEST_ASSERT_FALSE(iron_string_from_utf16(&s, high_high, 3));
    TEST_ASSERT_TRUE(iron_string_from_utf16(&s, high_high + 1, 2));
    TEST_ASSERT_EQUAL_size_t(4, iron_string_byte_len(&s));
    iron_string_release(&s);
    /* A count that ends between the halves of a real pair. */
    uint16_t pair[3] = { 0xD83D, 0xDE00, 0 };
    TEST_ASSERT_FALSE(iron_string_from_utf16(&s, pair, 1));
    TEST_ASSERT_TRUE(is_empty_string(&s));
    TEST_ASSERT_TRUE(iron_string_from_utf16(&s, pair, IRON_NUL_TERMINATED));
    TEST_ASSERT_EQUAL_MEMORY("\xF0\x9F\x98\x80", iron_string_cstr(&s), 4);
    iron_string_release(&s);
}

void test_utf16_zero_unit_in_counted_buffer_is_kept(void) {
    uint16_t units[4] = { 'a', 0, 0x00E9, 0 };
    Iron_String s;
    TEST_ASSERT_TRUE(iron_string_from_utf16(&s, units, 3));
    TEST_ASSERT_EQUAL_size_t(4, iron_string_byte_len(&s));
    TEST_ASSERT_EQUAL_size_t(3, iron_string_codepoint_count(&s));
    TEST_ASSERT_EQUAL_MEMORY("a\0\xC3\xA9", iron_string_cstr(&s), 4);
    iron_string_release(&s);
    TEST_ASSERT_TRUE(iron_string_from_utf16(&s, units, IRON_NUL_TERMINATED));
    TEST_ASSERT_EQUAL_size_t(1, iron_string_byte_len(&s));
    TEST_ASSERT_EQUAL_STRING("a", iron_string_cstr(&s));
    iron_string_release(&s);
}

/* The counted units end a malloc block, so a read past the count is an
 * error under AddressSanitizer; a high surrogate as the last counted unit
 * is unpaired whatever lies beyond. */
void test_utf16_reads_nothing_after_the_count(void) {
    uint16_t *units = malloc(3 * sizeof(uint16_t));
    TEST_ASSERT_NOT_NULL(units);
    units[0] = 'o'; units[1] = 'k'; units[2] = '!';
    Iron_String s;
    TEST_ASSERT_TRUE(iron_string_from_utf16(&s, units, 3));
    TEST_ASSERT_EQUAL_STRING("ok!", iron_string_cstr(&s));
    iron_string_release(&s);
    units[2] = 0xD83D;
    TEST_ASSERT_FALSE(iron_string_from_utf16(&s, units, 3));
    free(units);

    uint16_t garbage[3] = { 'x', 0xD83D, 0xDE00 };
    TEST_ASSERT_FALSE(iron_string_from_utf16(&s, garbage, 2));
    TEST_ASSERT_TRUE(iron_string_from_utf16(&s, garbage, 1));
    TEST_ASSERT_EQUAL_STRING("x", iron_string_cstr(&s));
    iron_string_release(&s);
}

void test_utf16_inline_heap_and_long_results(void) {
    uint16_t units[2000];
    for (int i = 0; i < 2000; i++) units[i] = 'x';
    Iron_String s;
    TEST_ASSERT_TRUE(iron_string_from_utf16(&s, units, 23));
    TEST_ASSERT_EQUAL_UINT8(0, s.heap.flags & 0x01);
    TEST_ASSERT_EQUAL_size_t(23, iron_string_byte_len(&s));
    iron_string_release(&s);
    TEST_ASSERT_TRUE(iron_string_from_utf16(&s, units, 24));
    TEST_ASSERT_EQUAL_UINT8(1, s.heap.flags & 0x01);
    TEST_ASSERT_EQUAL_size_t(24, iron_string_byte_len(&s));
    TEST_ASSERT_EQUAL_size_t(24, iron_string_codepoint_count(&s));
    TEST_ASSERT_EQUAL_UINT8(0, (uint8_t)iron_string_cstr(&s)[24]);
    iron_string_release(&s);
    /* 11 two-byte characters and one ASCII: 23 bytes, inline. */
    for (int i = 0; i < 11; i++) units[i] = 0x00E9;
    TEST_ASSERT_TRUE(iron_string_from_utf16(&s, units, 12));
    TEST_ASSERT_EQUAL_UINT8(0, s.heap.flags & 0x01);
    TEST_ASSERT_EQUAL_size_t(23, iron_string_byte_len(&s));
    TEST_ASSERT_EQUAL_size_t(12, iron_string_codepoint_count(&s));
    iron_string_release(&s);
    /* 1000 surrogate pairs: 4000 bytes, 1000 characters. */
    for (int i = 0; i < 2000; i += 2) { units[i] = 0xD83D; units[i + 1] = 0xDE00; }
    TEST_ASSERT_TRUE(iron_string_from_utf16(&s, units, 2000));
    TEST_ASSERT_EQUAL_size_t(4000, iron_string_byte_len(&s));
    TEST_ASSERT_EQUAL_size_t(1000, iron_string_codepoint_count(&s));
    TEST_ASSERT_EQUAL_MEMORY("\xF0\x9F\x98\x80", iron_string_cstr(&s) + 3996, 4);
    iron_string_release(&s);
}

void test_utf16_failure_and_argument_cases(void) {
    Iron_String s;
    uint16_t units[2] = { 'a', 0 };
    TEST_ASSERT_TRUE(iron_string_from_utf16(&s, NULL, 0));
    TEST_ASSERT_TRUE(is_empty_string(&s));
    iron_string_release(&s);
    TEST_ASSERT_TRUE(iron_string_from_utf16(&s, units + 1, IRON_NUL_TERMINATED));
    TEST_ASSERT_TRUE(is_empty_string(&s));
    TEST_ASSERT_FALSE(iron_string_from_utf16(&s, units, -1));
    TEST_ASSERT_TRUE(is_empty_string(&s));
    TEST_ASSERT_FALSE(iron_string_from_utf16(&s, units, INT64_MIN + 1));
    TEST_ASSERT_FALSE(iron_string_from_utf16(&s, NULL, 3));
    TEST_ASSERT_TRUE(is_empty_string(&s));
    TEST_ASSERT_FALSE(iron_string_from_utf16(&s, NULL, IRON_NUL_TERMINATED));
    TEST_ASSERT_TRUE(is_empty_string(&s));
    iron_string_release(&s);  /* releasing the empty string is harmless */
    iron_string_release(&s);
}

void test_utf8_to_utf16_invalid_input_writes_nothing(void) {
    static const struct { const char *b; int n; } bad[] = {
        { "\x80", 1 }, { "a\xBF", 2 }, { "\xC0\x80", 2 }, { "\xC1\xBF", 2 },
        { "\xE0\x80\x80", 3 }, { "\xE0\x9F\xBF", 3 }, { "\xED\xA0\x80", 3 },
        { "\xED\xBF\xBF", 3 }, { "\xF0\x80\x80\x80", 4 }, { "\xF0\x8F\xBF\xBF", 4 },
        { "\xF4\x90\x80\x80", 4 }, { "\xF5\x80\x80\x80", 4 }, { "\xFF", 1 },
        { "\xFE", 1 }, { "\xC3\x28", 2 }, { "ok\xE2\x82", 4 },
    };
    uint16_t buf[16];
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        for (int term = 0; term < 2; term++) {
            fill_aa(buf, 16);
            TEST_ASSERT_EQUAL_INT64(-1, iron_utf16_from_utf8(bad[i].b, bad[i].n, term, buf, 16));
            TEST_ASSERT_TRUE(all_aa(buf, 16));
        }
    }
    /* Each valid sequence cut short at every length, at the end and
     * followed by more text. */
    static const char *good[] = { "\xC3\xA9", "\xE2\x82\xAC", "\xF0\x9F\x98\x80", "\xF4\x8F\xBF\xBF" };
    for (size_t g = 0; g < 4; g++) {
        int len = (int)strlen(good[g]);
        TEST_ASSERT_GREATER_THAN_INT64(0, iron_utf16_from_utf8(good[g], len, false, NULL, 0));
        for (int cut = 1; cut < len; cut++) {
            char text[8];
            memcpy(text, good[g], (size_t)cut);
            text[cut] = 'z';
            fill_aa(buf, 16);
            TEST_ASSERT_EQUAL_INT64(-1, iron_utf16_from_utf8(text, cut, false, buf, 16));
            TEST_ASSERT_EQUAL_INT64(-1, iron_utf16_from_utf8(text, cut + 1, false, buf, 16));
            TEST_ASSERT_TRUE(all_aa(buf, 16));
        }
    }
}

void test_utf8_to_utf16_two_call_sizing(void) {
    const char *text = "a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80";  /* a é € 😀 */
    int64_t bytes = (int64_t)strlen(text);
    uint16_t buf[8];
    int64_t need = iron_utf16_from_utf8(text, bytes, false, NULL, 0);
    TEST_ASSERT_EQUAL_INT64(5, need);
    fill_aa(buf, 8);
    TEST_ASSERT_EQUAL_INT64(5, iron_utf16_from_utf8(text, bytes, false, buf, need - 1));
    TEST_ASSERT_TRUE(all_aa(buf, 8));
    TEST_ASSERT_EQUAL_INT64(5, iron_utf16_from_utf8(text, bytes, false, buf, -3));
    TEST_ASSERT_TRUE(all_aa(buf, 8));
    TEST_ASSERT_EQUAL_INT64(5, iron_utf16_from_utf8(text, bytes, false, buf, need));
    uint16_t want[5] = { 'a', 0x00E9, 0x20AC, 0xD83D, 0xDE00 };
    TEST_ASSERT_EQUAL_HEX16_ARRAY(want, buf, 5);
    TEST_ASSERT_EQUAL_HEX16(0xAAAA, buf[5]);
    /* Terminated: one more unit, written and counted. */
    TEST_ASSERT_EQUAL_INT64(6, iron_utf16_from_utf8(text, bytes, true, NULL, 0));
    fill_aa(buf, 8);
    TEST_ASSERT_EQUAL_INT64(6, iron_utf16_from_utf8(text, bytes, true, buf, 5));
    TEST_ASSERT_TRUE(all_aa(buf, 8));
    TEST_ASSERT_EQUAL_INT64(6, iron_utf16_from_utf8(text, IRON_NUL_TERMINATED, true, buf, 6));
    TEST_ASSERT_EQUAL_HEX16_ARRAY(want, buf, 5);
    TEST_ASSERT_EQUAL_HEX16(0, buf[5]);
    TEST_ASSERT_EQUAL_HEX16(0xAAAA, buf[6]);
    /* Back again gives the same bytes. */
    Iron_String s;
    TEST_ASSERT_TRUE(iron_string_from_utf16(&s, buf, IRON_NUL_TERMINATED));
    TEST_ASSERT_EQUAL_STRING(text, iron_string_cstr(&s));
    iron_string_release(&s);
}

void test_utf8_to_utf16_terminate_and_zero_bytes(void) {
    uint16_t buf[8];
    fill_aa(buf, 8);
    TEST_ASSERT_EQUAL_INT64(-1, iron_utf16_from_utf8("a\0b", 3, true, buf, 8));
    TEST_ASSERT_TRUE(all_aa(buf, 8));
    TEST_ASSERT_EQUAL_INT64(3, iron_utf16_from_utf8("a\0b", 3, false, buf, 8));
    TEST_ASSERT_EQUAL_HEX16('a', buf[0]);
    TEST_ASSERT_EQUAL_HEX16(0, buf[1]);
    TEST_ASSERT_EQUAL_HEX16('b', buf[2]);
    TEST_ASSERT_EQUAL_HEX16(0xAAAA, buf[3]);
    /* A C string to a counted buffer: no terminator is written. */
    fill_aa(buf, 8);
    TEST_ASSERT_EQUAL_INT64(3, iron_utf16_from_utf8("abc", IRON_NUL_TERMINATED, false, buf, 8));
    TEST_ASSERT_EQUAL_HEX16('c', buf[2]);
    TEST_ASSERT_EQUAL_HEX16(0xAAAA, buf[3]);
    /* Empty text: 0 is success without a terminator, 1 with one. */
    fill_aa(buf, 8);
    TEST_ASSERT_EQUAL_INT64(0, iron_utf16_from_utf8("", 0, false, buf, 8));
    TEST_ASSERT_EQUAL_INT64(0, iron_utf16_from_utf8(NULL, 0, false, buf, 8));
    TEST_ASSERT_EQUAL_INT64(0, iron_utf16_from_utf8("", IRON_NUL_TERMINATED, false, buf, 8));
    TEST_ASSERT_TRUE(all_aa(buf, 8));
    TEST_ASSERT_EQUAL_INT64(1, iron_utf16_from_utf8(NULL, 0, true, buf, 8));
    TEST_ASSERT_EQUAL_HEX16(0, buf[0]);
    TEST_ASSERT_EQUAL_HEX16(0xAAAA, buf[1]);
    TEST_ASSERT_EQUAL_INT64(1, iron_utf16_from_utf8("", IRON_NUL_TERMINATED, true, NULL, 0));
}

void test_utf8_to_utf16_argument_errors(void) {
    uint16_t buf[4];
    fill_aa(buf, 4);
    TEST_ASSERT_EQUAL_INT64(-1, iron_utf16_from_utf8(NULL, 3, false, buf, 4));
    TEST_ASSERT_EQUAL_INT64(-1, iron_utf16_from_utf8(NULL, IRON_NUL_TERMINATED, true, buf, 4));
    TEST_ASSERT_EQUAL_INT64(-1, iron_utf16_from_utf8("abc", -1, false, buf, 4));
    TEST_ASSERT_EQUAL_INT64(-1, iron_utf16_from_utf8("abc", INT64_MIN + 1, false, buf, 4));
    TEST_ASSERT_TRUE(all_aa(buf, 4));
}

/* A new heap string is not counted. The first question counts it, and the
 * number stays in the block, for every copy of the value (#3397). */
void test_characters_are_counted_when_asked_and_once(void) {
    enum { SIZE = 1000 };
    char text[SIZE];
    memset(text, 'a', SIZE);
    memcpy(text + 500, "\xC3\xA9", 2);
    Iron_String part = iron_string_from_cstr(text, 600), rest = iron_string_from_cstr(text + 600, 400);
    Iron_String made[4];
    char *bytes;
    made[0] = iron_string_from_cstr(text, SIZE);
    iron_string_alloc_bytes(&made[1], SIZE + 50, &bytes);
    memcpy(bytes, text, SIZE);
    iron_string_seal_bytes(&made[1], SIZE);
    made[2] = iron_string_concat(&part, &rest);
    made[3] = Iron_string_substring(made[0], 0, SIZE - 1);
    for (int i = 0; i < 4; i++) {
        TEST_ASSERT_EQUAL_UINT32(IRON_STRING_COUNT_UNKNOWN, made[i].heap.codepoint_count);
        Iron_String copy = made[i];
        iron_string_retain(&copy);
        TEST_ASSERT_EQUAL_INT64(SIZE - 1, iron_string_len_p(&made[i]));
        /* Seen only if a later question walks the text again. */
        made[i].heap.data[0] = (char)0xC3;
        TEST_ASSERT_EQUAL_INT64(SIZE - 1, iron_string_len_p(&copy));
        made[i].heap.data[0] = 'a';
        iron_string_release(&copy);
        TEST_ASSERT_EQUAL_INT64(SIZE - 1, iron_string_len_p(&made[i]));
    }
    /* A block that is sealed again at another length is counted again. */
    iron_string_seal_bytes(&made[1], 600);
    TEST_ASSERT_EQUAL_INT64(599, iron_string_len_p(&made[1]));
    /* An append carries its own count, also where it grows in the block. */
    Iron_String longer = iron_string_concat_append(&made[1], &rest);
    TEST_ASSERT_EQUAL_INT64(999, iron_string_len_p(&longer));
    TEST_ASSERT_EQUAL_INT64(599, iron_string_len_p(&made[1]));
    /* An interned string has its count in the value. */
    Iron_String literal = iron_string_from_literal(text, SIZE);
    TEST_ASSERT_EQUAL_UINT32(SIZE - 1, literal.heap.codepoint_count);
    for (int i = 0; i < 4; i++) iron_string_release(&made[i]);
    iron_string_release(&longer);
    iron_string_release(&part);
    iron_string_release(&rest);
}

/* The count passes over ASCII in blocks (#3276): it must be what stepping
 * from lead byte to lead byte gives, for any bytes, wherever a block ends
 * and however a text is put together. */
static size_t count_by_steps(const char *d, size_t n) {
    size_t c = 0;
    for (size_t i = 0; i < n; c++) {
        unsigned char ch = (unsigned char)d[i];
        i += ch < 0x80 ? 1 : (ch & 0xE0) == 0xC0 ? 2 : (ch & 0xF0) == 0xE0 ? 3 : 4;
    }
    return c;
}

void test_codepoint_count_matches_steps_for_any_bytes(void) {
    enum { SIZE = 400 };
    char text[SIZE];
    uint32_t r = 12345;
    /* One byte in `rare` is not ASCII; 1 makes every byte arbitrary. */
    static const unsigned rare[] = {1, 3, 20, 100, 1000};
    for (size_t kind = 0; kind < sizeof rare / sizeof rare[0]; kind++) {
        for (size_t n = 0; n <= SIZE; n++) {
            for (size_t i = 0; i < n; i++) {
                r = r * 1664525u + 1013904223u;
                text[i] = (char)((r >> 8) % rare[kind] == 0 ? (r >> 24) | 0x80 : (r >> 24) & 0x7f);
            }
            Iron_String whole = iron_string_from_cstr(text, n);
            TEST_ASSERT_EQUAL_UINT64(count_by_steps(text, n), iron_string_codepoint_count(&whole));
            size_t cut = n ? r % n : 0;
            Iron_String head = iron_string_from_cstr(text, cut);
            Iron_String tail = iron_string_from_cstr(text + cut, n - cut);
            Iron_String joined = iron_string_concat_append(&head, &tail);
            TEST_ASSERT_EQUAL_UINT64(count_by_steps(text, n), iron_string_codepoint_count(&joined));
            iron_string_release(&joined);
            iron_string_release(&tail);
            iron_string_release(&head);
            iron_string_release(&whole);
        }
    }
}

/* Long text that is not ASCII is counted by several walks side by side
 * (#3322), each from a guessed start. The count must be the plain one for
 * arbitrary bytes, for walks that never meet (one length of sequence
 * throughout, begun out of step) and for every length around a chunk. */
void test_codepoint_count_of_long_text_matches_steps(void) {
    enum { SIZE = 60000 };
    char *text = (char *)malloc(SIZE);
    TEST_ASSERT_NOT_NULL(text);
    uint32_t r = 99;
    static const char *const pattern[] = {
        "\xC3\xA9", "\xE2\x82\xAC", "\xF0\x9F\x98\x80", "\x80", "\xFF", "\xC3",
        "\xE2", "a\xC3\xA9", "\xE2\x82\xAC\xC3\xA9", "\xF0\x9F\x98\x80z", "\xF0\x80\x80\xE0" };
    enum { PATTERNS = sizeof pattern / sizeof pattern[0] };
    for (size_t kind = 0; kind < PATTERNS + 3; kind++) {
        size_t period = kind < PATTERNS ? strlen(pattern[kind]) : 0;
        for (size_t i = 0; i < SIZE; i++) {
            r = r * 1664525u + 1013904223u;
            if (period) text[i] = pattern[kind][i % period];
            else if (kind == PATTERNS) text[i] = (char)(r >> 24);
            else if (kind == PATTERNS + 1) text[i] = (char)((r >> 24) | 0x80);
            else text[i] = (char)(i / 700 % 2 ? 'x' : r >> 24);
        }
        for (size_t round = 0; round < 60; round++) {
            r = r * 1664525u + 1013904223u;
            size_t n = round < 40 ? 16384 * (1 + round % 3) + round - 20 : (r >> 8) % SIZE;
            size_t from = (r >> 4) % 5;
            if (from + n > SIZE) from = 0;
            Iron_String whole = iron_string_from_cstr(text + from, n);
            TEST_ASSERT_EQUAL_UINT64(count_by_steps(text + from, n),
                                     iron_string_codepoint_count(&whole));
            iron_string_release(&whole);
        }
    }
    free(text);
}

/* ── main ────────────────────────────────────────────────────────────────── */

int main(void) {
    UNITY_BEGIN();

    /* Iron_String */
    RUN_TEST(test_sso_short_string);
    RUN_TEST(test_sso_boundary);
    RUN_TEST(test_heap_long_string);
    RUN_TEST(test_empty_string);
    RUN_TEST(test_codepoint_count_ascii);
    RUN_TEST(test_characters_are_counted_when_asked_and_once);
    RUN_TEST(test_codepoint_count_utf8);
    RUN_TEST(test_codepoint_count_matches_steps_for_any_bytes);
    RUN_TEST(test_codepoint_count_of_long_text_matches_steps);
    RUN_TEST(test_string_equals_same);
    RUN_TEST(test_string_equals_different);
    RUN_TEST(test_string_equals_different_length);
    RUN_TEST(test_string_equals_inline_is_the_function);
    RUN_TEST(test_concat_sso);
    RUN_TEST(test_concat_heap);
    RUN_TEST(test_intern_deduplicates);
    RUN_TEST(test_intern_different_strings);
    RUN_TEST(test_paged_intern_preserves_embedded_nul_and_aliases);
    RUN_TEST(test_string_release_consumes_owned_but_not_interned_storage);

    /* UTF-16 for foreign boundaries (#1454) */
    RUN_TEST(test_utf16_every_scalar_both_ways);
    RUN_TEST(test_utf16_unpaired_surrogates_are_errors);
    RUN_TEST(test_utf16_zero_unit_in_counted_buffer_is_kept);
    RUN_TEST(test_utf16_reads_nothing_after_the_count);
    RUN_TEST(test_utf16_inline_heap_and_long_results);
    RUN_TEST(test_utf16_failure_and_argument_cases);
    RUN_TEST(test_utf8_to_utf16_invalid_input_writes_nothing);
    RUN_TEST(test_utf8_to_utf16_two_call_sizing);
    RUN_TEST(test_utf8_to_utf16_terminate_and_zero_bytes);
    RUN_TEST(test_utf8_to_utf16_argument_errors);

    /* Iron_Rc + Iron_Weak: legacy v1.x API removed in Phase 26 Plan 26-01.
     * Coverage migrated to tests/unit/test_rc_layout.c +
     * tests/unit/test_rc_atomic_ordering.c +
     * tests/unit/test_runtime_rc_concurrent.c. See note above. */

    /* Builtins */
    RUN_TEST(test_Iron_print_no_crash);
    RUN_TEST(test_Iron_println_no_crash);
    RUN_TEST(test_Iron_len);
    RUN_TEST(test_Iron_len_utf8);
    RUN_TEST(test_Iron_min);
    RUN_TEST(test_Iron_max);
    RUN_TEST(test_Iron_clamp);
    RUN_TEST(test_Iron_abs);

    return UNITY_END();
}
