/* Private eager JSON record construction. Included by iron_json.c after its
 * scalar decoders and storage helpers. */
#ifndef IRON_JSON_RECORDS_H
#define IRON_JSON_RECORDS_H

static inline size_t json_record_skip_space(const uint8_t *p, size_t n, size_t i) {
    while (i < n) {
        uint8_t c = p[i];
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r')
            break;
        ++i;
        while (n - i >= 8) {
            uint64_t w;
            memcpy(&w, p + i, 8);
            w ^= UINT64_C(0x2020202020202020);
            if (w) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
                w = __builtin_bswap64(w);
#endif
                i += (unsigned)__builtin_ctzll(w) / 8;
                break;
            }
            i += 8;
        }
    }
    return i;
}

/* Count the leading ASCII digits of one checked, little-endian word. */
static inline unsigned json_record_digits(const uint8_t *p) {
    uint64_t w;
    memcpy(&w, p, 8);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    w = __builtin_bswap64(w);
#endif
    w = ((w + UINT64_C(0x4646464646464646)) | (w - UINT64_C(0x3030303030303030))) &
        UINT64_C(0x8080808080808080);
    return w ? (unsigned)__builtin_ctzll(w) / 8 : 8;
}

static const uint64_t json_record_powers[] = {
    1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000,
    UINT64_C(1000000000), UINT64_C(10000000000), UINT64_C(100000000000),
    UINT64_C(1000000000000), UINT64_C(10000000000000), UINT64_C(100000000000000),
    UINT64_C(1000000000000000), UINT64_C(10000000000000000)
};

static inline unsigned json_record_magnitude(const uint8_t *p, uint64_t *mag) {
    unsigned n = json_record_digits(p);
    if (!n)
        return 0;
    *mag = json_magnitude8(p, n);
    if (n < 8)
        return n;
    unsigned tail = json_record_digits(p + 8);
    if (tail)
        *mag = *mag * json_record_powers[tail] + json_magnitude8(p + 8, tail);
    return n + tail;
}

/* Decode a decimal of up to 19 digits without losing its significand.
 * The existing scanner handles long integers, subnormals and range errors. */
static inline bool json_record_short_number(const uint8_t *p, size_t n, size_t *pos, Iron_Json *out) {
    size_t i = *pos;
    bool negative = p[i] == '-';
    i += negative;
    if (n - i < 17)
        return false;
    uint64_t mag;
    unsigned whole = json_record_magnitude(p + i, &mag);
    if (!whole || (whole > 1 && p[i] == '0'))
        return false;
    i += whole;
    unsigned frac = 0;
    bool real = false;
    if (p[i] == '.') {
        real = true;
        if (n - i < 18)
            return false;
        uint64_t part;
        ++i;
        frac = json_record_magnitude(p + i, &part);
        if (!frac || whole + frac > 19)
            return false;
        mag = mag * json_record_powers[frac] + part;
        i += frac;
        if (frac == 16) {
            while (i < n && (unsigned)(p[i] - '0') <= 9) {
                if (whole + frac >= 19)
                    return false;
                mag = mag * 10 + p[i++] - '0';
                ++frac;
            }
        }
        if (i == n)
            return false;
    }
    int exponent = -(int)frac;
    if ((p[i] | 32) == 'e') {
        real = true;
        ++i;
        if (i == n)
            return false;
        bool minus = p[i] == '-';
        if (minus || p[i] == '+')
            ++i;
        if (i == n || (unsigned)(p[i] - '0') > 9)
            return false;
        int e = 0;
        while (i < n && (unsigned)(p[i] - '0') <= 9) {
            if (e > 400)
                return false;
            e = e * 10 + p[i++] - '0';
        }
        exponent += minus ? -e : e;
    }
    if (i == n || (p[i] != ',' && p[i] != '}' && p[i] != ']' && p[i] != ' ' && p[i] != '\t' && p[i] != '\r' &&
                   p[i] != '\n'))
        return false;
    if (!real) {
        out->node.tag = Iron_JsonNode_TAG_Int;
        out->node.data.Int._0 = (int64_t)(negative ? 0 - mag : mag);
    } else if (mag <= (UINT64_C(1) << 53) && exponent >= -22 && exponent <= 22) {
        double v = (double)mag;
        if (exponent < 0)
            v /= json_pow10[-exponent];
        else
            v *= json_pow10[exponent];
        out->node.tag = Iron_JsonNode_TAG_Float;
        out->node.data.Float._0 = negative ? -v : v;
    } else {
        uint64_t bits = Iron_jsonnative_decimal_bits(mag, exponent, negative);
        if (!bits)
            return false;
        out->node.tag = Iron_JsonNode_TAG_Float;
        memcpy(&out->node.data.Float._0, &bits, 8);
    }
    *pos = i;
    return true;
}

enum { JSON_RECORD_NODES = 96 };
typedef struct {
    Iron_JsonObject *object;
    uint16_t next, count;
    uint8_t kind, prefix_length, has_heap_keys;
    const uint8_t *prefix;
    uint64_t first_word, last_word;
} JsonRecordNode;

typedef struct {
    Iron_Optional_Iron_JsonBuildContext_ handle;
    JsonBuilder *state;
    Iron_View_uint8_t data;
    const uint8_t *bytes;
    size_t length;
    unsigned used;
    size_t sample_end;
    JsonRecordNode nodes[JSON_RECORD_NODES];
} JsonRecordLayout;

/* The example is already fully parsed and rooted in its parent. Its keys
 * describe destination sizes and positions, never the new scalar values. */
static bool json_record_learn(JsonRecordLayout *layout, const Iron_Json *value, unsigned level) {
    if (layout->used == JSON_RECORD_NODES || level > 8)
        return false;
    JsonRecordNode *node = &layout->nodes[layout->used++];
    node->kind = (uint8_t)value->node.tag;
    node->count = 0;
    node->prefix_length = 0;
    node->has_heap_keys = 0;
    if (value->node.tag == Iron_JsonNode_TAG_Obj) {
        node->object = value->node.data.Obj._0;
        if (!node->object || node->object->keys.count < 0 || node->object->keys.count > 32 ||
            node->object->keys.count != node->object->values.count)
            return false;
        node->count = (uint16_t)node->object->keys.count;
        for (unsigned j = 0; j < node->count; ++j)
            node->has_heap_keys |= node->object->keys.items[j].heap.flags & 1;
        for (unsigned j = 0; j < node->count; ++j)
            if (!json_record_learn(layout, node->object->values.items + j, level + 1))
                return false;
    } else if (value->node.tag == Iron_JsonNode_TAG_Arr) {
        const Iron___RcList__Json *array = value->node.data.Arr._0;
        if (!array || array->items.count < 0 || array->items.count > 64)
            return false;
        node->count = (uint16_t)array->items.count;
        if (node->count && !json_record_learn(layout, array->items.items, level + 1))
            return false;
    }
    node->next = (uint16_t)layout->used;
    return true;
}

/* Only the bounded, previously parsed example uses this lexical skip. */
static size_t json_record_skip(const uint8_t *s, size_t n, size_t pos) {
    if (pos >= n)
        return n;
    if (s[pos] == '"') {
        size_t close = json_string_close(s, pos, n);
        return close < n ? close + 1 : n;
    }
    if (s[pos] == '{' || s[pos] == '[') {
        int depth = 0;
        for (; pos < n; ++pos) {
            uint8_t c = s[pos];
            if (c == '"') {
                size_t p = json_record_skip(s, n, pos);
                if (p == n)
                    return n;
                pos = p - 1;
                continue;
            }
            if (c == '{' || c == '[')
                ++depth;
            else if ((c == '}' || c == ']') && --depth == 0)
                return pos + 1;
        }
        return n;
    }
    while (pos < n && s[pos] != ',' && s[pos] != '}' && s[pos] != ']' && s[pos] != ' ' && s[pos] != '\t' &&
           s[pos] != '\r' && s[pos] != '\n')
        ++pos;
    return pos;
}
/* Save each checked field's entire prefix: separator, key, colon and trivia.
 * Bounds stop at the next record. Unusual spellings take the grammar path. */
static size_t json_record_learn_prefixes(JsonRecordLayout *layout, JsonRecordNode *node, size_t pos,
                                         unsigned level) {
    const uint8_t *s = layout->bytes;
    size_t n = layout->sample_end;
    if (pos >= n || level > 8)
        return n;
    if (node->kind == Iron_JsonNode_TAG_Obj && s[pos] == '{') {
        JsonRecordNode *child = node + 1;
        for (unsigned j = 0; j < node->count; ++j) {
            size_t base = pos;
            pos = json_record_skip_space(s, n, pos);
            if (pos == n || s[pos++] != (j ? ',' : '{'))
                return n;
            pos = json_record_skip_space(s, n, pos);
            int64_t at = Iron_jsonnative_key_end(layout->data, (int64_t)pos, node->object, j);
            if (at < 0 || (size_t)at >= n)
                return n;
            size_t length = (size_t)at - base;
            if (length <= 128) {
                child->prefix = s + base;
                child->prefix_length = (uint8_t)length;
                child->first_word = 0;
                memcpy(&child->first_word, s + base, length < 8 ? length : 8);
                if (length >= 8)
                    memcpy(&child->last_word, s + base + length - 8, 8);
            }
            pos = json_record_learn_prefixes(layout, child, (size_t)at, level + 1);
            if (pos == n)
                return n;
            child = layout->nodes + child->next;
        }
        if (!node->count)
            ++pos;
        pos = json_record_skip_space(s, n, pos);
        return pos < n && s[pos] == '}' ? pos + 1 : n;
    }
    if (node->kind == Iron_JsonNode_TAG_Arr && s[pos] == '[' && node->count) {
        size_t first = json_record_skip_space(s, n, pos + 1);
        if (first < n && s[first] != ']')
            json_record_learn_prefixes(layout, node + 1, first, level + 1);
    }
    return json_record_skip(s, n, pos);
}

static inline bool json_record_prefix_matches(const uint8_t *s, size_t available,
                                              const JsonRecordNode *child) {
    unsigned len = child->prefix_length;
    if (!len || available < len)
        return false;
    if (len <= 8 && available >= 8) {
        uint64_t u, v = child->first_word;
        memcpy(&u, s, 8);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        return !((u ^ v) >> (8 * (8 - len)));
#else
        return !((u ^ v) << (8 * (8 - len)));
#endif
    }
    if (len >= 8 && len <= 16) {
        uint64_t a, b = child->first_word, c, d = child->last_word;
        memcpy(&a, s, 8);
        memcpy(&c, s + len - 8, 8);
        return !((a ^ b) | (c ^ d));
    }
    return !memcmp(s, child->prefix, len);
}

static inline int64_t json_record_member(JsonRecordLayout *layout, const JsonRecordNode *obj,
                                         const JsonRecordNode *child, unsigned j, size_t p) {
    if (p >= layout->length)
        return -1;
    if (json_record_prefix_matches(layout->bytes + p, layout->length - p, child))
        return (int64_t)(p + child->prefix_length);
    p = json_record_skip_space(layout->bytes, layout->length, p);
    if (p == layout->length || layout->bytes[p++] != (j ? ',' : '{'))
        return -1;
    p = json_record_skip_space(layout->bytes, layout->length, p);
    return p == layout->length ? -1 : Iron_jsonnative_key_end(layout->data, (int64_t)p, obj->object, j);
}

static bool json_record_value(JsonRecordLayout *layout, const JsonRecordNode *node, size_t *position,
                              int64_t depth, Iron_Json *out);

/* Build directly into fresh public key and value lists. Advance the value
 * count after each complete child so a failed match releases exactly its
 * already initialized contents before the ordinary parser retries. */
static bool json_record_object(JsonRecordLayout *layout, const JsonRecordNode *node, size_t *position,
                               int64_t depth, Iron_Json *out) {
    size_t p = *position;
    if (!node || node->kind != Iron_JsonNode_TAG_Obj || p >= layout->length)
        return false;
    if (!node->count) {
        p = json_record_skip_space(layout->bytes, layout->length, p + 1);
        if (p == layout->length || layout->bytes[p] != '}')
            return false;
        Iron_List_Iron_String keys = {0};
        Iron_List_Iron_Json values = {0};
        *out = Iron_jsonnative_own_object(&keys, &values);
        *position = p + 1;
        return true;
    }
    const JsonRecordNode *child = node + 1;
    int64_t first = json_record_member(layout, node, child, 0, p);
    if (first < 0)
        return false;
    const Iron_JsonObject *example = node->object;
    const size_t count = node->count;
    Iron_JsonObject *obj = json_packed_object(&layout->state->page, count);
    obj->values.count = 0;
    memcpy(obj->keys.items, example->keys.items, count * sizeof(Iron_String));
    if (node->has_heap_keys)
        for (size_t j = 0; j < count; ++j)
            if (obj->keys.items[j].heap.flags & 1)
                iron_string_retain(&obj->keys.items[j]);
    p = (size_t)first;
    for (unsigned j = 0;;) {
        if (!json_record_value(layout, child, &p, depth - 1, obj->values.items + j))
            goto bad;
        ++obj->values.count;
        if (++j == count)
            break;
        child = layout->nodes + child->next;
        int64_t next = json_record_member(layout, node, child, j, p);
        if (next < 0)
            goto bad;
        p = (size_t)next;
    }
    p = json_record_skip_space(layout->bytes, layout->length, p);
    if (p == layout->length || layout->bytes[p++] != '}')
        goto bad;
    out->node.tag = Iron_JsonNode_TAG_Obj;
    out->node.data.Obj._0 = obj;
    *position = p;
    return true;
bad:
    iron_rc_release(obj);
    return false;
}

static bool json_record_array(JsonRecordLayout *layout, const JsonRecordNode *node, size_t *position,
                              int64_t depth, Iron_Json *out) {
    if (!node || node->kind != Iron_JsonNode_TAG_Arr)
        return false;
    size_t p = json_record_skip_space(layout->bytes, layout->length, *position + 1);
    if (p >= layout->length)
        return false;
    if (layout->bytes[p] == ']') {
        *out = Iron_jsonnative_empty_array(layout->handle);
        *position = p + 1;
        return true;
    }
    size_t cap = node->count ? node->count : 4;
    void *items;
    Iron___RcList__Json *arr = iron_rc_page_alloc_with_list(
        &layout->state->page, sizeof(*arr), cap * sizeof(Iron_Json), 1, json_drop_array, &items);
    arr->items =
        (Iron_List_Iron_Json){.items = items, .capacity = (int64_t)cap, .storage_align = IRON_LIST_PACKED};
    const JsonRecordNode *child = node->count ? node + 1 : NULL;
    for (;;) {
        Iron_Json *slot = json_slots(&arr->items, 1);
        if (!json_record_value(layout, child, &p, depth - 1, slot)) {
            --arr->items.count;
            break;
        }
        p = json_record_skip_space(layout->bytes, layout->length, p);
        if (p == layout->length)
            break;
        if (layout->bytes[p] == ']') {
            out->node.tag = Iron_JsonNode_TAG_Arr;
            out->node.data.Arr._0 = arr;
            *position = p + 1;
            return true;
        }
        if (layout->bytes[p++] != ',')
            break;
        p = json_record_skip_space(layout->bytes, layout->length, p);
    }
    iron_rc_release(arr);
    return false;
}

static bool json_record_number(JsonRecordLayout *layout, size_t *pos, Iron_Json *out) {
    if (json_record_short_number(layout->bytes, layout->length, pos, out))
        return true;
    JsonScan scan = {.p = layout->bytes, .len = layout->length, .pos = *pos};
    if (!js_number(&scan, out))
        return false;
    *pos = scan.pos;
    return true;
}

static bool json_record_value(JsonRecordLayout *layout, const JsonRecordNode *node, size_t *position,
                              int64_t depth, Iron_Json *out) {
    size_t p = *position;
    const uint8_t *s = layout->bytes;
    size_t n = layout->length;
    if (p >= n)
        return false;
    switch (s[p]) {
    case '{':
        return depth > 0 && json_record_object(layout, node, position, depth, out);
    case '[':
        return depth > 0 && json_record_array(layout, node, position, depth, out);
    case '"': {
        bool ok;
        int64_t at = (int64_t)p;
        out->node.data.Str._0 = Iron_jsonnative_read_string(layout->data, &at, &ok, layout->handle);
        if (!ok)
            return false;
        out->node.tag = Iron_JsonNode_TAG_Str;
        *position = (size_t)at;
        return true;
    }
    case 't':
        if (n - p < 4 || memcmp(s + p, "true", 4))
            return false;
        out->node.tag = Iron_JsonNode_TAG_Bool;
        out->node.data.Bool._0 = true;
        *position = p + 4;
        return true;
    case 'f':
        if (n - p < 5 || memcmp(s + p, "false", 5))
            return false;
        out->node.tag = Iron_JsonNode_TAG_Bool;
        out->node.data.Bool._0 = false;
        *position = p + 5;
        return true;
    case 'n':
        if (n - p < 4 || memcmp(s + p, "null", 4))
            return false;
        out->node.tag = Iron_JsonNode_TAG_Null;
        *position = p + 4;
        return true;
    default:
        return ((unsigned)(s[p] - '0') <= 9 || s[p] == '-') && json_record_number(layout, position, out);
    }
}

/* Once a container establishes a run of records, compile its last example
 * into this bounded stack layout. A layout mismatch, an unsupported nesting
 * shape or unusual punctuation hands the current record back at its first
 * byte. Each accepted record already owns the same mutable cells as Json.parse. */
static int64_t json_record_run(Iron_Optional_Iron_JsonBuildContext_ handle, Iron_View_uint8_t data,
                               int64_t start, int64_t next, int64_t depth, Iron_List_Iron_Json *values,
                               Iron_List_Iron_String *keys, bool *closed) {
    *closed = false;
    JsonBuilder *state = json_builder(handle);
    if (!state || depth < 1 || start < 0 || start >= next || next < 0 || next >= data.len ||
        values->count < 1)
        return next;
    Iron_Json *sample = &values->items[values->count - 1];
    if (sample->node.tag != Iron_JsonNode_TAG_Obj || data.ptr[next] != (keys ? '"' : '{') ||
        values->count < 3)
        return next;
    if (values->items[values->count - 2].node.tag != Iron_JsonNode_TAG_Obj ||
        !values->items[values->count - 2].node.data.Obj._0 || !sample->node.data.Obj._0 ||
        values->items[values->count - 2].node.data.Obj._0->keys.count != sample->node.data.Obj._0->keys.count)
        return next;
    JsonRecordLayout layout;
    layout.handle = handle;
    layout.state = state;
    layout.data = data;
    layout.bytes = data.ptr;
    layout.length = (size_t)data.len;
    layout.used = 0;
    layout.sample_end = (size_t)next;
    if (!json_record_learn(&layout, sample, 0))
        return next;
    if (next - start <= 32768)
        json_record_learn_prefixes(&layout, layout.nodes, (size_t)start, 0);
    size_t pos = (size_t)next, n = (size_t)data.len;
    while (pos < n && data.ptr[pos] == (keys ? '"' : '{')) {
        size_t at = pos;
        Iron_String key = {0};
        if (keys) {
            int64_t k = (int64_t)at;
            bool ok;
            key = Iron_jsonnative_read_string(data, &k, &ok, handle);
            at = json_record_skip_space(data.ptr, n, (size_t)k);
            if (!ok || at >= n || data.ptr[at++] != ':') {
                json_drop_string(&key);
                break;
            }
            at = json_record_skip_space(data.ptr, n, at);
            if (at == n || data.ptr[at] != '{') {
                json_drop_string(&key);
                break;
            }
        }
        Iron_Json value;
        if (!json_record_object(&layout, layout.nodes, &at, depth, &value)) {
            json_drop_string(&key);
            break;
        }
        size_t end = json_record_skip_space(data.ptr, n, at);
        int close = keys ? '}' : ']';
        if (end == n || (data.ptr[end] != ',' && data.ptr[end] != close)) {
            iron_rc_release(value.node.data.Obj._0);
            json_drop_string(&key);
            break;
        }
        if (keys)
            Iron_List_Iron_String_push(keys, key);
        Iron_Json *slot = json_slots(values, 1);
        slot->node.tag = Iron_JsonNode_TAG_Obj;
        slot->node.data.Obj._0 = value.node.data.Obj._0;
        if (data.ptr[end] == close) {
            *closed = true;
            return (int64_t)end + 1;
        }
        pos = json_record_skip_space(data.ptr, n, end + 1);
    }
    return (int64_t)pos;
}

int64_t Iron_jsonnative_array_records(Iron_Optional_Iron_JsonBuildContext_ handle, Iron_View_uint8_t data,
                                      int64_t start, int64_t next, int64_t depth, Iron_List_Iron_Json *values,
                                      bool *closed) {
    return json_record_run(handle, data, start, next, depth, values, NULL, closed);
}

int64_t Iron_jsonnative_object_records(Iron_Optional_Iron_JsonBuildContext_ handle, Iron_View_uint8_t data,
                                       int64_t start, int64_t next, int64_t depth, Iron_JsonObject *object,
                                       bool *closed) {
    if (!object || object->keys.count != object->values.count) {
        *closed = false;
        return next;
    }
    return json_record_run(handle, data, start, next, depth, &object->values, &object->keys, closed);
}

#endif
