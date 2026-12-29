/* iron_json_stream.h -- the native half of JsonStream (json.iron): the walk
 * of iron_json_reader.h over a text that nothing has checked. Included by
 * iron_json.c after it.
 *
 * A token is checked when it becomes the next one, to its last byte, so what
 * `next` names can be read: `end` is the first byte after it, and `number`
 * holds an Int, the bits of a Float, or whether a string has an escape. An
 * opening bracket is checked against the depth limit. The first error ends
 * the walk: the position goes to the end of the text, where every step finds
 * nothing to read. What the error is, the scanner says (JsonStream.finish). */

enum { JS_READING = 0, JS_FAILED = 1, JS_FINISHED = 2 };

/* The first byte from `i` that is not JSON whitespace, or `n`. */
static size_t js_space_long(const uint8_t *p, size_t i, size_t n) {
#ifdef JR_LANES
    while (i < n && n - i >= JR_LANES) {
        JrBlock v = jr_load(p + i);
        JrBlock space = jr_or(jr_or(jr_is(v, ' '), jr_is(v, '\n')), jr_or(jr_is(v, '\r'), jr_is(v, '\t')));
        uint64_t bits = jr_bits(jr_not(space));
        if (bits) return i + jr_lane(bits);
        i += JR_LANES;
    }
#endif
    while (i < n && (p[i] == ' ' || p[i] == '\n' || p[i] == '\r' || p[i] == '\t')) i++;
    return i;
}
static inline size_t js_space(const uint8_t *p, size_t i, size_t n) {
    if (__builtin_expect(i < n && p[i] > 32, 1)) return i;
    return js_space_long(p, i, n);
}

/* Whether p[i..end) is well-formed UTF-8. */
#if defined(__ARM_NEON) && defined(__aarch64__) && !defined(IRON_SIMD_SCALAR)
/* Keiser and Lemire (2021): what is wrong with two bytes in a row is the and
 * of three lookups by their halves, and a third or fourth byte has to be a
 * continuation exactly where a lead byte asks for one. */
static inline uint8x16_t js_utf8_errors(uint8x16_t v, uint8x16_t before) {
    enum { SHORT = 1, LONG = 2, OVER3 = 4, LARGE = 8, SURROGATE = 16, OVER2 = 32, LARGE1000 = 64, OVER4 = 64, TWO = 128,
           CARRY = SHORT | LONG | TWO };
    static const uint8_t first_high[16] = {
        LONG, LONG, LONG, LONG, LONG, LONG, LONG, LONG, TWO, TWO, TWO, TWO,
        SHORT | OVER2, SHORT, SHORT | OVER3 | SURROGATE, SHORT | LARGE | LARGE1000 | OVER4,
    };
    static const uint8_t first_low[16] = {
        CARRY | OVER3 | OVER2 | OVER4, CARRY | OVER2, CARRY, CARRY, CARRY | LARGE,
        CARRY | LARGE | LARGE1000, CARRY | LARGE | LARGE1000, CARRY | LARGE | LARGE1000, CARRY | LARGE | LARGE1000,
        CARRY | LARGE | LARGE1000, CARRY | LARGE | LARGE1000, CARRY | LARGE | LARGE1000, CARRY | LARGE | LARGE1000,
        CARRY | LARGE | LARGE1000 | SURROGATE, CARRY | LARGE | LARGE1000, CARRY | LARGE | LARGE1000,
    };
    static const uint8_t second_high[16] = {
        SHORT, SHORT, SHORT, SHORT, SHORT, SHORT, SHORT, SHORT,
        LONG | OVER2 | TWO | OVER3 | LARGE1000 | OVER4, LONG | OVER2 | TWO | OVER3 | LARGE,
        LONG | OVER2 | TWO | SURROGATE | LARGE, LONG | OVER2 | TWO | SURROGATE | LARGE,
        SHORT, SHORT, SHORT, SHORT,
    };
    uint8x16_t one = vextq_u8(before, v, 15);
    uint8x16_t pair = vandq_u8(vandq_u8(vqtbl1q_u8(vld1q_u8(first_high), vshrq_n_u8(one, 4)),
                                        vqtbl1q_u8(vld1q_u8(first_low), vandq_u8(one, vdupq_n_u8(15)))),
                               vqtbl1q_u8(vld1q_u8(second_high), vshrq_n_u8(v, 4)));
    uint8x16_t third = vqsubq_u8(vextq_u8(before, v, 14), vdupq_n_u8(0xE0 - 0x80));
    uint8x16_t fourth = vqsubq_u8(vextq_u8(before, v, 13), vdupq_n_u8(0xF0 - 0x80));
    return veorq_u8(vandq_u8(vorrq_u8(third, fourth), vdupq_n_u8(0x80)), pair);
}
static __attribute__((noinline)) bool js_utf8(const uint8_t *p, size_t i, size_t end) {
    uint8x16_t before = vdupq_n_u8(0), errors = vdupq_n_u8(0);
    for (; end - i >= 16; i += 16) {
        uint8x16_t v = vld1q_u8(p + i);
        errors = vorrq_u8(errors, js_utf8_errors(v, before));
        before = v;
    }
    /* The rest, and zeros behind it: a sequence that is cut off is short. */
    uint8_t last[16] = {0};
    memcpy(last, p + i, end - i);
    errors = vorrq_u8(errors, js_utf8_errors(vld1q_u8(last), before));
    return vmaxvq_u8(errors) == 0;
}
#else
static __attribute__((noinline)) bool js_utf8(const uint8_t *p, size_t i, size_t end) {
    while (i < end) {
        if (p[i] < 0x80) { i++; continue; }
        int64_t width = Iron_json_utf8_width((Iron_View_uint8_t){(uint8_t *)p, (int64_t)end}, (int64_t)i, (int64_t)end);
        if (width <= 0) return false;
        i += (size_t)width;
    }
    return true;
}
#endif

/* From `i` inside a string: the first quote, backslash or control character,
 * or `n`. `*wide` is set when a byte above 127 was passed. */
static inline size_t js_text_stop(const uint8_t *p, size_t i, size_t n, bool *wide) {
#ifdef JR_LANES
    while (i < n && n - i >= JR_LANES) {
        JrBlock v = jr_load(p + i);
        uint64_t stops = jr_bits(jr_or(jr_or(jr_is(v, '"'), jr_is(v, '\\')), jr_up_to(v, 31)));
        uint64_t high = jr_bits(jr_not(jr_up_to(v, 127)));
        if (stops) {
            if (high & ((stops & (0 - stops)) - 1)) *wide = true;
            return i + jr_lane(stops);
        }
        if (high) *wide = true;
        i += JR_LANES;
        /* A longer string is mostly text: four blocks for one branch. */
        while (n - i >= 4 * JR_LANES) {
            JrBlock a = jr_load(p + i), b = jr_load(p + i + JR_LANES);
            JrBlock c = jr_load(p + i + 2 * JR_LANES), d = jr_load(p + i + 3 * JR_LANES);
            JrBlock quote = jr_or(jr_or(jr_is(a, '"'), jr_is(b, '"')), jr_or(jr_is(c, '"'), jr_is(d, '"')));
            JrBlock slash = jr_or(jr_or(jr_is(a, '\\'), jr_is(b, '\\')), jr_or(jr_is(c, '\\'), jr_is(d, '\\')));
            JrBlock control = jr_or(jr_or(jr_up_to(a, 31), jr_up_to(b, 31)), jr_or(jr_up_to(c, 31), jr_up_to(d, 31)));
            if (jr_bits(jr_or(jr_or(quote, slash), control))) break;
            if (jr_bits(jr_not(jr_up_to(jr_or(jr_or(a, b), jr_or(c, d)), 127)))) *wide = true;
            i += 4 * JR_LANES;
        }
    }
#endif
    while (i < n && p[i] != '"' && p[i] != '\\' && p[i] >= 32) {
        if (p[i] > 127) *wide = true;
        i++;
    }
    return i;
}

/* The string whose text starts at `from` and has a backslash at `i`: where
 * its closing quote is, or `n` when it is not one. */
static __attribute__((noinline)) size_t js_escaped_quote(const uint8_t *p, size_t from, size_t i, size_t n, bool wide) {
    for (;;) {
        if (i >= n || p[i] < 32) return n;
        if (p[i] == '"') break;
        if (n - i < 2) return n;
        switch (p[i + 1]) {
        case '"': case '\\': case '/': case 'b': case 'f': case 'n': case 'r': case 't':
            i += 2;
            break;
        default: {
            int64_t next = (int64_t)i;
            if (Iron_json_escape_scalar((Iron_View_uint8_t){(uint8_t *)p, (int64_t)n}, (int64_t)i, (int64_t)n, &next) < 0)
                return n;
            i = (size_t)next;
        }
        }
        i = js_text_stop(p, i, n, &wide);
    }
    return !wide || js_utf8(p, from, i) ? i : n;
}

/* The string at `i`: the first byte after it, or 0 when it is not one. */
static inline size_t js_string_token(const uint8_t *p, size_t i, size_t n, bool *escaped) {
    bool wide = false;
    size_t from = i + 1, quote = js_text_stop(p, from, n, &wide);
    *escaped = false;
    if (quote >= n) return 0;
    if (p[quote] == '"') return !wide || js_utf8(p, from, quote) ? quote + 1 : 0;
    if (p[quote] != '\\') return 0;
    *escaped = true;
    quote = js_escaped_quote(p, from, quote, n, wide);
    return quote < n ? quote + 1 : 0;
}

/* The number at `i` that js_number_token leaves: any shape, any place. */
static __attribute__((noinline)) size_t js_general_number(const uint8_t *p, size_t i, size_t n, Iron_JsonReader *r) {
    Iron_View_uint8_t data = {(uint8_t *)p, (int64_t)n};
    Iron_JsonNumberToken token = Iron_json_number_token(data, (int64_t)i);
    if (token.kind == Iron_JsonNumberKind_Integer) {
        r->next = IRON_JSON_OP_INT;
        r->number = (int64_t)(token.negative ? 0 - token.magnitude : token.magnitude);
        return (size_t)token.end;
    }
    if (token.kind != Iron_JsonNumberKind_Decimal) return 0;
    uint64_t sign = (uint64_t)token.negative << 63, bits = 0;
    if (!token.discarded_nonzero) {
        if (!token.magnitude) bits = sign;
        else if ((bits = iron_decimal_bits(token.magnitude, token.exponent)) != 0) bits |= sign;
    }
    if (!bits && (token.discarded_nonzero || token.magnitude))
        bits = Iron_jsonnative_slow_decimal_bits((Iron_View_uint8_t){(uint8_t *)p + i, token.end - (int64_t)i});
    if ((bits << 1) >> 53 == 0x7FF) return 0; /* out of range */
    r->next = IRON_JSON_OP_FLOAT;
    memcpy(&r->number, &bits, sizeof bits);
    return (size_t)token.end;
}

/* The number at `i`, read once: its value and kind go to `r`. Gives the first
 * byte after it, or 0 when it is not a number. */
static inline size_t js_number_token(const uint8_t *p, size_t i, size_t n, Iron_JsonReader *r) {
    if (__builtin_expect(n - i > IRON_DECIMAL_WINDOW, 1)) {
        size_t sign = p[i] == '-';
        const uint8_t *q = p + i + sign;
        uint64_t w = iron_decimal_load(q), stops = iron_decimal_stops(w);
        if (__builtin_expect(stops != 0, 1)) {
            unsigned count = (unsigned)__builtin_ctzll(stops) >> 3;
            uint8_t next = q[count];
            if (__builtin_expect(count == 0 || (count > 1 && q[0] == '0'), 0)) return 0;
            if (next == '.') {
                uint64_t bits;
                const uint8_t *stop;
                if (__builtin_expect(iron_decimal_fixed(q, &bits, &stop), 1)) {
                    bits |= (uint64_t)sign << 63;
                    r->next = IRON_JSON_OP_FLOAT;
                    memcpy(&r->number, &bits, sizeof bits);
                    return (size_t)(stop - p);
                }
            } else if ((next | 32) != 'e') {
                int64_t value = (int64_t)iron_decimal_join_first(w, count);
                r->next = IRON_JSON_OP_INT;
                r->number = sign ? -value : value;
                return i + sign + count;
            }
        } else if (q[0] != '0') {
            /* 8 to 15 digits: ids and times are that long. */
            uint64_t more = iron_decimal_load(q + 8), ends = iron_decimal_stops(more);
            if (__builtin_expect(ends != 0, 1)) {
                unsigned count = (unsigned)__builtin_ctzll(ends) >> 3;
                uint8_t next = q[8 + count];
                if (next != '.' && (next | 32) != 'e') {
                    int64_t value = (int64_t)(iron_decimal_join(w) * iron_decimal_pow10[count] +
                                              iron_decimal_join_first(more, count));
                    r->next = IRON_JSON_OP_INT;
                    r->number = sign ? -value : value;
                    return i + sign + 8 + count;
                }
            }
        }
    }
    return js_general_number(p, i, n, r);
}

static __attribute__((noinline, cold)) void js_failed(Iron_JsonStream *s, size_t n) {
    s->state = JS_FAILED;
    s->r.next = IRON_JSON_OP_END;
    s->r.pos = (int64_t)n;
}

/* Makes the value at `i` the next token. */
static inline void js_value(const uint8_t *p, size_t n, size_t i, Iron_JsonStream *s) {
    Iron_JsonReader *r = &s->r;
    size_t end = 0;
    if (i < n) {
        int64_t op = jr_ops[p[i]];
        switch (op) {
        case IRON_JSON_OP_STR: {
            bool escaped;
            end = js_string_token(p, i, n, &escaped);
            r->next = IRON_JSON_OP_STR;
            r->number = escaped;
            break;
        }
        case IRON_JSON_OP_INT:
            end = js_number_token(p, i, n, r);
            break;
        case IRON_JSON_OP_ARR:
        case IRON_JSON_OP_OBJ:
            if (r->known < s->max_depth) end = i + 1;
            r->next = op;
            break;
        case IRON_JSON_OP_FALSE:
            if (n - i >= 5 && memcmp(p + i, "false", 5) == 0) end = i + 5;
            r->next = op;
            break;
        case IRON_JSON_OP_TRUE:
            if (n - i >= 4 && memcmp(p + i, "true", 4) == 0) end = i + 4;
            r->next = op;
            break;
        case IRON_JSON_OP_NULL: /* and every byte that starts no token */
            if (n - i >= 4 && memcmp(p + i, "null", 4) == 0) end = i + 4;
            r->next = op;
            break;
        default: break;
        }
    }
    if (__builtin_expect(!end, 0)) {
        js_failed(s, n);
        return;
    }
    r->pos = (int64_t)i;
    r->end = (int64_t)end;
}

/* Makes the key at `i` the next token. */
static inline void js_key(const uint8_t *p, size_t n, size_t i, Iron_JsonStream *s) {
    bool escaped;
    size_t end = i < n && p[i] == '"' ? js_string_token(p, i, n, &escaped) : 0;
    if (__builtin_expect(!end, 0)) {
        js_failed(s, n);
        return;
    }
    s->r.next = IRON_JSON_OP_KEY;
    s->r.number = escaped;
    s->r.pos = (int64_t)i;
    s->r.end = (int64_t)end;
}

static inline void js_ended(Iron_JsonStream *s, size_t i) {
    s->r.next = IRON_JSON_OP_END;
    s->r.pos = (int64_t)i;
}

/* The value whose text ends at `i` is done: go to the next token. */
static inline void js_after(const uint8_t *p, size_t n, size_t i, Iron_JsonStream *s) {
    i = js_space(p, i, n);
    if (__builtin_expect(s->r.known == 0, 0)) {
        if (i < n) js_failed(s, n);
        else js_ended(s, n);
        return;
    }
    bool object = s->r.containers & 1;
    if (__builtin_expect(i >= n, 0)) {
        js_failed(s, n);
    } else if (p[i] == ',') {
        i = js_space(p, i + 1, n);
        if (object) js_key(p, n, i, s);
        else js_value(p, n, i, s);
    } else if (p[i] == (object ? '}' : ']')) {
        js_ended(s, i);
    } else {
        js_failed(s, n);
    }
}

/* At a key: past it and its colon, to its value. */
static inline void js_after_key(const uint8_t *p, size_t n, Iron_JsonStream *s) {
    size_t i = js_space(p, (size_t)s->r.end, n);
    if (__builtin_expect(i >= n || p[i] != ':', 0)) {
        js_failed(s, n);
        return;
    }
    i++;
    if (i < n && p[i] == ' ') i++;
    js_value(p, n, js_space(p, i, n), s);
}

/* At an opening bracket: into the container. */
static inline void js_enter(const uint8_t *p, size_t n, Iron_JsonStream *s) {
    Iron_JsonReader *r = &s->r;
    bool object = r->next == IRON_JSON_OP_OBJ;
    if (__builtin_expect((r->known & 63) == 0 && r->known > 0, 0)) {
        Iron_List_uint64_t_push(&s->outer, r->containers);
        r->containers = 0;
    }
    r->containers = r->containers << 1 | object;
    r->known++;
    size_t i = js_space(p, (size_t)r->pos + 1, n);
    if (i < n && p[i] == (object ? '}' : ']')) js_ended(s, i);
    else if (object) js_key(p, n, i, s);
    else js_value(p, n, i, s);
}

/* At a closing bracket: past it. */
static inline void js_leave(const uint8_t *p, size_t n, Iron_JsonStream *s) {
    Iron_JsonReader *r = &s->r;
    r->containers >>= 1;
    r->known--;
    if (__builtin_expect((r->known & 63) == 0 && r->known > 0, 0)) r->containers = Iron_List_uint64_t_pop(&s->outer);
    js_after(p, n, (size_t)r->pos + 1, s);
}

/* The text of a stream. `i` is where the next token starts, `n` when there is
 * none: after the document, after an error, and after finish(). */
#define JS_AT(s)                                                                    \
    const Iron_View_uint8_t js_view = iron_string_bytes(&(s)->r.text);              \
    const uint8_t *const p = js_view.ptr;                                           \
    const size_t n = (size_t)js_view.len;                                           \
    const size_t i = (size_t)(s)->r.pos

/* A step with nothing to read. */
static __attribute__((noinline, cold)) void js_nothing(const Iron_JsonStream *s) {
    if (s->state == JS_FINISHED) jw_panic("JsonStream: used after finish()");
}

/* Past the next value and everything in it, all of it checked. Gives where
 * the value ends, or 0 when it is broken or there is none. */
static size_t js_skip(const uint8_t *p, size_t n, Iron_JsonStream *s) {
    Iron_JsonReader *r = &s->r;
    if (r->next == IRON_JSON_OP_KEY) js_after_key(p, n, s);
    if (r->next == IRON_JSON_OP_END) return 0;
    if (r->next != IRON_JSON_OP_ARR && r->next != IRON_JSON_OP_OBJ) {
        size_t end = (size_t)r->end;
        js_after(p, n, end, s);
        return end;
    }
    const int64_t inside = r->known + 1;
    js_enter(p, n, s);
    while (s->state == JS_READING) {
        switch (r->next) {
        case IRON_JSON_OP_KEY: js_after_key(p, n, s); break;
        case IRON_JSON_OP_ARR:
        case IRON_JSON_OP_OBJ: js_enter(p, n, s); break;
        case IRON_JSON_OP_END: {
            bool last = r->known == inside;
            size_t end = (size_t)r->pos + 1;
            js_leave(p, n, s);
            if (last) return end;
            break;
        }
        default: js_after(p, n, (size_t)r->end, s); break;
        }
    }
    return 0;
}

void Iron_jsonnative_stream_start(Iron_JsonStream *s) {
    JS_AT(s);
    js_value(p, n, js_space(p, i, n), s);
}

void Iron_jsonnative_stream_skip(Iron_JsonStream *s) {
    JS_AT(s);
    if (i >= n) js_nothing(s);
    else (void)js_skip(p, n, s);
}

int64_t Iron_jsonnative_stream_value_end(Iron_JsonStream *s) {
    JS_AT(s);
    (void)i;
    return (int64_t)js_skip(p, n, s);
}

static inline bool js_begin(Iron_JsonStream *s, int64_t op) {
    JS_AT(s);
    if (__builtin_expect(i >= n, 0)) {
        js_nothing(s);
        return false;
    }
    if (s->r.next != op) {
        (void)js_skip(p, n, s);
        return false;
    }
    js_enter(p, n, s);
    return true;
}
bool Iron_jsonnative_stream_begin_object(Iron_JsonStream *s) { return js_begin(s, IRON_JSON_OP_OBJ); }
bool Iron_jsonnative_stream_begin_array(Iron_JsonStream *s) { return js_begin(s, IRON_JSON_OP_ARR); }

/* At the end of a container or of the text. */
static inline void js_at_end(const uint8_t *p, size_t i, size_t n, Iron_JsonStream *s) {
    if (i < n) js_leave(p, n, s);
    else js_nothing(s);
}

bool Iron_jsonnative_stream_next_item(Iron_JsonStream *s) {
    if (s->r.next != IRON_JSON_OP_END) return true;
    JS_AT(s);
    js_at_end(p, i, n, s);
    return false;
}

/* The `len` bytes of a checked string at `from`, as a String of its own. */
static inline void js_text(const uint8_t *p, size_t from, size_t len, size_t n, bool escaped, Iron_String *out) {
    if (__builtin_expect(escaped, 0)) {
        jr_escaped_string(out, p + from, len);
        return;
    }
#if defined(JR_LANES) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    if (__builtin_expect(len < IRON_STRING_SSO_MAX && n - from >= 2 * JR_LANES, 1)) {
        JrBlock v = jr_load(p + from);
        uint64_t last = 0, size = len;
        if (len < JR_LANES) {
            v = jr_and(v, jr_load(jr_keep + JR_LANES - len));
        } else {
            memcpy(&last, p + from + JR_LANES, 8);
            last &= (UINT64_C(1) << 8 * (len - JR_LANES)) - 1;
        }
        last |= (uint64_t)IRON_STRING_JSON_PLAIN << 56;
        jr_store(out->sso.data, v);
        memcpy(out->sso.data + JR_LANES, &last, 8);
        memcpy(out->sso.data + JR_LANES + 8, &size, 8);
        return;
    }
#endif
    char *dst;
    jr_alloc(out, len, &dst);
    if (len) memcpy(dst, p + from, len);
    jr_seal(out, len, true);
}

Iron_JsonMaybeText Iron_jsonnative_stream_next_key(Iron_JsonStream *s) {
    JS_AT(s);
    if (__builtin_expect(s->r.next == IRON_JSON_OP_KEY, 1)) {
        Iron_JsonMaybeText out;
        js_text(p, i + 1, (size_t)s->r.end - i - 2, n, s->r.number != 0, &out.value);
        js_after_key(p, n, s);
        out.has_value = true;
        return out;
    }
    if (s->r.next == IRON_JSON_OP_END) js_at_end(p, i, n, s);
    return (Iron_JsonMaybeText){0};
}

Iron_View_uint8_t Iron_jsonnative_stream_key_bytes(Iron_JsonStream *s) {
    JS_AT(s);
    if (__builtin_expect(s->r.next != IRON_JSON_OP_KEY, 0)) {
        js_nothing(s);
        jw_panic("JsonStream: key_bytes() where there is no key (ask next_item() first)");
    }
    Iron_View_uint8_t out = jr_lend(&s->r, p + i + 1, (size_t)s->r.end - i - 2, s->r.number != 0);
    js_after_key(p, n, s);
    return out;
}

Iron_View_uint8_t Iron_jsonnative_stream_string_bytes(Iron_JsonStream *s) {
    JS_AT(s);
    if (__builtin_expect(s->r.next != IRON_JSON_OP_STR, 0)) {
        js_nothing(s);
        jw_panic("JsonStream: string_bytes() where the next value is not a string (ask peek() first)");
    }
    Iron_View_uint8_t out = jr_lend(&s->r, p + i + 1, (size_t)s->r.end - i - 2, s->r.number != 0);
    js_after(p, n, (size_t)s->r.end, s);
    return out;
}

/* A read that asks for another type than the next value has. */
static __attribute__((noinline)) void js_other(Iron_JsonStream *s) { Iron_jsonnative_stream_skip(s); }

static inline bool js_read_string(Iron_JsonStream *s, Iron_String *value) {
    if (__builtin_expect(s->r.next != IRON_JSON_OP_STR, 0)) {
        js_other(s);
        return false;
    }
    JS_AT(s);
    js_text(p, i + 1, (size_t)s->r.end - i - 2, n, s->r.number != 0, value);
    js_after(p, n, (size_t)s->r.end, s);
    return true;
}

Iron_JsonMaybeText Iron_jsonnative_stream_string(Iron_JsonStream *s) {
    Iron_JsonMaybeText out;
    out.has_value = js_read_string(s, &out.value);
    if (!out.has_value) memset(&out, 0, sizeof out);
    return out;
}
Iron_String Iron_jsonnative_stream_string_or(Iron_JsonStream *s, Iron_String fallback) {
    Iron_String value;
    if (js_read_string(s, &value)) return value;
    iron_string_retain(&fallback);
    return fallback;
}

static inline bool js_read_int(Iron_JsonStream *s, int64_t *value) {
    if (__builtin_expect(s->r.next != IRON_JSON_OP_INT, 0)) {
        js_other(s);
        return false;
    }
    *value = s->r.number;
    JS_AT(s);
    (void)i;
    js_after(p, n, (size_t)s->r.end, s);
    return true;
}

static inline bool js_read_float(Iron_JsonStream *s, double *value) {
    if (__builtin_expect(s->r.next == IRON_JSON_OP_FLOAT, 1)) {
        memcpy(value, &s->r.number, sizeof *value);
    } else if (s->r.next == IRON_JSON_OP_INT) {
        *value = jr_int_float(s->r.number);
    } else {
        js_other(s);
        return false;
    }
    JS_AT(s);
    (void)i;
    js_after(p, n, (size_t)s->r.end, s);
    return true;
}

static inline bool js_read_bool(Iron_JsonStream *s, bool *value) {
    if (__builtin_expect(s->r.next != IRON_JSON_OP_TRUE && s->r.next != IRON_JSON_OP_FALSE, 0)) {
        js_other(s);
        return false;
    }
    *value = s->r.next == IRON_JSON_OP_TRUE;
    JS_AT(s);
    (void)i;
    js_after(p, n, (size_t)s->r.end, s);
    return true;
}

Iron_JsonMaybeInt Iron_jsonnative_stream_int(Iron_JsonStream *s) {
    Iron_JsonMaybeInt out = {0};
    int64_t value;
    if (js_read_int(s, &value)) { out.value = value; out.has_value = true; }
    return out;
}
Iron_JsonMaybeFloat Iron_jsonnative_stream_float(Iron_JsonStream *s) {
    Iron_JsonMaybeFloat out = {0};
    out.has_value = js_read_float(s, &out.value);
    return out;
}
Iron_JsonMaybeBool Iron_jsonnative_stream_bool(Iron_JsonStream *s) {
    Iron_JsonMaybeBool out = {0};
    out.has_value = js_read_bool(s, &out.value);
    return out;
}
int64_t Iron_jsonnative_stream_int_or(Iron_JsonStream *s, int64_t fallback) {
    int64_t value;
    return js_read_int(s, &value) ? value : fallback;
}
double Iron_jsonnative_stream_float_or(Iron_JsonStream *s, double fallback) {
    double value;
    return js_read_float(s, &value) ? value : fallback;
}
bool Iron_jsonnative_stream_bool_or(Iron_JsonStream *s, bool fallback) {
    bool value;
    return js_read_bool(s, &value) ? value : fallback;
}

/* Checks what was not read. True when the whole text is a document. */
bool Iron_jsonnative_stream_finish(Iron_JsonStream *s) {
    JS_AT(s);
    if (i >= n) js_nothing(s);
    while (s->state == JS_READING && (size_t)s->r.pos < n) {
        if (s->r.next == IRON_JSON_OP_END) js_leave(p, n, s);
        else (void)js_skip(p, n, s);
    }
    bool good = s->state == JS_READING;
    s->state = JS_FINISHED;
    js_ended(s, n);
    return good;
}

/* The end of a stream's life. */
void Iron_jsonnative_stream_end(int64_t state) {
    if (state != JS_FINISHED)
        jw_panic("JsonStream: a reader ended without finish(), so an error in its text would have gone unnoticed");
}
