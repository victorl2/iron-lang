/* Private, parse-scoped reconstruction of a previously verified object.
 * The source representative stays owned until its entry is replaced or the
 * builder is dropped. The returned DOM owns a fresh cell for every container. */
#ifndef IRON_JSON_REPEATED_H
#define IRON_JSON_REPEATED_H

enum {
    JSON_COPY_BUCKETS = 64, JSON_COPY_WAYS = 2, JSON_COPY_NODES = 120,
    JSON_COPY_MIN_BYTES = 1024, JSON_COPY_MAX_BYTES = 16384, JSON_COPY_PLAN_BUDGET = 65536
};

typedef struct {
    const void *source;
    uint64_t heap_keys, heap_values;
    uint8_t parent, field, kind, count;
} JsonCopyNode;

typedef struct {
    unsigned count, depth;
    JsonCopyNode nodes[];
} JsonCopyLayout;

typedef struct {
    Iron_JsonObject *object;
    JsonCopyLayout *layout;
    const uint8_t *raw;
    uint32_t hash;
    uint16_t length;
    uint8_t hits;
    bool unsupported;
} JsonCopyEntry;

typedef struct JsonObjectSamples {
    size_t plan_bytes;
    JsonCopyEntry entries[JSON_COPY_BUCKETS][JSON_COPY_WAYS];
} JsonObjectSamples;

static size_t json_copy_layout_size(unsigned count) {
    return sizeof(JsonCopyLayout) + count * sizeof(JsonCopyNode);
}

static void json_forget_object_samples(JsonObjectSamples *samples) {
    if (!samples) return;
    for (size_t i = 0; i < JSON_COPY_BUCKETS; ++i) {
        for (size_t j = 0; j < JSON_COPY_WAYS; ++j) {
            JsonCopyEntry *entry = &samples->entries[i][j];
            if (entry->object) iron_rc_release(entry->object);
            free(entry->layout);
        }
    }
    free(samples);
}

/* A preorder list describes where every nested mutable member belongs.
 * All topology and ownership checks finish before a new cell is allocated. */
static bool json_describe_copy(const Iron_JsonNode *v, unsigned level, unsigned parent, unsigned field,
                               JsonCopyNode *nodes, unsigned *count, unsigned *depth) {
    if (*count == JSON_COPY_NODES || level > 16) return false;
    unsigned index = (*count)++;
    JsonCopyNode *node = &nodes[index];
    *node = (JsonCopyNode){.parent = (uint8_t)parent, .field = (uint8_t)field, .kind = (uint8_t)v->tag};
    if (*depth < level) *depth = level;
    const Iron_List_Iron_Json *members;
    if (v->tag == Iron_JsonNode_TAG_Obj) {
        const Iron_JsonObject *object = v->data.Obj._0;
        if (!object || (uint64_t)object->keys.count > 64 || object->keys.count != object->values.count) return false;
        node->source = object;
        for (int64_t i = 0; i < object->keys.count; ++i)
            if (object->keys.items[i].heap.flags & 1u) node->heap_keys |= UINT64_C(1) << i;
        members = &object->values;
    } else {
        const Iron___RcList__Json *array = v->data.Arr._0;
        if (!array || (uint64_t)array->items.count > 64) return false;
        node->source = array;
        members = &array->items;
    }
    node->count = (uint8_t)members->count;
    for (unsigned i = 0; i < node->count; ++i) {
        const Iron_JsonNode *child = &members->items[i].node;
        if (child->tag == Iron_JsonNode_TAG_Str) {
            if (child->data.Str._0.heap.flags & 1u) node->heap_values |= UINT64_C(1) << i;
        } else if (child->tag == Iron_JsonNode_TAG_Arr || child->tag == Iron_JsonNode_TAG_Obj) {
            if (!json_describe_copy(child, level + 1, index, i, nodes, count, depth)) return false;
        }
    }
    return true;
}

static JsonCopyLayout *json_learn_copy(JsonCopyEntry *entry, JsonObjectSamples *samples) {
    JsonCopyNode nodes[JSON_COPY_NODES];
    unsigned count = 0, depth = 0;
    Iron_JsonNode root = {.tag = Iron_JsonNode_TAG_Obj, .data.Obj._0 = entry->object};
    if (!json_describe_copy(&root, 1, 0, 0, nodes, &count, &depth)) {
        entry->unsupported = true;
        return NULL;
    }
    size_t size = json_copy_layout_size(count);
    if (size > JSON_COPY_PLAN_BUDGET - samples->plan_bytes) return NULL;
    JsonCopyLayout *layout = malloc(size);
    if (!layout) return NULL;
    layout->count = count;
    layout->depth = depth;
    memcpy(layout->nodes, nodes, count * sizeof(*nodes));
    samples->plan_bytes += size;
    entry->layout = layout;
    return layout;
}

static Iron_Json json_copy_object(JsonBuilder *state, const JsonCopyLayout *layout) {
    Iron_Json root;
    Iron_Json *fields[JSON_COPY_NODES];
    for (unsigned i = 0; i < layout->count; ++i) {
        const JsonCopyNode *node = &layout->nodes[i];
        Iron_Json *out = i ? &fields[node->parent][node->field] : &root;
        const Iron_List_Iron_Json *original;
        Iron_List_Iron_Json *members;
        if (node->kind == Iron_JsonNode_TAG_Obj) {
            const Iron_JsonObject *source = node->source;
            Iron_JsonObject *object = json_packed_object(&state->page, node->count);
            if (node->count) memcpy(object->keys.items, source->keys.items, node->count * sizeof(Iron_String));
            for (uint64_t mask = node->heap_keys; mask; mask &= mask - 1)
                iron_string_retain(&object->keys.items[__builtin_ctzll(mask)]);
            original = &source->values;
            members = &object->values;
            out->node.tag = Iron_JsonNode_TAG_Obj;
            out->node.data.Obj._0 = object;
        } else {
            const Iron___RcList__Json *source = node->source;
            void *items;
            Iron___RcList__Json *array = iron_rc_page_alloc_with_list(&state->page, sizeof(*array),
                    node->count * sizeof(Iron_Json), node->count ? 1 : 0, json_drop_array, &items);
            array->items = (Iron_List_Iron_Json){.items = items, .count = node->count, .capacity = node->count,
                                                  .storage_align = node->count ? IRON_LIST_PACKED : 0};
            original = &source->items;
            members = &array->items;
            out->node.tag = Iron_JsonNode_TAG_Arr;
            out->node.data.Arr._0 = array;
        }
        fields[i] = members->items;
        if (node->count) memcpy(members->items, original->items, node->count * sizeof(Iron_Json));
        for (uint64_t mask = node->heap_values; mask; mask &= mask - 1)
            iron_string_retain(&members->items[__builtin_ctzll(mask)].node.data.Str._0);
        /* Nested pointer slots are filled by subsequent preorder entries,
         * before the root becomes visible outside this constructor. */
    }
    return root;
}

static JsonBuilder *json_object_source(Iron_Optional_Iron_JsonBuildContext_ handle,
                                       Iron_View_uint8_t data, int64_t start) {
    if (start < 0 || data.len < JSON_TEXT_MIN_INPUT || start > data.len - JSON_COPY_MIN_BYTES) return NULL;
    JsonBuilder *state = json_builder(handle);
    if (!state || state->text_hits < 2 || state->source.heap.data != (const char *)data.ptr ||
        state->source.heap.byte_length != (size_t)data.len) return NULL;
    return state;
}

/* Look up the complete spelling before disturbing another builder's open
 * payload window. Only constructing the matched copy allocates on its cursor. */
static const JsonCopyLayout *json_find_object_copy(Iron_Optional_Iron_JsonBuildContext_ handle,
                                                   Iron_View_uint8_t data, int64_t start, int64_t depth,
                                                   int64_t *end) {
    JsonBuilder *state = json_object_source(handle, data, start);
    if (!state || !state->object_samples || depth < 1) return NULL;
    uint32_t hash = json_record_hash(data.ptr + start);
    JsonCopyEntry *bucket = state->object_samples->entries[hash & (JSON_COPY_BUCKETS - 1)];
    for (size_t i = 0; i < JSON_COPY_WAYS; ++i) {
        JsonCopyEntry *entry = &bucket[i];
        if (!entry->raw || entry->unsupported || entry->hash != hash || entry->length > data.len - start ||
            data.ptr[start + entry->length - 1] != '}' || memcmp(entry->raw, data.ptr + start, entry->length))
            continue;
        JsonCopyLayout *layout = entry->layout ? entry->layout : json_learn_copy(entry, state->object_samples);
        if (!layout || layout->depth > (uint64_t)depth) continue;
        if (entry->hits < UINT8_MAX) ++entry->hits;
        *end = start + entry->length;
        return layout;
    }
    return NULL;
}

Iron_Json Iron_jsonnative_repeated_object(Iron_Optional_Iron_JsonBuildContext_ handle, Iron_View_uint8_t data,
                                          int64_t start, int64_t depth, int64_t *end) {
    const JsonCopyLayout *layout = json_find_object_copy(handle, data, start, depth, end);
    return layout ? json_copy_object(json_builder(handle), layout) : (Iron_Json){0};
}

void Iron_jsonnative_sample_object(Iron_Optional_Iron_JsonBuildContext_ handle, Iron_View_uint8_t data,
                                   int64_t start, int64_t end, Iron_Json value) {
    if (start < 0 || end < start || end > data.len || end - start < JSON_COPY_MIN_BYTES ||
        end - start > JSON_COPY_MAX_BYTES || value.node.tag != Iron_JsonNode_TAG_Obj || !value.node.data.Obj._0)
        return;
    JsonBuilder *state = json_object_source(handle, data, start);
    if (!state) return;
    if (!state->object_samples) state->object_samples = calloc(1, sizeof(*state->object_samples));
    JsonObjectSamples *samples = state->object_samples;
    if (!samples) return;
    uint32_t hash = json_record_hash(data.ptr + start);
    JsonCopyEntry *bucket = samples->entries[hash & (JSON_COPY_BUCKETS - 1)], *slot = bucket;
    for (size_t i = 0; i < JSON_COPY_WAYS; ++i) {
        if (!bucket[i].object) { slot = &bucket[i]; break; }
        if (bucket[i].hits <= slot->hits) slot = &bucket[i];
    }
    if (slot->layout) {
        samples->plan_bytes -= json_copy_layout_size(slot->layout->count);
        free(slot->layout);
    }
    iron_rc_retain(value.node.data.Obj._0);
    if (slot->object) iron_rc_release(slot->object);
    *slot = (JsonCopyEntry){.object = value.node.data.Obj._0, .raw = data.ptr + start,
                            .length = (uint16_t)(end - start), .hash = hash};
}
#endif
