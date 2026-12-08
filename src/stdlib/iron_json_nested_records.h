/* Private parse-local storage for repeated arrays of record groups. A group
 * has scalar fields and one array of flat numeric records. Every replay
 * constructs the entire graph with new, independently mutable containers. */
#ifndef IRON_JSON_NESTED_RECORDS_H
#define IRON_JSON_NESTED_RECORDS_H

enum {
    JSON_GROUP_BUCKETS = 16, JSON_GROUP_WAYS = 24, JSON_GROUP_FIELDS = 8,
    JSON_GROUP_MAX = 24, JSON_GROUP_ROWS = 384,
    JSON_GROUP_MIN_BYTES = 512, JSON_GROUP_MAX_BYTES = 32768
};

typedef struct {
    const uint8_t *spelling;
    size_t size;
    uint32_t hash;
    uint16_t length, groups, hits;
    uint16_t counts[JSON_GROUP_MAX];
    /* Scalar values for each wrapper, followed by numeric row values. */
    Iron_Json fields[];
} JsonGroupSpelling;

typedef struct JsonRecordGroups {
    const JsonRecordNode *wrapper;
    const JsonFlatTile *tile;
    size_t sample_offset;
    size_t value_offset, object_bytes;
    unsigned array_field;
    JsonGroupSpelling *buckets[JSON_GROUP_BUCKETS][JSON_GROUP_WAYS];
} JsonRecordGroups;

static void json_learn_groups(JsonRecordLayout *layout, JsonRecordNode *wrapper, size_t sample) {
    if (!layout->tile_count || layout->group_count == JSON_RECORD_TILE_LIMIT ||
        wrapper->kind != Iron_JsonNode_TAG_Obj || wrapper->count < 2 || wrapper->count > JSON_GROUP_FIELDS ||
        wrapper->has_heap_keys || wrapper->flat_tile) return;
    const JsonRecordNode *child = wrapper + 1;
    const JsonFlatTile *tile = NULL;
    unsigned field = 0;
    for (unsigned i = 0; i < wrapper->count; ++i) {
        if (child->kind == Iron_JsonNode_TAG_Arr && child->count && child[1].flat_tile &&
            child[1].flat_tile->number_fields_only) {
            if (tile) return;
            tile = child[1].flat_tile;
            field = i;
        } else if (child->kind > Iron_JsonNode_TAG_Str) return;
        child = layout->nodes + child->next;
    }
    if (!tile) return;
    JsonRecordGroups *groups = calloc(1, sizeof(*groups));
    if (!groups) return;
    const size_t key_offset = (sizeof(Iron_JsonObject) + sizeof(void *) + 7) & ~(size_t)7;
    groups->value_offset = json_object_values_offset(wrapper->count);
    groups->object_bytes = 8 + sizeof(Iron_RcHeader) + sizeof(IronAllocHdr) + key_offset +
                           groups->value_offset + wrapper->count * sizeof(Iron_Json);
    groups->tile = tile;
    groups->wrapper = wrapper;
    groups->array_field = field;
    groups->sample_offset = (size_t)(tile->spelling - layout->bytes) - sample;
    layout->groups[layout->group_count++] = groups;
    wrapper->group_id = (uint8_t)layout->group_count;
}

static void json_forget_groups(JsonRecordLayout *layout) {
    for (unsigned i = 0; i < layout->group_count; ++i) {
        JsonRecordGroups *groups = layout->groups[i];
        for (unsigned j = 0; j < JSON_GROUP_BUCKETS; ++j)
            for (unsigned k = 0; k < JSON_GROUP_WAYS && groups->buckets[j][k]; ++k)
                free(groups->buckets[j][k]);
        free(groups);
    }
}

static inline uint32_t json_group_hash(JsonRecordLayout *layout, const JsonRecordGroups *groups, size_t start) {
    size_t first = json_record_skip_space(layout->bytes, layout->length, start + 1);
    uint32_t hash = 0;
    if (groups->sample_offset < layout->length - first)
        json_tile_hash(layout, groups->tile, first + groups->sample_offset, &hash);
    return hash;
}

static inline Iron___RcList__Json *json_group_array(JsonRecordLayout *layout, IronRcPayloadCursor *cursor,
                                                    unsigned count) {
    Iron___RcList__Json *array = json_array_in_window(cursor, &layout->state->page, count, json_drop_array);
    if (!array) {
        iron_rc_commit_payload(cursor);
        void *items;
        array = iron_rc_page_alloc_with_list(&layout->state->page, sizeof(*array), count * sizeof(Iron_Json),
                                             count ? 1 : 0, json_drop_array, &items);
        array->items = (Iron_List_Iron_Json){.items = items, .capacity = count,
                                             .storage_align = count ? IRON_LIST_PACKED : 0};
    }
    array->items.count = count;
    return array;
}

/* Reserve separate ordinary container cells in one construction window. Both
 * acquire their own backing credit and the lists retain their own owner. */
static inline Iron_JsonObject *json_build_group_wrapper(JsonRecordLayout *layout, IronRcPayloadCursor *cursor,
                                                        const JsonRecordGroups *groups, unsigned count,
                                                        Iron___RcList__Json **inner) {
    const size_t header = 8 + sizeof(Iron_RcHeader) + sizeof(IronAllocHdr);
    const size_t key_offset = (sizeof(Iron_JsonObject) + sizeof(void *) + 7) & ~(size_t)7;
    unsigned fields = groups->wrapper->count;
    size_t value_offset = groups->value_offset;
    size_t object_bytes = groups->object_bytes;
    size_t item_offset = count ? (sizeof(**inner) + sizeof(void *) + 7) & ~(size_t)7 : sizeof(**inner);
    size_t bytes = object_bytes + header + item_offset + count * sizeof(Iron_Json);
    char *block = iron_rc_reserve_payload(cursor, &layout->state->page, bytes, 2);
    Iron_JsonObject *object;
    if (!block) {
        iron_rc_commit_payload(cursor);
        object = json_packed_object(&layout->state->page, fields);
        *inner = json_group_array(layout, cursor, count);
        return object;
    }
    IronRcPage *page = cursor->window.page;
    object = iron_rc_init_page_cell(block, page, sizeof(*object), 2, json_drop_packed_object);
    json_init_object_lists(object, iron_rc_inline_items(object, key_offset), fields, value_offset, false);
    Iron___RcList__Json *array = iron_rc_init_page_cell(block + object_bytes, page, sizeof(*array),
                                                        count ? 1 : 0, json_drop_array);
    array->items = (Iron_List_Iron_Json){.items = count ? iron_rc_inline_items(array, item_offset) : NULL,
                                         .count = count, .capacity = count,
                                         .storage_align = count ? IRON_LIST_PACKED : 0};
    *inner = array;
    return object;
}

static Iron___RcList__Json *json_build_group_array(JsonRecordLayout *layout, const JsonRecordGroups *groups,
                                                   const JsonGroupSpelling *entry) {
    const JsonFlatTile *tile = groups->tile;
    const unsigned fields = groups->wrapper->count;
    const JsonTileStoredNumber *numbers = (const void *)(entry->fields + entry->groups * fields);
    IronRcPayloadCursor cursor = {0};
    Iron___RcList__Json *outer = json_group_array(layout, &cursor, entry->groups);
    /* Gather the final list destinations before opening the contiguous
     * leaf-cell window. Empty inner arrays have no backing list. */
    Iron_Json *destinations[JSON_GROUP_MAX];
    unsigned ends[JSON_GROUP_MAX], total = 0;
    for (unsigned i = 0; i < entry->groups; ++i) {
        Iron___RcList__Json *inner;
        Iron_JsonObject *object = json_build_group_wrapper(layout, &cursor, groups, entry->counts[i], &inner);
        memcpy(object->keys.items, groups->wrapper->object->keys.items, fields * sizeof(Iron_String));
        memcpy(object->values.items, entry->fields + i * fields, fields * sizeof(Iron_Json));
        object->values.items[groups->array_field] =
            (Iron_Json){.node = {.tag = Iron_JsonNode_TAG_Arr, .data.Arr._0 = inner}};
        outer->items.items[i] = (Iron_Json){.node = {.tag = Iron_JsonNode_TAG_Obj, .data.Obj._0 = object}};
        destinations[i] = inner->items.items;
        total += entry->counts[i];
        ends[i] = total;
    }
    iron_rc_commit_payload(&cursor);
    if (tile->cells == 2 && tile->holes == 1)
        json_tile_store_numbers(layout, tile, numbers, NULL, total, NULL, destinations, ends, 1, true);
    else if (tile->cells == 1 && tile->holes == 3)
        json_tile_store_numbers(layout, tile, numbers, NULL, total, NULL, destinations, ends, 3, false);
    else
        json_tile_store_numbers(layout, tile, numbers, NULL, total, NULL, destinations, ends, tile->holes,
                                tile->cells == 2);
    return outer;
}

static bool json_replay_groups(JsonRecordLayout *layout, JsonRecordGroups *groups, uint32_t hash,
                               size_t *position, Iron_Json *out) {
    size_t p = *position;
    JsonGroupSpelling **bucket = groups->buckets[hash & (JSON_GROUP_BUCKETS - 1)];
    for (unsigned i = 0; i < JSON_GROUP_WAYS && bucket[i]; ++i) {
        JsonGroupSpelling *entry = bucket[i];
        if (entry->hash != hash || entry->length > layout->length - p || layout->bytes[p + entry->length - 1] != ']' ||
            memcmp(entry->spelling, layout->bytes + p, entry->length)) continue;
        out->node.tag = Iron_JsonNode_TAG_Arr;
        out->node.data.Arr._0 = json_build_group_array(layout, groups, entry);
        *position = p + entry->length;
        if (entry->hits < 32) ++entry->hits;
        return true;
    }
    return false;
}

static inline bool json_group_object_matches(const Iron_JsonNode *value, const Iron_String *keys, unsigned count) {
    if (value->tag != Iron_JsonNode_TAG_Obj || !value->data.Obj._0) return false;
    const Iron_JsonObject *object = value->data.Obj._0;
    return object->values.count == (int64_t)count && object->keys.count == (int64_t)count &&
           !memcmp(object->keys.items, keys, count * sizeof(*keys));
}

/* Inspect the completed first tree before remembering any scalar bits. An
 * unexpected field, nonempty child, or independently owned string declines
 * the spelling. The table contains no container or string-owner pointers. */
static bool json_save_group_row(const JsonFlatTile *tile, const Iron_String *keys, const Iron_JsonNode *value,
                                JsonTileStoredNumber *numbers) {
    unsigned fields = tile->holes + (tile->cells == 2);
    if (!json_group_object_matches(value, keys, fields)) return false;
    const Iron_JsonObject *row = value->data.Obj._0;
    if (tile->cells == 2) {
        const Iron_JsonNode *array = &row->values.items[tile->array_slot].node;
        if (array->tag != Iron_JsonNode_TAG_Arr || !array->data.Arr._0 || array->data.Arr._0->items.count)
            return false;
    }
    for (unsigned i = 0; i < tile->holes; ++i) {
        const Iron_JsonNode *number = &row->values.items[tile->number[i].slot].node;
        if (number->tag != Iron_JsonNode_TAG_Int && number->tag != Iron_JsonNode_TAG_Float) return false;
        numbers[i].tag = number->tag;
        memcpy(&numbers[i].bits, &number->data, sizeof(numbers[i].bits));
    }
    return true;
}

static void json_remember_groups(JsonRecordLayout *layout, JsonRecordGroups *groups, uint32_t hash,
                                 size_t start, size_t end, const Iron___RcList__Json *outer) {
    if (outer->items.count <= 0 || outer->items.count > JSON_GROUP_MAX ||
        end - start < JSON_GROUP_MIN_BYTES || end - start > JSON_GROUP_MAX_BYTES)
        return;
    unsigned count = (unsigned)outer->items.count;
    const unsigned fields = groups->wrapper->count;
    const Iron___RcList__Json *arrays[JSON_GROUP_MAX];
    unsigned total = 0;
    for (unsigned i = 0; i < count; ++i) {
        const Iron_JsonNode *value = &outer->items.items[i].node;
        if (!json_group_object_matches(value, groups->wrapper->object->keys.items, fields)) return;
        const Iron_JsonObject *object = value->data.Obj._0;
        const Iron_JsonNode *array = &object->values.items[groups->array_field].node;
        if (array->tag != Iron_JsonNode_TAG_Arr || !array->data.Arr._0) return;
        arrays[i] = array->data.Arr._0;
        if ((uint64_t)arrays[i]->items.count > JSON_GROUP_ROWS - total) return;
        total += (unsigned)arrays[i]->items.count;
        for (unsigned j = 0; j < fields; ++j) {
            if (j == groups->array_field) continue;
            const Iron_JsonNode *scalar = &object->values.items[j].node;
            if ((unsigned)scalar->tag > Iron_JsonNode_TAG_Str ||
                (scalar->tag == Iron_JsonNode_TAG_Str && (scalar->data.Str._0.heap.flags & 1u))) return;
        }
    }

    JsonGroupSpelling **bucket = groups->buckets[hash & (JSON_GROUP_BUCKETS - 1)], **slot = bucket;
    for (unsigned i = 0; i < JSON_GROUP_WAYS; ++i) {
        if (!bucket[i]) { slot = bucket + i; break; }
        if (bucket[i]->hits <= (*slot)->hits) slot = bucket + i;
    }
    const JsonFlatTile *tile = groups->tile;
    size_t size = sizeof(JsonGroupSpelling) + count * fields * sizeof(Iron_Json) +
                  total * tile->holes * sizeof(JsonTileStoredNumber);
    size_t old_size = *slot ? (*slot)->size : 0;
    if (size > JSON_TILE_IMAGE_BUDGET - (layout->tile_image_bytes - old_size)) return;
    JsonGroupSpelling *entry = malloc(size);
    if (!entry) return;
    JsonTileStoredNumber *numbers = (void *)(entry->fields + count * fields);
    const size_t header = 8 + sizeof(Iron_RcHeader) + sizeof(IronAllocHdr);
    const size_t key_offset = (sizeof(Iron_JsonObject) + sizeof(void *) + 7) & ~(size_t)7;
    const Iron_String *row_keys = (const void *)(tile->image + header + key_offset);
    for (unsigned i = 0; i < count; ++i) {
        const Iron_JsonObject *object = outer->items.items[i].node.data.Obj._0;
        Iron_Json *fixed = entry->fields + i * fields;
        memcpy(fixed, object->values.items, fields * sizeof(*fixed));
        fixed[groups->array_field] = (Iron_Json){0};
        unsigned rows = (unsigned)arrays[i]->items.count;
        entry->counts[i] = (uint16_t)rows;
        for (unsigned j = 0; j < rows; ++j) {
            if (!json_save_group_row(tile, row_keys, &arrays[i]->items.items[j].node, numbers)) {
                free(entry);
                return;
            }
            numbers += tile->holes;
        }
    }
    entry->spelling = layout->bytes + start;
    entry->size = size;
    entry->hash = hash;
    entry->length = (uint16_t)(end - start);
    entry->groups = (uint16_t)count;
    entry->hits = 0;
    layout->tile_image_bytes = layout->tile_image_bytes - old_size + size;
    free(*slot);
    *slot = entry;
}

#endif
