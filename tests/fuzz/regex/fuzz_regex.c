/* tests/fuzz/regex/fuzz_regex.c: the engine of the regex module
 * (src/stdlib/iron_regex.c) on arbitrary patterns and texts (#3291).
 *
 * The first byte of an input picks the mode, the second one where the
 * search starts; then come the pattern, a byte FF, and the text. A pattern
 * is refused with a position inside it, or it compiles, and then for the
 * matches of an iteration:
 *
 *   - they are inside the text, in order, none empty right after another;
 *   - in text mode they start and end on character boundaries and hold
 *     only valid UTF-8;
 *   - every group lies inside its match;
 *   - the simulation alone finds the same match as the engine the search
 *     picks;
 *   - the search that wants only the span and the one that wants only the
 *     answer agree with the one that finds the groups.
 *
 * Every crash, ASan / UBSan report or failed check aborts, and libFuzzer
 * reports an input that takes too long: the time of a search is bounded by
 * the size of the compiled pattern times the length of the text, and the
 * texts are cut to keep that product small.
 *
 * Built two ways:
 *   - with libFuzzer (IRON_ENABLE_FUZZING=ON): fuzz_regex.
 *   - standalone (-DIRON_FUZZ_STANDALONE), in every build: patterns made at
 *     random from pieces of the syntax, with a fixed seed.
 *       test_regex_fuzz ITERATIONS SEED
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "stdlib/iron_regex.h"

static const uint8_t *g_data;
static size_t         g_size;

static void failed(const char *what, int line) {
    fprintf(stderr, "fuzz_regex: check failed: %s (line %d)\ninput:", what, line);
    for (size_t i = 0; i < g_size; i++) fprintf(stderr, " %02x", g_data[i]);
    fprintf(stderr, "\n");
    abort();
}
#define CHECK(c) do { if (!(c)) failed(#c, __LINE__); } while (0)

static int char_len(const uint8_t *s, int64_t n) {
    Iron_View_uint8_t v = {(uint8_t *)s, 0};
    for (v.len = 1; v.len <= 4 && v.len <= n; v.len++)
        if (iron_bytes_valid_utf8(v)) return (int)v.len;
    return 0;
}

/* Whether text[0 .. at) can be cut at `at`: no valid character goes over it. */
static bool boundary(const uint8_t *text, int64_t len, int64_t at) {
    for (int64_t s = at - 3 < 0 ? 0 : at - 3; s < at; s++)
        if (s + char_len(text + s, len - s) > at) return false;
    return true;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 3) return 0;
    g_data = data;
    g_size = size;
    bool bytes = data[0] & 1;
    const uint8_t *pattern = data + 2, *end = data + size;
    const uint8_t *cut = memchr(pattern, 0xFF, size - 2);
    if (!cut) cut = end;
    size_t plen = (size_t)(cut - pattern);
    /* A copy of its own, so that a read past the end is seen. */
    int64_t len = cut < end ? end - cut - 1 : 0;

    iron_regex_error err;
    iron_regex *re = iron_regex_new(pattern, plen, bytes, &err);
    if (!re) {
        CHECK(err.kind >= IRON_REGEX_INVALID && err.kind <= IRON_REGEX_TOO_LARGE);
        CHECK(err.at >= 0 && err.at <= (int64_t)plen);
        CHECK(err.text[0]);
        return 0;
    }
    CHECK(err.kind == IRON_REGEX_OK);
    int64_t most = 2000000 / iron_regex_size(re);
    if (len > most) len = most;
    uint8_t *text = malloc((size_t)len + 1);
    CHECK(text != NULL);
    if (len) memcpy(text, cut + 1, (size_t)len);

    int nslots = 2 * (iron_regex_groups(re) + 1);
    int64_t *slots = malloc((size_t)nslots * sizeof *slots), two[2];
    int64_t *slow = calloc((size_t)nslots, sizeof *slow), *fast = calloc((size_t)nslots, sizeof *fast);
    CHECK(slots != NULL && slow != NULL && fast != NULL);
    int64_t from = len ? data[1] % (len + 1) : 0;
    bool more = iron_regex_search(re, text, len, from, slots, nslots);
    CHECK(iron_regex_search(re, text, len, from, NULL, 0) == more);
    int64_t start = -1, stop = from;
    for (int round = 0; round < 40; round++) {
        if (start < 0) CHECK(iron_regex_search(re, text, len, from, two, 2) == more);
        else CHECK(iron_regex_search_after(re, text, len, start, stop, two, 2) == more);
        if (start < 0) {
            CHECK(iron_regex_search_by(re, IRON_REGEX_SIMULATION, text, len, from, two, 2) == more);
        } else {
            CHECK(iron_regex_search_by(re, IRON_REGEX_SIMULATION, text, len, stop, slow, nslots) ==
                  iron_regex_search(re, text, len, stop, fast, nslots));
            CHECK(slow[0] == fast[0] && memcmp(slow, fast, (size_t)nslots * sizeof *slow) == 0);
        }
        if (!more) break;
        CHECK(two[0] == slots[0] && two[1] == slots[1]);
        CHECK(slots[0] >= stop && slots[1] >= slots[0] && slots[1] <= len);
        if (start >= 0) CHECK(slots[1] > slots[0] || slots[0] > stop);
        if (!bytes) {
            CHECK(boundary(text, len, slots[0]) && boundary(text, len, slots[1]));
            for (int64_t at = slots[0]; at < slots[1];) {
                int n = char_len(text + at, len - at);
                CHECK(n > 0);
                at += n;
            }
        }
        for (int g = 2; g < nslots; g += 2)
            CHECK((slots[g] == -1 && slots[g + 1] == -1) ||
                  (slots[g] >= slots[0] && slots[g + 1] >= slots[g] && slots[g + 1] <= slots[1]));
        start = slots[0];
        stop = slots[1];
        more = iron_regex_search_after(re, text, len, start, stop, slots, nslots);
    }
    free(slots);
    free(slow);
    free(fast);
    free(text);
    iron_regex_free(re);
    return 0;
}

#ifdef IRON_FUZZ_STANDALONE

static uint64_t g_state;
static uint32_t pick(uint32_t n) {
    g_state ^= g_state << 13;
    g_state ^= g_state >> 7;
    g_state ^= g_state << 17;
    return (uint32_t)(g_state >> 20) % n;
}

static const char *const k_pieces[] = {
    "a", "b", "ab", "a", "b", ".", ".*", "x", "0", " ", "\n", "\xC3\xA9", "\xE2\x82\xAC", "(", ")", "(?:", ")", "|", "|",
    "*", "+", "?", "*?", "+?", "??", "{2}", "{1,3}", "{0,2}?", "{2,}", "{30}", "[ab]", "[^a]", "[a-z0-9]", "[^\\w]", "[",
    "]", "^", "$", "\\b", "\\B", "\\A", "\\z", "\\d", "\\w", "\\s", "\\D", "\\W", "\\S", "\\pL", "\\p{Lu}", "\\P{N}",
    "(?i)", "(?m)", "(?s)", "(?x)", "(?i:", "(?m:", "(?<n>", "\\x41", "\\xe9", "\\x{20AC}", "\\", "{", "}", "-", "#",
    "[[:alpha:]]", "\\1", "(?=", "svc-", "ms=[89]", "\\.",
    /* Loops over what can match nothing: the order of their threads. */
    "(?:^|a)+", "(?:a|$)*", "(?:\\b|a|b)+", "(?:\\B|a)*?", "(?:|a)+", "(?m:^|a|\n)+", "(?:a*|b)*", "(?:a?$|b)+",
};
static const char *const k_text[] = {
    "a", "b", "ab", "aab", "x", "0", " ", "\n", "_", "\xC3\xA9", "\xE2\x82\xAC", "\xC3", "\xA9", "\xFF", "\xF0\x9F\x98\x80",
    "A", "B", "svc-", "ms=8", "ms=", ".", "\xE2\x82", "aaaaaaaaaaaaaaaaaaaaaaaa",
};

static size_t put(uint8_t *out, size_t at, size_t cap, const char *piece) {
    size_t n = strlen(piece);
    if (at + n > cap) return at;
    memcpy(out + at, piece, n);
    return at + n;
}

int main(int argc, char **argv) {
    long count = argc > 1 ? atol(argv[1]) : 20000;
    g_state = (argc > 2 ? strtoull(argv[2], NULL, 10) : 1) * 0x9E3779B97F4A7C15u | 1;
    long compiled = 0;
    for (long i = 0; i < count; i++) {
        uint8_t in[8192];
        size_t n = 0;
        in[n++] = (uint8_t)pick(4);
        in[n++] = pick(3) ? 0 : (uint8_t)pick(256);
        for (uint32_t k = 1 + pick(12); k; k--)
            n = put(in, n, 512, k_pieces[pick((uint32_t)(sizeof k_pieces / sizeof *k_pieces))]);
        iron_regex_error err;
        iron_regex *re = iron_regex_new(in + 2, n - 2, in[0] & 1, &err);
        if (re) compiled++;
        iron_regex_free(re);
        in[n++] = 0xFF;
        /* Now and then with long stretches that match little, which the
         * search for a literal passes over. */
        bool sparse = !pick(4);
        for (uint32_t k = pick(40); k; k--) {
            n = put(in, n, sizeof in, k_text[pick((uint32_t)(sizeof k_text / sizeof *k_text))]);
            if (!sparse) continue;
            for (uint32_t fill = pick(300); fill && n < sizeof in; fill--) in[n++] = '~';
        }
        LLVMFuzzerTestOneInput(in, n);
    }
    printf("regex fuzz OK: %ld patterns, %ld compiled\n", count, compiled);
    return 0;
}

#endif /* IRON_FUZZ_STANDALONE */
