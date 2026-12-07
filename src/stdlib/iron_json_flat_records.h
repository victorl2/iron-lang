/* Private array grammars and eager storage for flat object rows. */
#ifndef IRON_JSON_FLAT_RECORDS_H
#define IRON_JSON_FLAT_RECORDS_H

static bool json_record_number(JsonRecordLayout *layout, size_t *position, Iron_Json *out);

/* Flat objects with scalar fields and empty child containers occur in
 * homogeneous arrays. The first checked row supplies a byte grammar and
 * a pointer-free image of the mutable lists. Every use creates live cells. */
enum {
    JSON_TILE_BYTES = 2048,
    JSON_TILE_FIELDS = 8,
    JSON_TILE_HOLES = 3,
    JSON_TILE_CELLS = 9,
    JSON_TILE_SEQUENCES = 64,
    JSON_TILE_WAYS = 3,
    JSON_TILE_IMAGE_BUDGET = 262144
};
typedef struct {
    uint16_t offset, target;
} JsonTilePointer;
typedef struct {
    uint16_t offset, payload;
    uint8_t lists;
    void (*drop)(void *);
} JsonTileCell;
typedef struct {
    uint16_t start, end, destination;
    uint8_t width, negative, slot;
} JsonTileNumber;
typedef struct {
    const uint8_t *source;
    unsigned char *image;
    uint32_t hash;
    uint16_t length, rows, hits;
} JsonTileSequence;
typedef struct JsonFlatTile {
    const uint8_t *spelling;
    size_t length, width, gap;
    unsigned holes, cells, fixes;
    bool number_fields_only;
    unsigned array_slot;
    JsonTileNumber number[JSON_TILE_HOLES];
    JsonTileCell cell[JSON_TILE_CELLS];
    JsonTilePointer fix[4 + JSON_TILE_FIELDS];
    JsonTileSequence (*sequences)[JSON_TILE_WAYS];
    _Alignas(8) unsigned char image[JSON_TILE_BYTES];
} JsonFlatTile;

static void json_forget_tiles(JsonRecordLayout *layout) {
    for (unsigned i = 0; i < layout->tile_count; ++i) {
        JsonFlatTile *tile = layout->tiles[i];
        if (tile->sequences) {
            for (unsigned b = 0; b < JSON_TILE_SEQUENCES; ++b)
                for (unsigned w = 0; w < JSON_TILE_WAYS; ++w)
                    free(tile->sequences[b][w].image);
            free(tile->sequences);
        }
        free(tile);
    }
}
static void json_tile_pointer(JsonFlatTile *t, size_t offset, size_t target) {
    t->fix[t->fixes++] = (JsonTilePointer){(uint16_t)offset, (uint16_t)target};
}
static bool json_tile_cell(JsonFlatTile *t, size_t payload, size_t extra, unsigned lists,
                           void (*drop)(void *), size_t *result) {
    const size_t header = 8 + sizeof(Iron_RcHeader) + sizeof(IronAllocHdr);
    size_t size = (header + payload + extra + 7) & ~(size_t)7;
    if (t->cells == JSON_TILE_CELLS || size > JSON_TILE_BYTES - t->width)
        return false;
    t->cell[t->cells++] = (JsonTileCell){(uint16_t)t->width, (uint16_t)payload, (uint8_t)lists, drop};
    *result = t->width + header;
    t->width += size;
    return true;
}
static void json_record_learn_tile(JsonRecordLayout *l, JsonRecordNode *node, size_t start, size_t end) {
    if (node->kind != Iron_JsonNode_TAG_Obj || !node->count || node->count > JSON_TILE_FIELDS ||
        node->has_heap_keys || end <= start || end - start > JSON_TILE_BYTES ||
        l->tile_count == JSON_RECORD_TILE_LIMIT)
        return;
    JsonFlatTile shape = {.spelling = l->bytes + start, .length = end - start};
    const Iron_JsonObject *example = node->object;
    unsigned count = node->count;
    size_t key_offset = (sizeof(Iron_JsonObject) + sizeof(void *) + 7) & ~(size_t)7;
    size_t values_offset = json_object_values_offset(count);
    size_t extra = key_offset - sizeof(Iron_JsonObject) + values_offset + sizeof(Iron_Json) * count;
    size_t root, keys, values;
    if (!json_tile_cell(&shape, sizeof(Iron_JsonObject), extra, 2, json_drop_packed_object, &root))
        return;
    keys = root + key_offset;
    values = keys + values_offset;
    Iron_JsonObject object = {
        .keys = {.count = count, .capacity = count, .storage_align = IRON_LIST_PACKED},
        .values = {.count = count, .capacity = count, .storage_align = IRON_LIST_PACKED}};
    memcpy(shape.image + root, &object, sizeof(object));
    memcpy(shape.image + keys, example->keys.items, count * sizeof(Iron_String));
    json_tile_pointer(&shape, keys - sizeof(void *), root);
    json_tile_pointer(&shape, values - sizeof(void *), root);
    json_tile_pointer(&shape, root + offsetof(Iron_JsonObject, keys) + offsetof(Iron_List_Iron_String, items),
                      keys);
    json_tile_pointer(&shape, root + offsetof(Iron_JsonObject, values) + offsetof(Iron_List_Iron_Json, items),
                      values);
    size_t at = start + 1;
    unsigned arrays = 0;
    for (unsigned j = 0; j < count; ++j) {
        at = json_record_skip_space(l->bytes, end, at);
        if (j) {
            if (at >= end || l->bytes[at++] != ',')
                return;
            at = json_record_skip_space(l->bytes, end, at);
        }
        int64_t member = Iron_jsonnative_key_end(l->data, (int64_t)at, node->object, j);
        if (member < 0 || (size_t)member >= end)
            return;
        at = (size_t)member;
        size_t next = json_record_skip(l->bytes, end, at);
        if (next <= at || next >= end)
            return;
        const Iron_JsonNode *v = &example->values.items[j].node;
        size_t dest = values + j * sizeof(Iron_Json);
        if (v->tag == Iron_JsonNode_TAG_Int || v->tag == Iron_JsonNode_TAG_Float) {
            if (shape.holes == JSON_TILE_HOLES)
                return;
            JsonTileNumber *num = shape.number + shape.holes++;
            num->slot = (uint8_t)j;
            num->start = (uint16_t)(at - start);
            num->end = (uint16_t)(next - start);
            num->destination = (uint16_t)dest;
            num->negative = l->bytes[at] == '-';
            size_t k = at + num->negative;
            if (next > k && next - k <= 16) {
                size_t digit = k;
                for (; digit < next && ((unsigned)(l->bytes[digit] - '0') < 10); ++digit) {
                }
                if (digit == next)
                    num->width = (uint8_t)(next - k);
            }
        } else if (v->tag == Iron_JsonNode_TAG_Arr || v->tag == Iron_JsonNode_TAG_Obj) {
            bool arr = v->tag == Iron_JsonNode_TAG_Arr;
            if (arr ? (!v->data.Arr._0 || v->data.Arr._0->items.count)
                    : (!v->data.Obj._0 || v->data.Obj._0->keys.count || v->data.Obj._0->values.count))
                return;
            arrays += arr;
            if (arr)
                shape.array_slot = j;
            size_t child;
            if (!json_tile_cell(&shape, arr ? sizeof(Iron___RcList__Json) : sizeof(Iron_JsonObject), 0, 0,
                                arr ? json_drop_array : json_drop_object, &child))
                return;
            memcpy(shape.image + dest + offsetof(Iron_JsonNode, tag), &v->tag, sizeof(v->tag));
            json_tile_pointer(&shape, dest + offsetof(Iron_JsonNode, data), child);
        } else {
            if (v->tag == Iron_JsonNode_TAG_Str && (v->data.Str._0.heap.flags & 1))
                return;
            memcpy(shape.image + dest, v, sizeof(*v));
        }
        at = next;
    }
    if (!shape.holes || json_record_skip_space(l->bytes, end, at) != end - 1 || l->bytes[end - 1] != '}')
        return;
    if (shape.cells == 1)
        shape.cell[0].drop = json_drop_leaf_record;
    if (count == 2 && shape.cells == 2 && arrays == 1)
        shape.cell[0].drop = json_drop_empty_child_record;
    shape.number_fields_only = (arrays <= 1 && shape.cells == arrays + 1 && shape.holes + arrays == count);
    JsonFlatTile *t = malloc(sizeof(*t));
    if (!t)
        return;
    size_t comma = json_record_skip_space(l->bytes, l->length, end);
    if (comma < l->length && l->bytes[comma] == ',')
        shape.gap = json_record_skip_space(l->bytes, l->length, comma + 1) - comma;
    *t = shape;
    l->tiles[l->tile_count++] = t;
    node->flat_tile = t;
}

static bool json_tile_number_row(JsonRecordLayout *l, const JsonFlatTile *t, size_t *position,
                                 Iron_Json *numbers) {
    size_t p = *position, original = 0, n = l->length;
    for (unsigned j = 0; j < t->holes; ++j) {
        const JsonTileNumber *field = t->number + j;
        size_t prefix = field->start - original;
        if (n - p < prefix || memcmp(l->bytes + p, t->spelling + original, prefix))
            return false;
        p += prefix;
        if (p == n)
            return false;
        unsigned width = field->width;
        size_t first = p + field->negative;
        if (width && n - first >= 17 && (!field->negative || l->bytes[p] == '-') &&
            (width == 1 || l->bytes[first] != '0') &&
            json_record_digits(l->bytes + first) >= (width < 8 ? width : 8) &&
            (width <= 8 || json_record_digits(l->bytes + first + 8) >= width - 8) &&
            (unsigned)(l->bytes[first + width] - '0') > 9 && l->bytes[first + width] != '.' &&
            (l->bytes[first + width] | 32) != 'e') {
            const uint8_t *digits = l->bytes + first;
            uint64_t magnitude = width <= 8 ? json_magnitude8(digits, width)
                                            : json_magnitude8(digits, width - 8) * UINT64_C(100000000) +
                                                  json_magnitude8(digits + width - 8, 8);
            numbers[j].node.tag = Iron_JsonNode_TAG_Int;
            numbers[j].node.data.Int._0 = (int64_t)(field->negative ? 0 - magnitude : magnitude);
            p = first + width;
        } else if ((l->bytes[p] != '-' && (unsigned)(l->bytes[p] - '0') > 9) ||
                   !json_record_number(l, &p, numbers + j))
            return false;
        original = field->end;
    }
    size_t tail = t->length - original;
    if (n - p < tail || memcmp(l->bytes + p, t->spelling + original, tail))
        return false;
    *position = p + tail;
    return true;
}
static void json_tile_numbers(unsigned char *raw, const JsonFlatTile *t, const Iron_Json *numbers) {
    for (unsigned k = 0; k < t->holes; ++k) {
        unsigned char *v = raw + t->number[k].destination;
        memcpy(v + offsetof(Iron_JsonNode, tag), &numbers[k].node.tag, sizeof(numbers[k].node.tag));
        memcpy(v + offsetof(Iron_JsonNode, data), &numbers[k].node.data, 8);
    }
}
/* A repeated numeric member only needs its public kind and its exact
 * integer/binary64 bits. It never contains an owned address. */
typedef struct {
    Iron_JsonNode_Tag tag;
    uint64_t bits;
} JsonTileStoredNumber;

typedef struct {
    Iron_Json fields[JSON_TILE_HOLES];
} JsonTileNumberRow;

static inline void json_tile_set_number(Iron_Json *slot, const JsonTileStoredNumber *stored,
                                        const Iron_Json *fresh) {
    if (stored) {
        slot->node.tag = stored->tag;
        memcpy(&slot->node.data, &stored->bits, sizeof(stored->bits));
    } else {
        slot->node.tag = fresh->node.tag;
        memcpy(&slot->node.data, &fresh->node.data, sizeof(uint64_t));
    }
}

/* Construct the public descriptors directly for all-numeric rows with at
 * most one empty array. The array has its own ordinary mutable RC cell. */
static inline __attribute__((always_inline)) void
json_tile_store_numbers(JsonRecordLayout *layout, const JsonFlatTile *tile,
                        const JsonTileStoredNumber *stored, const JsonTileNumberRow *fresh,
                        unsigned count, Iron_Json *out, Iron_Json *const *groups, const unsigned *ends,
                        unsigned holes, bool has_array) {
    const size_t header = 8 + sizeof(Iron_RcHeader) + sizeof(IronAllocHdr);
    size_t key_offset = (sizeof(Iron_JsonObject) + sizeof(void *) + 7) & ~(size_t)7;
    unsigned fields = holes + (unsigned)has_array;
    size_t value_offset = key_offset + json_object_values_offset(fields);
    unsigned done = 0, group = 0, index = 0;
    while (done < count) {
        IronRcCellWindow window = iron_rc_open_cell_window(&layout->state->page, tile->width, count - done);
        for (unsigned i = 0; i < window.capacity; ++i) {
            unsigned row = done + i;
            char *block = window.block + i * window.stride;
#if defined(__x86_64__) || defined(__i386__)
            /* A row spans several cache lines. Acquire the next row's lines
             * while the current independent cells and their lists are filled. */
            if (i + 1 < window.capacity) {
                char *next = block + window.stride;
                for (size_t offset = 0; offset < window.stride; offset += 64)
                    __builtin_prefetch(next + offset, 1, 3);
            }
#endif
            Iron_JsonObject *object =
                iron_rc_init_page_cell(block, window.page, sizeof(*object), 2, tile->cell[0].drop);
            Iron_String *keys = iron_rc_inline_items(object, key_offset);
            Iron_Json *values = iron_rc_inline_items(object, value_offset);
            object->keys = (Iron_List_Iron_String){
                .items = keys, .count = fields, .capacity = fields, .storage_align = IRON_LIST_PACKED};
            object->values = (Iron_List_Iron_Json){
                .items = values, .count = fields, .capacity = fields, .storage_align = IRON_LIST_PACKED};
            memcpy(keys, tile->image + header + key_offset, fields * sizeof(*keys));
            for (unsigned j = 0; j < holes; ++j) {
                unsigned slot = has_array ? tile->number[j].slot : j;
                json_tile_set_number(values + slot, stored ? stored + row * holes + j : NULL,
                                     stored ? NULL : fresh[row].fields + j);
            }
            if (has_array) {
                Iron___RcList__Json *child = iron_rc_init_page_cell(block + tile->cell[1].offset, window.page,
                                                                    sizeof(*child), 0, json_drop_array);
                child->items = (Iron_List_Iron_Json){0};
                values[tile->array_slot].node.tag = Iron_JsonNode_TAG_Arr;
                values[tile->array_slot].node.data.Arr._0 = child;
            }
            Iron_Json *destination;
            if (groups) {
                while (row == ends[group]) {
                    ++group;
                    index = 0;
                }
                destination = groups[group] + index++;
            } else {
                destination = out + row;
            }
            destination->node.tag = Iron_JsonNode_TAG_Obj;
            destination->node.data.Obj._0 = object;
        }
        iron_rc_finish_cell_window(window, window.capacity, tile->cells);
        done += (unsigned)window.capacity;
    }
}

static void json_tile_store(JsonRecordLayout *layout, const JsonFlatTile *t, const unsigned char *cached,
                            const JsonTileNumberRow *numbers, unsigned count,
                            Iron_List_Iron_Json *list) {
    Iron_Json *out = json_slots(list, count);
    if (t->number_fields_only) {
        const JsonTileStoredNumber *stored = (const void *)cached;
        if (t->cells == 2 && t->holes == 1)
            json_tile_store_numbers(layout, t, stored, numbers, count, out, NULL, NULL, 1, true);
        else if (t->cells == 1 && t->holes == 3)
            json_tile_store_numbers(layout, t, stored, numbers, count, out, NULL, NULL, 3, false);
        else
            json_tile_store_numbers(layout, t, stored, numbers, count, out, NULL, NULL, t->holes, t->cells == 2);
        return;
    }
    unsigned done = 0;
    while (done < count) {
        IronRcCellWindow w = iron_rc_open_cell_window(&layout->state->page, t->width, count - done);
        if (cached)
            memcpy(w.block, cached + done * t->width, w.capacity * t->width);
        for (unsigned i = 0; i < w.capacity; ++i) {
            char *raw = w.block + i * w.stride;
            if (!cached) {
                memcpy(raw, t->image, t->width);
                json_tile_numbers((unsigned char *)raw, t, numbers[done + i].fields);
            }
            Iron_JsonObject *o = iron_rc_init_page_cell(raw, w.page, sizeof(*o), 2, t->cell[0].drop);
            for (unsigned k = 1; k < t->cells; ++k) {
                const JsonTileCell *cell = t->cell + k;
                iron_rc_init_page_cell(raw + cell->offset, w.page, cell->payload, 0, cell->drop);
            }
            for (unsigned k = 0; k < t->fixes; ++k) {
                void *target = raw + t->fix[k].target;
                memcpy(raw + t->fix[k].offset, &target, sizeof(target));
            }
            out[done + i].node.tag = Iron_JsonNode_TAG_Obj;
            out[done + i].node.data.Obj._0 = o;
        }
        iron_rc_finish_cell_window(w, w.capacity, t->cells);
        done += (unsigned)w.capacity;
    }
}
/* Hash a few numeric lanes to select bounded candidates for an array. Only
 * the subsequent length check and complete memcmp accept a spelling. */
static bool json_tile_hash(const JsonRecordLayout *l, const JsonFlatTile *t, size_t p, uint32_t *result) {
    if (t->number[0].end < 8 || t->length < 16)
        return false;
    unsigned rows = 0;
    uint64_t hash = UINT64_C(0x9e3779b185ebca87);
    for (; rows < 3; ++rows) {
        if (l->length - p < t->length || l->bytes[p] != '{' || l->bytes[p + t->length - 1] != '}')
            break;
        uint64_t digits;
        memcpy(&digits, l->bytes + p + t->number[0].end - 8, 8);
        hash = (hash ^ digits) * UINT64_C(0x9ddfea08eb382d69);
        if (rows == 2) {
            ++rows;
            break;
        }
        size_t comma = p + t->length;
        /* A comma and following indentation recur in a row layout. The
         * first example can cheaply propose the next sampled row offset. */
        if (comma == l->length || l->bytes[comma] != ',')
            comma = json_record_skip_space(l->bytes, l->length, comma);
        if (comma == l->length || l->bytes[comma] != ',') {
            ++rows;
            break;
        }
        size_t test = t->gap < l->length - comma ? comma + t->gap : l->length;
        if (!t->gap || test >= l->length || l->bytes[test] != '{') {
            test = json_record_skip_space(l->bytes, l->length, comma + 1);
        }
        p = test;
    }
    if (rows < 2)
        return false;
    *result = (uint32_t)((hash ^ (hash >> 31)) >> 16);
    return true;
}
/* Images hold unowned scalar bits and layout metadata. Each occurrence
 * below constructs new RC headers, direct lists, and independent children. */
static bool json_tile_repeated_rows(JsonRecordLayout *l, JsonFlatTile *t, size_t *at, uint32_t hash,
                                    Iron_List_Iron_Json *out) {
    if (!t->sequences)
        return false;
    JsonTileSequence *bucket = t->sequences[hash & (JSON_TILE_SEQUENCES - 1)];
    for (unsigned i = 0; i < JSON_TILE_WAYS; ++i) {
        JsonTileSequence *entry = bucket + i;
        if (!entry->source || entry->hash != hash || entry->length > l->length - *at ||
            l->bytes[*at + entry->length - 1] != ']' || memcmp(l->bytes + *at, entry->source, entry->length))
            continue;
        json_tile_store(l, t, entry->image, NULL, entry->rows, out);
        if (entry->hits < 32)
            ++entry->hits;
        *at += entry->length;
        return true;
    }
    return false;
}
static void json_tile_remember_rows(JsonRecordLayout *l, JsonFlatTile *t, uint32_t hash,
                                    const uint8_t *source, size_t length,
                                    const JsonTileNumberRow *numbers, unsigned rows) {
    if (rows < 2 || rows > 16 || length > 16384)
        return;
    if (!t->sequences)
        t->sequences = calloc(JSON_TILE_SEQUENCES, sizeof(*t->sequences));
    if (!t->sequences)
        return;
    JsonTileSequence *bucket = t->sequences[hash & (JSON_TILE_SEQUENCES - 1)], *entry = bucket;
    for (unsigned i = 0; i < JSON_TILE_WAYS; ++i) {
        if (!bucket[i].source) {
            entry = bucket + i;
            break;
        }
        if (bucket[i].hits <= entry->hits)
            entry = bucket + i;
    }
    size_t width = t->number_fields_only ? t->holes * sizeof(JsonTileStoredNumber) : t->width;
    size_t bytes = rows * width, old = entry->rows * width;
    if (bytes > JSON_TILE_IMAGE_BUDGET - (l->tile_image_bytes - old))
        return;
    unsigned char *image = realloc(entry->image, bytes);
    if (!image)
        return;
    l->tile_image_bytes = l->tile_image_bytes - old + bytes;
    *entry = (JsonTileSequence){
        .source = source, .image = image, .hash = hash, .length = (uint16_t)length, .rows = (uint16_t)rows};
    for (unsigned row = 0; row < rows; ++row) {
        unsigned char *raw = image + row * width;
        if (t->number_fields_only) {
            JsonTileStoredNumber *stored = (void *)raw;
            for (unsigned j = 0; j < t->holes; ++j) {
                stored[j].tag = numbers[row].fields[j].node.tag;
                memcpy(&stored[j].bits, &numbers[row].fields[j].node.data, sizeof(stored[j].bits));
            }
        } else {
            memcpy(raw, t->image, t->width);
            json_tile_numbers(raw, t, numbers[row].fields);
        }
    }
}
/* A mismatch leaves the cursor at the first unfinished object. Complete
 * preceding records already live in their parent and remain independently
 * reachable while the normal grammar resumes. */
static bool json_tile_rows(JsonRecordLayout *l, JsonFlatTile *t, size_t *at, int64_t depth,
                           Iron_List_Iron_Json *out) {
    if (depth < 1 || (t->cells > 1 && depth < 2))
        return false;
    size_t start = *at, p = start;
    uint32_t hash = 0;
    bool have_hash = json_tile_hash(l, t, p, &hash);
    if (have_hash && json_tile_repeated_rows(l, t, &p, hash, out)) {
        *at = p;
        return true;
    }
    while (p < l->length) {
        unsigned rows = 0;
        JsonTileNumberRow numbers[16];
        bool closed = false;
        while (rows < 16 && p < l->length && l->bytes[p] == '{') {
            size_t end = p;
            if (!json_tile_number_row(l, t, &end, numbers[rows].fields))
                break;
            end = json_record_skip_space(l->bytes, l->length, end);
            if (end == l->length || (l->bytes[end] != ']' && l->bytes[end] != ','))
                break;
            ++rows;
            if (l->bytes[end] == ']') {
                p = end + 1;
                closed = true;
                break;
            }
            p = json_record_skip_space(l->bytes, l->length, end + 1);
        }
        if (!rows)
            break;
        if (have_hash && closed)
            json_tile_remember_rows(l, t, hash, l->bytes + start, p - start, numbers, rows);
        json_tile_store(l, t, NULL, numbers, rows, out);
        *at = p;
        if (closed)
            return true;
        if (rows < 16)
            break;
        have_hash = false;
    }
    return false;
}

#endif
