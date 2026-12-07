/* Eager construction for arrays of JSON objects. The stream owns
 * a bounded window of string delimiter masks and parse-local allocation
 * hints. Each object owns its actual member lists and mutable children. */
#ifndef IRON_JSON_OBJECT_SEQUENCE_H
#define IRON_JSON_OBJECT_SEQUENCE_H

enum {
    JSON_STREAM_BLOCKS = 2048,
    JSON_STREAM_HINTS = 512,
    JSON_STREAM_INITIAL_MEMBERS = 8,
    JSON_STREAM_PACKED_GROW_LIMIT = 32
};

typedef struct {
    Iron_Optional_Iron_JsonBuildContext_ handle;
    JsonBuilder *builder;
    Iron_View_uint8_t data;
    const uint8_t *bytes;
    size_t length;
    uint64_t *marks;
    size_t mark_capacity, window_begin, window_end;
    uint16_t capacities[JSON_STREAM_HINTS];
    IronRcPayloadCursor allocation;
    bool sample_objects;
    /* Contexts that have produced an object large enough to reuse. */
    uint64_t large_objects[4];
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
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    for (size_t i = 0; i < words; ++i) stream->marks[i] = __builtin_bswap64(stream->marks[i]);
#endif
    stream->marks[words] = stream->marks[words + 1] = UINT64_MAX;
    stream->window_begin = begin;
    stream->window_end = begin + length;
}

/* The bitmap uses ascending byte order on every host. An unaligned read
 * covers 57 or more positions from any input byte. Two marked sentinel
 * words also cover a final unaligned read starting in the last mask. */
static inline uint64_t json_stream_mask_word(const uint8_t *at) {
    uint64_t word;
    memcpy(&word, at, sizeof(word));
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    word = __builtin_bswap64(word);
#endif
    return word;
}

static inline size_t json_stream_mask_offset(JsonObjectStream *stream, size_t start) {
    size_t offset = start - stream->window_begin;
    if (offset >= stream->window_end - stream->window_begin) {
        json_stream_refill(stream, start);
        offset = start - stream->window_begin;
    }
    return offset;
}

static inline size_t json_stream_following_mark(const uint8_t *mask, size_t base) {
    for (;;) {
        uint64_t word = json_stream_mask_word(mask);
        if (word) return base + (unsigned)__builtin_ctzll(word);
        mask += sizeof(word);
        base += 64;
    }
}

static inline size_t json_stream_span(JsonObjectStream *stream, size_t start) {
    size_t offset = json_stream_mask_offset(stream, start);
    const uint8_t *mask = (const uint8_t *)stream->marks + (offset >> 3);
    uint64_t bits = json_stream_mask_word(mask) >> (offset & 7);
    if (bits) return (unsigned)__builtin_ctzll(bits);
    return json_stream_following_mark(mask + sizeof(bits), 64 - (offset & 7));
}

static inline size_t json_stream_stop(JsonObjectStream *stream, size_t start) {
    size_t end = start + json_stream_span(stream, start);
    return end < stream->window_end ? end : stream->length;
}

static inline void json_stream_commit(JsonObjectStream *stream) {
    iron_rc_commit_payload(&stream->allocation);
}

static inline char *json_stream_reserve(JsonObjectStream *stream, size_t bytes, bool cell) {
    return iron_rc_reserve_payload(&stream->allocation, &stream->builder->page, bytes, cell ? 1 : 0);
}

static inline Iron_JsonObject *json_stream_new_object(JsonObjectStream *stream, size_t capacity) {
    const size_t members = (sizeof(Iron_JsonObject) + sizeof(void *) + 7) & ~(size_t)7;
    size_t values = json_object_values_offset(capacity);
    size_t bytes = 8 + sizeof(Iron_RcHeader) + sizeof(IronAllocHdr) + members + values + capacity * sizeof(Iron_Json);
    char *block = bytes <= 2048 ? json_stream_reserve(stream, bytes, true) : NULL;
    if (!block) {
        /* These lists already require their own allocation. Leave the
         * active text window available for the object's member strings. */
        if (capacity >= 32) return json_packed_object(NULL, capacity);
        json_stream_commit(stream);
        return json_packed_object(&stream->builder->page, capacity);
    }
    Iron_JsonObject *obj = iron_rc_init_page_cell(block, stream->allocation.window.page, sizeof(*obj), 2, json_drop_packed_object);
    return json_init_object_lists(obj, iron_rc_inline_items(obj, members), capacity, values, false);
}

#if defined(__clang__) && defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX && !defined(IRON_SIMD_SCALAR)
typedef uint8_t JsonStreamInlineWord __attribute__((ext_vector_type(32)));
enum { JSON_STREAM_INLINE_READ = sizeof(JsonStreamInlineWord) };
_Static_assert(sizeof(Iron_String) == JSON_STREAM_INLINE_READ && IRON_STRING_SSO_MAX == 23 &&
               offsetof(struct iron_string_sso_storage, len) == IRON_STRING_SSO_MAX + 1,
               "packed JSON text requires the x86-64 string layout");

/* A window into these bytes keeps exactly length source lanes. Clearing
 * the rest supplies the C terminator, including at full inline capacity. */
static const uint8_t json_stream_prefix_mask[24 + JSON_STREAM_INLINE_READ] = {
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255
};

static inline void json_stream_inline(const uint8_t *bytes, size_t length, Iron_String *out) {
    JsonStreamInlineWord word, mask;
    memcpy(&word, bytes, sizeof(word));
    memcpy(&mask, json_stream_prefix_mask + 24 - length, sizeof(mask));
    word &= mask;
    memcpy(out, &word, sizeof(word));
    uint16_t metadata = (uint16_t)((length << 8) | ((length < IRON_STRING_SSO_MAX) * IRON_STRING_JSON_PLAIN));
    memcpy((uint8_t *)out + IRON_STRING_SSO_MAX, &metadata, sizeof(metadata));
}

static inline void json_stream_init_ascii(Iron_String *out, char *data, size_t length, void *page) {
    _Static_assert(offsetof(struct iron_string_heap_storage, byte_length) == 8 &&
                   offsetof(struct iron_string_heap_storage, codepoint_count) == 12 &&
                   offsetof(struct iron_string_heap_storage, _padding) == 16,
                   "packed page metadata requires adjacent x86-64 length fields");
    /* ASCII has equal byte and codepoint counts. The next little-endian
     * word holds the concat byte, the page offset and the immutable flags. */
    uint64_t lengths = (uint64_t)length * UINT64_C(0x100000001);
    uint32_t offset = (uint32_t)(data - (char *)page);
    uint64_t flags = 1 | IRON_STRING_PAGED | IRON_STRING_JSON_PLAIN;
    uint64_t properties = ((uint64_t)offset << 8) | (flags << 56);
    data[length] = 0;
    out->heap.data = data;
    memcpy((uint8_t *)out + offsetof(struct iron_string_heap_storage, byte_length), &lengths, sizeof(lengths));
    memcpy((uint8_t *)out + offsetof(struct iron_string_heap_storage, _padding), &properties, sizeof(properties));
}
#else
enum { JSON_STREAM_INLINE_READ = sizeof(((Iron_String *)0)->sso.data) };

static inline void json_stream_inline(const uint8_t *bytes, size_t length, Iron_String *out) {
    memcpy(out->sso.data, bytes, sizeof(out->sso.data));
    /* At full inline length the terminator clears the overlapping flag. */
    out->sso.data[IRON_STRING_SSO_MAX] = IRON_STRING_JSON_PLAIN;
    out->sso.data[length] = 0;
    out->sso.len = (uint8_t)length;
}

static inline void json_stream_init_ascii(Iron_String *out, char *data, size_t length, void *page) {
    iron_string_init_on_page(out, data, length, page, (uint32_t)length, IRON_STRING_JSON_PLAIN);
}
#endif

static void json_stream_copy_long(JsonObjectStream *stream, size_t start, size_t length, Iron_String *out) {
    char *destination = length <= 2048 ? json_stream_reserve(stream, length + 1, false) : NULL;
    if (destination) {
        json_stream_init_ascii(out, destination, length, stream->allocation.window.page);
    } else {
        json_stream_commit(stream);
        iron_string_alloc_paged(out, length, &destination, &stream->builder->page);
        out->heap.codepoint_count = (uint32_t)length;
        out->heap.flags |= IRON_STRING_JSON_PLAIN;
    }
    memcpy(destination, stream->bytes + start, length);
}

static inline void json_stream_copy_text(JsonObjectStream *stream, size_t start, size_t length, Iron_String *out) {
    if (length <= IRON_STRING_SSO_MAX) json_stream_inline(stream->bytes + start, length, out);
    else json_stream_copy_long(stream, start, length, out);
}

static inline bool json_stream_string(JsonObjectStream *stream, size_t *position, Iron_String *out) {
    size_t start = *position + 1;
    size_t marked = SIZE_MAX;
    if (stream->length - start >= JSON_STREAM_INLINE_READ) {
        size_t end = json_stream_stop(stream, start);
        if (end < stream->window_end) marked = end;
        if (end < stream->length && stream->bytes[end] == '"') {
            size_t length = end - start;
            json_stream_copy_text(stream, start, length, out);
            *position = end + 1;
            return true;
        }
    }
    int64_t at = (int64_t)*position;
    if (!json_read_string_from_mark(stream->data, &at, stream->handle, out, &stream->allocation, marked)) return false;
    *position = (size_t)at;
    return true;
}

/* The source and inline descriptors both have eight readable bytes. Only
 * the bytes belonging to the key contribute to its allocation hint. */
static inline uint64_t json_stream_key_prefix(const uint8_t *bytes, size_t length) {
    uint64_t word;
    memcpy(&word, bytes, sizeof(word));
    if (length >= sizeof(word)) return word;
    if (!length) return 0;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return word & (UINT64_MAX << (8 * (8 - length)));
#else
    return word & (UINT64_MAX >> (8 * (8 - length)));
#endif
}

static inline uint64_t json_stream_key_word(const Iron_String *key) {
    if (key->heap.flags & 1) {
        if (key->heap.byte_length < sizeof(uint64_t)) {
            uint64_t word = 0;
            memcpy(&word, key->heap.data, key->heap.byte_length);
            return word;
        }
        return json_stream_key_prefix((const uint8_t *)key->heap.data, sizeof(uint64_t));
    }
    return json_stream_key_prefix((const uint8_t *)key->sso.data, key->sso.len);
}

/* A short first key can share a machine word with its value. End the
 * layout hint at the key's closing quote so changing an ID or string
 * does not discard the observed member count. */
static inline uint64_t json_stream_first_key(const uint8_t *key, size_t available) {
    if (available < sizeof(uint64_t)) return 0;
    uint64_t prefix = json_stream_mask_word(key);
    uint64_t difference = (prefix ^ UINT64_C(0x2222222222222222)) | UINT64_C(0xff);
    uint64_t closes = (difference - UINT64_C(0x0101010101010101)) & ~difference &
                      UINT64_C(0x8080808080808080);
    return closes ? prefix & (closes ^ (closes - 1)) : prefix;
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

/* Both ends of these overlapping fixed-size copies are within the two
 * byte spans. The caller already handled the inline (0–23 byte) case. */
static inline void json_stream_copy_heap_bytes(char *out, const uint8_t *bytes, size_t length) {
    if (length <= 32) {
        memcpy(out, bytes, 16);
        memcpy(out + length - 16, bytes + length - 16, 16);
    } else if (length <= 64) {
        memcpy(out, bytes, 32);
        memcpy(out + length - 32, bytes + length - 32, 32);
    } else if (length <= 128) {
        memcpy(out, bytes, 64);
        memcpy(out + length - 64, bytes + length - 64, 64);
    } else memcpy(out, bytes, length);
}

typedef struct {
    char *next, *limit;
    void *page;
    unsigned strings;
} JsonStreamTextWindow;

static inline JsonStreamTextWindow json_stream_text_window(JsonObjectStream *stream) {
    char *next = stream->allocation.next;
    return (JsonStreamTextWindow){
        .next = next,
        .limit = next ? stream->allocation.window.begin + stream->allocation.window.available : NULL,
        .page = stream->allocation.window.page,
    };
}

static inline void json_stream_publish_text(JsonObjectStream *stream, JsonStreamTextWindow window) {
    stream->allocation.next = window.next;
    stream->allocation.strings += window.strings;
}

/* Both member keys and plain string values use the current payload window.
 * Publish its completed strings before an allocation can switch pages. */
static inline void json_stream_member_text(JsonObjectStream *stream, JsonStreamTextWindow *window,
                                          size_t start, size_t length, Iron_String *out) {
    if (length <= IRON_STRING_SSO_MAX) {
        json_stream_inline(stream->bytes + start, length, out);
    } else if (window->next && length < 2048 && (size_t)(window->limit - window->next) > length) {
        json_stream_init_ascii(out, window->next, length, window->page);
        json_stream_copy_heap_bytes(window->next, stream->bytes + start, length);
        window->next += length + 1;
        ++window->strings;
    } else {
        json_stream_publish_text(stream, *window);
        json_stream_copy_long(stream, start, length, out);
        *window = json_stream_text_window(stream);
    }
}

static bool json_stream_value(JsonObjectStream *stream, size_t *position, unsigned depth,
                              uint64_t parent, Iron_Json *out);

typedef enum {
    JSON_STREAM_ERROR,
    JSON_STREAM_KEY,       /* the next opening key quote */
    JSON_STREAM_VALUE,     /* a complete key followed by its value */
    JSON_STREAM_DELIMITER  /* the delimiter after a complete scalar */
} JsonStreamPosition;

/* A long stream can finish both scalars and nested members inside this
 * loop. Shorter streams hand a complete key back for value decoding. */
static inline __attribute__((always_inline)) JsonStreamPosition
json_stream_scalar_members(JsonObjectStream *stream, Iron_JsonObject *object, size_t *position, size_t *count,
                           size_t capacity, size_t space, size_t indent, unsigned depth, bool extended) {
    const uint8_t *s = stream->bytes;
    size_t p = *position, n = stream->length, fields = *count;
    Iron_String *keys = object->keys.items;
    Iron_Json *values = object->values.items;
    JsonStreamTextWindow text = json_stream_text_window(stream);
    JsonStreamPosition state = JSON_STREAM_KEY;
    /* A key ends within one word. With this much input, its punctuation,
     * an inline value and ten integer digits all fit before the tail. */
    const size_t lookahead = extended ? 160 : (JSON_STREAM_INLINE_READ >= 32 ? JSON_STREAM_INLINE_READ + 1 : 32);
    while (fields < capacity && n - p >= lookahead) {
        size_t key = p + 1;
        size_t offset = json_stream_mask_offset(stream, key);
        const uint8_t *mask = (const uint8_t *)stream->marks + (offset >> 3);
        uint64_t marks = json_stream_mask_word(mask) >> (offset & 7);
        if (!marks) break;
        size_t length = (unsigned)__builtin_ctzll(marks), close = key + length;
        if (close >= stream->window_end || (!extended && n - close < sizeof(uint32_t))) break;
        uint32_t delimiter;
        memcpy(&delimiter, s + close, sizeof(delimiter));
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        delimiter = __builtin_bswap32(delimiter);
#endif
        size_t value = close + 3;
        unsigned kind = delimiter >> 24;
        if (!IRON_LIKELY((delimiter & UINT32_C(0x00ffffff)) == UINT32_C(0x203a22))) {
            if ((delimiter & UINT32_C(0xffff)) != UINT32_C(0x3a22)) break;
            value = close + 2;
            kind = (delimiter >> 16) & 255u;
        }
        size_t end, marked = SIZE_MAX;
        Iron_JsonNode *node = &values[fields].node;
        if (kind == '"') {
            size_t first = value + 1;
            if (!extended && n - first < JSON_STREAM_INLINE_READ) goto general_value;
            /* Remove the key's closing quote and the value's opening quote.
             * A long key can put the second quote in the next bitmap word. */
            uint64_t after_key = marks & (marks - 1);
            if (after_key) {
                uint64_t after_value = after_key & (after_key - 1);
                end = after_value ? key + (unsigned)__builtin_ctzll(after_value)
                                  : json_stream_following_mark(mask + sizeof(marks), key + 64 - (offset & 7));
            } else end = json_stream_stop(stream, first);
            if (end < stream->window_end) marked = end;
            if (end >= stream->window_end || s[end] != '"') goto general_value;
            json_stream_member_text(stream, &text, first, end - first, &node->data.Str._0);
            node->tag = Iron_JsonNode_TAG_Str;
            ++end;
        } else if (kind == 'n' || kind == 't' || kind == 'f') {
            if (!extended && n - value < 5) break;
            if (!memcmp(s + value, "null", 4)) {
                node->tag = Iron_JsonNode_TAG_Null;
                end = value + 4;
            } else if (!memcmp(s + value, "true", 4)) {
                node->tag = Iron_JsonNode_TAG_Bool;
                node->data.Bool._0 = true;
                end = value + 4;
            } else if (!memcmp(s + value, "false", 5)) {
                node->tag = Iron_JsonNode_TAG_Bool;
                node->data.Bool._0 = false;
                end = value + 5;
            } else break;
        } else if (kind >= '0' && kind <= '9') {
            end = value;
            int64_t magnitude = 0;
            do {
                magnitude = 10 * magnitude + (s[end++] - '0');
            } while (end - value < 10 && (extended || end < n) && (unsigned)(s[end] - '0') <= 9);
            if ((!extended && end == n) || (s[end] != ',' && s[end] != '}' && s[end] > ' ') ||
                (end - value > 1 && s[value] == '0')) goto general_value;
            node->tag = Iron_JsonNode_TAG_Int;
            node->data.Int._0 = magnitude;
        } else {
general_value:
            if (!extended) {
                json_stream_member_text(stream, &text, key, length, keys + fields);
                p = value;
                state = JSON_STREAM_VALUE;
                break;
            }
            /* The key spelling and punctuation are already verified. Decode
             * the value once, then continue at the next ordinary member. */
            json_stream_publish_text(stream, text);
            bool ok;
            end = value;
            if (kind == '"') {
                int64_t at = (int64_t)value;
                ok = json_read_string_from_mark(stream->data, &at, stream->handle, &node->data.Str._0,
                                                &stream->allocation, marked);
                end = (size_t)at;
                if (ok) node->tag = Iron_JsonNode_TAG_Str;
            } else {
                uint64_t scope = kind == '{' || kind == '[' ? json_stream_key_prefix(s + key, length) : 0;
                ok = json_stream_value(stream, &end, depth - 1, scope, values + fields);
            }
            text = json_stream_text_window(stream);
            if (!ok) {
                state = JSON_STREAM_ERROR;
                break;
            }
        }
        json_stream_member_text(stream, &text, key, length, keys + fields);
        ++fields;
        if (n - end >= 2 && s[end] == ',' && n - space >= 8 &&
            json_stream_same_indent(s + end + 1, s + space, indent, n - end - 1)) {
            p = end + indent;
            continue;
        }
        p = end;
        state = JSON_STREAM_DELIMITER;
        break;
    }
    json_stream_publish_text(stream, text);
    *position = p;
    *count = fields;
    return state;
}

static Iron_JsonObject *json_stream_grow_object(JsonObjectStream *stream, Iron_JsonObject *obj) {
    size_t capacity = (size_t)obj->keys.capacity;
    if (capacity > PTRDIFF_MAX / sizeof(Iron_Json) / 2) iron_oom_abort("JSON record members");
    size_t next = capacity ? capacity * 2 : JSON_STREAM_INITIAL_MEMBERS;
    /* The builder has the only reference, and all capacity slots are
     * initialized. Move both lists into one packed allocation and clear
     * the old counts before releasing their now-empty storage. Keep
     * large objects on the ordinary list growth path. */
    if (capacity <= JSON_STREAM_PACKED_GROW_LIMIT && obj->keys.storage_align == IRON_LIST_PACKED) {
        Iron_JsonObject *larger = json_stream_new_object(stream, next);
        memcpy(larger->keys.items, obj->keys.items, capacity * sizeof(Iron_String));
        memcpy(larger->values.items, obj->values.items, capacity * sizeof(Iron_Json));
        obj->keys.count = obj->values.count = 0;
        iron_rc_release(obj);
        return larger;
    }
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
    return obj;
}

static bool json_stream_object(JsonObjectStream *stream, size_t *position, unsigned depth,
                               uint64_t parent, Iron_Json *out) {
    const uint8_t *s = stream->bytes;
    size_t n = stream->length;
    size_t space = *position + 1;
    size_t p = json_stream_space(stream, space);
    if (p >= n) return false;
    size_t indent = p - space + 1;
    uint64_t first = json_stream_first_key(s + p, n - p);
    unsigned slot = (unsigned)(((first * UINT64_C(11400714819323198485)) ^
                                (parent * UINT64_C(1609587929392839161)) ^
                                (depth * UINT64_C(15109941189107272237))) >> 55);
    size_t capacity = stream->capacities[slot];
    if (s[p] == '}') capacity = 0;
    else if (!capacity) capacity = JSON_STREAM_INITIAL_MEMBERS;
    else if (capacity >= 8) capacity = (capacity + 3) & ~(size_t)3;
    Iron_JsonObject *object = json_stream_new_object(stream, capacity);
    size_t fields = 0;
    bool pending_key = false;
    if (s[p] != '}') {
        for (;;) {
            if (p >= n || s[p] != '"') goto bad;
            if (fields >= capacity) {
                object = json_stream_grow_object(stream, object);
                capacity = (size_t)object->keys.capacity;
            }
            JsonStreamPosition state;
            if (stream->sample_objects)
                state = json_stream_scalar_members(stream, object, &p, &fields, capacity, space, indent, depth, true);
            else state = json_stream_scalar_members(stream, object, &p, &fields, capacity, space, indent, depth, false);
            if (state == JSON_STREAM_ERROR) goto bad;
            if (state != JSON_STREAM_DELIMITER) {
                if (fields == capacity) continue;
                Iron_String *key = object->keys.items + fields;
                if (state == JSON_STREAM_KEY) {
                    if (!json_stream_string(stream, &p, key)) goto bad;
                    pending_key = true;
                    p = json_stream_space(stream, p);
                    if (p == n || s[p++] != ':') goto bad;
                    p = json_stream_space(stream, p);
                    if (p == n) goto bad;
                } else pending_key = true;
                uint64_t scope = s[p] == '{' || s[p] == '[' ? json_stream_key_word(key) : 0;
                if (!json_stream_value(stream, &p, depth - 1, scope, object->values.items + fields)) goto bad;
                ++fields;
                pending_key = false;
            }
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
    unsigned capacity = stream->bytes[p] == ']' ? 0 : 2;
    Iron___RcList__Json *array = json_array_in_window(&stream->allocation, &stream->builder->page,
                                                      capacity, json_drop_array);
    if (!array) return false;
    if (!capacity) {
        out->node.tag = Iron_JsonNode_TAG_Arr;
        out->node.data.Arr._0 = array;
        *position = p + 1;
        return true;
    }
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

/* A repeated long string makes a repeated enclosing object plausible.
 * The builder retains the first tree during parsing. Every matching spelling
 * receives fresh mutable containers and may share immutable string storage. */
static bool json_stream_nested_object(JsonObjectStream *stream, size_t *position, unsigned depth,
                                      uint64_t parent, Iron_Json *out) {
    if (!depth) return false;
    size_t start = *position;
    if (!stream->sample_objects || stream->builder->text_hits < 2 || start < 4096)
        return json_stream_object(stream, position, depth, parent, out);
    uint64_t context = parent ^ ((uint64_t)depth * UINT64_C(0x9e3779b97f4a7c15));
    unsigned bucket = (unsigned)((context * UINT64_C(0xa0761d6478bd642f)) >> 56);
    uint64_t bit = UINT64_C(1) << (bucket & 63);
    if (stream->large_objects[bucket >> 6] & bit) {
        int64_t end = (int64_t)start;
        const JsonCopyLayout *layout = json_find_object_copy(stream->handle, stream->data, (int64_t)start, depth, &end);
        if (layout) {
            json_stream_commit(stream);
            *out = json_copy_object(stream->builder, layout);
            *position = (size_t)end;
            return true;
        }
    }
    if (!json_stream_object(stream, position, depth, parent, out)) return false;
    if (*position - start >= JSON_COPY_MIN_BYTES) {
        stream->large_objects[bucket >> 6] |= bit;
        Iron_jsonnative_sample_object(stream->handle, stream->data, (int64_t)start, (int64_t)*position, *out);
    }
    return true;
}

static bool json_stream_value(JsonObjectStream *stream, size_t *position, unsigned depth,
                              uint64_t parent, Iron_Json *out) {
    size_t p = *position;
    if (p >= stream->length) return false;
    const uint8_t *s = stream->bytes;
    size_t left = stream->length - p;
    switch (s[p]) {
    case '{': return json_stream_nested_object(stream, position, depth, parent, out);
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
    bool sample_objects = start >= JSON_COPY_MIN_BYTES && data.len >= JSON_TEXT_MIN_INPUT;
    /* A byte-identical subtree can skip many blocks without decoding them. */
    size_t limit = sample_objects ? 32 : JSON_STREAM_BLOCKS;
    if (blocks > limit) blocks = limit;
    uint64_t *marks = malloc((blocks + 2) * sizeof(*marks));
    if (!marks) return start;
    JsonObjectStream stream = {.handle = handle, .builder = builder, .data = data, .bytes = data.ptr,
                               .length = (size_t)data.len, .marks = marks, .mark_capacity = blocks,
                               .sample_objects = sample_objects};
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
    json_stream_commit(&stream);
    free(marks);
    return (int64_t)p;
}
#endif
