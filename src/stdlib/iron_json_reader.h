/* iron_json_reader.h -- the native half of JsonReader (json.iron): one step
 * of a walk over the text of a document. Included by iron_json.c.
 *
 * The text has been checked to be JSON before the first step, so the steps
 * look for the end of a value and not for errors. They still read nothing
 * outside the text, wherever the position is.
 *
 * Between two steps the position is at the first byte of a token: a value,
 * the opening quote of a key, a closing bracket, or the end of the text.
 * Commas, colons and whitespace are passed by the step before. */

#if defined(__ARM_NEON) && defined(__aarch64__) && !defined(IRON_SIMD_SCALAR)
#include <arm_neon.h>
typedef uint8x16_t JrBlock;
#define JR_LANES 16
static inline JrBlock jr_load(const uint8_t *p) { return vld1q_u8(p); }
static inline JrBlock jr_is(JrBlock v, uint8_t c) { return vceqq_u8(v, vdupq_n_u8(c)); }
static inline JrBlock jr_up_to(JrBlock v, uint8_t c) { return vcleq_u8(v, vdupq_n_u8(c)); }
static inline JrBlock jr_or(JrBlock a, JrBlock b) { return vorrq_u8(a, b); }
static inline JrBlock jr_and(JrBlock a, JrBlock b) { return vandq_u8(a, b); }
static inline void jr_store(void *p, JrBlock v) { vst1q_u8((uint8_t *)p, v); }
static inline JrBlock jr_lower(JrBlock v) { return vorrq_u8(v, vdupq_n_u8(32)); }
static inline JrBlock jr_not(JrBlock v) { return vmvnq_u8(v); }
/* Four bits per lane: lanes from the mask are zero, or where to look. */
static inline uint64_t jr_bits(JrBlock m) {
    return vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(m), 4)), 0);
}
static inline unsigned jr_lane(uint64_t bits) { return (unsigned)__builtin_ctzll(bits) >> 2; }
#elif defined(__SSE2__) && !defined(IRON_SIMD_SCALAR)
#include <emmintrin.h>
typedef __m128i JrBlock;
#define JR_LANES 16
static inline JrBlock jr_load(const uint8_t *p) { return _mm_loadu_si128((const __m128i *)p); }
static inline JrBlock jr_is(JrBlock v, uint8_t c) { return _mm_cmpeq_epi8(v, _mm_set1_epi8((char)c)); }
static inline JrBlock jr_up_to(JrBlock v, uint8_t c) {
    return _mm_cmpeq_epi8(_mm_min_epu8(v, _mm_set1_epi8((char)c)), v);
}
static inline JrBlock jr_or(JrBlock a, JrBlock b) { return _mm_or_si128(a, b); }
static inline JrBlock jr_and(JrBlock a, JrBlock b) { return _mm_and_si128(a, b); }
static inline void jr_store(void *p, JrBlock v) { _mm_storeu_si128((__m128i *)p, v); }
static inline JrBlock jr_lower(JrBlock v) { return _mm_or_si128(v, _mm_set1_epi8(32)); }
static inline JrBlock jr_not(JrBlock v) { return _mm_xor_si128(v, _mm_set1_epi8(-1)); }
static inline uint64_t jr_bits(JrBlock m) { return (unsigned)_mm_movemask_epi8(m); }
static inline unsigned jr_lane(uint64_t bits) { return (unsigned)__builtin_ctzll(bits); }
#endif

/* The first byte from `i` that is not whitespace, or `n`. Outside a string
 * a checked document has no byte up to 32 but whitespace. */
static size_t jr_space_long(const uint8_t *p, size_t i, size_t n) {
#ifdef JR_LANES
    while (i < n && n - i >= JR_LANES) {
        uint64_t bits = jr_bits(jr_not(jr_up_to(jr_load(p + i), 32)));
        if (bits) return i + jr_lane(bits);
        i += JR_LANES;
    }
#endif
    while (i < n && p[i] <= 32) i++;
    return i;
}
static inline size_t jr_space(const uint8_t *p, size_t i, size_t n) {
    if (i < n && p[i] > 32) return i;
#ifdef JR_LANES
    if (i < n && n - i >= JR_LANES) {
        uint64_t bits = jr_bits(jr_not(jr_up_to(jr_load(p + i), 32)));
        if (bits) return i + jr_lane(bits);
    }
#endif
    return jr_space_long(p, i, n);
}

/* From `i` inside a string: the first quote or backslash, or `n`. */
static inline size_t jr_text_stop(const uint8_t *p, size_t i, size_t n) {
#ifdef JR_LANES
    while (i < n && n - i >= JR_LANES) {
        JrBlock v = jr_load(p + i);
        uint64_t bits = jr_bits(jr_or(jr_is(v, '"'), jr_is(v, '\\')));
        if (bits) return i + jr_lane(bits);
        i += JR_LANES;
        /* A longer string is mostly text: four blocks for one branch. */
        while (n - i >= 4 * JR_LANES) {
            JrBlock a = jr_load(p + i), b = jr_load(p + i + JR_LANES);
            JrBlock c = jr_load(p + i + 2 * JR_LANES), d = jr_load(p + i + 3 * JR_LANES);
            JrBlock quote = jr_or(jr_or(jr_is(a, '"'), jr_is(b, '"')), jr_or(jr_is(c, '"'), jr_is(d, '"')));
            JrBlock slash = jr_or(jr_or(jr_is(a, '\\'), jr_is(b, '\\')), jr_or(jr_is(c, '\\'), jr_is(d, '\\')));
            if (jr_bits(jr_or(quote, slash))) break;
            i += 4 * JR_LANES;
        }
    }
#endif
    while (i < n && p[i] != '"' && p[i] != '\\') i++;
    return i;
}

/* The closing quote of the string whose text starts at `i`, or `n`.
 * `*escaped` tells whether a backslash was passed. */
static inline size_t jr_quote(const uint8_t *p, size_t i, size_t n, bool *escaped) {
    *escaped = false;
    for (;;) {
        i = jr_text_stop(p, i, n);
        if (i >= n || p[i] == '"') return i;
        *escaped = true;
        i = n - i > 2 ? i + 2 : n;
    }
}

static inline size_t jr_string_end(const uint8_t *p, size_t i, size_t n) {
    bool escaped;
    size_t quote = jr_quote(p, i + 1, n, &escaped);
    return quote < n ? quote + 1 : n;
}

/* The end of the number or literal at `i`. */
static inline size_t jr_atom_end(const uint8_t *p, size_t i, size_t n) {
#ifdef JR_LANES
    while (i < n && n - i >= JR_LANES) {
        JrBlock v = jr_load(p + i);
        JrBlock stop = jr_or(jr_or(jr_up_to(v, 32), jr_is(v, ',')), jr_is(jr_lower(v), '}'));
        uint64_t bits = jr_bits(stop);
        if (bits) return i + jr_lane(bits);
        i += JR_LANES;
    }
#endif
    while (i < n && p[i] > 32 && p[i] != ',' && (p[i] | 32) != '}') i++;
    return i;
}

/* The end of the array or object that opens at `i`. */
static size_t jr_container_end(const uint8_t *p, size_t i, size_t n) {
    size_t depth = 0;
    while (i < n) {
#ifdef JR_LANES
        if (n - i >= JR_LANES) {
            JrBlock v = jr_load(p + i), w = jr_lower(v);
            uint64_t bits = jr_bits(jr_or(jr_is(v, '"'), jr_or(jr_is(w, '{'), jr_is(w, '}'))));
            if (!bits) { i += JR_LANES; continue; }
            i += jr_lane(bits);
        }
#endif
        uint8_t c = p[i];
        if (c == '"') { i = jr_string_end(p, i, n); continue; }
        i++;
        if ((c | 32) == '{') depth++;
        else if ((c | 32) == '}' && --depth == 0) return i;
    }
    return n;
}

/* Whether the string at `i` is a key: only a colon can tell it from an
 * element of an array when the enclosing container is not known. */
static bool jr_key_at(const uint8_t *p, size_t i, size_t n) {
    if (i >= n || p[i] != '"') return false;
    size_t end = jr_space(p, jr_string_end(p, i, n), n);
    return end < n && p[end] == ':';
}

/* A number that is not a plain integer of up to 18 digits. */
static bool jr_long_integer(const uint8_t *p, size_t n, int64_t *value, size_t *end) {
    size_t i = 0;
    bool negative = p[0] == '-';
    uint64_t v = 0;
    if (negative) i++;
    size_t first = i;
    for (; i < n && p[i] >= '0' && p[i] <= '9'; i++) {
        if (i - first >= 19) return false;
        v = v * 10 + (uint64_t)(p[i] - '0');
    }
    if (i < n && (p[i] == '.' || (p[i] | 32) == 'e')) return false;
    if (v > (uint64_t)INT64_MAX + negative) return false;
    *value = (int64_t)(negative ? 0 - v : v);
    *end = i;
    return true;
}

/* The integer at `p`, `n` bytes before the end of the text. False when the
 * number is a Float. */
static inline bool jr_integer(const uint8_t *p, size_t n, int64_t *value, size_t *end) {
    if (n >= 10) {
        size_t sign = p[0] == '-';
        uint64_t w = iron_decimal_load(p + sign);
        uint64_t stops = iron_decimal_stops(w);
        if (stops) {
            unsigned count = (unsigned)__builtin_ctzll(stops) >> 3;
            uint8_t next = p[sign + count];
            if (next == '.' || (next | 32) == 'e') return false;
            int64_t v = (int64_t)iron_decimal_join_first(w, count);
            *value = sign ? -v : v;
            *end = sign + count;
            return true;
        }
    }
    return jr_long_integer(p, n, value, end);
}

/* What a token is by its first byte; jr_go() looks further at a number. */
#define JR_INT_ IRON_JSON_OP_INT
static const uint8_t jr_ops[256] = {
    ['"'] = IRON_JSON_OP_STR,   ['{'] = IRON_JSON_OP_OBJ,  ['['] = IRON_JSON_OP_ARR,
    ['}'] = IRON_JSON_OP_END,   [']'] = IRON_JSON_OP_END,  ['n'] = IRON_JSON_OP_NULL,
    ['t'] = IRON_JSON_OP_TRUE,  ['f'] = IRON_JSON_OP_FALSE,
    ['-'] = JR_INT_, ['0'] = JR_INT_, ['1'] = JR_INT_, ['2'] = JR_INT_, ['3'] = JR_INT_, ['4'] = JR_INT_,
    ['5'] = JR_INT_, ['6'] = JR_INT_, ['7'] = JR_INT_, ['8'] = JR_INT_, ['9'] = JR_INT_,
};
#undef JR_INT_

/* Makes the token at `i` the next one. An Int is read here, once: `number`
 * and `end` hold what a read of it gives and where it goes on. */
static inline void jr_go(const uint8_t *p, size_t n, size_t i, bool key, Iron_JsonReader *r) {
    int64_t next = IRON_JSON_OP_END;
    if (i < n) {
        next = key && p[i] == '"' ? IRON_JSON_OP_KEY : jr_ops[p[i]];
        if (next == IRON_JSON_OP_INT) {
            size_t length;
            if (jr_integer(p + i, n - i, &r->number, &length)) r->end = (int64_t)(i + length);
            else next = IRON_JSON_OP_FLOAT;
        }
    }
    r->next = next;
    r->pos = (int64_t)i;
}

/* The value that ended at `i` is done: go to the next token. */
static inline void jr_after(const uint8_t *p, size_t n, size_t i, Iron_JsonReader *r) {
    bool key = false;
    i = jr_space(p, i, n);
    if (i < n && p[i] == ',') {
        i = jr_space(p, i + 1, n);
        if (__builtin_expect(!r->known, 0)) {
            r->containers = jr_key_at(p, i, n);
            r->known = 1;
        }
        key = r->containers & 1;
    }
    jr_go(p, n, i, key, r);
}

/* Past the key whose closing quote is at `quote`: to its value. */
static inline void jr_after_key(const uint8_t *p, size_t n, size_t quote, Iron_JsonReader *r) {
    /* Nearly always `":` and the value, or one space between. */
    size_t i;
    if (n - quote > 3 && p[quote + 1] == ':' && p[i = quote + 2 + (p[quote + 2] == ' ')] > 32) {
        jr_go(p, n, i, false, r);
        return;
    }
    i = jr_space(p, quote + 1, n);
    jr_go(p, n, i < n ? jr_space(p, i + 1, n) : n, false, r);
}

/* The text and the position of a reader; the position is inside the text. */
#define JR_AT(r)                                                                    \
    const Iron_View_uint8_t jr_view = iron_string_bytes(&(r)->text);                \
    const uint8_t *const p = jr_view.ptr;                                           \
    const size_t n = (size_t)jr_view.len;                                           \
    size_t i = (r)->pos < 0 || (size_t)(r)->pos > n ? n : (size_t)(r)->pos

/* An Int as the nearest Float, whatever the rounding mode is. */
static inline double jr_int_float(int64_t integer) {
    if (integer >= -(INT64_C(1) << 53) && integer <= INT64_C(1) << 53) return (double)integer;
    uint64_t magnitude = integer < 0 ? 0 - (uint64_t)integer : (uint64_t)integer;
    uint64_t bits = iron_decimal_bits(magnitude, 0) | (uint64_t)(integer < 0) << 63;
    double value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

/* The number at `p`, not an Int, read the general way. */
static double jr_general_float(const uint8_t *p, size_t n, size_t *end) {
    Iron_View_uint8_t data = {(uint8_t *)p, (int64_t)n};
    Iron_JsonNumberToken token = Iron_json_number_token(data, 0);
    *end = (size_t)token.end;
    uint64_t bits = 0;
    if (!token.discarded_nonzero) {
        if (!token.magnitude) return token.negative ? -0.0 : 0.0;
        bits = iron_decimal_bits(token.magnitude, token.exponent);
        if (bits) bits |= (uint64_t)token.negative << 63;
    }
    if (!bits) bits = Iron_jsonnative_slow_decimal_bits((Iron_View_uint8_t){data.ptr, token.end});
    double value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

/* A window of zeros after a window of ones: loaded `k` bytes before the
 * middle it keeps the first `k` lanes. */
static const uint8_t jr_keep[32] = {
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
};

/* The text of a checked string with escapes, `len` bytes at `src`, written to
 * `dst`, which has room for as many: an escape is never shorter than what it
 * stands for. Gives the length. */
static size_t jr_unescape(const uint8_t *src, size_t len, char *dst, bool *plain) {
    size_t i = 0, out = 0;
    for (;;) {
        size_t stop = jr_text_stop(src, i, len);
        size_t run = stop - i;
        if (run <= 16 && len - i >= 16) memcpy(dst + out, src + i, 16);
        else memcpy(dst + out, src + i, run);
        out += run;
        if (stop + 1 >= len) return out;
        i = stop + 2;
        uint8_t c = src[stop + 1];
        switch (c) {
        case 'n': c = '\n'; *plain = false; break;
        case 't': c = '\t'; *plain = false; break;
        case 'r': c = '\r'; *plain = false; break;
        case 'b': c = '\b'; *plain = false; break;
        case 'f': c = '\f'; *plain = false; break;
        case 'u': {
            int64_t next = (int64_t)stop;
            int64_t cp = Iron_json_escape_scalar((Iron_View_uint8_t){(uint8_t *)src, (int64_t)len},
                                                 (int64_t)stop, (int64_t)len, &next);
            if (cp < 0) return out; /* not in a checked string */
            if (cp < 32 || cp == '"' || cp == '\\') *plain = false;
            out += js_put_utf8(dst + out, (unsigned)cp);
            i = (size_t)next;
            continue;
        }
        case '/': break;
        default: *plain = false; break; /* '"' and '\\' */
        }
        dst[out++] = (char)c;
    }
}

/* What a String made from a checked document knows: valid UTF-8, and
 * whether no byte of it needs an escape in JSON. */
static inline void jr_seal(Iron_String *out, size_t len, bool plain) {
    if (len > IRON_STRING_SSO_MAX) out->heap.codepoint_count = IRON_STRING_COUNT_UNKNOWN;
    if (len != IRON_STRING_SSO_MAX) out->heap.flags |= plain ? IRON_STRING_JSON_PLAIN : IRON_STRING_JSON_UTF8;
}

static inline void jr_alloc(Iron_String *out, size_t len, char **dst) {
    iron_string_alloc_paged(out, len, dst,
                            len > IRON_STRING_SSO_MAX && len <= 2048 ? json_short_page(JSON_TEXT_CLASS) : NULL);
}

static __attribute__((noinline)) void jr_escaped_string(Iron_String *out, const uint8_t *src, size_t len) {
    char small[256], *text = small;
    if (len > sizeof small) {
        text = (char *)iron_mem_alloc(len);
        if (!text) iron_oom_abort("JsonReader string");
    }
    bool plain = true;
    size_t size = jr_unescape(src, len, text, &plain);
    char *dst;
    jr_alloc(out, size, &dst);
    memcpy(dst, text, size);
    jr_seal(out, size, plain);
    if (text != small) iron_mem_free(text);
}

static __attribute__((noinline)) size_t jr_long_text(const uint8_t *p, size_t i, size_t n, Iron_String *out) {
    bool escaped;
    size_t quote = jr_quote(p, i, n, &escaped), len = quote - i;
    if (escaped) {
        jr_escaped_string(out, p + i, len);
        return quote;
    }
    char *dst;
    jr_alloc(out, len, &dst);
    if (len) memcpy(dst, p + i, len);
    jr_seal(out, len, true);
    return quote;
}

/* The string whose text starts at `i`, as a String of its own in `*out`;
 * gives where its closing quote is. */
static inline size_t jr_text(const uint8_t *p, size_t i, size_t n, Iron_String *out) {
#if defined(JR_LANES) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    if (n - i >= 2 * JR_LANES) {
        /* Up to 23 bytes are kept in the String itself. */
        JrBlock v = jr_load(p + i);
        uint64_t bits = jr_bits(jr_or(jr_is(v, '"'), jr_is(v, '\\')));
        uint64_t last = 0;
        size_t len;
        if (bits) {
            len = jr_lane(bits);
            v = jr_and(v, jr_load(jr_keep + JR_LANES - len));
        } else {
            JrBlock w = jr_load(p + i + JR_LANES);
            bits = jr_bits(jr_or(jr_is(w, '"'), jr_is(w, '\\')));
            if (!bits) return jr_long_text(p, i, n, out);
            len = JR_LANES + jr_lane(bits);
            if (len >= IRON_STRING_SSO_MAX) return jr_long_text(p, i, n, out);
            memcpy(&last, p + i + JR_LANES, 8);
            last &= (UINT64_C(1) << 8 * (len - JR_LANES)) - 1;
        }
        if (p[i + len] != '"') return jr_long_text(p, i, n, out);
        last |= (uint64_t)IRON_STRING_JSON_PLAIN << 56;
        jr_store(out->sso.data, v);
        memcpy(out->sso.data + JR_LANES, &last, 8);
        last = len;
        memcpy(out->sso.data + JR_LANES + 8, &last, 8); /* the length, and zeros behind it */
        return i + len;
    }
#endif
    return jr_long_text(p, i, n, out);
}

Iron_String Iron_jsonnative_checked_string(Iron_View_uint8_t bytes, bool plain) {
    size_t len = (size_t)bytes.len;
    Iron_String out = {0};
    if (len <= IRON_STRING_SSO_MAX) {
        /* Two copies that overlap, so that none has a length to look at. */
        char *dst = out.sso.data;
        if (len >= 16) {
            memcpy(dst, bytes.ptr, 16);
            memcpy(dst + len - 8, bytes.ptr + len - 8, 8);
        } else if (len >= 8) {
            memcpy(dst, bytes.ptr, 8);
            memcpy(dst + len - 8, bytes.ptr + len - 8, 8);
        } else if (len >= 4) {
            memcpy(dst, bytes.ptr, 4);
            memcpy(dst + len - 4, bytes.ptr + len - 4, 4);
        } else {
            for (size_t i = 0; i < len; i++) dst[i] = (char)bytes.ptr[i];
        }
        out.sso.len = (uint8_t)len;
    } else {
        char *dst;
        jr_alloc(&out, len, &dst);
        memcpy(dst, bytes.ptr, len);
    }
    jr_seal(&out, len, plain);
    return out;
}

void Iron_jsonnative_reader_start(Iron_JsonReader *r) {
    JR_AT(r);
    jr_go(p, n, jr_space(p, i, n), false, r);
}

/* Past the next value, with everything nested in it, or past a key and its
 * value. Stays at the end of an array, an object or the text. */
void Iron_jsonnative_reader_skip(Iron_JsonReader *r) {
    JR_AT(r);
    if (i >= n) return;
    if (r->next == IRON_JSON_OP_KEY) {
        i = jr_space(p, jr_string_end(p, i, n), n);
        i = i < n ? jr_space(p, i + 1, n) : n;
        if (i >= n) return;
    }
    uint8_t c = p[i];
    if (c == '"') i = jr_string_end(p, i, n);
    else if ((c | 32) == '{') i = jr_container_end(p, i, n);
    else if ((c | 32) == '}') return;
    else i = r->next == IRON_JSON_OP_INT ? (size_t)r->end : jr_atom_end(p, i, n);
    jr_after(p, n, i, r);
}

static inline bool jr_enter(Iron_JsonReader *r, uint8_t bracket) {
    JR_AT(r);
    if (i >= n || p[i] != bracket) {
        Iron_jsonnative_reader_skip(r);
        return false;
    }
    r->containers = r->containers << 1 | (bracket == '{');
    if (r->known < 64) r->known++;
    jr_go(p, n, jr_space(p, i + 1, n), bracket == '{', r);
    return true;
}

bool Iron_jsonnative_reader_begin_object(Iron_JsonReader *r) { return jr_enter(r, '{'); }
bool Iron_jsonnative_reader_begin_array(Iron_JsonReader *r) { return jr_enter(r, '['); }

/* At a closing bracket: past it. */
static inline void jr_leave(const uint8_t *p, size_t n, size_t i, Iron_JsonReader *r) {
    r->containers >>= 1;
    if (r->known) r->known--;
    jr_after(p, n, i + 1, r);
}

bool Iron_jsonnative_reader_next_item(Iron_JsonReader *r) {
    JR_AT(r);
    if (i >= n) return false;
    if ((p[i] | 32) != '}') return true;
    jr_leave(p, n, i, r);
    return false;
}

Iron_JsonMaybeText Iron_jsonnative_reader_next_key(Iron_JsonReader *r) {
    JR_AT(r);
    if (i < n && r->next == IRON_JSON_OP_KEY) {
        Iron_JsonMaybeText out;
        jr_after_key(p, n, jr_text(p, i + 1, n, &out.value), r);
        out.has_value = true;
        return out;
    }
    if (i < n && (p[i] | 32) == '}') jr_leave(p, n, i, r);
    return (Iron_JsonMaybeText){0};
}

static inline bool jr_read_string(Iron_JsonReader *r, Iron_String *value) {
    JR_AT(r);
    if (i < n && r->next == IRON_JSON_OP_STR) {
        jr_after(p, n, jr_text(p, i + 1, n, value) + 1, r);
        return true;
    }
    Iron_jsonnative_reader_skip(r);
    return false;
}

Iron_JsonMaybeText Iron_jsonnative_reader_string(Iron_JsonReader *r) {
    Iron_JsonMaybeText out;
    out.has_value = jr_read_string(r, &out.value);
    if (!out.has_value) memset(&out, 0, sizeof out);
    return out;
}
Iron_String Iron_jsonnative_reader_string_or(Iron_JsonReader *r, Iron_String fallback) {
    Iron_String value;
    if (jr_read_string(r, &value)) return value;
    iron_string_retain(&fallback);
    return fallback;
}

static inline bool jr_read_int(Iron_JsonReader *r, int64_t *value) {
    JR_AT(r);
    if (r->next == IRON_JSON_OP_INT && i < n) {
        *value = r->number;
        jr_after(p, n, (size_t)r->end, r);
        return true;
    }
    Iron_jsonnative_reader_skip(r);
    return false;
}

static inline bool jr_read_float(Iron_JsonReader *r, double *value) {
    JR_AT(r);
    if (r->next == IRON_JSON_OP_INT && i < n) {
        *value = jr_int_float(r->number);
        jr_after(p, n, (size_t)r->end, r);
        return true;
    }
    if (r->next != IRON_JSON_OP_FLOAT || i >= n) {
        Iron_jsonnative_reader_skip(r);
        return false;
    }
    size_t sign = p[i] == '-', end;
    uint64_t bits;
    const uint8_t *stop;
    if (n - i > IRON_DECIMAL_WINDOW && iron_decimal_fixed(p + i + sign, &bits, &stop)) {
        bits |= (uint64_t)sign << 63;
        memcpy(value, &bits, sizeof *value);
        end = (size_t)(stop - p);
    } else {
        *value = jr_general_float(p + i, n - i, &end);
        end += i;
    }
    jr_after(p, n, end, r);
    return true;
}

static inline bool jr_read_bool(Iron_JsonReader *r, bool *value) {
    JR_AT(r);
    bool is_bool = i < n && (p[i] == 't' || p[i] == 'f');
    if (is_bool) {
        *value = p[i] == 't';
        jr_after(p, n, i + (*value ? 4 : 5), r);
    } else {
        Iron_jsonnative_reader_skip(r);
    }
    return is_bool;
}

Iron_JsonMaybeInt Iron_jsonnative_reader_int(Iron_JsonReader *r) {
    Iron_JsonMaybeInt out = {0};
    out.has_value = jr_read_int(r, &out.value);
    if (!out.has_value) out.value = 0;
    return out;
}
Iron_JsonMaybeFloat Iron_jsonnative_reader_float(Iron_JsonReader *r) {
    Iron_JsonMaybeFloat out = {0};
    out.has_value = jr_read_float(r, &out.value);
    return out;
}
Iron_JsonMaybeBool Iron_jsonnative_reader_bool(Iron_JsonReader *r) {
    Iron_JsonMaybeBool out = {0};
    out.has_value = jr_read_bool(r, &out.value);
    return out;
}
int64_t Iron_jsonnative_reader_int_or(Iron_JsonReader *r, int64_t fallback) {
    int64_t value;
    return jr_read_int(r, &value) ? value : fallback;
}
double Iron_jsonnative_reader_float_or(Iron_JsonReader *r, double fallback) {
    double value;
    return jr_read_float(r, &value) ? value : fallback;
}
bool Iron_jsonnative_reader_bool_or(Iron_JsonReader *r, bool fallback) {
    bool value;
    return jr_read_bool(r, &value) ? value : fallback;
}

/* The `len` bytes at `src` of a checked string, lent: where they are, or
 * decoded into the reader. */
static inline Iron_View_uint8_t jr_lend(Iron_JsonReader *r, const uint8_t *src, size_t len, bool escaped) {
    if (__builtin_expect(escaped, 0)) {
        iron_string_release(&r->decoded);
        jr_escaped_string(&r->decoded, src, len);
        return iron_string_bytes(&r->decoded);
    }
    return (Iron_View_uint8_t){(uint8_t *)src, (int64_t)len};
}

Iron_View_uint8_t Iron_jsonnative_reader_key_bytes(Iron_JsonReader *r) {
    JR_AT(r);
    if (__builtin_expect(r->next != IRON_JSON_OP_KEY || i >= n, 0))
        jw_panic("JsonReader: key_bytes() where there is no key (ask next_item() first)");
    bool escaped;
    size_t quote = jr_quote(p, i + 1, n, &escaped);
    Iron_View_uint8_t out = jr_lend(r, p + i + 1, quote - i - 1, escaped);
    jr_after_key(p, n, quote, r);
    return out;
}

Iron_View_uint8_t Iron_jsonnative_reader_string_bytes(Iron_JsonReader *r) {
    JR_AT(r);
    if (__builtin_expect(r->next != IRON_JSON_OP_STR || i >= n, 0))
        jw_panic("JsonReader: string_bytes() where the next value is not a string (ask peek() first)");
    bool escaped;
    size_t quote = jr_quote(p, i + 1, n, &escaped);
    Iron_View_uint8_t out = jr_lend(r, p + i + 1, quote - i - 1, escaped);
    jr_after(p, n, quote + 1, r);
    return out;
}
