/* Private grammar and object layout for eager records with fixed nested
 * objects. Included after the ordinary record parser and its storage helpers. */
#ifndef IRON_JSON_RECORD_PROGRAM_H
#define IRON_JSON_RECORD_PROGRAM_H

/* A row with fixed nested objects has one checked grammar instruction per
 * scalar or variable-length array. The representative belongs to the current
 * parent list. Nothing in the compiled layout outlives this parsing call. */
enum {
    JSON_PROGRAM_OPS = 48,
    JSON_PROGRAM_OBJECTS = 8,
    JSON_PROGRAM_BYTES = 2640,
    JSON_PROGRAM_PREFIX = 512,
    JSON_PROGRAM_SAMPLE = 32768,
    JSON_PROGRAM_TEXT_SLOTS = 16,
    JSON_PROGRAM_TEXT_BYTES = 64,
    JSON_PROGRAM_CELL_HEADER = 8 + sizeof(Iron_RcHeader) + sizeof(IronAllocHdr)
};
_Static_assert(JSON_PROGRAM_SAMPLE <= UINT16_MAX && JSON_PROGRAM_BYTES <= UINT16_MAX,
               "record source and destination offsets must fit in 16 bits");

/* A field can repeat a short escaped or multibyte spelling. Entries
 * borrow the input only until this record stream ends. Their decoded
 * strings are inline and have no heap reference to transfer or retain. */
typedef struct {
    const uint8_t *spelling;
    Iron_String decoded;
    uint8_t length;
} JsonProgramText;
/* An originally numeric pair can be edited or its lists moved before
 * release. Inspect the current two members before taking the scalar path. */
static void json_drop_record_pair(void *cell) {
    Iron_JsonObject *object = cell;
    if (object->keys.count == 2 && object->values.count == 2 && json_owns_object_lists(object) &&
        !((object->keys.items[0].heap.flags | object->keys.items[1].heap.flags) & 1u) &&
        (unsigned)(object->values.items[0].node.tag | object->values.items[1].node.tag) < Iron_JsonNode_TAG_Str) {
        iron_rc_finish_inline_lists(cell, 2);
        return;
    }
    json_drop_packed_object(cell);
}

typedef struct {
    const JsonRecordNode *node;
    void (*drop)(void *);
    uint16_t cell_offset, keys_offset, values_offset, parent_value_offset;
} JsonProgramObject;
typedef struct {
    uint64_t first, last;
    JsonProgramText *texts;
    uint16_t start, length, destination;
    uint8_t value_width, node_index;
} JsonProgramStep;
typedef struct {
    _Alignas(8) unsigned char image[JSON_PROGRAM_BYTES];
    unsigned heap_keys;
    uint16_t key_refs[JSON_RECORD_NODES];
    const uint8_t *raw;
    size_t begin, previous;
    unsigned objects, steps, deepest, width, metadata;
    uint16_t tail_start, tail_len;
    JsonProgramObject object[JSON_PROGRAM_OBJECTS];
    JsonProgramStep step[JSON_PROGRAM_OPS];
} JsonRecordProgram;
static bool json_program_shape(JsonRecordLayout *layout, JsonRecordProgram *program,
                               const JsonRecordNode *node, size_t *position, unsigned parent, unsigned field,
                               unsigned level) {
    size_t at = *position, n = layout->sample_end;
    if (!node || node->kind != Iron_JsonNode_TAG_Obj || program->objects == JSON_PROGRAM_OBJECTS ||
        node->repeated_text || at >= n || layout->bytes[at++] != '{')
        return false;
    /* Lay out all cell headers, descriptors and keys together. Their value
     * lists follow in the same page, each with its own movable owner anchor. */
    const size_t cell = program->metadata + JSON_PROGRAM_CELL_HEADER;
    const size_t keys = cell + ((sizeof(Iron_JsonObject) + sizeof(void *) + 7) & ~(size_t)7);
    const size_t metadata = (keys + node->count * sizeof(Iron_String) + 7) & ~(size_t)7;
    const size_t values = (program->width - program->metadata + sizeof(void *) + 7) & ~(size_t)7;
    const size_t end = metadata + ((values + node->count * sizeof(Iron_Json) + 7) & ~(size_t)7);
    if (!node->count || end > JSON_PROGRAM_BYTES)
        return false;
    unsigned id = program->objects++;
    JsonProgramObject *object = &program->object[id];
    *object = (JsonProgramObject){.node = node, .cell_offset = (uint16_t)program->metadata,
                                  .keys_offset = (uint16_t)keys, .values_offset = (uint16_t)values};
    object->drop = json_drop_packed_object;
    if (node->count == 2 && node[1].kind < Iron_JsonNode_TAG_Str &&
        layout->nodes[node[1].next].kind < Iron_JsonNode_TAG_Str)
        object->drop = json_drop_record_pair;
    if (id)
        object->parent_value_offset =
            (uint16_t)(program->object[parent].values_offset + field * sizeof(Iron_Json));
    program->width = (unsigned)end;
    program->metadata = (unsigned)metadata;
    if (level > program->deepest)
        program->deepest = level;
    const JsonRecordNode *child = node + 1;
    for (unsigned j = 0; j < node->count; ++j) {
        at = json_record_skip_space(layout->bytes, n, at);
        if (j) {
            if (at == n || layout->bytes[at++] != ',')
                return false;
            at = json_record_skip_space(layout->bytes, n, at);
        }
        if (at == n || layout->bytes[at] != '"')
            return false;
        int64_t member = Iron_jsonnative_key_end(layout->data, (int64_t)at, node->object, j);
        if (member < 0 || (size_t)member >= n)
            return false;
        at = (size_t)member;
        if (child->kind == Iron_JsonNode_TAG_Obj) {
            if (!json_program_shape(layout, program, child, &at, id, j, level + 1))
                return false;
        } else {
            if (program->steps == JSON_PROGRAM_OPS || at < program->previous ||
                at - program->previous > JSON_PROGRAM_PREFIX)
                return false;
            JsonProgramStep *step = program->step + program->steps++;
            *step = (JsonProgramStep){.node_index = (uint8_t)(child - layout->nodes),
                                      .destination = (uint16_t)(values + j * sizeof(Iron_Json)),
                                      .start = (uint16_t)(program->previous - program->begin),
                                      .length = (uint16_t)(at - program->previous)};

            if (step->length) {
                memcpy(&step->first, layout->bytes + program->previous, step->length < 8 ? step->length : 8);
                if (step->length >= 8)
                    memcpy(&step->last, layout->bytes + at - 8, 8);
            }
            size_t end = json_record_skip(layout->bytes, n, at);
            if (end <= at || end >= n)
                return false;
            if (child->kind == Iron_JsonNode_TAG_Str && end - at >= 2 && end - at <= 98)
                step->value_width = (uint8_t)(end - at - 2);
            program->previous = end;
            at = end;
        }
        child = layout->nodes + child->next;
    }
    at = json_record_skip_space(layout->bytes, n, at);
    if (at == n || layout->bytes[at++] != '}')
        return false;
    *position = at;
    return true;
}
/* Preparing the fixed prefix also converts each relative value offset to
 * its final position. Publishing a row then needs one copy of its keys and
 * descriptors, ordinary initialization of each RC header and its backlinks. */
static void json_program_image(JsonRecordProgram *program) {
    for (unsigned i = 0; i < program->objects; ++i) {
        JsonProgramObject *obj = &program->object[i];
        obj->values_offset += (uint16_t)program->metadata;
        if (i) obj->parent_value_offset += (uint16_t)program->metadata;
        size_t count = obj->node->count;
        size_t cell = obj->cell_offset + JSON_PROGRAM_CELL_HEADER;
        size_t keys = obj->keys_offset;
        Iron_JsonObject object = {
            .keys = {.count = count, .capacity = count, .storage_align = IRON_LIST_PACKED},
            .values = {.count = count, .capacity = count, .storage_align = IRON_LIST_PACKED}};
        memcpy(program->image + cell, &object, sizeof(object));
        const Iron_String *original_keys = obj->node->object->keys.items;
        memcpy(program->image + keys, original_keys, count * sizeof(Iron_String));
        for (unsigned j = 0; j < count; ++j)
            if (original_keys[j].heap.flags & 1u)
                program->key_refs[program->heap_keys++] = (uint16_t)(keys + j * sizeof(Iron_String));
    }
    for (unsigned i = 0; i < program->steps; ++i)
        program->step[i].destination += (uint16_t)program->metadata;
}
static bool json_program_prepare(JsonRecordLayout *layout, JsonRecordProgram *program, size_t start) {
    const JsonRecordNode *root = layout->nodes;
    if (root->count < 4 || root->count > 24 || root->repeated_text ||
        layout->sample_end - start > JSON_PROGRAM_SAMPLE)
        return false;
    if (layout->used < 12)
        return false;
    for (unsigned i = 0; i < layout->used; ++i) {
        const JsonRecordNode *element = layout->nodes + i;
        if (element->kind == Iron_JsonNode_TAG_Arr && element->count &&
            element[1].kind >= Iron_JsonNode_TAG_Arr)
            return false;
    }
    *program = (JsonRecordProgram){.raw = layout->bytes + start, .begin = start, .previous = start};
    size_t end = start;
    if (!json_program_shape(layout, program, root, &end, 0, 0, 0) || program->objects < 2 ||
        program->steps < 8 || end - program->previous > JSON_PROGRAM_PREFIX)
        return false;
    json_program_image(program);
    program->tail_start = (uint16_t)(program->previous - start);
    program->tail_len = (uint16_t)(end - program->previous);
    return true;
}
static void json_program_drop_array(void *payload) {
    const Iron_List_Iron_Json *list = &((Iron___RcList__Json *)payload)->items;
    if (list->storage_align == IRON_LIST_PACKED && list->items && ((void **)list->items)[-1] == payload) {
        int64_t i = 0;
        for (; i < list->count; ++i) {
            const Iron_JsonNode *node = &list->items[i].node;
            if ((unsigned)node->tag > Iron_JsonNode_TAG_Str ||
                (node->tag == Iron_JsonNode_TAG_Str && (node->data.Str._0.heap.flags & 1u))) break;
        }
        if (i == list->count) {
            iron_rc_finish_inline_lists(payload, 1);
            return;
        }
    }
    json_drop_array(payload);
}

/* Validate a bounded run of inline strings before reserving its ordinary
 * mutable array. Equal-sized rows normally fit the example's capacity. A
 * longer array grows through the same list operation as a user mutation. */
static bool json_program_string_array(JsonRecordLayout *layout, const JsonRecordNode *example,
                                      size_t *position, Iron_Json *out) {
    const uint8_t *bytes = layout->bytes;
    size_t n = layout->length, p = json_record_skip_space(bytes, n, *position + 1);
    Iron_Json strings[8];
    unsigned count = 0;
    if (p == n) return false;
    if (bytes[p] != ']') {
        for (;;) {
            if (p >= n || bytes[p] != '"' || n - p < 25 || count == sizeof(strings) / sizeof(strings[0]))
                return false;
            if (!json_inline_string(bytes, p + 1, &p, &strings[count].node.data.Str._0)) return false;
            strings[count++].node.tag = Iron_JsonNode_TAG_Str;
            p = json_record_skip_space(bytes, n, p);
            if (p == n) return false;
            if (bytes[p] == ']') break;
            if (bytes[p++] != ',') return false;
            p = json_record_skip_space(bytes, n, p);
        }
    }
    unsigned capacity = count ? (example->count ? example->count : 4) : 0;
    Iron___RcList__Json *array = json_array_in_window(&layout->allocation, &layout->state->page,
                                                      capacity, json_program_drop_array);
    if (!array) return false;
    if (count) memcpy(json_slots(&array->items, count), strings, count * sizeof(strings[0]));
    out->node.tag = Iron_JsonNode_TAG_Arr;
    out->node.data.Arr._0 = array;
    *position = p + 1;
    return true;
}

static inline bool json_program_hint_string(JsonRecordLayout *layout, const JsonProgramStep *step,
                                            size_t *position, Iron_Json *out) {
    size_t p = *position, width = step->value_width, n = layout->length;
    if (width <= IRON_STRING_SSO_MAX || p >= n || n - p <= width + 1 || layout->bytes[p] != '"' ||
        layout->bytes[p + width + 1] != '"')
        return false;
    const uint8_t *s = layout->bytes + p + 1;
    uint64_t bad = 0;
    size_t k = 0;
    uint64_t word;
    for (; k + 8 < width; k += 8) {
        memcpy(&word, s + k, 8);
        bad |= json_special8(word);
    }
    memcpy(&word, s + width - 8, 8);
    bad |= json_special8(word);
    if (bad)
        return false;
    Iron_String *v = &out->node.data.Str._0;
    char *dst = iron_rc_reserve_payload(&layout->allocation, &layout->state->page, width + 1, 0);
    if (!dst) return false;
    iron_string_init_on_page(v, dst, width, layout->allocation.window.page, (uint32_t)width,
                             IRON_STRING_JSON_PLAIN);
    memcpy(dst, s, width);
    out->node.tag = Iron_JsonNode_TAG_Str;
    *position = p + width + 2;
    return true;
}
static inline unsigned json_program_text_bucket(const uint8_t *spelling) {
    uint32_t first;
    memcpy(&first, spelling, sizeof(first));
    return (first * UINT32_C(2654435761)) >> 28;
}

static bool json_program_string(JsonRecordLayout *layout, JsonProgramStep *step,
                                size_t *position, Iron_Json *out) {
    const size_t start = *position, available = layout->length - start;
    const uint8_t *spelling = layout->bytes + start;
    Iron_String *decoded = &out->node.data.Str._0;
    if (step->texts && available >= sizeof(uint32_t)) {
        const JsonProgramText *entry = &step->texts[json_program_text_bucket(spelling)];
        if (entry->spelling && entry->length <= available && spelling[entry->length - 1] == '"' &&
            !memcmp(entry->spelling, spelling, entry->length)) {
            *decoded = entry->decoded;
            out->node.tag = Iron_JsonNode_TAG_Str;
            *position += entry->length;
            return true;
        }
    }
    int64_t end = (int64_t)start;
    if (!json_read_string_with_window(layout->data, &end, layout->handle, decoded, &layout->allocation))
        return false;
    size_t length = (size_t)end - start;
    if (!(decoded->heap.flags & 1u) && length >= sizeof(uint32_t) && length <= JSON_PROGRAM_TEXT_BYTES) {
        if (!step->texts)
            step->texts = calloc(JSON_PROGRAM_TEXT_SLOTS, sizeof(*step->texts));
        if (step->texts)
            step->texts[json_program_text_bucket(spelling)] =
                (JsonProgramText){.spelling = spelling, .decoded = *decoded, .length = (uint8_t)length};
    }
    out->node.tag = Iron_JsonNode_TAG_Str;
    *position = (size_t)end;
    return true;
}

static void json_program_forget_texts(JsonRecordProgram *program) {
    for (unsigned k = 0; k < program->steps; ++k) free(program->step[k].texts);
}

static bool json_program_value(JsonRecordLayout *layout, JsonProgramStep *step, size_t *p,
                               int64_t depth, Iron_Json *out) {
    size_t at = *p, n = layout->length;
    if (at >= n)
        return false;
    unsigned c = layout->bytes[at];
    if (c == '"') {
        if (step->value_width > IRON_STRING_SSO_MAX) {
            if (json_program_hint_string(layout, step, p, out))
                return true;
        } else if (n - at >= 25) {
            size_t next;
            if (json_inline_string(layout->bytes, at + 1, &next, &out->node.data.Str._0)) {
                out->node.tag = Iron_JsonNode_TAG_Str;
                *p = next;
                return true;
            }
        }
        return json_program_string(layout, step, p, out);
    }
    if ((unsigned)(c - '0') < 10 || c == '-')
        return json_record_number(layout, p, out);
    const JsonRecordNode *node = &layout->nodes[step->node_index];
    if (c == '[' && depth > node->depth) {
        if (json_program_string_array(layout, node, p, out)) return true;
        iron_rc_commit_payload(&layout->allocation);
        return json_record_array(layout, node, p, depth - node->depth, out);
    }
    if (c == 't' && n - at >= 4 && !memcmp(layout->bytes + at, "true", 4)) {
        out->node.tag = Iron_JsonNode_TAG_Bool;
        out->node.data.Bool._0 = true;
        *p = at + 4;
        return true;
    }
    if (c == 'f' && n - at >= 5 && !memcmp(layout->bytes + at, "false", 5)) {
        out->node.tag = Iron_JsonNode_TAG_Bool;
        out->node.data.Bool._0 = false;
        *p = at + 5;
        return true;
    }
    if (c == 'n' && n - at >= 4 && !memcmp(layout->bytes + at, "null", 4)) {
        out->node.tag = Iron_JsonNode_TAG_Null;
        *p = at + 4;
        return true;
    }
    iron_rc_commit_payload(&layout->allocation);
    return json_record_value(layout, node, p, depth - node->depth, out);
}
static unsigned char *json_program_allocate(JsonRecordLayout *layout, const JsonRecordProgram *program,
                                            Iron_JsonObject **root) {
    unsigned char *raw = (void *)iron_rc_reserve_payload(&layout->allocation, &layout->state->page,
                                                       program->width, program->objects);
    if (!raw) return NULL;
    memcpy(raw, program->image, program->metadata);
    for (unsigned i = 0; i < program->objects; ++i) {
        const JsonProgramObject *shape = &program->object[i];
        Iron_JsonObject *object = iron_rc_init_page_cell((char *)raw + shape->cell_offset,
                                                         layout->allocation.window.page, sizeof(*object),
                                                         2, shape->drop);
        object->keys.items = (void *)(raw + shape->keys_offset);
        ((void **)object->keys.items)[-1] = object;
        object->values.items = (void *)(raw + shape->values_offset);
        ((void **)object->values.items)[-1] = object;
        if (i) {
            Iron_Json *parent_value = (void *)(raw + shape->parent_value_offset);
            parent_value->node.tag = Iron_JsonNode_TAG_Obj;
            parent_value->node.data.Obj._0 = object;
        } else {
            *root = object;
        }
    }
    for (unsigned i = 0; i < program->heap_keys; ++i)
        iron_string_retain((void *)(raw + program->key_refs[i]));
    return raw;
}
static bool json_program_parse(JsonRecordLayout *layout, JsonRecordProgram *program, size_t *position,
                               int64_t depth, Iron_Json *out) {
    if (!program->objects || (int64_t)program->deepest >= depth)
        return false;
    size_t p = *position, n = layout->length;
    Iron_JsonObject *object = NULL;
    unsigned char *raw = json_program_allocate(layout, program, &object);
    if (!raw) return false;
    JsonProgramStep *end = program->step + program->steps;
    JsonProgramStep *step = program->step;
    for (; step < end; ++step) {
        if (step->length && !json_record_match_bytes(layout->bytes + p, n - p, program->raw + step->start,
                                                     step->length, step->first, step->last))
            goto bad;
        p += step->length;
        if (!json_program_value(layout, step, &p, depth, (Iron_Json *)(raw + step->destination)))
            goto bad;
    }
    if (n - p < program->tail_len ||
        memcmp(layout->bytes + p, program->raw + program->tail_start, program->tail_len))
        goto bad;
    out->node.tag = Iron_JsonNode_TAG_Obj;
    out->node.data.Obj._0 = object;
    *position = p + program->tail_len;
    return true;
bad:
    /* Completed values and nested objects already own their resources. A
     * rejected field never transfers ownership. Initialize it and the other
     * untouched slots before the ordinary destructor visits the partial row. */
    for (; step < end; ++step)
        ((Iron_Json *)(raw + step->destination))->node.tag = Iron_JsonNode_TAG_Null;
    iron_rc_release(object);
    return false;
}

#endif
