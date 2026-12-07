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
    /* On this range a nonzero significand gives a normal binary64 result.
     * The one-multiply kernel declines a possible carry from the lower power
     * limb, which the general converter below resolves exactly. */
    if (real && mag && exponent >= -18 && exponent <= -5) {
        uint64_t bits = Iron_json_row_normal_bits(mag, json_pow5_128[342 + exponent][0],
                                                 json_normal_exponent_word(exponent, negative));
        if (bits) {
            out->node.tag = Iron_JsonNode_TAG_Float;
            memcpy(&out->node.data.Float._0, &bits, sizeof(bits));
            *pos = i;
            return true;
        }
    }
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

enum { JSON_RECORD_NODES = 96, JSON_RECORD_TILE_LIMIT = 16 };
_Static_assert(JSON_RECORD_NODES <= UINT8_MAX, "record node indices must fit in one byte");
typedef struct {
    Iron_JsonObject *object;
    struct JsonFlatTile *flat_tile;
    uint8_t next, count, depth, kind, prefix_length;
    bool has_heap_keys : 1, repeated_text : 1;
    uint8_t group_id;
    const uint8_t *prefix;
    uint64_t first_word, last_word;
} JsonRecordNode;

typedef struct {
    const Iron_JsonObject *object;
    const JsonRecordNode *shape;
    const uint8_t *raw;
    uint32_t length, hash;
} JsonRecordSpelling;
typedef struct {
    IronRcPayloadCursor allocation;
    JsonRecordSpelling *recent;
    /* Publish these borrowed object pointers only when the parent list owns
     * the complete record. A failed partial parse never enters the table. */
    JsonRecordSpelling pending[8];
    unsigned pending_count;
    Iron_Optional_Iron_JsonBuildContext_ handle;
    JsonBuilder *state;
    Iron_View_uint8_t data;
    const uint8_t *bytes;
    size_t length;
    unsigned used;
    size_t sample_end;
    unsigned tile_count, group_count;
    struct JsonRecordGroups *groups[JSON_RECORD_TILE_LIMIT];
    size_t tile_image_bytes;
    struct JsonFlatTile *tiles[JSON_RECORD_TILE_LIMIT];
    JsonRecordNode nodes[JSON_RECORD_NODES];
} JsonRecordLayout;

/* The example is already fully parsed and rooted in its parent. Its keys
 * describe destination sizes and positions, never the new scalar values. */
static bool json_record_learn(JsonRecordLayout *layout, const Iron_Json *value, unsigned level) {
    if (layout->used == JSON_RECORD_NODES || level > 8)
        return false;
    JsonRecordNode *node = &layout->nodes[layout->used++];
    *node = (JsonRecordNode){.kind = (uint8_t)value->node.tag, .depth = (uint8_t)level};
    if (value->node.tag == Iron_JsonNode_TAG_Obj) {
        node->object = value->node.data.Obj._0;
        if (!node->object || node->object->keys.count < 0 || node->object->keys.count > 32 ||
            node->object->keys.count != node->object->values.count)
            return false;
        node->count = (uint8_t)node->object->keys.count;
        if (layout->state->text_hits >= 2) {
            bool flat = true, large = false;
            for (unsigned j = 0; j < node->count; ++j) {
                const Iron_JsonNode *v = &node->object->values.items[j].node;
                if (v->tag > Iron_JsonNode_TAG_Str)
                    flat = false;
                if (v->tag == Iron_JsonNode_TAG_Str && (v->data.Str._0.heap.flags & 1) &&
                    v->data.Str._0.heap.byte_length >= 128)
                    large = true;
            }
            node->repeated_text = flat && large;
        }

        for (unsigned j = 0; j < node->count; ++j)
            node->has_heap_keys |= node->object->keys.items[j].heap.flags & 1;
        for (unsigned j = 0; j < node->count; ++j)
            if (!json_record_learn(layout, node->object->values.items + j, level + 1))
                return false;
    } else if (value->node.tag == Iron_JsonNode_TAG_Arr) {
        const Iron___RcList__Json *array = value->node.data.Arr._0;
        if (!array || array->items.count < 0 || array->items.count > 64)
            return false;
        node->count = (uint8_t)array->items.count;
        if (node->count && !json_record_learn(layout, array->items.items, level + 1))
            return false;
    }
    node->next = (uint8_t)layout->used;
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
#include "iron_json_flat_records.h"
#include "iron_json_nested_records.h"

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
        if (first < n && s[first] != ']') {
            size_t end = json_record_learn_prefixes(layout, node + 1, first, level + 1);
            if (end < n) {
                json_record_learn_tile(layout, node + 1, first, end);
                json_learn_groups(layout, node + 1, first);
            }
        }
    }
    return json_record_skip(s, n, pos);
}

static inline bool json_record_match_bytes(const uint8_t *s, size_t available, const uint8_t *expected,
                                           unsigned len, uint64_t first, uint64_t last) {
    if (!len || available < len)
        return false;
    if (len <= 8 && available >= 8) {
        uint64_t u, v = first;
        memcpy(&u, s, 8);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        return !((u ^ v) >> (8 * (8 - len)));
#else
        return !((u ^ v) << (8 * (8 - len)));
#endif
    }
    if (len >= 8 && len <= 16) {
        uint64_t a, b = first, c, d = last;
        memcpy(&a, s, 8);
        memcpy(&c, s + len - 8, 8);
        return !((a ^ b) | (c ^ d));
    }
    return !memcmp(s, expected, len);
}

static inline int64_t json_record_member(JsonRecordLayout *layout, const JsonRecordNode *obj,
                                         const JsonRecordNode *child, unsigned j, size_t p) {
    if (p >= layout->length)
        return -1;
    if (json_record_match_bytes(layout->bytes + p, layout->length - p, child->prefix,
                                child->prefix_length, child->first_word, child->last_word))
        return (int64_t)(p + child->prefix_length);
    p = json_record_skip_space(layout->bytes, layout->length, p);
    if (p == layout->length || layout->bytes[p++] != (j ? ',' : '{'))
        return -1;
    p = json_record_skip_space(layout->bytes, layout->length, p);
    return p == layout->length ? -1 : Iron_jsonnative_key_end(layout->data, (int64_t)p, obj->object, j);
}

static bool json_record_value(JsonRecordLayout *layout, const JsonRecordNode *node, size_t *position,
                              int64_t depth, Iron_Json *out);

enum { JSON_RECORD_SPELLINGS = 1024, JSON_RECORD_SAMPLE_BYTES = 256 };

/* Sample the midpoint of each quarter of the same 256-byte prefix. A hash
 * selects a candidate. Matching every input byte, including the closing
 * brace, proves its numbers, strings and punctuation have the same values. */
static uint32_t json_record_hash(const uint8_t *bytes) {
    const size_t quarter = JSON_RECORD_SAMPLE_BYTES / 4;
    uint64_t a, b, c, d;
    memcpy(&a, bytes + quarter / 2, 8);
    memcpy(&b, bytes + quarter + quarter / 2, 8);
    memcpy(&c, bytes + 2 * quarter + quarter / 2, 8);
    memcpy(&d, bytes + 3 * quarter + quarter / 2, 8);
    uint64_t mixed =
        a ^ (b << 27 | b >> 37) ^ (c * UINT64_C(0xa0761d6478bd642f)) ^ (d * UINT64_C(0xe7037ed1a0b428db));
    return (uint32_t)((mixed * UINT64_C(0x9e3779b97f4a7c15)) >> 32);
}

static bool json_record_copy_spelling(JsonRecordLayout *layout, const JsonRecordNode *node, size_t *pos,
                                      Iron_Json *out) {
    const uint8_t *raw = layout->bytes + *pos;
    size_t available = layout->length - *pos;
    if (!layout->recent || available < JSON_RECORD_SAMPLE_BYTES)
        return false;
    uint32_t hash = json_record_hash(raw);
    const JsonRecordSpelling *entry = &layout->recent[hash & (JSON_RECORD_SPELLINGS - 1)];
    if (entry->shape != node || entry->hash != hash || entry->length > available ||
        raw[entry->length - 1] != '}' || memcmp(raw, entry->raw, entry->length))
        return false;
    /* Each copy owns its own mutable object and both lists. Only immutable
     * string backing may share a reference with the earlier complete value. */
    Iron_JsonObject *obj = json_packed_object(&layout->state->page, node->count);
    memcpy(obj->keys.items, entry->object->keys.items, node->count * sizeof(Iron_String));
    memcpy(obj->values.items, entry->object->values.items, node->count * sizeof(Iron_Json));
    for (unsigned j = 0; j < node->count; ++j) {
        if (node->has_heap_keys && (obj->keys.items[j].heap.flags & 1))
            iron_string_retain(obj->keys.items + j);
        Iron_JsonNode *value = &obj->values.items[j].node;
        if (value->tag == Iron_JsonNode_TAG_Str && (value->data.Str._0.heap.flags & 1))
            iron_string_retain(&value->data.Str._0);
    }
    out->node.tag = Iron_JsonNode_TAG_Obj;
    out->node.data.Obj._0 = obj;
    *pos += entry->length;
    return true;
}

static void json_record_stage_spelling(JsonRecordLayout *layout, const JsonRecordNode *node, size_t start,
                                       size_t end, Iron_JsonObject *obj) {
    size_t length = end - start;
    if (length < 2 * JSON_RECORD_SAMPLE_BYTES || length > 16384 ||
        layout->pending_count == sizeof(layout->pending) / sizeof(layout->pending[0]))
        return;
    for (unsigned j = 0; j < node->count; ++j)
        if (obj->values.items[j].node.tag > Iron_JsonNode_TAG_Str)
            return;
    if (!layout->recent) {
        layout->recent = calloc(JSON_RECORD_SPELLINGS, sizeof(*layout->recent));
        if (!layout->recent)
            return;
    }
    const uint8_t *raw = layout->bytes + start;
    layout->pending[layout->pending_count++] = (JsonRecordSpelling){
        .object = obj, .shape = node, .raw = raw, .length = (uint32_t)length, .hash = json_record_hash(raw)};
}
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

static bool json_record_with_literals(JsonRecordLayout *layout, const JsonRecordNode *node, size_t *p,
                                      int64_t depth, Iron_Json *out) {
    if (json_record_copy_spelling(layout, node, p, out))
        return true;
    size_t start = *p;
    if (!json_record_object(layout, node, p, depth, out))
        return false;
    json_record_stage_spelling(layout, node, start, *p, out->node.data.Obj._0);
    return true;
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
    JsonRecordGroups *groups = node->count && node[1].group_id ? layout->groups[node[1].group_id - 1] : NULL;
    size_t start = *position;
    uint32_t hash = 0;
    if (groups && layout->length - start >= JSON_GROUP_MIN_BYTES && depth >= 4 + (groups->tile->cells > 1)) {
        hash = json_group_hash(layout, groups, start);
        if (json_replay_groups(layout, groups, hash, position, out)) return true;
    } else groups = NULL;
    size_t cap = node->count ? node->count : 4;
    void *items;
    Iron___RcList__Json *arr = iron_rc_page_alloc_with_list(
        &layout->state->page, sizeof(*arr), cap * sizeof(Iron_Json), 1, json_drop_array, &items);
    arr->items =
        (Iron_List_Iron_Json){.items = items, .capacity = (int64_t)cap, .storage_align = IRON_LIST_PACKED};
    const JsonRecordNode *child = node->count ? node + 1 : NULL;
    if (child && child->flat_tile && json_tile_rows(layout, child->flat_tile, &p, depth - 1, &arr->items)) {
        out->node.tag = Iron_JsonNode_TAG_Arr;
        out->node.data.Arr._0 = arr;
        *position = p;
        return true;
    }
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
            if (groups) json_remember_groups(layout, groups, hash, start, p + 1, arr);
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
        if (depth <= 0)
            return false;
        if (node && node->repeated_text)
            return json_record_with_literals(layout, node, position, depth, out);
        return json_record_object(layout, node, position, depth, out);
    case '[':
        return depth > 0 && json_record_array(layout, node, position, depth, out);
    case '"': {
        int64_t at = (int64_t)p;
        if (!json_read_string_into(layout->data, &at, layout->handle, &out->node.data.Str._0))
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

#include "iron_json_record_program.h"

/* Once a container establishes a run of records, compile its last example
 * into this bounded stack layout. A layout mismatch, an unsupported nesting
 * shape or unusual punctuation hands the current record back at its first
 * byte. Each accepted record already owns the same mutable cells as Json.parse. */
static int64_t json_record_run(Iron_Optional_Iron_JsonBuildContext_ handle, Iron_View_uint8_t data,
                               int64_t start, int64_t next, int64_t depth, Iron_List_Iron_Json *values,
                               Iron_List_Iron_String *keys, bool *closed) {
    *closed = false;
    JsonBuilder *state = json_builder(handle);
    if (!state || depth < 1 || start < 0 || start >= next || next < 0 || next >= data.len || values->count < 1)
        return next;
    Iron_Json *sample = &values->items[values->count - 1];
    if (sample->node.tag != Iron_JsonNode_TAG_Obj || data.ptr[next] != (keys ? '"' : '{') || values->count < 3)
        return next;
    if (values->items[values->count - 2].node.tag != Iron_JsonNode_TAG_Obj ||
        !values->items[values->count - 2].node.data.Obj._0 || !sample->node.data.Obj._0 ||
        values->items[values->count - 2].node.data.Obj._0->keys.count != sample->node.data.Obj._0->keys.count)
        return next;
    JsonRecordLayout layout;
    layout.allocation = (IronRcPayloadCursor){0};
    layout.handle = handle;
    layout.state = state;
    layout.data = data;
    layout.bytes = data.ptr;
    layout.length = (size_t)data.len;
    layout.used = 0;
    layout.tile_count = 0;
    layout.group_count = 0;
    layout.tile_image_bytes = 0;
    layout.recent = NULL;
    layout.pending_count = 0;
    layout.sample_end = (size_t)next;
    if (!json_record_learn(&layout, sample, 0))
        return next;
    if (next - start <= 32768)
        json_record_learn_prefixes(&layout, layout.nodes, (size_t)start, 0);
    JsonRecordProgram program;
    bool have_program = json_program_prepare(&layout, &program, (size_t)start);
    size_t pos = (size_t)next, n = (size_t)data.len;
    while (pos < n && data.ptr[pos] == (keys ? '"' : '{')) {
        size_t at = pos;
        Iron_String key = {0};
        if (keys) {
            iron_rc_commit_payload(&layout.allocation);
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
        bool ok = have_program && json_program_parse(&layout, &program, &at, depth, &value);
        if (!ok) {
            iron_rc_commit_payload(&layout.allocation);
            layout.pending_count = 0;
            ok = layout.nodes[0].repeated_text
                      ? json_record_with_literals(&layout, layout.nodes, &at, depth, &value)
                      : json_record_object(&layout, layout.nodes, &at, depth, &value);
        }
        if (!ok) {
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
        for (unsigned j = 0; j < layout.pending_count; ++j) {
            JsonRecordSpelling spelling = layout.pending[j];
            layout.recent[spelling.hash & (JSON_RECORD_SPELLINGS - 1)] = spelling;
        }
        layout.pending_count = 0;
        if (data.ptr[end] == close) {
            *closed = true;
            pos = end + 1;
            break;
        }
        pos = json_record_skip_space(data.ptr, n, end + 1);
    }
    iron_rc_commit_payload(&layout.allocation);
    if (have_program) json_program_forget_texts(&program);
    json_forget_groups(&layout);
    json_forget_tiles(&layout);
    free(layout.recent);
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
