/* Eager construction for top-level arrays of JSON objects. The stream owns
 * a bounded window of string delimiter masks. Its only layout hints are
 * allocation sizes. Each object reads and owns its actual keys and values. */
#ifndef IRON_JSON_OBJECT_SEQUENCE_H
#define IRON_JSON_OBJECT_SEQUENCE_H

enum { JSON_STREAM_BLOCKS = 2048, JSON_STREAM_HINTS = 128 };

typedef struct {
    Iron_Optional_Iron_JsonBuildContext_ handle;
    JsonBuilder *builder;
    Iron_View_uint8_t data;
    const uint8_t *bytes;
    size_t length;
    uint64_t *marks;
    size_t mark_capacity, window_begin, window_end;
    uint16_t capacities[JSON_STREAM_HINTS];
} JsonObjectStream;

static inline size_t json_stream_space(const JsonObjectStream *stream, size_t at) {
    if (at < stream->length && stream->bytes[at] <= ' ')
        return json_record_skip_space(stream->bytes, stream->length, at);
    return at;
}

static void json_stream_refill(JsonObjectStream *stream, size_t start) {
    size_t begin = start & ~(size_t)63;
    size_t length = stream->length - begin;
    if (length > stream->mark_capacity * 64) length = stream->mark_capacity * 64;
    size_t words = (length + 63) / 64;
    Iron_View_uint8_t bytes = {(uint8_t *)stream->bytes + begin, (int64_t)length};
    Iron_View_uint64_t marks = {stream->marks, (int64_t)words};
    Iron_json_stream_string_stops(bytes, marks);
    stream->marks[words] = UINT64_MAX;
    stream->window_begin = begin;
    stream->window_end = begin + length;
}

/* A complete block after the window is marked. A token crossing its end
 * takes the existing strict decoder, which also handles escapes and UTF-8. */
static inline size_t json_stream_stop(JsonObjectStream *stream, size_t start) {
    if (start < stream->window_begin || start >= stream->window_end)
        json_stream_refill(stream, start);
    size_t word = (start - stream->window_begin) >> 6;
    uint64_t bits = stream->marks[word] & (UINT64_MAX << (start & 63));
    while (!bits) bits = stream->marks[++word];
    size_t end = stream->window_begin + 64 * word + (unsigned)__builtin_ctzll(bits);
    return end < stream->window_end ? end : stream->length;
}

/* All checked short strings have at least one full inline payload readable
 * from the input. The terminator and the immutable JSON flags have the same
 * representation as strings produced by the general decoder. */
static inline void json_stream_inline(const uint8_t *bytes, size_t length, Iron_String *out) {
    memcpy(out->sso.data, bytes, sizeof(out->sso.data));
    out->sso.data[length] = 0;
    out->sso.len = (uint8_t)length;
    if (length < IRON_STRING_SSO_MAX) out->heap.flags = IRON_STRING_JSON_PLAIN;
}

static inline bool json_stream_string(JsonObjectStream *stream, size_t *position, Iron_String *out) {
    size_t start = *position + 1;
    if (stream->length - start >= sizeof(out->sso.data)) {
        size_t end = json_stream_stop(stream, start);
        if (end < stream->length && stream->bytes[end] == '"') {
            size_t length = end - start;
            if (length <= IRON_STRING_SSO_MAX) {
                json_stream_inline(stream->bytes + start, length, out);
            } else {
                char *destination;
                iron_string_alloc_paged(out, length, &destination, &stream->builder->page);
                memcpy(destination, stream->bytes + start, length);
                out->heap.codepoint_count = (uint32_t)length;
                out->heap.flags |= IRON_STRING_JSON_PLAIN;
            }
            *position = end + 1;
            return true;
        }
    }
    int64_t at = (int64_t)*position;
    if (!json_read_string_into(stream->data, &at, stream->handle, out)) return false;
    *position = (size_t)at;
    return true;
}

static inline bool json_stream_key(JsonObjectStream *stream, size_t *position, Iron_String *out) {
    size_t start = *position + 1;
    if (stream->length - start >= sizeof(out->sso.data)) {
        size_t end = json_stream_stop(stream, start);
        size_t length = end - start;
        if (length <= IRON_STRING_SSO_MAX && end < stream->length && stream->bytes[end] == '"') {
            json_stream_inline(stream->bytes + start, length, out);
            *position = end + 1;
            return true;
        }
    }
    return json_stream_string(stream, position, out);
}

static inline uint64_t json_stream_key_word(const Iron_String *key) {
    uint64_t word;
    if (key->heap.flags & 1) {
        if (key->heap.byte_length < sizeof(word)) {
            word = 0;
            memcpy(&word, key->heap.data, key->heap.byte_length);
            return word;
        }
        memcpy(&word, key->heap.data, sizeof(word));
    } else {
        unsigned length = key->sso.len;
        if (!length) return 0;
        memcpy(&word, key->sso.data, sizeof(word));
        if (length < 8) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
            word &= ~(UINT64_MAX >> (8 * length));
#else
            word &= UINT64_MAX >> (64 - 8 * length);
#endif
        }
    }
    return word;
}

static inline bool json_stream_same_indent(const uint8_t *at, const uint8_t *first,
                                          size_t length, size_t available) {
    if (length > available) return false;
    if (length >= 8 && length <= 16) {
        uint64_t a, b, c, d;
        memcpy(&a, at, 8);
        memcpy(&b, first, 8);
        memcpy(&c, at + length - 8, 8);
        memcpy(&d, first + length - 8, 8);
        return !((a ^ b) | (c ^ d));
    }
    if (length < 8 && available >= 8) {
        uint64_t a, b;
        memcpy(&a, at, 8);
        memcpy(&b, first, 8);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        return !((a ^ b) >> (8 * (8 - length)));
#else
        return !((a ^ b) << (8 * (8 - length)));
#endif
    }
    return !memcmp(at, first, length);
}

static void json_stream_grow_object(Iron_JsonObject *obj) {
    size_t capacity = (size_t)obj->keys.capacity;
    if (capacity > PTRDIFF_MAX / sizeof(Iron_Json) / 2) iron_oom_abort("JSON record members");
    size_t next = capacity ? capacity * 2 : 4;
    void *keys = IRON_LIST_REALLOC(Iron_String, obj->keys.storage_align, obj->keys.items,
                                  capacity * sizeof(Iron_String), next * sizeof(Iron_String));
    if (!keys) iron_oom_abort("JSON record keys");
    obj->keys.items = keys;
    obj->keys.capacity = (int64_t)next;
    void *values = IRON_LIST_REALLOC(Iron_Json, obj->values.storage_align, obj->values.items,
                                    capacity * sizeof(Iron_Json), next * sizeof(Iron_Json));
    if (!values) iron_oom_abort("JSON record values");
    obj->values.items = values;
    obj->values.capacity = (int64_t)next;
}

static bool json_stream_value(JsonObjectStream *stream, size_t *position, unsigned depth,
                              uint64_t parent, Iron_Json *out);

static bool json_stream_object(JsonObjectStream *stream, size_t *position, unsigned depth,
                               uint64_t parent, Iron_Json *out) {
    const uint8_t *s = stream->bytes;
    size_t n = stream->length;
    size_t space = *position + 1;
    size_t p = json_stream_space(stream, space);
    if (p >= n) return false;
    size_t indent = p - space + 1;
    uint64_t first = 0;
    if (n - p >= 8) memcpy(&first, s + p, 8);
    unsigned slot = (unsigned)(((first * UINT64_C(11400714819323198485)) ^
                                (parent * UINT64_C(1609587929392839161)) ^
                                (depth * UINT64_C(15109941189107272237))) >> 57);
    size_t capacity = stream->capacities[slot];
    if (s[p] == '}') capacity = 0;
    else if (!capacity) capacity = 4;
    Iron_JsonObject *object = json_packed_object(&stream->builder->page, capacity);
    size_t fields = 0;
    bool pending_key = false;
    if (s[p] != '}') {
        for (;;) {
            if (p >= n || s[p] != '"') goto bad;
            if (fields >= capacity) {
                json_stream_grow_object(object);
                capacity = (size_t)object->keys.capacity;
            }
            Iron_String *key = object->keys.items + fields;
            if (!json_stream_key(stream, &p, key)) goto bad;
            pending_key = true;
            if (n - p >= 3 && s[p] == ':' && s[p + 1] == ' ' && s[p + 2] > ' ') {
                p += 2;
            } else {
                p = json_stream_space(stream, p);
                if (p == n || s[p++] != ':') goto bad;
                p = json_stream_space(stream, p);
            }
            if (p == n) goto bad;
            Iron_Json *value = object->values.items + fields;
            if (s[p] == '"') {
                if (!json_stream_string(stream, &p, &value->node.data.Str._0)) goto bad;
                value->node.tag = Iron_JsonNode_TAG_Str;
            } else {
                uint64_t scope = s[p] == '{' || s[p] == '[' ? json_stream_key_word(key) : 0;
                if (!json_stream_value(stream, &p, depth - 1, scope, value)) goto bad;
            }
            ++fields;
            pending_key = false;
            /* Reuse only the verified whitespace and opening quote before
             * this object's first key. Mixed indentation follows the grammar. */
            if (n - p >= 2 && s[p] == ',' && n - space >= 8 &&
                json_stream_same_indent(s + p + 1, s + space, indent, n - p - 1)) {
                p += indent;
                continue;
            }
            p = json_stream_space(stream, p);
            if (p == n) goto bad;
            if (s[p] == '}') break;
            if (s[p++] != ',') goto bad;
            p = json_stream_space(stream, p);
        }
    }
    stream->capacities[slot] = fields <= 64 ? (uint16_t)fields : 0;
    object->keys.count = object->values.count = (int64_t)fields;
    out->node.tag = Iron_JsonNode_TAG_Obj;
    out->node.data.Obj._0 = object;
    *position = p + 1;
    return true;
bad:
    object->keys.count = (int64_t)(fields + pending_key);
    object->values.count = (int64_t)fields;
    iron_rc_release(object);
    return false;
}

static bool json_stream_array(JsonObjectStream *stream, size_t *position, unsigned depth,
                              uint64_t parent, Iron_Json *out) {
    size_t p = json_stream_space(stream, *position + 1);
    if (p == stream->length) return false;
    if (stream->bytes[p] == ']') {
        *out = Iron_jsonnative_empty_array(stream->handle);
        *position = p + 1;
        return true;
    }
    void *items;
    Iron___RcList__Json *array = iron_rc_page_alloc_with_list(&stream->builder->page, sizeof(*array),
                                      4 * sizeof(Iron_Json), 1, json_drop_array, &items);
    array->items = (Iron_List_Iron_Json){.items = items, .capacity = 4, .storage_align = IRON_LIST_PACKED};
    for (;;) {
        Iron_Json *slot = json_slots(&array->items, 1);
        if (!json_stream_value(stream, &p, depth - 1, parent, slot)) {
            --array->items.count;
            break;
        }
        p = json_stream_space(stream, p);
        if (p == stream->length) break;
        uint8_t separator = stream->bytes[p++];
        if (separator == ']') {
            out->node.tag = Iron_JsonNode_TAG_Arr;
            out->node.data.Arr._0 = array;
            *position = p;
            return true;
        }
        if (separator != ',') break;
        p = json_stream_space(stream, p);
    }
    iron_rc_release(array);
    return false;
}

static bool json_stream_value(JsonObjectStream *stream, size_t *position, unsigned depth,
                              uint64_t parent, Iron_Json *out) {
    size_t p = *position;
    if (p >= stream->length) return false;
    const uint8_t *s = stream->bytes;
    size_t left = stream->length - p;
    switch (s[p]) {
    case '{': return depth && json_stream_object(stream, position, depth, parent, out);
    case '[': return depth && json_stream_array(stream, position, depth, parent, out);
    case '"':
        if (!json_stream_string(stream, position, &out->node.data.Str._0)) return false;
        out->node.tag = Iron_JsonNode_TAG_Str;
        return true;
    case 'n':
        if (left < 4 || memcmp(s + p, "null", 4)) return false;
        out->node.tag = Iron_JsonNode_TAG_Null;
        *position += 4;
        return true;
    case 't':
        if (left < 4 || memcmp(s + p, "true", 4)) return false;
        out->node.tag = Iron_JsonNode_TAG_Bool;
        out->node.data.Bool._0 = true;
        *position += 4;
        return true;
    case 'f':
        if (left < 5 || memcmp(s + p, "false", 5)) return false;
        out->node.tag = Iron_JsonNode_TAG_Bool;
        out->node.data.Bool._0 = false;
        *position += 5;
        return true;
    default:
        if ((unsigned)(s[p] - '0') > 9 && s[p] != '-') return false;
        if (json_record_short_number(s, stream->length, position, out)) return true;
        JsonScan scan = {.p = s, .len = stream->length, .pos = p};
        if (!js_number(&scan, out)) return false;
        *position = scan.pos;
        return true;
    }
}

int64_t Iron_jsonnative_object_sequence(Iron_Optional_Iron_JsonBuildContext_ handle, Iron_View_uint8_t data,
                                       int64_t start, int64_t depth, Iron_List_Iron_Json *values, bool *closed) {
    *closed = false;
    JsonBuilder *builder = json_builder(handle);
    if (!builder || start < 0 || start >= data.len || depth < 1 || depth > 32) return start;
    size_t blocks = ((size_t)data.len - ((size_t)start & ~(size_t)63) + 63) / 64;
    if (blocks > JSON_STREAM_BLOCKS) blocks = JSON_STREAM_BLOCKS;
    uint64_t *marks = malloc((blocks + 1) * sizeof(*marks));
    if (!marks) return start;
    JsonObjectStream stream = {.handle = handle, .builder = builder, .data = data, .bytes = data.ptr,
                               .length = (size_t)data.len, .marks = marks, .mark_capacity = blocks};
    size_t p = (size_t)start;
    while (p < stream.length && stream.bytes[p] == '{') {
        size_t next = p;
        Iron_Json object;
        if (!json_stream_object(&stream, &next, (unsigned)depth, 0, &object)) break;
        next = json_stream_space(&stream, next);
        if (next == stream.length || (stream.bytes[next] != ',' && stream.bytes[next] != ']')) {
            iron_rc_release(object.node.data.Obj._0);
            break;
        }
        *json_slots(values, 1) = object;
        if (stream.bytes[next++] == ']') {
            *closed = true;
            p = next;
            break;
        }
        p = json_stream_space(&stream, next);
    }
    free(marks);
    return (int64_t)p;
}
#endif
