/* Destruction of adjacent, individually mutable object records. */
#ifndef IRON_JSON_FLAT_RELEASE_H
#define IRON_JSON_FLAT_RELEASE_H

static void json_drop_packed_object(void *);
static void json_drop_array(void *);
static void json_drop_leaf_record(void *cell) { json_drop_packed_object(cell); }
static void json_drop_empty_child_record(void *cell) { json_drop_packed_object(cell); }

static bool json_original_lists(const Iron_JsonObject *o, size_t count) {
    if (o->keys.count != (int64_t)count || o->values.count != (int64_t)count ||
        o->keys.storage_align != IRON_LIST_PACKED || o->values.storage_align != IRON_LIST_PACKED)
        return false;
    const char *keys = (const char *)o + ((sizeof(*o) + sizeof(void *) + 7) & ~(size_t)7);
    const char *values = keys + ((count * sizeof(Iron_String) + sizeof(void *) + 7) & ~(size_t)7);
    return (const char *)o->keys.items == keys && (const char *)o->values.items == values &&
           ((const void *const *)keys)[-1] == o && ((const void *const *)values)[-1] == o;
}
static size_t json_finish_leaf_records(void *last, size_t stride, size_t count) {
    size_t verified = 0;
    for (uintptr_t address = (uintptr_t)last; verified < count; address -= stride) {
        const Iron_JsonObject *o = (void *)address;
        size_t n = (size_t)o->keys.count;
        if (!n || n > 8 || !json_original_lists(o, n))
            break;
        unsigned i = 0;
        for (; i < n; ++i) {
            const Iron_JsonNode *field = &o->values.items[i].node;
            if ((o->keys.items[i].heap.flags & 1u) || (unsigned)field->tag > Iron_JsonNode_TAG_Str ||
                (field->tag == Iron_JsonNode_TAG_Str && (field->data.Str._0.heap.flags & 1u)))
                break;
        }
        if (i != n)
            break;
        ++verified;
    }
    return verified;
}
static size_t json_finish_empty_arrays(void *last, size_t stride, size_t count) {
    size_t i = 0;
    for (uintptr_t address = (uintptr_t)last; i < count; address -= stride) {
        const Iron___RcList__Json *a = (void *)address;
        if (a->items.items || a->items.count || a->items.capacity || a->items.storage_align)
            break;
        ++i;
    }
    return i;
}
/* Only the runtime's exclusive-parent callback inspects mutable fields. A
 * second exclusive callback inspects the separately retained or moved child. */
static size_t json_finish_child_records(void *last, size_t stride, size_t count) {
    const Iron_JsonObject *first = last;
    if (count < 2 || !json_original_lists(first, 2))
        return 0;
    unsigned field = first->values.items[0].node.tag == Iron_JsonNode_TAG_Arr ? 0 : 1;
    size_t verified = 0;
    uintptr_t last_child = 0;
    for (uintptr_t address = (uintptr_t)last; verified < count; address -= stride) {
        const Iron_JsonObject *o = (void *)address;
        if (!json_original_lists(o, 2) || ((o->keys.items[0].heap.flags | o->keys.items[1].heap.flags) & 1u))
            break;
        const Iron_JsonNode *v = &o->values.items[field].node, *other = &o->values.items[1 - field].node;
        if (v->tag != Iron_JsonNode_TAG_Arr || (unsigned)other->tag > Iron_JsonNode_TAG_Str ||
            (other->tag == Iron_JsonNode_TAG_Str && (other->data.Str._0.heap.flags & 1u)))
            break;
        uintptr_t child = (uintptr_t)v->data.Arr._0;
        if (!verified) {
            if (child <= address || child - address >= stride)
                break;
            last_child = child;
        } else if (last_child - child != verified * stride)
            break;
        ++verified;
    }
    if (verified < 2)
        return 0;
    return iron_rc_release_leaf_run((void *)last_child, verified, stride, 0, json_drop_array,
                                    json_finish_empty_arrays);
}
static size_t json_release_flat_records(const Iron_Json *last, size_t count) {
    if (last[-1].node.tag != Iron_JsonNode_TAG_Obj || last[-2].node.tag != Iron_JsonNode_TAG_Obj)
        return 0;
    uintptr_t address = (uintptr_t)last->node.data.Obj._0, prev = (uintptr_t)last[-1].node.data.Obj._0;
    if (prev >= address)
        return 0;
    size_t stride = address - prev;
    if (stride > 2048 || prev - (uintptr_t)last[-2].node.data.Obj._0 != stride)
        return 0;
    void (*drop)(void *) = iron_rc_header_of((void *)address)->drop_fn;
    if (drop != json_drop_leaf_record && drop != json_drop_empty_child_record)
        return 0;
    size_t n = 3;
    while (n < count && n < 64 && last[-(ptrdiff_t)n].node.tag == Iron_JsonNode_TAG_Obj &&
           address - (uintptr_t)last[-(ptrdiff_t)n].node.data.Obj._0 == n * stride)
        ++n;
    return iron_rc_release_leaf_run((void *)address, n, stride, 2, drop,
                                    drop == json_drop_leaf_record ? json_finish_leaf_records
                                                                  : json_finish_child_records);
}

#endif
