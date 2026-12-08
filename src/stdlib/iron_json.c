/* iron_json.c -- strict RFC 8259 JSON scanner and streaming writer.
 *
 * Scanner: one pass over the input that validates the grammar, UTF-8 and
 * escapes, decodes strings and numbers, and records the document as a
 * tape (see iron_json.h). The compact writer borrows the compiler-generated
 * DOM layout to read mutable trees directly.
 * Hot paths: strings are scanned eight bytes at a time and copied once;
 * integers are accumulated directly and floats take an exact fast path
 * (Clinger) before falling back to strtod.
 *
 * Writer: a growable byte buffer with a container stack, addressed by an
 * opaque Int handle that a JsonWriter on the Iron side owns. Values are
 * appended in place (commas, indentation and escaping are inserted here),
 * so encoding builds no intermediate tree or strings.
 */

/* The bundled archive's private helpers share this translation unit. */
#ifndef IRON_BUILDING_ARCHIVE
#define IRON_BUILDING_ARCHIVE
#endif
#include "iron_json.h"
#include "runtime/iron_errors.h"
#include "runtime/iron_rc_page.h"
#include "iron_json_ryu.h"

#if (defined(__unix__) || defined(__APPLE__)) && !defined(__wasm__)
#include <pthread.h>
#define IRON_JSON_THREAD_PAGES 1
#endif

#include <fenv.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__x86_64__) || defined(_M_X64)
#include <xmmintrin.h>
#endif
#if defined(__SSSE3__) && !defined(IRON_SIMD_SCALAR)
#include <tmmintrin.h>
#endif

/* ── Small helpers ──────────────────────────────────────────────────────── */

static Iron_String json_cstr(const char *s) {
    return iron_string_from_cstr(s, strlen(s));
}

static void *json_grow(void *p, size_t *cap, size_t need, size_t elem, const char *where) {
    if (need <= *cap) return p;
    size_t nc = *cap ? *cap : 16;
    while (nc < need) nc *= 2;
    void *np = iron_mem_realloc(p, nc * elem);
    if (!np) iron_oom_abort(where);
    *cap = nc;
    return np;
}

/* On the final strong release the callback owns its child list. A nested
 * callback transfers this list into the active walk before its rc block
 * is reclaimed. The normal release handles each child's refcount and
 * weak references, so an independently retained subtree stays intact. */
typedef struct {
    Iron_List_Iron_Json *lists;
    size_t count, cap;
    Iron_List_Iron_Json first[8];
} JsonDropStack;
static _Thread_local JsonDropStack *json_dropping;

static void json_drop_push(JsonDropStack *s, Iron_List_Iron_Json list) {
    if (s->count == s->cap) {
        size_t old_cap = s->cap;
        if (s->lists == s->first) {
            s->cap = 0;
            s->lists = json_grow(NULL, &s->cap, old_cap + 1, sizeof(list), "json release");
            memcpy(s->lists, s->first, old_cap * sizeof(list));
        } else {
            s->lists = json_grow(s->lists, &s->cap, old_cap + 1, sizeof(list), "json release");
        }
    }
    s->lists[s->count++] = list;
}

/* Inline strings need no release or clearing store when their slot dies. */
static inline void json_drop_string(Iron_String *s) {
    if (s->heap.flags & 1u) iron_string_release(s);
}

static void json_drop_pair(void *p);

static size_t json_finish_scalar_pairs(void *last, size_t stride, size_t count) {
    const size_t offset = (sizeof(Iron___RcList__Json) + sizeof(void *) + 7) & ~(size_t)7;
    size_t i = 0;
    for (uintptr_t address = (uintptr_t)last; i < count; address -= stride) {
        Iron___RcList__Json *cell = (void *)address;
        Iron_Json *items = (void *)(address + offset);
        if (cell->items.items != items || cell->items.count != 2 || cell->items.storage_align != IRON_LIST_PACKED ||
            items[0].node.tag >= Iron_JsonNode_TAG_Str || items[1].node.tag >= Iron_JsonNode_TAG_Str) break;
        ++i;
    }
    return i;
}

/* Public list edits can retain, reorder or replace any child. Check the
 * actual pointers before asking the runtime to retire a same-page prefix. */
static size_t json_release_pair_run(const Iron_Json *last, size_t count) {
    if (last[-1].node.tag != Iron_JsonNode_TAG_Arr) return 0;
    uintptr_t address = (uintptr_t)last->node.data.Arr._0;
    uintptr_t previous = (uintptr_t)last[-1].node.data.Arr._0;
    if (previous >= address) return 0;
    size_t stride = address - previous;
    if (stride > 4096) return 0;
    if (count > 32) count = 32;
    size_t n = 2;
    while (n < count && last[-(ptrdiff_t)n].node.tag == Iron_JsonNode_TAG_Arr &&
           (uintptr_t)last[-(ptrdiff_t)n].node.data.Arr._0 == address - n * stride) ++n;
    return iron_rc_release_leaf_run(last->node.data.Arr._0, n, stride, 1, json_drop_pair, json_finish_scalar_pairs);
}

#include "iron_json_flat_release.h"

static void json_drop_children(Iron_List_Iron_Json list) {
    if (!list.items) return;
    if (json_dropping) {
        json_drop_push(json_dropping, list);
        return;
    }
    JsonDropStack s;
    s.count = 1;
    s.cap = sizeof(s.first) / sizeof(s.first[0]);
    s.lists = s.first;
    s.first[0] = list;
    json_dropping = &s;
    while (s.count) {
        Iron_List_Iron_Json *top = &s.lists[s.count - 1];
        // A scalar run has nothing to release. Walk its tags locally
        // before touching the stack again for a possible child callback.
        int64_t n = top->count;
        while (n && top->items[n - 1].node.tag < Iron_JsonNode_TAG_Str) --n;
        top->count = n;
        if (top->count == 0) {
            IRON_LIST_FREE(Iron_Json, top->storage_align, top->items);
            s.count--;
            continue;
        }
        Iron_Json *last = &top->items[top->count - 1];
#if (defined(__GNUC__) || defined(__clang__)) && !defined(__wasm__)
        /* The list owns these references. Only prefetch immutable header
         * addresses and the public object itself before its turn to drop. */
        if (top->count >= 16 && last[-3].node.tag == Iron_JsonNode_TAG_Obj) {
            Iron_JsonObject *next = last[-3].node.data.Obj._0;
            if (next) {
                __builtin_prefetch(iron_rc_header_of(next), 0, 3);
                __builtin_prefetch(next, 0, 3);
                __builtin_prefetch(&next->values.storage_align, 0, 3);
            }
        }
#endif
        if (last->node.tag == Iron_JsonNode_TAG_Arr && top->count >= 2) {
            size_t done = json_release_pair_run(last, (size_t)top->count);
            if (done) {
                top->count -= (int64_t)done;
                continue;
            }
        }
        if (last->node.tag == Iron_JsonNode_TAG_Obj && top->count >= 3) {
            size_t done = json_release_flat_records(last, (size_t)top->count);
            if (done) {
                top->count -= (int64_t)done;
                continue;
            }
        }
        Iron_JsonNode *node = &top->items[--top->count].node;
        switch (node->tag) {
        case Iron_JsonNode_TAG_Str: json_drop_string(&node->data.Str._0); break;
        case Iron_JsonNode_TAG_Arr: iron_rc_release(node->data.Arr._0); break;
        case Iron_JsonNode_TAG_Obj: iron_rc_release(node->data.Obj._0); break;
        case Iron_JsonNode_TAG_Null:
        case Iron_JsonNode_TAG_Bool:
        case Iron_JsonNode_TAG_Int:
        case Iron_JsonNode_TAG_Float: break;
        }
    }
    json_dropping = NULL;
    if (s.lists != s.first) iron_mem_free(s.lists);
}

static void json_drop_array(void *p) {
    json_drop_children(((Iron___RcList__Json *)p)->items);
}

static void json_drop_object(void *p) {
    Iron_JsonObject *obj = p;
    Iron_List_Iron_String_free(&obj->keys);
    json_drop_children(obj->values);
}

Iron_Json Iron_jsonnative_own_array(Iron_List_Iron_Json *values) {
    Iron___RcList__Json *array = iron_rc_alloc_aligned(
        sizeof(*array), _Alignof(Iron___RcList__Json), json_drop_array);
    array->items = *values;
    *values = (Iron_List_Iron_Json){0};
    return (Iron_Json){.node = {.tag = Iron_JsonNode_TAG_Arr, .data.Arr._0 = array}};
}

static inline void json_store_number(Iron_Json *slot, int64_t kind, uint64_t bits) {
    if (kind == IRON_JSON_OP_INT) {
        slot->node.tag = Iron_JsonNode_TAG_Int;
        slot->node.data.Int._0 = (int64_t)bits;
    } else {
        slot->node.tag = Iron_JsonNode_TAG_Float;
        memcpy(&slot->node.data.Float._0, &bits, sizeof(bits));
    }
}

static void json_drop_pair(void *p) {
    Iron___RcList__Json *array = p;
    Iron_List_Iron_Json *list = &array->items;
    if (list->storage_align == IRON_LIST_PACKED && list->items && ((void **)list->items)[-1] == p) {
        bool scalars = true;
        for (int64_t i = 0; i < list->count; ++i)
            if (list->items[i].node.tag >= Iron_JsonNode_TAG_Str) scalars = false;
        if (scalars) {
            iron_rc_finish_inline_lists(p, 1);
            return;
        }
    }
    json_drop_array(p);
}

typedef struct {
    uint32_t offset, length;
    Iron_String decoded;
} JsonOwnedText;

enum { JSON_SHAPE_SLOTS = 32, JSON_CONTEXT_SLOTS = 128 };

enum { JSON_TEXT_FIRST = 16, JSON_TEXT_MAX = 4096, JSON_TEXT_MIN_INPUT = 128 * 1024 };

typedef struct {
    Iron_JsonBuildContext exposed;
    IronRcPage *page;
    const void *thread;
    Iron_JsonObject *shapes[JSON_SHAPE_SLOTS];
    Iron_JsonObject **context_shapes;
    Iron_String source;
    struct JsonObjectSamples *object_samples;
    JsonOwnedText *texts;
    uint16_t *text_index;
    uint32_t text_slots, text_count, text_capacity;
    unsigned text_hits;
} JsonBuilder;

static _Thread_local char json_builder_thread;

static void json_forget_object_samples(struct JsonObjectSamples *samples);

static void json_drop_builder(void *ptr) {
    JsonBuilder *state = ptr;
    iron_rc_page_seal(&state->page);
    for (size_t i = 0; i < state->text_count; ++i) json_drop_string(&state->texts[i].decoded);
    free(state->texts);
    json_forget_object_samples(state->object_samples);
    free(state->text_index);
    json_drop_string(&state->source);
    for (size_t i = 0; i < JSON_SHAPE_SLOTS; ++i)
        if (state->shapes[i]) iron_rc_release(state->shapes[i]);
    if (state->context_shapes) {
        for (size_t i = 0; i < JSON_CONTEXT_SLOTS; ++i)
            if (state->context_shapes[i]) iron_rc_release(state->context_shapes[i]);
        free(state->context_shapes);
    }
}

static void json_try_document_batch(IronRcPage **cursor);

Iron_JsonBuildContext *Iron_jsonnative_builder(Iron_String input, bool batch_containers) {
    JsonBuilder *state = iron_rc_alloc(sizeof(*state), json_drop_builder);
    *state = (JsonBuilder){.thread = &json_builder_thread};
    if (batch_containers)
        json_try_document_batch(&state->page);
    if ((input.heap.flags & 1u) && input.heap.byte_length >= JSON_TEXT_MIN_INPUT) {
        state->source = input;
        iron_string_retain(&state->source);
    }
    return &state->exposed;
}

static inline JsonBuilder *json_builder(Iron_Optional_Iron_JsonBuildContext_ handle) {
    if (!handle.has_value || !handle.value || iron_rc_header_of(handle.value)->drop_fn != json_drop_builder)
        return NULL;
    JsonBuilder *state = (JsonBuilder *)handle.value;
    return state->thread == &json_builder_thread ? state : NULL;
}

/* One cursor per object size keeps adjacent similarly sized requests close
 * together. Long-lived but sparsely retained children must not pin a page
 * for every few requests. Sample how many cells actually remain in use. */
enum { JSON_SHORT_CLASSES = 12 };
#ifdef IRON_JSON_THREAD_PAGES
typedef struct {
    IronRcPage *page;
    unsigned skip, retry, probe;
} JsonShortClass;

typedef struct {
    JsonShortClass sizes[JSON_SHORT_CLASSES];
    IronRcPageBatch *document_batch;
} JsonShortPages;
static pthread_key_t json_short_key;
static pthread_once_t json_short_once = PTHREAD_ONCE_INIT;
static bool json_short_available;

static void json_short_drop(void *ptr) {
    JsonShortPages *pages = ptr;
    for (size_t i = 0; i < JSON_SHORT_CLASSES; ++i) iron_rc_page_seal(&pages->sizes[i].page);
    iron_rc_page_batch_release(pages->document_batch);
    free(pages);
}

static void json_short_exit(void) {
    JsonShortPages *pages = pthread_getspecific(json_short_key);
    if (pages && !pthread_setspecific(json_short_key, NULL)) json_short_drop(pages);
}

static void json_short_start(void) {
    if (!pthread_key_create(&json_short_key, json_short_drop)) {
        json_short_available = true;
        atexit(json_short_exit);
    }
}

static JsonShortPages *json_thread_pages(void) {
    pthread_once(&json_short_once, json_short_start);
    if (!json_short_available) return NULL;
    JsonShortPages *pages = pthread_getspecific(json_short_key);
    if (!pages) {
        pages = calloc(1, sizeof *pages);
        if (!pages) return NULL;
        if (pthread_setspecific(json_short_key, pages)) {
            free(pages);
            return NULL;
        }
        /* A one-off parse on a new thread needs no backing pages. */
        for (size_t i = 0; i < JSON_SHORT_CLASSES; ++i) pages->sizes[i].skip = 16;
    }
    return pages;
}

static void json_try_document_batch(IronRcPage **cursor) {
    JsonShortPages *pages = json_thread_pages();
    if (pages) iron_rc_page_try_batch(cursor, &pages->document_batch);
}

static IronRcPage **json_short_page(unsigned index) {
    JsonShortPages *pages = json_thread_pages();
    if (!pages) return NULL;
    JsonShortClass *group = &pages->sizes[index];
    if (group->skip) {
        --group->skip;
        return NULL;
    }
    if (++group->probe == 8) {
        group->probe = 0;
        IronPageOccupancy occupancy = iron_rc_page_occupancy(group->page);
        if (occupancy == IRON_PAGE_SPARSE) {
            iron_rc_page_seal(&group->page);
            group->skip = group->retry ? group->retry : 64;
            group->retry = group->skip < 4096 ? 2 * group->skip : group->skip;
            return NULL;
        }
        if (occupancy == IRON_PAGE_DENSE) group->retry = 0;
    }
    if (!group->page) iron_rc_page_open_batch(&group->page);
    return &group->page;
}
#else
static void json_try_document_batch(IronRcPage **cursor) { (void)cursor; }
static IronRcPage **json_short_page(unsigned index) { (void)index; return NULL; }
#endif

static inline IronRcPage **json_builder_page(Iron_Optional_Iron_JsonBuildContext_ handle, unsigned group) {
    if (!handle.has_value) return json_short_page(group);
    JsonBuilder *state = json_builder(handle);
    return state ? &state->page : NULL;
}

static inline Iron___RcList__Json *json_pair_on_page(IronRcPage **page, int64_t k1, uint64_t a, int64_t k2, uint64_t b) {
    void *items;
    Iron___RcList__Json *array = iron_rc_page_alloc_with_list(page, sizeof(*array), 2 * sizeof(Iron_Json), 1, json_drop_pair, &items);
    array->items = (Iron_List_Iron_Json){.items = items, .count = 2, .capacity = 2, .storage_align = IRON_LIST_PACKED};
    json_store_number(&array->items.items[0], k1, a);
    json_store_number(&array->items.items[1], k2, b);
    return array;
}

Iron_Json Iron_jsonnative_pooled_pair(Iron_Optional_Iron_JsonBuildContext_ state, int64_t k1, uint64_t a,
                                    int64_t k2, uint64_t b) {
    return (Iron_Json){.node = {.tag = Iron_JsonNode_TAG_Arr, .data.Arr._0 = json_pair_on_page(json_builder_page(state, 0), k1, a, k2, b)}};
}

static int64_t Iron_json_flat_capacity(Iron_View_uint8_t data, int64_t start);

/* A lone growing numeric list is already efficient. With other parsed
 * allocations live, moving a large list repeatedly can churn glibc's top
 * heap. Count its remaining entries before growing a second large buffer. */
void Iron_jsonnative_reserve_numeric(Iron_Optional_Iron_JsonBuildContext_ handle, Iron_View_uint8_t bytes,
                                     int64_t start, Iron_List_Iron_Json *out) {
    JsonBuilder *state = json_builder(handle);
    if (!state || !state->page || out->count != 4) return;
    int64_t count = Iron_json_flat_capacity(bytes, start);
    if (count < 256 || count > 65536) return;
    int64_t capacity = out->count + count;
    if (capacity <= out->capacity) return;
    IRON_LIST_CANCEL_SPARE(out);
    void *items = IRON_LIST_REALLOC(Iron_Json, out->storage_align, out->items,
        (size_t)out->capacity * sizeof(Iron_Json), (size_t)capacity * sizeof(Iron_Json));
    if (!items) iron_oom_abort("JSON numeric array reservation");
    out->items = items;
    out->capacity = capacity;
}

static inline Iron_Json *json_reserve_slots(Iron_List_Iron_Json *out, size_t n) {
    IRON_LIST_CANCEL_SPARE(out);
    size_t limit = PTRDIFF_MAX / sizeof(Iron_Json);
    size_t used = (size_t)out->count;
    if (used > limit || n > limit - used) iron_oom_abort("JSON numeric array");
    size_t need = used + n;
    size_t cap = (size_t)out->capacity;
    if (need > cap) {
        size_t next = cap <= limit / 2 ? 2 * cap : limit;
        if (next < need) next = need;
        if (next < 8) next = 8;
        void *items = IRON_LIST_REALLOC(Iron_Json, out->storage_align, out->items,
                                        cap * sizeof(Iron_Json), next * sizeof(Iron_Json));
        if (!items) iron_oom_abort("JSON numeric array");
        out->items = items;
        out->capacity = (int64_t)next;
    }
    return out->items + used;
}

static inline Iron_Json *json_slots(Iron_List_Iron_Json *out, size_t n) {
    Iron_Json *slots = json_reserve_slots(out, n);
    out->count += (int64_t)n;
    return slots;
}

void Iron_jsonnative_push_number(Iron_List_Iron_Json *out, int64_t kind, uint64_t bits) {
    json_store_number(json_slots(out, 1), kind, bits);
}

/* Each array has an ordinary RC cell. Its initial list, when present,
 * owns an independent weak reference and can move or grow normally. */
static inline Iron___RcList__Json *json_array_in_window(IronRcPayloadCursor *cursor, IronRcPage **page,
                                                        unsigned capacity, void (*drop)(void *)) {
    const size_t header = 8 + sizeof(Iron_RcHeader) + sizeof(IronAllocHdr);
    size_t offset = sizeof(Iron___RcList__Json);
    if (capacity) offset = (offset + sizeof(void *) + 7) & ~(size_t)7;
    char *block = iron_rc_reserve_payload(cursor, page, header + offset + capacity * sizeof(Iron_Json), 1);
    if (!block) return NULL;
    Iron___RcList__Json *array = iron_rc_init_page_cell(block, cursor->window.page, sizeof(*array),
                                                       capacity ? 1 : 0, drop);
    array->items = (Iron_List_Iron_Json){.items = capacity ? iron_rc_inline_items(array, offset) : NULL,
                                         .capacity = capacity, .storage_align = capacity ? IRON_LIST_PACKED : 0};
    return array;
}

void Iron_jsonnative_push_pair(Iron_Optional_Iron_JsonBuildContext_ state, Iron_List_Iron_Json *out,
                               int64_t k1, uint64_t a, int64_t k2, uint64_t b) {
    Iron_Json *slot = json_slots(out, 1);
    slot->node.tag = Iron_JsonNode_TAG_Arr;
    slot->node.data.Arr._0 = json_pair_on_page(json_builder_page(state, 0), k1, a, k2, b);
}

/* The Iron classifier has checked all digits, separators and leading zeroes.
 * Write their values straight to final independently addressable Json slots. */
static uint64_t Iron_json_group_magnitude(uint64_t word, int64_t width);
static inline uint64_t json_magnitude8(const uint8_t *p, unsigned width) {
    uint64_t word;
    memcpy(&word, p, sizeof(word));
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    word = __builtin_bswap64(word);
#endif
    return Iron_json_group_magnitude(word, (int64_t)width);
}

bool Iron_jsonnative_push_digits(Iron_View_uint8_t bytes, int64_t start, int64_t width, int64_t stride,
                                int64_t count, Iron_List_Iron_Json *out) {
    if (width < 1 || width > 16 || stride <= width || stride > width + 2 || count < 1 || count > 32 ||
        start < 0 || start > bytes.len || (count - 1) * stride + (width < 8 ? 8 : width) > bytes.len - start)
        return false;
    Iron_Json *slots = json_slots(out, (size_t)count);
    for (int64_t i = 0; i < count; ++i) {
        const uint8_t *src = bytes.ptr + start + i * stride;
        uint64_t mag = width <= 8 ? json_magnitude8(src, (unsigned)width) :
            json_magnitude8(src, (unsigned)width - 8) * UINT64_C(100000000) + json_magnitude8(src + width - 8, 8);
        slots[i].node.tag = Iron_JsonNode_TAG_Int;
        slots[i].node.data.Int._0 = (int64_t)mag;
    }
    return true;
}

Iron_Json Iron_jsonnative_number_pair(int64_t k1, uint64_t a, int64_t k2, uint64_t b) {
    return Iron_jsonnative_pooled_pair((Iron_Optional_Iron_JsonBuildContext_){0}, k1, a, k2, b);
}

Iron_Json Iron_jsonnative_empty_array(Iron_Optional_Iron_JsonBuildContext_ state) {
    void *unused;
    Iron___RcList__Json *array = iron_rc_page_alloc_with_list(json_builder_page(state, 0), sizeof(*array), 0, 0, json_drop_array, &unused);
    array->items = (Iron_List_Iron_Json){0};
    return (Iron_Json){.node = {.tag = Iron_JsonNode_TAG_Arr, .data.Arr._0 = array}};
}

/* The common case releases both fields in place. Bound direct callbacks:
 * user mutation can create deeper graphs than the input parser accepted. */
static _Thread_local unsigned json_object_drop_depth;

static size_t json_object_values_offset(size_t n) {
    return (n * sizeof(Iron_String) + sizeof(void *) + 7) & ~(size_t)7;
}

typedef struct {
    void *page;
    size_t count;
} JsonStringPageRefs;

/* A moved key or an edited value can point to any owner. Combine only
 * references obtained from the live descriptors of strings being dropped. */
static inline void json_drop_member_string(JsonStringPageRefs *refs, Iron_String *string) {
    unsigned flags = string->heap.flags;
    if (!(flags & 1)) return;
    if ((flags & (IRON_STRING_PAGED | 3)) != (IRON_STRING_PAGED | 1)) {
        iron_string_release(string);
        return;
    }
    void *page = iron_string_storage_page(string);
    if (page != refs->page) {
        if (refs->count) iron_rc_release_page_references(refs->page, refs->count);
        refs->page = page;
        refs->count = 0;
    }
    ++refs->count;
}

static inline bool json_owns_object_lists(const Iron_JsonObject *obj) {
    return obj->keys.storage_align == IRON_LIST_PACKED && obj->values.storage_align == IRON_LIST_PACKED &&
           obj->keys.items && obj->values.items && ((void **)obj->keys.items)[-1] == obj &&
           ((void **)obj->values.items)[-1] == obj;
}

static void json_drop_packed_object(void *p) {
    Iron_JsonObject *obj = p;
    if (json_object_drop_depth < 16 && json_owns_object_lists(obj)) {
        ++json_object_drop_depth;
        JsonStringPageRefs refs = {0};
        Iron_String *keys = obj->keys.items;
        const int64_t key_count = obj->keys.count;
        for (int64_t i = 0; i < key_count; ++i) json_drop_member_string(&refs, &keys[i]);
        Iron_Json *values = obj->values.items;
        const int64_t value_count = obj->values.count;
        for (int64_t i = 0; i < value_count; ++i) {
            Iron_JsonNode *node = &values[i].node;
            switch (node->tag) {
            case Iron_JsonNode_TAG_Str: json_drop_member_string(&refs, &node->data.Str._0); break;
            case Iron_JsonNode_TAG_Arr: iron_rc_release(node->data.Arr._0); break;
            case Iron_JsonNode_TAG_Obj: iron_rc_release(node->data.Obj._0); break;
            case Iron_JsonNode_TAG_Null:
            case Iron_JsonNode_TAG_Bool:
            case Iron_JsonNode_TAG_Int:
            case Iron_JsonNode_TAG_Float: break;
            }
        }
        if (refs.count) iron_rc_release_page_references(refs.page, refs.count);
        --json_object_drop_depth;
        iron_rc_finish_inline_lists(p, 2);
    } else {
        json_drop_object(p);
    }
}

static inline Iron_JsonObject *json_init_object_lists(Iron_JsonObject *obj, void *first, size_t n,
                                                   size_t second_offset, bool values_first) {
    void *second = (char *)first + second_offset;
    ((void **)second)[-1] = obj;
    obj->keys = (Iron_List_Iron_String){.items = values_first ? second : first, .count = (int64_t)n,
                                        .capacity = (int64_t)n, .storage_align = IRON_LIST_PACKED};
    obj->values = (Iron_List_Iron_Json){.items = values_first ? first : second, .count = (int64_t)n,
                                       .capacity = (int64_t)n, .storage_align = IRON_LIST_PACKED};
    return obj;
}

/* Both lists own a weak reference to the cell. Short requests put the
 * value tags next to the header for the compact writer. Record programs
 * and larger documents keep their keys first. */
static Iron_JsonObject *json_packed_object_order(IronRcPage **page, size_t n, bool values_first) {
    if (n > (PTRDIFF_MAX - 16) / (sizeof(Iron_String) + sizeof(Iron_Json)))
        iron_oom_abort("JSON object members");
    size_t offset = values_first ? (n * sizeof(Iron_Json) + sizeof(void *) + 7) & ~(size_t)7 :
                                  json_object_values_offset(n);
    size_t bytes = offset + n * (values_first ? sizeof(Iron_String) : sizeof(Iron_Json));
    void *first;
    Iron_JsonObject *obj = iron_rc_page_alloc_with_list(page, sizeof(*obj), bytes, 2, json_drop_packed_object, &first);
    return json_init_object_lists(obj, first, n, offset, values_first);
}

static inline Iron_JsonObject *json_packed_object(IronRcPage **page, size_t n) {
    return json_packed_object_order(page, n, false);
}

static Iron_Optional_Iron_JsonObject_ json_start_shape(JsonBuilder *state, const Iron_JsonObject *source) {
    if (!source) return (Iron_Optional_Iron_JsonObject_){0};
    const Iron_List_Iron_String *keys = &source->keys;
    if (keys->count < 1 || keys->count > 64) return (Iron_Optional_Iron_JsonObject_){0};
    Iron_JsonObject *out = json_packed_object(&state->page, (size_t)keys->count);
    out->values.count = 0;
    memcpy(out->keys.items, keys->items, keys->count * sizeof(Iron_String));
    for (int64_t i = 0; i < keys->count; ++i)
        if (keys->items[i].heap.flags & 1u) iron_string_retain(&keys->items[i]);
    return (Iron_Optional_Iron_JsonObject_){.value = out, .has_value = true};
}

Iron_Optional_Iron_JsonObject_ Iron_jsonnative_start_shape(Iron_Optional_Iron_JsonBuildContext_ handle, int64_t slot) {
    JsonBuilder *state = json_builder(handle);
    if (!state || (uint64_t)slot >= JSON_SHAPE_SLOTS) return (Iron_Optional_Iron_JsonObject_){0};
    return json_start_shape(state, state->shapes[slot]);
}

/* The enclosing key and first member select a contextual candidate.
 * Until that context has a representative, use the ordinary candidate. */
Iron_Optional_Iron_JsonObject_ Iron_jsonnative_context_shape(Iron_Optional_Iron_JsonBuildContext_ handle,
        int64_t base, int64_t slot) {
    JsonBuilder *state = json_builder(handle);
    if (!state || (uint64_t)base >= JSON_SHAPE_SLOTS || slot < JSON_SHAPE_SLOTS ||
        slot >= JSON_SHAPE_SLOTS + JSON_CONTEXT_SLOTS) return (Iron_Optional_Iron_JsonObject_){0};
    Iron_JsonObject *source = state->shapes[base];
    if (state->context_shapes && state->context_shapes[slot - JSON_SHAPE_SLOTS])
        source = state->context_shapes[slot - JSON_SHAPE_SLOTS];
    return json_start_shape(state, source);
}

void Iron_jsonnative_remember_shape(Iron_Optional_Iron_JsonBuildContext_ handle, int64_t slot, Iron_Json value) {
    JsonBuilder *state = json_builder(handle);
    if (!state || (uint64_t)slot >= JSON_SHAPE_SLOTS + JSON_CONTEXT_SLOTS || value.node.tag != Iron_JsonNode_TAG_Obj) return;
    Iron_JsonObject *obj = value.node.data.Obj._0;
    if (obj->keys.count < 1 || obj->keys.count > 64) return;
    Iron_JsonObject **target;
    if (slot < JSON_SHAPE_SLOTS) {
        target = &state->shapes[slot];
    } else {
        if (!state->context_shapes) {
            state->context_shapes = calloc(JSON_CONTEXT_SLOTS, sizeof(*state->context_shapes));
            if (!state->context_shapes) return;
        }
        target = &state->context_shapes[slot - JSON_SHAPE_SLOTS];
    }
    iron_rc_retain(obj);
    if (*target) iron_rc_release(*target);
    *target = obj;
}

void Iron_jsonnative_shorter_shape(Iron_JsonObject *obj, int64_t count) {
    if ((uint64_t)count > (uint64_t)obj->keys.count) return;
    for (int64_t i = count; i < obj->keys.count; ++i) json_drop_string(&obj->keys.items[i]);
    obj->keys.count = count;
}

static uint64_t Iron_json_special_word(uint64_t word);

/* A max-length SSO string needs its flag byte for the C terminator. Check
 * the actual 23 bytes before accepting their unescaped JSON spelling. */
static inline bool json_plain_full_sso(const Iron_String *key) {
    if ((key->heap.flags & 1u) || key->sso.len != IRON_STRING_SSO_MAX) return false;
    uint64_t first, middle, last;
    memcpy(&first, key->sso.data, 8);
    memcpy(&middle, key->sso.data + 8, 8);
    memcpy(&last, key->sso.data + IRON_STRING_SSO_MAX - 8, 8);
    return !(Iron_json_special_word(first) | Iron_json_special_word(middle) | Iron_json_special_word(last));
}

int64_t Iron_jsonnative_key_end(Iron_View_uint8_t bytes, int64_t position, Iron_JsonObject *obj, int64_t field) {
    if ((uint64_t)field >= (uint64_t)obj->keys.count || (uint64_t)position >= (uint64_t)bytes.len ||
            bytes.ptr[position] != '"') return -1;
    const Iron_String *key = &obj->keys.items[field];
    if (!(key->heap.flags & IRON_STRING_JSON_PLAIN) && !json_plain_full_sso(key)) return -1;
    const char *s = key->sso.data;
    size_t len = key->sso.len;
    if (key->heap.flags & 1u) { s = key->heap.data; len = key->heap.byte_length; }
    size_t n = (size_t)bytes.len, i = (size_t)position + 1;
    const uint8_t *p = bytes.ptr;
    if (n - i <= len || p[i + len] != '"') return -1;
    if (len <= 8 && n - i >= 8) {
        uint64_t a, b;
        memcpy(&a, p + i, 8);
        memcpy(&b, s, 8);
        if (len) {
            uint64_t bits = UINT64_MAX >> (64 - 8 * len);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
            bits = __builtin_bswap64(bits);
#endif
            if ((a ^ b) & bits) return -1;
        }
    } else if (len >= 8 && len <= 16) {
        uint64_t a, b, x, y;
        memcpy(&a, p + i, 8);
        memcpy(&b, s, 8);
        memcpy(&x, p + i + len - 8, 8);
        memcpy(&y, s + len - 8, 8);
        if ((a ^ b) | (x ^ y)) return -1;
    } else if (memcmp(p + i, s, len)) return -1;
    i += len + 1;
    if (i == n || p[i] != ':') {
        while (i < n && (p[i] == ' ' || p[i] == '\n' || p[i] == '\r' || p[i] == '\t')) ++i;
        if (i == n || p[i] != ':') return -1;
    }
    ++i;
    while (i < n && (p[i] == ' ' || p[i] == '\n' || p[i] == '\r' || p[i] == '\t')) ++i;
    return (int64_t)i;
}

Iron_Json Iron_jsonnative_small_object(bool two, Iron_String *k1, Iron_Json *v1, Iron_String *k2, Iron_Json *v2) {
    Iron_JsonObject *obj = json_packed_object_order(NULL, two ? 2 : 1, true);
    obj->keys.items[0] = *k1;
    *k1 = (Iron_String){0};
    obj->values.items[0] = *v1;
    *v1 = (Iron_Json){0};
    if (two) {
        obj->keys.items[1] = *k2;
        *k2 = (Iron_String){0};
        obj->values.items[1] = *v2;
        *v2 = (Iron_Json){0};
    }
    return (Iron_Json){.node = {.tag = Iron_JsonNode_TAG_Obj, .data.Obj._0 = obj}};
}

/* The reader stages siblings and nested fields in the same lists. Reserve
 * the next growth step before larger short objects start filling them. */
void Iron_jsonnative_prepare_members(Iron_List_Iron_String *keys, Iron_List_Iron_Json *values) {
    if (keys->items || values->items) return;
    enum { INITIAL_MEMBERS = 16 };
    Iron_String *key_items = iron_mem_alloc(INITIAL_MEMBERS * sizeof *key_items);
    Iron_Json *value_items = iron_mem_alloc(INITIAL_MEMBERS * sizeof *value_items);
    if (!key_items || !value_items) iron_oom_abort("JSON object staging");
    *keys = (Iron_List_Iron_String){.items = key_items, .capacity = INITIAL_MEMBERS};
    *values = (Iron_List_Iron_Json){.items = value_items, .capacity = INITIAL_MEMBERS};
}

Iron_JsonObject *Iron_jsonnative_pooled_object(Iron_Optional_Iron_JsonBuildContext_ state, Iron_List_Iron_String *keys, Iron_List_Iron_Json *values,
                                            int64_t count, bool more) {
    Iron_JsonObject *obj;
    if (count <= 0 || count > keys->count || count > values->count) {
        Iron_List_Iron_String empty_keys = {0};
        Iron_List_Iron_Json empty_values = {0};
        return Iron_jsonnative_own_object(&empty_keys, &empty_values).node.data.Obj._0;
    }
    if (more) {
        /* The object needs more entries. Transfer whole staging buffers if
         * possible, otherwise copy the short tail into growable lists. */
        if (count == keys->count && count == values->count)
            return Iron_jsonnative_own_object(keys, values).node.data.Obj._0;
        if ((uint64_t)count > (size_t)PTRDIFF_MAX / (2 * sizeof(Iron_Json)) ||
            (uint64_t)count > (size_t)PTRDIFF_MAX / (2 * sizeof(Iron_String)))
            iron_oom_abort("JSON object members");
        int64_t cap = count * 2;
        obj = iron_rc_alloc_aligned(sizeof(*obj), _Alignof(Iron_JsonObject), json_drop_object);
        obj->keys = (Iron_List_Iron_String){.items = iron_mem_alloc((size_t)cap * sizeof(Iron_String)),
                                            .count = count, .capacity = cap};
        obj->values = (Iron_List_Iron_Json){.items = iron_mem_alloc((size_t)cap * sizeof(Iron_Json)),
                                           .count = count, .capacity = cap};
        if (!obj->keys.items || !obj->values.items) iron_oom_abort("JSON object members");
    } else {
        unsigned group = count >= JSON_SHORT_CLASSES ? JSON_SHORT_CLASSES - 1 : (unsigned)count - 1;
        obj = json_packed_object_order(json_builder_page(state, group), (size_t)count, !state.has_value);
    }
    keys->count -= count;
    values->count -= count;
    memcpy(obj->keys.items, keys->items + keys->count, (size_t)count * sizeof(Iron_String));
    memcpy(obj->values.items, values->items + values->count, (size_t)count * sizeof(Iron_Json));
    return obj;
}

Iron_JsonObject *Iron_jsonnative_take_object(Iron_List_Iron_String *keys, Iron_List_Iron_Json *values,
                                            int64_t count, bool more) {
    return Iron_jsonnative_pooled_object((Iron_Optional_Iron_JsonBuildContext_){0}, keys, values, count, more);
}

Iron_Json Iron_jsonnative_own_object(Iron_List_Iron_String *keys, Iron_List_Iron_Json *values) {
    Iron_JsonObject *object = iron_rc_alloc_aligned(
        sizeof(*object), _Alignof(Iron_JsonObject), json_drop_object);
    object->keys = *keys;
    object->values = *values;
    *keys = (Iron_List_Iron_String){0};
    *values = (Iron_List_Iron_Json){0};
    return (Iron_Json){.node = {.tag = Iron_JsonNode_TAG_Obj, .data.Obj._0 = object}};
}

Iron_String Iron_jsonnative_error_text(int64_t code) {
    switch (code) {
        case 0: return json_cstr("");
        case IRON_ERR_JSON_SYNTAX: return json_cstr("malformed JSON");
        case IRON_ERR_JSON_DEPTH: return json_cstr("JSON nesting exceeds the depth limit");
        case IRON_ERR_JSON_TOO_LARGE: return json_cstr("JSON input exceeds the size limit");
        case IRON_ERR_JSON_BAD_UTF8: return json_cstr("invalid UTF-8 in JSON input");
        case IRON_ERR_JSON_BAD_STRING: return json_cstr("invalid JSON string");
        case IRON_ERR_JSON_BAD_NUMBER: return json_cstr("invalid JSON number");
        case IRON_ERR_JSON_TYPE: return json_cstr("JSON value has another type");
        case IRON_ERR_JSON_MISSING: return json_cstr("JSON value not present");
        default: return json_cstr("JSON error");
    }
}

/* ── UTF-8 ──────────────────────────────────────────────────────────────── */

static int64_t Iron_json_utf8_width(Iron_View_uint8_t data, int64_t position, int64_t limit);

int64_t Iron_jsonnative_utf8_width(Iron_View_uint8_t data, int64_t position, int64_t limit) {
    return Iron_json_utf8_width(data, position, limit);
}

static inline size_t json_utf8_len(const uint8_t *bytes, size_t position, size_t length) {
    Iron_View_uint8_t data = {(uint8_t *)bytes, (int64_t)length};
    return (size_t)Iron_json_utf8_width(data, (int64_t)position, (int64_t)length);
}

/* ── Scanner ────────────────────────────────────────────────────────────── */

typedef struct {
    const unsigned char *p;
    size_t len, pos;
    int64_t max_depth;

    int64_t *ops;   size_t nops, capops;
    double *fl;     size_t nfl, capfl;
    Iron_String *strs; size_t nstrs, capstrs;
    unsigned char *stack; size_t depth, capstack;
    char *scratch;  size_t capscratch;
    Iron_String *decoded; /* direct destination when decoding one bounded token */

    int64_t err;
    size_t err_pos;
    char err_msg[200];
} JsonScan;

static void js_fail(JsonScan *j, int64_t code, size_t pos, const char *msg) {
    if (j->err) return;
    j->err = code;
    j->err_pos = pos;
    snprintf(j->err_msg, sizeof(j->err_msg), "%s", msg);
}

static inline void js_op(JsonScan *j, int64_t op) {
    if (j->nops == j->capops)
        j->ops = (int64_t *)json_grow(j->ops, &j->capops, j->nops + 1, sizeof(int64_t), "json tape");
    j->ops[j->nops++] = op;
}

static inline void js_str(JsonScan *j, int64_t op, const char *s, size_t n, bool plain) {
    js_op(j, op);
    if (j->nstrs == j->capstrs)
        j->strs = (Iron_String *)json_grow(j->strs, &j->capstrs, j->nstrs + 1, sizeof(Iron_String), "json strings");
    Iron_String value;
    char *dst;
    iron_string_alloc_bytes(&value, n, &dst);
    if (n) memcpy(dst, s, n);
    if (n > IRON_STRING_SSO_MAX) value.heap.codepoint_count = IRON_STRING_COUNT_UNKNOWN;
    if (n != IRON_STRING_SSO_MAX) value.heap.flags |= plain ? IRON_STRING_JSON_PLAIN : IRON_STRING_JSON_UTF8;
    j->strs[j->nstrs++] = value;
}

static int64_t Iron_json_escape_scalar(Iron_View_uint8_t data, int64_t slash, int64_t limit, int64_t *next);
static int64_t Iron_json_hex_quad(Iron_View_uint8_t data, int64_t at);

int64_t Iron_jsonnative_escape_scalar(Iron_View_uint8_t data, int64_t slash, int64_t limit, int64_t *next) {
    return Iron_json_escape_scalar(data, slash, limit, next);
}

int64_t Iron_jsonnative_hex_quad(Iron_View_uint8_t data, int64_t at) {
    return Iron_json_hex_quad(data, at);
}

static size_t js_put_utf8(char *o, unsigned cp) {
    if (cp < 0x80) { o[0] = (char)cp; return 1; }
    if (cp < 0x800) {
        o[0] = (char)(0xC0 | (cp >> 6));
        o[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        o[0] = (char)(0xE0 | (cp >> 12));
        o[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        o[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    o[0] = (char)(0xF0 | (cp >> 18));
    o[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    o[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    o[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* A string starting at the opening quote j->pos. Emits `op` with the
 * decoded text. Returns 0 on error. */
static int js_string(JsonScan *j, int64_t op) {
    const unsigned char *p = j->p;
    size_t len = j->len;
    size_t start = j->pos + 1, i = start;
    for (;;) {
        while (i + 8 <= len) {
            uint64_t w;
            memcpy(&w, p + i, 8);
            if (Iron_json_special_word(w)) break;
            i += 8;
        }
        if (i >= len) { js_fail(j, IRON_ERR_JSON_SYNTAX, j->pos, "unterminated string"); return 0; }
        unsigned char c = p[i];
        if (c == '"') {
            js_str(j, op, (const char *)p + start, i - start, true);
            j->pos = i + 1;
            return 1;
        }
        if (c == '\\') break;
        if (c < 0x20) {
            js_fail(j, IRON_ERR_JSON_BAD_STRING, i, "control character in string (escape it)");
            return 0;
        }
        if (c >= 0x80) {
            size_t n = json_utf8_len(p, i, len);
            if (!n) { js_fail(j, IRON_ERR_JSON_BAD_UTF8, i, "invalid UTF-8 in string"); return 0; }
            i += n;
            continue;
        }
        i++;
    }

    /* Slow path: escapes. The decoded text is never longer than the
     * remaining raw text, so the scratch buffer is sized once. */
    size_t need = len - start + 1;
    char *o;
    if (j->decoded) {
        iron_string_alloc_bytes(j->decoded, len - start - 1, &o);
    } else {
        j->scratch = (char *)json_grow(j->scratch, &j->capscratch, need, 1, "json string");
        o = j->scratch;
    }
    bool plain = true; /* decoded characters can still be JSON-plain */
    size_t on = i - start;
    memcpy(o, p + start, on);
    for (;;) {
        if (i >= len) { js_fail(j, IRON_ERR_JSON_SYNTAX, j->pos, "unterminated string"); return 0; }
        unsigned char c = p[i];
        if (c == '"') break;
        if (c == '\\') {
            Iron_View_uint8_t data = {(uint8_t *)p, (int64_t)len};
            int64_t next = (int64_t)i;
            int64_t cp = Iron_json_escape_scalar(data, (int64_t)i, data.len, &next);
            if (cp < 0) {
                switch (cp) {
                case -2: js_fail(j, IRON_ERR_JSON_SYNTAX, j->pos, "unterminated string"); break;
                case -3: js_fail(j, IRON_ERR_JSON_BAD_STRING, i, "\\u must be followed by four hex digits"); break;
                case -4: js_fail(j, IRON_ERR_JSON_BAD_STRING, i,
                                 "lone high surrogate (\\uD800-\\uDBFF must be followed by a low surrogate)"); break;
                case -5: js_fail(j, IRON_ERR_JSON_BAD_STRING, i, "lone low surrogate"); break;
                default: js_fail(j, IRON_ERR_JSON_BAD_STRING, i, "invalid escape sequence"); break;
                }
                return 0;
            }
            if (cp < 32 || cp == '"' || cp == '\\') plain = false;
            on += js_put_utf8(o + on, (unsigned)cp);
            i = (size_t)next;
            continue;
        }
        if (c < 0x20) {
            js_fail(j, IRON_ERR_JSON_BAD_STRING, i, "control character in string (escape it)");
            return 0;
        }
        if (c >= 0x80) {
            size_t n = json_utf8_len(p, i, len);
            if (!n) { js_fail(j, IRON_ERR_JSON_BAD_UTF8, i, "invalid UTF-8 in string"); return 0; }
            memcpy(o + on, p + i, n);
            on += n;
            i += n;
            continue;
        }
        /* Copy a run of plain bytes. */
        size_t r = i + 1;
        while (r < len) {
            if (len - r >= 8) {
                uint64_t block;
                memcpy(&block, p + r, 8);
                if (!Iron_json_special_word(block)) { r += 8; continue; }
            }
            unsigned char d = p[r];
            if (d == '"' || d == '\\' || d < 0x20 || d >= 0x80) break;
            r++;
        }
        memcpy(o + on, p + i, r - i);
        on += r - i;
        i = r;
    }
    if (j->decoded) {
        /* A string containing mostly escapes can shrink substantially. */
        if (len - start - 1 - on > 4096 && len - start - 1 - on > on / 4) {
            Iron_String exact = iron_string_from_cstr(o, on);
            iron_string_release(j->decoded);
            *j->decoded = exact;
        } else {
            iron_string_seal_bytes(j->decoded, on);
        }
        if (on != IRON_STRING_SSO_MAX)
            j->decoded->heap.flags |= plain ? IRON_STRING_JSON_PLAIN : IRON_STRING_JSON_UTF8;
    } else {
        js_str(j, op, o, on, plain);
    }
    j->pos = i + 1;
    return 1;
}

static uint64_t Iron_json_kernel_decimal_bits(uint64_t significand, int64_t exponent, bool negative,
                                               uint64_t scale_hi, uint64_t scale_lo);

Iron_String Iron_jsonnative_copy_string(Iron_View_uint8_t bytes) {
    size_t len = (size_t)bytes.len;
    Iron_String out;
    char *dst;
    iron_string_alloc_bytes(&out, len, &dst);
    if (len) memcpy(dst, bytes.ptr, len);
    if (len > IRON_STRING_SSO_MAX) out.heap.codepoint_count = IRON_STRING_COUNT_UNKNOWN;
    return out;
}

/* Copy each group while checking plain ASCII. For a short slice use
 * overlapping bounded loads; no padding is required on the input. */
static inline uint64_t json_copy_ascii8(char *dst, const uint8_t *src) {
    uint64_t block;
    memcpy(&block, src, 8);
    memcpy(dst, &block, 8);
    return Iron_json_special_word(block);
}

Iron_String Iron_jsonnative_ascii_string(Iron_View_uint8_t bytes) {
    size_t n = (size_t)bytes.len;
    Iron_String out = {0};
    char *dst;
    if (n <= IRON_STRING_SSO_MAX) {
        out.sso.len = (uint8_t)n;
        dst = out.sso.data;
    } else {
        iron_string_alloc_bytes(&out, n, &dst);
    }
    uint64_t special = 0;
    if (n >= 8) {
        for (size_t i = 0; i < n - 8; i += 8)
            special |= json_copy_ascii8(dst + i, bytes.ptr + i);
        special |= json_copy_ascii8(dst + n - 8, bytes.ptr + n - 8);
    } else if (n) {
        if (n >= 4) {
            memcpy(dst, bytes.ptr, 4);
            memcpy(dst + n - 4, bytes.ptr + n - 4, 4);
        } else if (n >= 2) {
            memcpy(dst, bytes.ptr, 2);
            memcpy(dst + n - 2, bytes.ptr + n - 2, 2);
        } else {
            dst[0] = (char)bytes.ptr[0];
        }
        uint64_t short_bytes;
        memcpy(&short_bytes, dst, 8);
        uint64_t live = UINT64_MAX >> (64 - 8 * n);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        live = __builtin_bswap64(live);
#endif
        special = Iron_json_special_word(short_bytes) & live;
    }
    if (!special && n != IRON_STRING_SSO_MAX) out.heap.flags |= IRON_STRING_JSON_PLAIN;
    if (n > IRON_STRING_SSO_MAX)
        out.heap.codepoint_count = special ? IRON_STRING_COUNT_UNKNOWN : (uint32_t)n;
    return out;
}

/* Decode one quoted token with the same strict scanner as the native
 * tape. Its caller borrows the current token and owns the resulting String. */
Iron_String Iron_jsonnative_decoded_string(Iron_View_uint8_t bytes, bool *ok) {
    Iron_String out = {0};
    *ok = false;
    if (bytes.len < 2 || bytes.ptr[0] != '"' || bytes.ptr[bytes.len - 1] != '"') return out;
    int64_t op;
    JsonScan j = {.p = bytes.ptr, .len = (size_t)bytes.len, .ops = &op, .capops = 1,
                  .strs = &out, .capstrs = 1, .decoded = &out};
    *ok = js_string(&j, IRON_JSON_OP_STR) && j.pos == j.len;
    if (!*ok) {
        iron_string_release(&out);
        return (Iron_String){0};
    }
    return out;
}

static int64_t Iron_json_plain_span(Iron_View_uint8_t bytes, int64_t start, bool *ascii);

/* Handle initial short ASCII runs without a dispatched call. Longer spans
 * and multibyte characters use the bounded SIMD validator. */
static inline int64_t json_plain_stop(Iron_View_uint8_t bytes, size_t i, bool *ascii) {
    const size_t n = (size_t)bytes.len;
    const uint8_t *p = bytes.ptr;
    if (n - i >= 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        w = __builtin_bswap64(w);
#endif
        uint64_t special = Iron_json_special_word(w);
        if (!special) i += 8;
        else {
            i += (unsigned)__builtin_ctzll(special) >> 3;
            if (p[i] < 128) return (int64_t)i;
        }
        return Iron_json_plain_span(bytes, (int64_t)i, ascii);
    }
    while (i < n) {
        uint8_t c = p[i];
        if (c == '"' || c == '\\' || c < 32) break;
        if (c < 128) { ++i; continue; }
        size_t width = json_utf8_len(p, i, n);
        if (!width) return -1;
        *ascii = false;
        i += width;
    }
    return (int64_t)i;
}

/* The first unescaped quote bounds the direct allocation. Validate each
 * escape below, including any candidate that ends partway through a pair. */
static size_t json_string_close(const uint8_t *p, size_t slash, size_t n) {
    size_t pos = slash + 1;
    while (pos < n) {
        const uint8_t *end = memchr(p + pos, '"', n - pos);
        if (!end) break;
        size_t close = (size_t)(end - p), i = close;
        while (i > slash && p[i - 1] == '\\') --i;
        if (((close - i) & 1) == 0) return close;
        pos = close + 1;
    }
    return n;
}

static size_t json_escape_bytes(const uint8_t *p, size_t *i, size_t close, char *out, bool *plain) {
    Iron_View_uint8_t data = {(uint8_t *)p, (int64_t)close};
    int64_t next = (int64_t)*i;
    int64_t cp = Iron_json_escape_scalar(data, next, data.len, &next);
    if (cp < 0) return 0;
    *i = (size_t)next;
    if (cp < 32 || cp == '"' || cp == '\\') *plain = false;
    return js_put_utf8(out, (unsigned)cp);
}

/* Hash only chooses a candidate. The entire original spelling, including
 * escapes and its terminating quote, must match before sharing an immutable
 * decoded value. The retained source and dictionary die with this parse. */
static uint32_t json_text_hash(const uint8_t *p) {
    uint64_t a, b, c;
    memcpy(&a, p, 8);
    memcpy(&b, p + 8, 8);
    memcpy(&c, p + 16, 8);
    uint64_t mixed = (a ^ (b << 23 | b >> 41) ^ c * UINT64_C(0xd6e8feb86659fd93)) * UINT64_C(0x9e3779b97f4a7c15);
    return (uint32_t)(mixed >> 32);
}

/* Keep a small table until actual duplicate text justifies a larger one.
 * Bound the table by the input size and a fixed maximum. */
static void json_grow_texts(JsonBuilder *state, const uint8_t *source) {
    uint32_t slots = JSON_TEXT_FIRST;
    while (slots < JSON_TEXT_MAX && slots < state->source.heap.byte_length / 768) slots *= 2;
    if (slots == state->text_slots) return;
    uint16_t *index = calloc(slots, sizeof(*index));
    if (!index) return;
    for (uint32_t i = 0; i < state->text_count; ++i) {
        size_t slot = json_text_hash(source + state->texts[i].offset) & (slots - 1);
        index[slot] = (uint16_t)(i + 1);
    }
    free(state->text_index);
    state->text_index = index;
    state->text_slots = slots;
}

/* Buckets hold compact one-based indices. Only present entries retain a
 * string or need to be dropped at the end of the document. */
static void json_remember_text(JsonBuilder *state, const uint8_t *source, size_t start,
                               size_t length, uint32_t hash, const Iron_String *decoded) {
    if (!state->text_index) {
        state->text_index = calloc(JSON_TEXT_FIRST, sizeof(*state->text_index));
        if (!state->text_index) return;
        state->text_slots = JSON_TEXT_FIRST;
        hash = json_text_hash(source + start);
    }
    uint16_t *slot = &state->text_index[hash & (state->text_slots - 1)];
    if (*slot) {
        JsonOwnedText *previous = &state->texts[*slot - 1];
        /* Keeping a stable sample lets us discover repeats even when their
         * reuse distance exceeds the initial table. Unique text creates no
         * further dictionary references once the sampled ranks settle. */
        if (state->text_hits < 2 && hash >= json_text_hash(source + previous->offset)) return;
        json_drop_string(&previous->decoded);
    } else {
        if (state->text_count == state->text_capacity) {
            uint32_t cap = state->text_capacity ? state->text_capacity * 2 : JSON_TEXT_FIRST;
            JsonOwnedText *entries = realloc(state->texts, cap * sizeof(*entries));
            if (!entries) return;
            state->texts = entries;
            state->text_capacity = cap;
        }
        *slot = (uint16_t)++state->text_count;
    }
    JsonOwnedText *entry = &state->texts[*slot - 1];
    entry->offset = (uint32_t)start;
    entry->length = (uint32_t)length;
    entry->decoded = *decoded;
    if (decoded->heap.flags & 1u) iron_string_retain(&entry->decoded);
}

/* With 24 readable bytes, decode an entire inline ASCII string or return
 * the first exceptional byte for the general decoder to resume at. */
static inline bool json_inline_string(const uint8_t *p, size_t start, size_t *next, Iron_String *result) {
    uint64_t chunks[3] = {0};
    size_t at = start;
    for (unsigned k = 0; k < 3; ++k) {
        uint64_t word;
        memcpy(&word, p + at, 8);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        word = __builtin_bswap64(word);
#endif
        uint64_t stop_bits = Iron_json_special_word(word);
        if (stop_bits) {
            unsigned lane = (unsigned)__builtin_ctzll(stop_bits) >> 3;
            at += lane;
            if (p[at] == '"') {
                chunks[k] = word & ~(UINT64_MAX << (8 * lane));
                *result = (Iron_String){0};
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
                for (unsigned j = 0; j <= k; ++j) chunks[j] = __builtin_bswap64(chunks[j]);
#endif
                memcpy(result->sso.data, chunks, sizeof(chunks));
                result->sso.len = (uint8_t)(at - start);
                if (result->sso.len < IRON_STRING_SSO_MAX) result->heap.flags = IRON_STRING_JSON_PLAIN;
                *next = at + 1;
                return true;
            }
            break;
        }
        chunks[k] = word;
        at += 8;
    }
    *next = at;
    return false;
}

/* A stream may have already verified the ASCII prefix ending at marked. */
static bool json_read_string_from_mark(Iron_View_uint8_t bytes, int64_t *position,
                                       Iron_Optional_Iron_JsonBuildContext_ handle, Iron_String *result,
                                       IronRcPayloadCursor *allocation, size_t marked) {
    const size_t n = (size_t)bytes.len, quote = (size_t)*position;
    const uint8_t *p = bytes.ptr;
    if (quote >= n || p[quote] != '"') goto bad;
    const size_t start = quote + 1;
    bool ascii = true, plain = true;
    JsonBuilder *text_owner = NULL;
    uint32_t hash = 0;
    int64_t stop;
    if (n - start >= 24) {
        size_t at = marked;
        if (marked == SIZE_MAX && json_inline_string(p, start, &at, result)) {
            *position = (int64_t)at;
            return true;
        }
        if (n >= JSON_TEXT_MIN_INPUT && n - start >= 256 && handle.has_value) {
            text_owner = json_builder(handle);
            if (text_owner && (text_owner->source.heap.data != (const char *)p ||
                               text_owner->source.heap.byte_length != n)) text_owner = NULL;
            if (text_owner && text_owner->text_index) {
                hash = json_text_hash(p + start);
                uint16_t id = text_owner->text_index[hash & (text_owner->text_slots - 1)];
                if (id) {
                    const JsonOwnedText *entry = &text_owner->texts[id - 1];
                    size_t len = entry->length;
                    if (len <= n - start && p[start + len - 1] == '"' &&
                        !memcmp(p + entry->offset, p + start, len)) {
                        Iron_String out = entry->decoded;
                        if (out.heap.flags & 1u) iron_string_retain(&out);
                        if (text_owner->text_hits < 2 && ++text_owner->text_hits == 2)
                            json_grow_texts(text_owner, p);
                        *position = (int64_t)(start + len);
                        *result = out;
                        return true;
                    }
                }
            }
        }
        stop = at < n && p[at] < 128 && (p[at] == '"' || p[at] == '\\' || p[at] < 32)
                ? (int64_t)at : Iron_json_plain_span(bytes, (int64_t)at, &ascii);
    } else stop = json_plain_stop(bytes, start, &ascii);
    if (stop < 0 || (size_t)stop >= n) goto bad;
    size_t i = (size_t)stop;
    size_t close = i;
    if (p[i] == '\\') close = json_string_close(p, i, n);
    else if (p[i] != '"') goto bad;
    if (close == n) goto bad;
    size_t capacity = close - start;
    *result = (Iron_String){0};
    char *dst = result->sso.data;
    if (capacity <= IRON_STRING_SSO_MAX) result->sso.len = (uint8_t)capacity;
    else {
        IronRcPage **pages = handle.has_value || capacity <= 1024 ? json_builder_page(handle, 0) : NULL;
        char *reserved = allocation && capacity < 2048 ? iron_rc_reserve_payload(allocation, pages, capacity + 1, 0) : NULL;
        if (reserved) {
            dst = reserved;
            iron_string_init_on_page(result, dst, capacity, allocation->window.page, IRON_STRING_COUNT_UNKNOWN, 0);
        } else {
            if (allocation) iron_rc_commit_payload(allocation);
            iron_string_alloc_paged(result, capacity, &dst, pages);
        }
    }
    size_t used = i - start;
    if (used) memcpy(dst, p + start, used);
    while (i < close) {
        if (p[i] != '\\') goto bad_owned;
        size_t wrote = json_escape_bytes(p, &i, close, dst + used, &plain);
        if (!wrote) goto bad_owned;
        used += wrote;
        if (i == close || p[i] == '\\') continue;
        size_t run = i;
        stop = json_plain_stop(bytes, i, &ascii);
        if (stop < 0 || (size_t)stop > close) goto bad_owned;
        i = (size_t)stop;
        if (i != run) memcpy(dst + used, p + run, i - run);
        used += i - run;
    }
    if (used == capacity) {
        if (used > IRON_STRING_SSO_MAX)
            result->heap.codepoint_count = ascii ? (uint32_t)used : IRON_STRING_COUNT_UNKNOWN;
    } else if (capacity - used > 4096 && capacity - used > used / 4) {
        Iron_String exact = iron_string_from_cstr(dst, used);
        iron_string_release(result);
        *result = exact;
    } else iron_string_seal_bytes(result, used);
    if (used != IRON_STRING_SSO_MAX)
        result->heap.flags |= plain ? IRON_STRING_JSON_PLAIN : IRON_STRING_JSON_UTF8;
    if (text_owner && capacity >= 256 && capacity < 16384)
        json_remember_text(text_owner, p, start, capacity + 1, hash, result);
    *position = (int64_t)(close + 1);
    return true;
bad_owned:
    iron_string_release(result);
bad:
    *result = (Iron_String){0};
    return false;
}

static bool json_read_string_with_window(Iron_View_uint8_t bytes, int64_t *position,
                                         Iron_Optional_Iron_JsonBuildContext_ handle, Iron_String *result,
                                         IronRcPayloadCursor *allocation) {
    return json_read_string_from_mark(bytes, position, handle, result, allocation, SIZE_MAX);
}

static inline bool json_read_string_into(Iron_View_uint8_t bytes, int64_t *position,
                                         Iron_Optional_Iron_JsonBuildContext_ handle, Iron_String *result) {
    return json_read_string_with_window(bytes, position, handle, result, NULL);
}

Iron_String Iron_jsonnative_read_string(Iron_View_uint8_t bytes, int64_t *position, bool *ok, Iron_Optional_Iron_JsonBuildContext_ handle) {
    Iron_String result;
    *ok = json_read_string_into(bytes, position, handle, &result);
    return result;
}

Iron_Json Iron_jsonnative_read_string_value(Iron_View_uint8_t bytes, int64_t *position, bool *ok,
                                           Iron_Optional_Iron_JsonBuildContext_ state) {
    Iron_Json result;
    result.node.tag = Iron_JsonNode_TAG_Str;
    *ok = json_read_string_into(bytes, position, state, &result.node.data.Str._0);
    return result;
}

bool Iron_jsonnative_has_repeated_text(Iron_Optional_Iron_JsonBuildContext_ handle) {
    JsonBuilder *state = json_builder(handle);
    return state && state->text_hits >= 2;
}


uint64_t Iron_jsonnative_decimal_bits(uint64_t significand, int64_t exponent, bool negative) {
    if (!significand || exponent < -342 || exponent > 308) return 0;
    const uint64_t *scale = json_pow5_128[exponent + 342];
    return Iron_json_kernel_decimal_bits(significand, exponent, negative, scale[0], scale[1]);
}

/* The short-decimal fast path can round in hardware once per document.
 * Save and restore the caller's controls and sticky flags. Native binary64
 * instructions use MXCSR on x86-64 and FPCR/FPSR on AArch64. Other mutable
 * environments use the C fenv API; WebAssembly has fixed nearest rounding. */
#if defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))
/* RMode, FZ/FZ16 and floating-point exception enables. */
#define JSON_FPCR_MODES ((3u << 22) | (1u << 24) | (1u << 19) | (1u << 15) | (31u << 8))
#elif defined(FE_TONEAREST) && !defined(__wasm__) && !defined(__x86_64__) && !defined(_M_X64)
static _Thread_local fenv_t json_number_environment;
static _Thread_local bool json_numbers_active;
#endif

uint64_t Iron_jsonnative_begin_numbers(void) {
#if defined(__x86_64__) || defined(_M_X64)
    unsigned saved = _mm_getcsr();
    const unsigned denormals_are_zero = 1u << 6;
    unsigned nearest = (saved | _MM_MASK_MASK) & ~(_MM_ROUND_MASK | _MM_FLUSH_ZERO_MASK | denormals_are_zero);
    if (nearest != saved) _mm_setcsr(nearest);
    return saved;
#elif defined(JSON_FPCR_MODES)
    uint64_t control, status;
    __asm__ volatile("mrs %0, fpcr" : "=r"(control) : : "memory");
    __asm__ volatile("mrs %0, fpsr" : "=r"(status) : : "memory");
    if (control & JSON_FPCR_MODES)
        __asm__ volatile("msr fpcr, %0" : : "r"(control & ~(uint64_t)JSON_FPCR_MODES) : "memory");
    return (control << 32) | (uint32_t)status;
#elif defined(FE_TONEAREST) && !defined(__wasm__)
    if (json_numbers_active || feholdexcept(&json_number_environment) != 0) return 0;
    fesetround(FE_TONEAREST);
    json_numbers_active = true;
    return 1;
#else
    return 0;
#endif
}

void Iron_jsonnative_end_numbers(uint64_t saved) {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_setcsr((unsigned)saved);
#elif defined(JSON_FPCR_MODES)
    uint64_t control = saved >> 32;
    if (control & JSON_FPCR_MODES) __asm__ volatile("msr fpcr, %0" : : "r"(control) : "memory");
    __asm__ volatile("msr fpsr, %0" : : "r"((uint64_t)(uint32_t)saved) : "memory");
#elif defined(FE_TONEAREST) && !defined(__wasm__)
    if (saved) {
        fesetenv(&json_number_environment);
        json_numbers_active = false;
    }
#else
    (void)saved;
#endif
}

/* Only wide decimals, subnormals and a possible overflow reach libc.
 * Express the already checked token as an integer times a power of ten:
 * strtod then needs no locale-dependent decimal-point character. */
uint64_t Iron_jsonnative_slow_decimal_bits(Iron_View_uint8_t token) {
    const uint8_t *p = token.ptr;
    size_t n = (size_t)token.len;
    char local[128];
    if (n > SIZE_MAX - 32) iron_oom_abort("json number");
    char *digits = n <= sizeof(local) - 32 ? local : (char *)malloc(n + 32);
    if (!digits) iron_oom_abort("json number");
    size_t i = 0, used = 0;
    uint64_t fraction = 0;
    bool point = false;
    for (; i < n && (p[i] | 32) != 'e'; ++i) {
        if (p[i] == '.') point = true;
        else {
            digits[used++] = (char)p[i];
            fraction += point;
        }
    }
    uint64_t exponent = 0;
    const uint64_t cap = (uint64_t)n + 400;
    bool negative = false;
    if (i < n) {
        ++i;
        if (i < n && (p[i] == '-' || p[i] == '+')) negative = p[i++] == '-';
        for (; i < n; ++i) {
            unsigned digit = p[i] - '0';
            exponent = exponent > (cap - digit) / 10 ? cap : exponent * 10 + digit;
        }
    }
    if (negative) exponent = exponent > cap - fraction ? cap : exponent + fraction;
    else if (exponent < fraction) {
        negative = true;
        exponent = fraction - exponent;
    } else exponent -= fraction;
    snprintf(digits + used, 32, "e%s%llu", negative ? "-" : "", (unsigned long long)exponent);

    /* libc can use the x87 environment independently of MXCSR. This rare
     * conversion must also leave its status flags as the caller supplied. */
#if defined(FE_TONEAREST) && !defined(__wasm__)
    fenv_t environment;
    bool held = feholdexcept(&environment) == 0;
    if (held) fesetround(FE_TONEAREST);
#endif
    double number = strtod(digits, NULL);
#if defined(FE_TONEAREST) && !defined(__wasm__)
    if (held) fesetenv(&environment);
#endif
    if (digits != local) free(digits);
    uint64_t bits;
    memcpy(&bits, &number, sizeof bits);
    return bits;
}

static const double json_pow10[] = {
    1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11,
    1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
};

/* A learned row contains only decimal widths, punctuation and digit ranges.
 * Every coordinate is read from its own validated bytes and eagerly stored
 * in an ordinary, independently owned array. A different grammar resumes in
 * the Iron reader without advancing its public cursor. */
enum { JSON_ROW_BYTES = 48, JSON_ROW_LAYOUTS = 8 };
/* Selecting sixteen consecutive lanes makes the prefix and live masks
 * without updating one lane of a vector at a time. */
static const uint8_t json_row_lanes[48] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};
typedef struct {
    unsigned start, end, head, fraction;
    bool negative;
    uint64_t exponent_word;
    uint64_t scale_high, scale_low;
    const uint8_t *prefix, *live;
} JsonDecimalField;

typedef struct {
    uint8_t low[JSON_ROW_BYTES], span[JSON_ROW_BYTES];
    JsonDecimalField fields[2];
    unsigned width;
} JsonDecimalRow;

static uint64_t Iron_json_row_punctuation(Iron_View_uint8_t data);
static bool Iron_json_row_matches(Iron_View_uint8_t data, Iron_View_uint8_t low, Iron_View_uint8_t span);
static uint64_t Iron_json_row_magnitude(Iron_View_uint8_t data, Iron_View_uint8_t prefix, Iron_View_uint8_t live);
static uint64_t Iron_json_row_normal_bits(uint64_t value, uint64_t scale, uint64_t exponent_word);

static inline Iron_View_uint8_t json_row_view(const uint8_t *data, int64_t len) {
    return (Iron_View_uint8_t){(uint8_t *)data, len};
}

static inline bool json_matches_row(const uint8_t *input, const JsonDecimalRow *row) {
    return Iron_json_row_matches(json_row_view(input, JSON_ROW_BYTES), json_row_view(row->low, JSON_ROW_BYTES),
                                 json_row_view(row->span, JSON_ROW_BYTES));
}

/* The decimal kernel encodes a normalized 64-bit significand and rounds to
 * the nearest binary64. The bounded decimal readers share its exponent word. */
static inline uint64_t json_normal_exponent_word(int exponent, bool negative) {
    int bias = ((exponent * 217706) >> 16) + 63 + 1022;
    return ((uint64_t)negative << 63) | ((uint64_t)bias << 52);
}

static bool json_learn_row(const uint8_t *input, JsonDecimalRow *row) {
    uint64_t punctuation = Iron_json_row_punctuation(json_row_view(input, JSON_ROW_BYTES));
    memset(row->low, '0', sizeof row->low);
    memset(row->span, 9, sizeof row->span);
    row->low[0] = '[';
    row->span[0] = 0;
    unsigned i = 1;
    for (unsigned k = 0; k < 2; ++k) {
        JsonDecimalField *field = &row->fields[k];
        field->negative = input[i] == '-';
        if (field->negative) {
            row->low[i] = '-';
            row->span[i++] = 0;
        }
        unsigned start = i;
        i = (unsigned)__builtin_ctzll(punctuation & (UINT64_MAX << i));
        if (i >= JSON_ROW_BYTES - 1) return false;
        unsigned whole = i - start;
        if (!whole || whole > 8 || input[i] != '.') return false;
        if (whole > 1) {
            if (input[start] == '0') return false;
            row->low[start] = '1';
            row->span[start] = 8;
        }
        unsigned point = i;
        row->low[i] = '.';
        row->span[i++] = 0;
        i = (unsigned)__builtin_ctzll(punctuation & (UINT64_MAX << i));
        if (i >= JSON_ROW_BYTES - 1) return false;
        unsigned fraction = i - point - 1;
        unsigned digits = whole + fraction;
        if (!fraction || fraction > 18 || digits > 19 || input[i] != (k ? ']' : ',')) return false;
        unsigned head = digits > 16 ? digits - 16 : 0;
        if (head > whole) return false;
        field->start = start;
        field->end = i;
        field->head = head;
        field->fraction = fraction;
        field->exponent_word = json_normal_exponent_word(-(int)fraction, field->negative);
        field->scale_high = json_pow5_128[342 - fraction][0];
        field->scale_low = json_pow5_128[342 - fraction][1];
        field->prefix = json_row_lanes + 16 + (fraction < 16 ? fraction : 16);
        field->live = json_row_lanes + (digits < 16 ? digits : 16);
        row->low[i] = input[i];
        row->span[i++] = 0;
    }
    if (i >= JSON_ROW_BYTES || (input[i] != ',' && input[i] != ']')) return false;
    /* Each use checks the enclosing separator. Both endings can reuse the
     * same validated numeric widths and punctuation. */
    row->width = i + 1;
    memset(row->low + i, 0, JSON_ROW_BYTES - i);
    memset(row->span + i, UINT8_MAX, JSON_ROW_BYTES - i);
    return true;
}

static __attribute__((noinline)) uint64_t json_row_general_bits(uint64_t value, const JsonDecimalField *field) {
    return Iron_json_kernel_decimal_bits(value, -(int64_t)field->fraction, field->negative,
                                         field->scale_high, field->scale_low);
}

static inline uint64_t json_row_lower_digits(const uint8_t *input, const JsonDecimalField *field) {
#if defined(__SSSE3__) && !defined(IRON_SIMD_SCALAR)
    /* The digit products fit each signed accumulator exactly. Fold sixteen
     * checked ASCII digits as adjacent pairs, groups of four and eights. */
    const uint8_t *end = input + field->end;
    __m128i before = _mm_loadu_si128((const __m128i *)(end - 17));
    __m128i after = _mm_loadu_si128((const __m128i *)(end - 16));
    __m128i prefix = _mm_loadu_si128((const __m128i *)field->prefix);
    __m128i live = _mm_loadu_si128((const __m128i *)field->live);
    __m128i selected = _mm_or_si128(_mm_and_si128(prefix, before), _mm_andnot_si128(prefix, after));
    __m128i digits = _mm_and_si128(_mm_and_si128(selected, _mm_set1_epi8(15)), live);
    __m128i pairs = _mm_maddubs_epi16(digits, _mm_set1_epi16(0x010a));
    __m128i quads = _mm_madd_epi16(pairs, _mm_set1_epi32(0x00010064));
    __m128i halves = _mm_madd_epi16(_mm_packs_epi32(quads, quads), _mm_set1_epi32(0x00012710));
    uint64_t groups;
    memcpy(&groups, &halves, sizeof(groups));
    return (uint64_t)(uint32_t)groups * UINT64_C(100000000) + (groups >> 32);
#else
    return Iron_json_row_magnitude(json_row_view(input + field->end - 17, 17),
                                   json_row_view(field->prefix, 16), json_row_view(field->live, 16));
#endif
}

static inline __attribute__((always_inline)) uint64_t json_row_bits(const uint8_t *input, const JsonDecimalField *field) {
    uint64_t low = json_row_lower_digits(input, field);
    uint64_t high = 0;
    const uint8_t *head = input + field->start;
    if (field->head) {
        high = head[0] - '0';
        if (field->head > 1) {
            high = high * 10 + head[1] - '0';
            if (field->head > 2) high = high * 10 + head[2] - '0';
        }
    }
    uint64_t value = high * UINT64_C(10000000000000000) + low;
    if (!value) return (uint64_t)field->negative << 63;
    if (field->fraction > 4) {
        uint64_t bits = Iron_json_row_normal_bits(value, field->scale_high, field->exponent_word);
        if (bits) return bits;
    }
    return json_row_general_bits(value, field);
}

/* Keep layout discovery off the repeated-row path. Each hint is verified
 * against the actual bytes before the caller can consume that row. */
static __attribute__((noinline)) int json_find_row_layout(const uint8_t *input, JsonDecimalRow *layouts,
                                                         unsigned active, unsigned used) {
    for (unsigned i = 0; i < used; ++i) {
        const JsonDecimalRow *candidate = &layouts[i];
        if (i != active && input[candidate->width - 2] == ']' && input[candidate->fields[0].end] == ',' &&
            json_matches_row(input, candidate)) return (int)i;
    }
    unsigned slot = used < JSON_ROW_LAYOUTS ? used : (active + 1) % JSON_ROW_LAYOUTS;
    return json_learn_row(input, &layouts[slot]) ? (int)slot : -1;
}

int64_t Iron_jsonnative_decimal_rows(Iron_Optional_Iron_JsonBuildContext_ handle, Iron_View_uint8_t data,
                                     int64_t start, Iron_List_Iron_Json *out, bool *closed) {
    *closed = false;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    (void)handle;
    (void)data;
    (void)out;
    return start;
#else
    JsonBuilder *builder = json_builder(handle);
    if (!builder || start < 17 || start > data.len) return start;
    const uint8_t *p = data.ptr + start, *end = data.ptr + data.len;
    enum {
        list_offset = (sizeof(Iron___RcList__Json) + sizeof(void *) + 7) & ~(size_t)7,
        cell_stride = (8 + sizeof(Iron_RcHeader) + sizeof(IronAllocHdr) + list_offset + 2 * sizeof(Iron_Json) + 7) & ~(size_t)7
    };
    IronRcCellWindow window = {0};
    size_t filled = 0;
    char *block = NULL;
    Iron_Json *slot = NULL;
    JsonDecimalRow layouts[JSON_ROW_LAYOUTS];
    unsigned active = 0, used = 0;
    while (end - p >= JSON_ROW_BYTES && *p == '[') {
        JsonDecimalRow *row = &layouts[active];
        if (!used || !json_matches_row(p, row)) {
            int found = json_find_row_layout(p, layouts, active, used);
            if (found < 0) break;
            active = (unsigned)found;
            if (active == used) ++used;
            row = &layouts[active];
        }
        uint8_t separator = p[row->width - 1];
        if (separator != ',' && separator != ']') break;
        uint64_t a = json_row_bits(p, &row->fields[0]);
        uint64_t b = json_row_bits(p, &row->fields[1]);
        if (filled == window.capacity) {
            if (filled) {
                iron_rc_finish_cell_window(window, filled, 1);
                out->count += (int64_t)filled;
            }
            slot = json_reserve_slots(out, 1);
            window = iron_rc_open_cell_window(&builder->page, cell_stride, (size_t)(out->capacity - out->count));
            block = window.block;
            filled = 0;
        }
        Iron___RcList__Json *cell = iron_rc_init_page_cell(block, window.page, sizeof(*cell), 1, json_drop_pair);
        Iron_Json *items = iron_rc_inline_items(cell, list_offset);
        cell->items = (Iron_List_Iron_Json){.items = items, .count = 2, .capacity = 2, .storage_align = IRON_LIST_PACKED};
        json_store_number(items, IRON_JSON_OP_FLOAT, a);
        json_store_number(items + 1, IRON_JSON_OP_FLOAT, b);
        slot->node.tag = Iron_JsonNode_TAG_Arr;
        slot->node.data.Arr._0 = cell;
        ++slot;
        block += cell_stride;
        ++filled;
        p += row->width;
        if (separator == ']') {
            *closed = true;
            break;
        }
    }
    if (filled) {
        iron_rc_finish_cell_window(window, filled, 1);
        out->count += (int64_t)filled;
    }
    return (int64_t)(p - data.ptr);
#endif
}

static int js_number(JsonScan *j, Iron_Json *value);

#include "iron_json_records.h"
#include "iron_json_repeated.h"

static int js_push(JsonScan *j, unsigned char kind) {
    if ((int64_t)j->depth >= j->max_depth) {
        js_fail(j, IRON_ERR_JSON_DEPTH, j->pos, "nesting is deeper than the depth limit");
        return 0;
    }
    if (j->depth == j->capstack)
        j->stack = (unsigned char *)json_grow(j->stack, &j->capstack, j->depth + 1, 1, "json stack");
    j->stack[j->depth++] = kind;
    return 1;
}

static void js_describe(char *out, size_t cap, const unsigned char *p, size_t len, size_t pos) {
    if (pos >= len) { snprintf(out, cap, "end of input"); return; }
    unsigned char c = p[pos];
    if (c >= 0x20 && c < 0x7F) snprintf(out, cap, "'%c'", c);
    else snprintf(out, cap, "byte 0x%02X", c);
}

static void js_expected(JsonScan *j, const char *what) {
    char got[32], msg[160];
    js_describe(got, sizeof(got), j->p, j->len, j->pos);
    snprintf(msg, sizeof(msg), "expected %s, found %s", what, got);
    js_fail(j, IRON_ERR_JSON_SYNTAX, j->pos, msg);
}

static void js_run(JsonScan *j);

/* 1-based line and column (in characters) of byte offset pos. */
static void js_locate(const unsigned char *p, size_t len, size_t pos, int64_t *line, int64_t *col) {
    int64_t l = 1, c = 1;
    if (pos > len) pos = len;
    for (size_t i = 0; i < pos; i++) {
        if (p[i] == '\n') { l++; c = 1; }
        else if ((p[i] & 0xC0) != 0x80) c++;
    }
    *line = l;
    *col = c;
}

Iron_JsonTape Iron_jsonnative_scan(Iron_String text, int64_t max_depth, int64_t max_bytes) {
    Iron_JsonTape t;
    memset(&t, 0, sizeof(t));
    JsonScan j;
    memset(&j, 0, sizeof(j));
    j.p = (const unsigned char *)iron_string_cstr(&text);
    j.len = iron_string_byte_len(&text);
    /* Limits below 1 mean 1; above IRON_JSON_MAX_DEPTH they are clamped so
     * that every operation on the resulting tree stays within the stack
     * (dropping a tree is the one recursive operation left). */
    j.max_depth = max_depth > 0 ? max_depth : 1;
    if (j.max_depth > IRON_JSON_MAX_DEPTH) j.max_depth = IRON_JSON_MAX_DEPTH;

    if (max_bytes >= 0 && (int64_t)j.len > max_bytes) {
        js_fail(&j, IRON_ERR_JSON_TOO_LARGE, 0, "input is larger than the size limit");
    } else {
        /* First reservation: one tape word per 4 input bytes covers most
         * documents without a grow (a grow copies the whole tape). */
        size_t guess = j.len / 4 + 16;
        j.ops = (int64_t *)json_grow(NULL, &j.capops, guess, sizeof(int64_t), "json tape");
        uint64_t saved = Iron_jsonnative_begin_numbers();
        js_run(&j);
        Iron_jsonnative_end_numbers(saved);
    }

    if (j.err) {
        for (size_t i = 0; i < j.nstrs; i++) iron_string_release(&j.strs[i]);
        iron_mem_free(j.ops);
        iron_mem_free(j.fl);
        iron_mem_free(j.strs);
        int64_t line = 1, col = 1;
        js_locate(j.p, j.len, j.err_pos, &line, &col);
        char msg[300];
        snprintf(msg, sizeof(msg), "%s at line %lld, column %lld", j.err_msg,
                 (long long)line, (long long)col);
        t.error = j.err;
        t.error_message = json_cstr(msg);
        t.line = line;
        t.column = col;
        t.offset = (int64_t)j.err_pos;
    } else {
        t.ops.items = j.ops;
        t.ops.count = (int64_t)j.nops;
        t.ops.capacity = (int64_t)j.capops;
        t.floats.items = j.fl;
        t.floats.count = (int64_t)j.nfl;
        t.floats.capacity = (int64_t)j.capfl;
        t.strs.items = j.strs;
        t.strs.count = (int64_t)j.nstrs;
        t.strs.capacity = (int64_t)j.capstrs;
        t.error_message = json_cstr("");
    }
    iron_mem_free(j.stack);
    iron_mem_free(j.scratch);
    return t;
}

/* ── Number formatting ──────────────────────────────────────────────────── */

/* Shortest round-trip digits: Ryu (Ulf Adams, PLDI 2018). For a finite,
 * nonzero double this finds the shortest decimal in the rounding interval
 * of v and, among those, the one closest to v: the digits Python's repr and
 * JavaScript print. The structure follows the reference implementation
 * (github.com/ulfjack/ryu, Apache-2.0 / Boost-1.0); the power-of-5 tables
 * are generated by scripts/gen_json_ryu_tables.py. */

/* Implementations from kernels/json.iron, compiled into the same
 * translation unit so the optimizer can inline the wide arithmetic. */
static uint64_t Iron_json_kernel_small_integer(uint64_t mantissa, int64_t exponent);
static uint64_t Iron_json_kernel_interval_digits(uint64_t mantissa, int64_t h,
                                                 uint64_t high, uint64_t low);
static uint64_t Iron_json_kernel_short_decimal(uint64_t mantissa, uint64_t power,
                                               uint64_t mask, int64_t shift);
static int64_t Iron_json_kernel_ryu_scale(int64_t exponent, int64_t *decimal, int64_t *shift);
static uint64_t Iron_json_kernel_ryu_mul(uint64_t m, uint64_t low, uint64_t high, int64_t shift);
static int64_t Iron_json_kernel_pow5_factor(uint64_t n);
static uint64_t Iron_json_kernel_ryu_digits(uint64_t mantissa, int64_t exponent,
                                            uint64_t low, uint64_t high,
                                            int64_t shift, int64_t *decimal);

/* Two decimal digits for each remainder modulo 100. Both JSON number
 * primitives need ordinary ASCII digits independent of the C locale. */
static const char json_digits2[] =
    "0001020304050607080910111213141516171819"
    "2021222324252627282930313233343536373839"
    "4041424344454647484950515253545556575859"
    "6061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

static char *json_uint_digits(uint64_t n, char *end) {
    while (n >= 10000) {
        unsigned tail = (unsigned)(n % 10000);
        end -= 4;
        memcpy(end, json_digits2 + 2 * (tail / 100), 2);
        memcpy(end + 2, json_digits2 + 2 * (tail % 100), 2);
        n /= 10000;
    }
    if (n >= 100) {
        end -= 2;
        memcpy(end, json_digits2 + 2 * (n % 100), 2);
        n /= 100;
    }
    if (n < 10) {
        *--end = (char)('0' + n);
    } else {
        end -= 2;
        memcpy(end, json_digits2 + 2 * n, 2);
    }
    return end;
}

/* Return an unsigned significand and its decimal scale for finite, nonzero v. */
static uint64_t json_shortest(uint64_t bits, int *decimal) {
    int64_t e10 = 0, shift = 0;
    int64_t exponent = (bits >> 52) & 0x7ff;
    uint64_t mantissa = bits & ((1ULL << 52) - 1);
    uint64_t out = Iron_json_kernel_small_integer(mantissa, exponent);
    if (!out && mantissa && exponent) {
        unsigned entry = json_writer_scale[exponent];
        if (entry) {
            unsigned index = entry >> 2;
            const uint64_t *power = json_pow5_128[index];
            /* Short reciprocal powers in the parser table are rounded up.
             * The writer interval uses a lower bound on the exact power. */
            uint64_t low = power[1] - (index >= 342 - 27 && index < 342);
            out = Iron_json_kernel_interval_digits(mantissa, entry & 3, power[0], low);
            e10 = 342 - (int)index;
        }
    }
    if (out == 0) {
        int64_t index = Iron_json_kernel_ryu_scale(exponent, &e10, &shift);
        const uint64_t *scale = index < 0 ? json_pow5_inv_split[~index] : json_pow5_split[index];
        out = Iron_json_kernel_ryu_digits(mantissa, exponent, scale[0], scale[1], shift, &e10);
    }
    *decimal = (int)e10;
    return out;
}

/* Copy four digits together and return their bytes as a little-endian word
 * so trailing-zero detection works the same way on every host. */
static inline uint32_t json_write_four_digits(char *dst, uint32_t group) {
    uint32_t word = json_digits4[group];
    uint32_t native = word;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    native = __builtin_bswap32(word);
#endif
    memcpy(dst, &native, sizeof native);
    return word;
}

/* At least one digit differs from '0'. Count complete zero bytes at the
 * most significant end; only the low nibble of an ASCII digit varies. */
static inline unsigned json_group_trailing(uint32_t word) {
    return (unsigned)__builtin_clz(word ^ UINT32_C(0x30303030)) >> 3;
}

static size_t json_write_significand(char *out, uint64_t sig, int decimal, bool negative) {
    char *o = out;
    if (negative) *o++ = '-';
    bool grouped = sig >= UINT64_C(1000000000000000) && sig < UINT64_C(100000000000000000);
    char scratch[20];
    char *short_digits = NULL;
    int n;
    if (grouped) {
        n = 16 + (sig >= UINT64_C(10000000000000000));
    } else {
        short_digits = json_uint_digits(sig, scratch + sizeof scratch);
        n = (int)(scratch + sizeof scratch - short_digits);
    }
    int e = decimal + n - 1;
    bool fixed = e >= -7 && e < 21;
    char *digits = o + (fixed ? (e < 0 ? 1 - e : 0) : 1);
    if (fixed) memset(o, '0', 32);
    if (grouped) {
        /* Compute the three quotients independently. Each difference below
         * is 0..9999, so subtraction modulo 2^32 retains every digit even
         * when the truncated full quotient exceeds UINT32_MAX. */
        uint32_t trillions = (uint32_t)(sig / UINT64_C(1000000000000));
        uint32_t hundred_millions = (uint32_t)(sig / UINT64_C(100000000));
        uint32_t ten_thousands = (uint32_t)(sig / UINT64_C(10000));
        *digits = (char)('0' + trillions / 10000);
        uint32_t first = json_write_four_digits(digits + n - 16, trillions % 10000);
        uint32_t second = json_write_four_digits(digits + n - 12, hundred_millions - trillions * 10000u);
        uint32_t third = json_write_four_digits(digits + n - 8, ten_thousands - hundred_millions * 10000u);
        uint32_t fourth = json_write_four_digits(digits + n - 4, (uint32_t)sig - ten_thousands * 10000u);
        const uint32_t zero_group = UINT32_C(0x30303030);
        if (fourth != zero_group) n -= json_group_trailing(fourth);
        else if (third != zero_group) n -= 4 + json_group_trailing(third);
        else if (second != zero_group) n -= 8 + json_group_trailing(second);
        else if (first != zero_group) n -= 12 + json_group_trailing(first);
        else n -= 16;
    } else {
        memcpy(digits, short_digits, (size_t)n);
        while (n > 1 && digits[n - 1] == '0') n--;
    }
    if (fixed && e >= 0) {
        int whole = e + 1;
        if (whole < n) {
            /* At most 16 digits follow the point. */
            memmove(o + whole + 1, o + whole, 16);
            o[whole] = '.';
            o += n + 1;
        } else {
            memcpy(o + whole, ".0", 2);
            o += whole + 2;
        }
    } else if (fixed) {
        o[1] = '.';
        o = digits + n;
    } else {
        o[0] = digits[0];
        o[1] = '.';
        o += n + (n > 1);
        *o++ = 'e';
        *o++ = e < 0 ? '-' : '+';
        unsigned magnitude = (unsigned)(e < 0 ? -e : e);
        if (magnitude < 10) {
            *o++ = (char)('0' + magnitude);
        } else {
            if (magnitude >= 100) {
                *o++ = (char)('0' + magnitude / 100);
                magnitude %= 100;
            }
            memcpy(o, json_digits2 + 2 * magnitude, 2);
            o += 2;
        }
    }
    return (size_t)(o - out);
}

/* JSON text for a float into out (>= 40 bytes); returns the length.
 * A whole value keeps a ".0" so it reads back as a float, exponents
 * outside -7..20 use scientific notation, and NaN/Infinity, which JSON
 * cannot represent, are written as null. */
static size_t json_fmt_float(double v, char *out) {
    if (!isfinite(v)) { memcpy(out, "null", 4); return 4; }
    if (v == 0.0) {
        if (signbit(v)) { memcpy(out, "-0.0", 4); return 4; }
        memcpy(out, "0.0", 3);
        return 3;
    }
    uint64_t bits;
    memcpy(&bits, &v, sizeof bits);
    int decimal;
    uint64_t sig = json_shortest(bits, &decimal);
    return json_write_significand(out, sig, decimal, bits >> 63);
}


Iron_String Iron_jsonnative_format_float(double f) {
    char buf[48];
    size_t n = json_fmt_float(f, buf);
    return iron_string_from_cstr(buf, n);
}

/* ── Writer ─────────────────────────────────────────────────────────────── */

enum { JW_OBJECT = 1, JW_HAS_ITEMS = 2, JW_WANT_VALUE = 4 };

typedef struct {
    Iron_SBRT output;
    unsigned char *st;
    size_t depth, capst;
    int indent;
    int root_done;
} JsonWriter;

static JsonWriter *jw(int64_t h) {
    return (JsonWriter *)(intptr_t)h;
}

static void jw_panic(const char *msg) {
    Iron_assert(false, json_cstr(msg));
}

static inline void jw_put(JsonWriter *w, const char *s, size_t n) {
    Iron_View_uint8_t bytes = {(uint8_t *)s, (int64_t)n};
    iron_sb_push_bytes(&w->output, bytes);
}

static inline void jw_ch(JsonWriter *w, char c) {
    iron_sb_push_byte(&w->output, (uint8_t)c);
}

static void jw_newline(JsonWriter *w, size_t depth) {
    size_t k = (size_t)w->indent * depth;
    iron_sb_reserve(&w->output, (int64_t)k + 1);
    char *dst = (char *)(uintptr_t)w->output.data + w->output.length;
    *dst = '\n';
    memset(dst + 1, ' ', k);
    w->output.length += (int64_t)k + 1;
}

static int64_t Iron_json_quote_chunk(Iron_View_uint8_t data, int64_t *position,
                                     Iron_View_uint8_t output, bool valid_utf8);

static void jw_quote(Iron_SBRT *sb, const unsigned char *p, size_t len) {
    Iron_View_uint8_t data = {(uint8_t *)p, (int64_t)len};
    iron_sb_reserve(sb, (int64_t)len + 2);
    ((char *)(uintptr_t)sb->data)[sb->length++] = '"';
    int64_t at = 0;
    while (at < data.len) {
        Iron_View_uint8_t out = {(uint8_t *)(uintptr_t)sb->data + sb->length, sb->capacity - sb->length - 1};
        sb->length += Iron_json_quote_chunk(data, &at, out, false);
        if (at < data.len) {
            int64_t extra = data.len - at + 6;
            int64_t available = (int64_t)UINT32_MAX - 1 - sb->length;
            if (extra > available) extra = available;
            if (extra <= sb->capacity - sb->length) iron_oom_abort("JSON string exceeds maximum size");
            iron_sb_reserve(sb, extra);
        }
    }
    ((char *)(uintptr_t)sb->data)[sb->length++] = '"';
}


/* A whole tree determines its own separators. Borrow its current node
 * ranges while the root is live, including mutable containers shared with
 * other Json handles. No generated ownership operations are needed here.
 * The compiler supplies the DOM declarations in iron_json_dom.generated.h. */
typedef struct {
    Iron_SBRT sb;
    char *end;
    char *limit;    /* Last start at which a complete key and scalar still fit. */
    char *scratch;  /* Non-NULL while the builder uses the caller's stack buffer. */
} Compact;

static __attribute__((noinline)) char *compact_grow(Compact *writer, char *dst, int64_t need) {
    writer->sb.length = (int64_t)((uintptr_t)dst - (uintptr_t)writer->sb.data);
    /* A fixed-size speculative store must not reject an otherwise valid
     * result near the maximum String size. Retry with the exact writer. */
    if (need > (int64_t)UINT32_MAX - 1 - writer->sb.length) return NULL;
    int64_t capacity = writer->sb.capacity;
    /* Smaller growth steps avoid glibc shrinking the heap between large
     * writes. Other allocators can use the larger growth threshold. */
#if defined(__GLIBC__)
    const int64_t large_buffer = 32 * 1024;
#else
    const int64_t large_buffer = 2 * 1024 * 1024;
#endif
    int64_t extra = capacity < large_buffer ? capacity : capacity / 4;
    int64_t target = capacity + extra;
    if (target < writer->sb.length + need) target = writer->sb.length + need;
    if (target > (int64_t)UINT32_MAX - 1) target = (int64_t)UINT32_MAX - 1;
    char *scratch = writer->scratch;
    if (scratch) {
        writer->sb.data = 0;
        writer->scratch = NULL;
    }
    iron_sb_grow_to(&writer->sb, target);
    char *base = (char *)(uintptr_t)writer->sb.data;
    if (scratch) memcpy(base, scratch, (size_t)writer->sb.length);
    writer->end = base + writer->sb.capacity;
    writer->limit = writer->end - 64;
    return base + writer->sb.length;
}
static inline __attribute__((always_inline)) char *compact_ensure(Compact *w, char *dst, int64_t bytes) {
    return (uintptr_t)w->end - (uintptr_t)dst < (uint64_t)bytes ? compact_grow(w, dst, bytes) : dst;
}

static __attribute__((noinline)) char *compact_slow_string(Compact *w, char *dst, const Iron_String *s) {
    /* Three overlapping words cover the complete 16..23-byte payload.
     * Full inline strings cannot carry the parser's plain-text flag
     * because that byte holds their NUL terminator. */
    if (!(s->heap.flags & 1) && s->sso.len >= 16) {
        size_t n = s->sso.len;
        uint64_t first, middle, last;
        memcpy(&first, s->sso.data, 8);
        memcpy(&middle, s->sso.data + 8, 8);
        memcpy(&last, s->sso.data + n - 8, 8);
        if (!(Iron_json_special_word(first) | Iron_json_special_word(middle) | Iron_json_special_word(last))) {
            *dst++ = '"';
            memcpy(dst, s->sso.data, sizeof s->sso.data);
            dst += n;
            *dst++ = '"';
            return dst;
        }
    }
    int64_t size = iron_string_byte_len_p(s);
    /* The general quoting routine may grow its builder. Promote first
     * unless even a six-byte escape for every input byte fits locally. */
    if (w->scratch && (int64_t)(w->end - dst) < 6 * size + 2) {
        dst = compact_grow(w, dst, size + 2);
        if (!dst) return NULL;
    }
    w->sb.length = (int64_t)((uintptr_t)dst - (uintptr_t)w->sb.data);
    jw_quote(&w->sb, (const unsigned char *)iron_string_data_p(s), (size_t)size);
    char *base = (char *)(uintptr_t)w->sb.data;
    w->end = base + w->sb.capacity;
    w->limit = w->end - 64;
    return compact_ensure(w, base + w->sb.length, 2);
}
static __attribute__((noinline)) char *compact_valid_string(Compact *w, char *dst, const Iron_String *s) {
    const unsigned char *p = (const unsigned char *)iron_string_data_p(s);
    size_t n = (size_t)iron_string_byte_len_p(s);
    dst = compact_ensure(w, dst, (int64_t)n + 4);
    if (!dst) return NULL;
    *dst++ = '"';
    Iron_View_uint8_t data = {(uint8_t *)p, (int64_t)n};
    int64_t at = 0;
    while (at < data.len) {
        Iron_View_uint8_t out = {(uint8_t *)dst, (int64_t)(w->end - dst) - 2};
        dst += Iron_json_quote_chunk(data, &at, out, true);
        if (at < data.len) {
            dst = compact_grow(w, dst, data.len - at + 7);
            if (!dst) return NULL;
        }
    }
    *dst++ = '"';
    return dst;
}
/* An unescaped heap string often spans only a few vector registers.
 * Copy both ends with constant-width loads, all within the live payload. */
static inline void compact_plain_bytes(char *dst, const char *src, size_t n) {
    if (n >= 16 && n <= 32) {
        memcpy(dst, src, 16);
        memcpy(dst + n - 16, src + n - 16, 16);
    } else if (n >= 32 && n <= 64) {
        memcpy(dst, src, 32);
        memcpy(dst + n - 32, src + n - 32, 32);
    } else if (n >= 64 && n <= 128) {
        memcpy(dst, src, 64);
        memcpy(dst + n - 64, src + n - 64, 64);
    } else {
        memcpy(dst, src, n);
    }
}

static inline __attribute__((always_inline)) char *compact_string(Compact *w, char *dst,
                                                                  const Iron_String *s) {
    /* The caller reserves enough room for a full inline payload. Copy its
     * fixed backing array, then advance only past the live bytes. */
    unsigned flags = s->heap.flags;
    if (!(flags & IRON_STRING_JSON_PLAIN)) {
        if (flags & IRON_STRING_JSON_UTF8) return compact_valid_string(w, dst, s);
        return compact_slow_string(w, dst, s);
    }
    if (flags & 1) {
        size_t n = s->heap.byte_length;
        dst = compact_ensure(w, dst, (int64_t)n + 4);
        if (!dst) return NULL;
        *dst++ = '"';
        compact_plain_bytes(dst, s->heap.data, n);
        dst += n;
    } else {
        *dst++ = '"';
        memcpy(dst, s->sso.data, sizeof s->sso.data);
        dst += s->sso.len;
    }
    *dst++ = '"';
    return dst;
}

static inline void compact_uint4(char *dst, uint32_t n) {
    memcpy(dst, json_digits2 + 2 * (n / 100), 2);
    memcpy(dst + 2, json_digits2 + 2 * (n % 100), 2);
}
static inline char *compact_uint8(char *dst, uint32_t n) {
    uint32_t first = n;
    if (n >= 10000) first /= 10000;
    if (first >= 100) {
        uint32_t high = first / 100;
        if (high >= 10) {
            memcpy(dst, json_digits2 + 2 * high, 2);
            dst += 2;
        } else
            *dst++ = (char)('0' + high);
        memcpy(dst, json_digits2 + 2 * (first % 100), 2);
        dst += 2;
    } else if (first >= 10) {
        memcpy(dst, json_digits2 + 2 * first, 2);
        dst += 2;
    } else
        *dst++ = (char)('0' + first);
    if (n >= 10000) {
        compact_uint4(dst, n % 10000);
        dst += 4;
    }
    return dst;
}
static inline char *compact_integer(char *dst, int64_t v) {
    uint64_t n = (uint64_t)v;
    if (v < 0) {
        *dst++ = '-';
        n = 0 - n;
    }
    if (n < 100000000) return compact_uint8(dst, (uint32_t)n);
    uint64_t high = n / 100000000;
    if (high >= 100000000) {
        dst = compact_uint8(dst, (uint32_t)(high / 100000000));
        uint32_t part = (uint32_t)(high % 100000000);
        compact_uint4(dst, part / 10000);
        compact_uint4(dst + 4, part % 10000);
        dst += 8;
    } else
        dst = compact_uint8(dst, (uint32_t)high);
    uint32_t low = (uint32_t)(n % 100000000);
    compact_uint4(dst, low / 10000);
    compact_uint4(dst + 4, low % 10000);
    return dst + 8;
}

/* A full 32-bit word needs one or two leading digits, then two complete
 * four-digit groups. The narrower divisions fit the input exactly. */
static inline char *compact_word_integer(char *dst, int64_t v) {
    uint64_t u = (uint64_t)v;
    if (u < 100000000 || u > UINT32_MAX) return compact_integer(dst, v);
    uint32_t n = (uint32_t)u;
    uint32_t top = n / 100000000u, mid = n / 10000u;
    if (top < 10) {
        *dst++ = (char)('0' + top);
    } else {
        memcpy(dst, json_digits2 + 2 * top, 2);
        dst += 2;
    }
    json_write_four_digits(dst, mid - top * 10000u);
    json_write_four_digits(dst + 4, n - mid * 10000u);
    return dst + 8;
}

/* Write adjacent integer nodes in one bounded reservation per group. */
static __attribute__((noinline)) char *compact_integer_run(Compact *w, char *dst,
                                                           const Iron_Json **next,
                                                           const Iron_Json *end) {
    const Iron_Json *p = *next;
    for (;;) {
        size_t count = (size_t)(end - p);
        if (count > 32) count = 32;
        if (w->scratch) {
            size_t room = (size_t)(w->end - dst);
            /* A speculative group must not promote a short result off the stack. */
            size_t fit = room >= 8 ? (room - 8) / 22 : 0;
            if (fit == 0) {
                *next = p;
                return dst;
            }
            if (count > fit) count = fit;
        }
        dst = compact_ensure(w, dst, (int64_t)count * 22 + 8);
        if (!dst) return NULL;
        const Iron_Json *stop = p + count;
        do {
            uint64_t value = (uint64_t)p->node.data.Int._0;
            if (value >= 1000 && value < 10000) {
                json_write_four_digits(dst, (uint32_t)value);
                dst[4] = ',';
                dst += 5;
            } else if (value < 1000) {
                uint32_t word = json_digits4[value];
                /* The high-byte sentinel keeps one digit for zero. */
                uint32_t nonzero = (word ^ UINT32_C(0x30303030)) | UINT32_C(0x01000000);
                unsigned skip = (unsigned)__builtin_ctz(nonzero) / 8;
                unsigned len = 4 - skip;
                uint64_t text = (uint64_t)(word >> (skip * 8)) | ((uint64_t)',' << (len * 8));
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
                text = __builtin_bswap64(text);
#endif
                memcpy(dst, &text, sizeof text);
                dst += len + 1;
            } else {
                dst = compact_word_integer(dst, p->node.data.Int._0);
                *dst++ = ',';
            }
            p++;
            if (p == end || p->node.tag != Iron_JsonNode_TAG_Int) {
                *next = p;
                return dst;
            }
        } while (p != stop);
    }
}

/* The coarse decimal interval can produce twelve digits, or thirteen at a
 * decade boundary. Powers of two have unequal rounding distances above
 * and below them and stay on the general path. */
static inline uint64_t compact_short_decimal(uint64_t bits, int *decimal) {
    unsigned index = (unsigned)((bits >> 52) & 0x7ff) - JSON_FIRST_SHORT_EXPONENT;
    uint64_t fraction = bits & ((UINT64_C(1) << 52) - 1);
    if (index >= sizeof json_short_intervals / sizeof *json_short_intervals || !fraction)
        return 0;
    *decimal = -json_short_intervals[index].decimal;
    return Iron_json_kernel_short_decimal(fraction | (UINT64_C(1) << 52),
                                          json_short_intervals[index].power,
                                          json_short_intervals[index].mask,
                                          json_short_intervals[index].shift);
}

static inline size_t compact_write_short(char *out, uint64_t sig, int decimal, bool negative) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return json_write_significand(out, sig, decimal, negative);
#else
    uint32_t high = (uint32_t)(sig / UINT64_C(100000000));
    uint32_t middle = (uint32_t)(sig / 10000);
    int extra = high >= 10000;
    int count = 12 + extra;
    int exponent = count + decimal - 1;
    if (exponent < -7) return json_write_significand(out, sig, decimal, negative);

    uint32_t first = json_digits4[high % 10000];
    uint32_t second = json_digits4[middle - high * 10000u];
    uint32_t third = json_digits4[(uint32_t)sig - middle * 10000u];
    unsigned char leading = (unsigned char)('0' + high / 10000);
    const uint32_t zeros = UINT32_C(0x30303030);
    if (third != zeros) count -= json_group_trailing(third);
    else if (second != zeros) count -= 4 + json_group_trailing(second);
    else if (first != zeros) count -= 8 + json_group_trailing(first);
    else count -= 12;

    *out = '-';
    char *number = out + negative;
    int whole = exponent + 1;
    bool point_inside = whole > 0 && whole < count;
    char *digits = number + (whole <= 0 ? 2 - whole : point_inside);
    if (whole <= 0) memcpy(number, "0.000000", 8);
    *digits = (char)leading;
    memcpy(digits + extra, &first, 4);
    memcpy(digits + extra + 4, &second, 4);
    memcpy(digits + extra + 8, &third, 4);
    if (whole <= 0) return (size_t)(digits + count - out);
    if (point_inside) {
        /* The suffix is already one byte to the right. Insert the decimal
         * point in the two digit words without reloading recent stores. */
        uint64_t pair = first | ((uint64_t)second << 32);
        uint64_t head = extra ? (pair << 8) | leading : pair;
        if (whole < 8) {
            unsigned shift = (unsigned)whole * 8;
            uint64_t mask = (UINT64_C(1) << shift) - 1;
            uint64_t dotted = (head & mask) | ((head & ~mask) << 8) | ((uint64_t)'.' << shift);
            memcpy(number, &dotted, 8);
        } else {
            memcpy(number, &head, 8);
            memmove(number + 8, number + 9, (size_t)(whole - 8));
            number[whole] = '.';
        }
        return (size_t)(number + count + 1 - out);
    }
    /* A whole value keeps its type when parsed again. The unused trailing
     * digits have already supplied all zeros up to the point. */
    memcpy(number + whole, ".0", 2);
    return (size_t)(number + whole + 2 - out);
#endif
}

/* Decompose a short run of floats before writing. The calculations for
 * each significand are independent of the variable-length output cursor. */
static inline __attribute__((always_inline)) char *compact_float_run(char *dst,
                                                                      const Iron_Json *nodes,
                                                                      unsigned count) {
    struct { uint64_t sig, bits; int decimal; bool short_decimal; } fields[4];
    for (unsigned i = 0; i < count; i++) {
        double v = nodes[i].node.data.Float._0;
        memcpy(&fields[i].bits, &v, 8);
        fields[i].sig = count == 4 ? compact_short_decimal(fields[i].bits, &fields[i].decimal) : 0;
        fields[i].short_decimal = fields[i].sig != 0;
        if (!fields[i].short_decimal)
            fields[i].sig = isfinite(v) && v != 0.0
                ? json_shortest(fields[i].bits, &fields[i].decimal) : 0;
    }
    for (unsigned i = 0; i < count; i++) {
        if (fields[i].short_decimal) {
            dst += compact_write_short(dst, fields[i].sig, fields[i].decimal, fields[i].bits >> 63);
        } else if (fields[i].sig) {
            dst += json_write_significand(dst, fields[i].sig, fields[i].decimal, fields[i].bits >> 63);
        } else {
            dst += json_fmt_float(nodes[i].node.data.Float._0, dst);
        }
        *dst++ = ',';
    }
    return dst;
}

/* Called after checking the first four tags. A bounded reservation covers
 * each group of up to sixteen adjacent numeric nodes. */
static __attribute__((noinline)) char *compact_long_floats(Compact *w, char *dst,
                                                            const Iron_Json *p, const Iron_Json *end,
                                                            const Iron_Json **resume) {
    for (;;) {
        size_t count = (size_t)(end - p);
        if (count > 16) count = 16;
        dst = compact_ensure(w, dst, (int64_t)count * 40 + 2);
        if (!dst) return NULL;
        size_t left = count;
        for (;;) {
            dst = compact_float_run(dst, p, 4);
            p += 4;
            if (end - p < 4 || p[0].node.tag != Iron_JsonNode_TAG_Float ||
                p[1].node.tag != Iron_JsonNode_TAG_Float || p[2].node.tag != Iron_JsonNode_TAG_Float ||
                p[3].node.tag != Iron_JsonNode_TAG_Float) {
                *resume = p;
                return dst;
            }
            left -= 4;
            if (left < 4) break;
        }
    }
}

/* Actual integer/float pairs do not need an additional traversal frame.
 * An exactly representable small integer float still carries its decimal point. */
static inline char *compact_pair_number(char *dst, const Iron_JsonNode *node) {
    if (node->tag == Iron_JsonNode_TAG_Int)
        return compact_word_integer(dst, node->data.Int._0);
    double value = node->data.Float._0;
    double magnitude = fabs(value);
    if (magnitude < 100000000 && (double)(uint32_t)magnitude == magnitude) {
        if (signbit(value)) *dst++ = '-';
        dst = compact_uint8(dst, (uint32_t)magnitude);
        memcpy(dst, ".0", 2);
        return dst + 2;
    }
    return dst + json_fmt_float(value, dst);
}

#if defined(__SIZEOF_INT128__) && !defined(IRON_SIMD_SCALAR)
typedef struct {
    uint64_t power, mask, half_ulp, next_ten, midpoint;
    unsigned shift;
    int decimal;
} JsonPairScale;

static bool json_pair_scale(unsigned exponent, JsonPairScale *scale) {
    static const uint64_t powers_of_five[] = {
        UINT64_C(1), UINT64_C(5), UINT64_C(25), UINT64_C(125),
        UINT64_C(625), UINT64_C(3125), UINT64_C(15625), UINT64_C(78125),
        UINT64_C(390625), UINT64_C(1953125), UINT64_C(9765625), UINT64_C(48828125),
        UINT64_C(244140625), UINT64_C(1220703125), UINT64_C(6103515625), UINT64_C(30517578125),
        UINT64_C(152587890625), UINT64_C(762939453125), UINT64_C(3814697265625), UINT64_C(19073486328125),
        UINT64_C(95367431640625), UINT64_C(476837158203125), UINT64_C(2384185791015625), UINT64_C(11920928955078125),
        UINT64_C(59604644775390625)
    };
    unsigned width = 1075u - exponent;
    if (width < 4 || width > 79) return false;
    /* ceil(width * log10(2)) for this range. One scaled ulp is at least
     * one decimal unit and less than ten. The product below fits 128 bits. */
    unsigned places = (width * 1233u >> 12) + 1;
    unsigned shift = width - places;
    uint64_t unit = UINT64_C(1) << shift;
    uint64_t power = powers_of_five[places];
    *scale = (JsonPairScale){.power = power, .mask = unit - 1, .half_ulp = power >> 1,
                             .next_ten = 10 * unit, .midpoint = unit >> 1,
                             .shift = shift, .decimal = -(int)places};
    return true;
}

static uint64_t Iron_json_pair_decimal_digits(uint64_t bits, uint64_t power, uint64_t mask,
                                              uint64_t half_ulp, uint64_t next_ten,
                                              uint64_t midpoint, int64_t shift);

static inline uint64_t json_pair_digits(uint64_t bits, const JsonPairScale *scale) {
    return Iron_json_pair_decimal_digits(bits, scale->power, scale->mask, scale->half_ulp,
                                         scale->next_ten, scale->midpoint, scale->shift);
}

static inline size_t json_write_pair_digits(char *out, uint64_t sig, int decimal, bool negative) {
#if defined(__SSE2__) && defined(__x86_64__)
    /* Every scaled significand contains sixteen or seventeen digits.
     * Format four independent groups, then insert the point into the
     * leading word without rereading the newly written output. */
    uint32_t high = (uint32_t)(sig / UINT64_C(100000000));
    uint32_t low = (uint32_t)sig - high * UINT32_C(100000000);
    unsigned extra = high >= 100000000u;
    unsigned lead = high / 100000000u;
    unsigned whole = (unsigned)(16 + decimal + (int)extra);
    if (whole >= 1 && whole <= 7) {
        high -= lead * 100000000u;
        unsigned a = high / 10000, c = low / 10000;
        __m128i digits = _mm_setr_epi32((int)json_digits4[a], (int)json_digits4[high - a * 10000],
                                       (int)json_digits4[c], (int)json_digits4[low - c * 10000]);
        unsigned nonzero = ~(unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(digits, _mm_set1_epi8('0'))) & 0xffff;
        unsigned count = nonzero ? extra + 32 - (unsigned)__builtin_clz(nonzero) : extra;
        if (count > whole) {
            *out = '-';
            char *number = out + negative;
            _mm_storeu_si128((__m128i *)(number + extra + 1), digits);
            uint64_t prefix = (uint64_t)_mm_cvtsi128_si64(digits);
            if (extra) prefix = (prefix << 8) | ('0' + lead);
            unsigned shift = 8 * whole;
            uint64_t mask = (UINT64_C(1) << shift) - 1;
            uint64_t dotted = (prefix & mask) | ((prefix & ~mask) << 8) | ((uint64_t)'.' << shift);
            memcpy(number, &dotted, sizeof dotted);
            return negative + count + 1;
        }
    }
#endif
    return json_write_significand(out, sig, decimal, negative);
}

/* Read each live pair before reusing the preceding exponents' scales.
 * A changed tag, arity or exponent resumes in the ordinary array walker. */
static __attribute__((noinline)) char *compact_scaled_pairs(Compact *w, char *dst, const Iron_Json **next,
                                                            const Iron_Json *end, uint64_t a, uint64_t b) {
    unsigned ea = (unsigned)((a >> 52) & 2047), eb = (unsigned)((b >> 52) & 2047);
    JsonPairScale left, right;
    if (!json_pair_scale(ea, &left) || !json_pair_scale(eb, &right)) return dst;
    const Iron_Json *p = *next;
    while ((a << 12) && (b << 12)) {
        uint64_t x = json_pair_digits(a, &left), y = json_pair_digits(b, &right);
        dst = compact_ensure(w, dst, 83);
        if (!dst) return NULL;
        *dst++ = '[';
        dst += json_write_pair_digits(dst, x, left.decimal, a >> 63);
        *dst++ = ',';
        dst += json_write_pair_digits(dst, y, right.decimal, b >> 63);
        *dst++ = ']';
        *dst++ = ',';
        if (++p == end || p->node.tag != Iron_JsonNode_TAG_Arr) break;
        const Iron_List_Iron_Json *list = &p->node.data.Arr._0->items;
        if (list->count != 2 || list->items[0].node.tag != Iron_JsonNode_TAG_Float ||
            list->items[1].node.tag != Iron_JsonNode_TAG_Float) break;
        memcpy(&a, &list->items[0].node.data.Float._0, sizeof a);
        memcpy(&b, &list->items[1].node.data.Float._0, sizeof b);
        if (((a >> 52) & 2047) != ea || ((b >> 52) & 2047) != eb) break;
    }
    *next = p;
    return dst;
}
#endif

/* Consume adjoining arrays of two numbers using their live element tags. */
static __attribute__((noinline)) char *compact_pair_run(Compact *w, char *dst,
                                                        const Iron_Json **next,
                                                        const Iron_Json *end) {
    const Iron_Json *p = *next;
    while (p != end && p->node.tag == Iron_JsonNode_TAG_Arr) {
        const Iron_List_Iron_Json *inner = &p->node.data.Arr._0->items;
        if (inner->count != 2) break;
        const Iron_JsonNode *first = &inner->items[0].node;
        const Iron_JsonNode *second = &inner->items[1].node;
        if ((first->tag != Iron_JsonNode_TAG_Float && first->tag != Iron_JsonNode_TAG_Int) ||
            (second->tag != Iron_JsonNode_TAG_Float && second->tag != Iron_JsonNode_TAG_Int)) break;
#if defined(__SIZEOF_INT128__) && !defined(IRON_SIMD_SCALAR)
        if (first->tag == Iron_JsonNode_TAG_Float && second->tag == Iron_JsonNode_TAG_Float && end - p >= 3) {
            uint64_t a, b;
            memcpy(&a, &first->data.Float._0, sizeof a);
            memcpy(&b, &second->data.Float._0, sizeof b);
            const Iron_Json *before = p;
            dst = compact_scaled_pairs(w, dst, &p, end, a, b);
            if (!dst) return NULL;
            if (p != before) continue;
        }
#endif
        dst = compact_ensure(w, dst, 83);
        if (!dst) return NULL;
        *dst++ = '[';
        if (first->tag == Iron_JsonNode_TAG_Float && second->tag == Iron_JsonNode_TAG_Float) {
            dst = compact_float_run(dst, inner->items, 2);
            dst[-1] = ']';
        } else {
            dst = compact_pair_number(dst, first);
            *dst++ = ',';
            dst = compact_pair_number(dst, second);
            *dst++ = ']';
        }
        *dst++ = ',';
        p++;
    }
    *next = p;
    return dst;
}

typedef struct {
    const Iron_Json *next, *end;
    const Iron_String *keys;
    char close;
} CompactFrame;

/* Emit a prefix of sibling objects without pushing a frame for every row.
 * Two inline strings plus quotes and separators fit the 64-byte field
 * allowance. Complex values, non-plain strings and long keys resume in
 * the ordinary walker at the first unfinished object. */
static __attribute__((noinline)) char *compact_record_run(Compact *w, char *dst,
                                                          const Iron_Json **next,
                                                          const Iron_Json *end) {
    const Iron_Json *p = *next;
    while (p != end && p->node.tag == Iron_JsonNode_TAG_Obj) {
        const Iron_JsonObject *obj = p->node.data.Obj._0;
        size_t n = (size_t)obj->keys.count;
        if (n > 16 || n > (size_t)obj->values.count) break;
        if (w->scratch && (size_t)(w->end - dst) < n * 64 + 4) break;
        dst = compact_ensure(w, dst, (int64_t)n * 64 + 4);
        if (!dst) return NULL;
        /* No later write in the row grows the allocation, so a failed
         * trial can rewind to this exact address. */
        char *mark = dst;
        /* Include the quote in the next field's delimiter. The prefix
         * changes once and never needs patching after the last field. */
        uint16_t prefix;
        memcpy(&prefix, "{\"", sizeof prefix);
        const Iron_Json *nodes = obj->values.items;
        const Iron_String *keys = obj->keys.items;
        for (size_t i = 0; i < n; i++) {
            const Iron_String *key = &keys[i];
            const Iron_JsonNode *node = &nodes[i].node;
            if ((key->heap.flags & (1 | IRON_STRING_JSON_PLAIN)) != IRON_STRING_JSON_PLAIN)
                goto partial;
            memcpy(dst, &prefix, sizeof prefix);
            memcpy(dst + 2, key->sso.data, sizeof key->sso.data);
            dst += key->sso.len + 2;
            memcpy(&prefix, ",\"", sizeof prefix);
            switch (node->tag) {
            case Iron_JsonNode_TAG_Int:
                memcpy(dst, "\":", 2);
                dst = compact_word_integer(dst + 2, node->data.Int._0);
                break;
            case Iron_JsonNode_TAG_Str: {
                const Iron_String *str = &node->data.Str._0;
                if ((str->heap.flags & (1 | IRON_STRING_JSON_PLAIN)) != IRON_STRING_JSON_PLAIN)
                    goto partial;
                memcpy(dst, "\":\"", 3);
                memcpy(dst + 3, str->sso.data, sizeof str->sso.data);
                dst += 3 + str->sso.len;
                *dst++ = '"';
                break;
            }
            case Iron_JsonNode_TAG_Arr:
                if (node->data.Arr._0->items.count) goto partial;
                memcpy(dst, "\":[]", 4);
                dst += 4;
                break;
            case Iron_JsonNode_TAG_Obj:
                if (node->data.Obj._0->keys.count) goto partial;
                memcpy(dst, "\":{}", 4);
                dst += 4;
                break;
            case Iron_JsonNode_TAG_Null:
                memcpy(dst, "\":null", 6);
                dst += 6;
                break;
            case Iron_JsonNode_TAG_Bool:
                if (node->data.Bool._0) {
                    memcpy(dst, "\":true", 6);
                    dst += 6;
                } else {
                    memcpy(dst, "\":false", 7);
                    dst += 7;
                }
                break;
            case Iron_JsonNode_TAG_Float:
            default:
                goto partial;
            }
        }
        if (!n) *dst++ = '{';
        memcpy(dst, "},", 2);
        dst += 2;
        p++;
        continue;
partial:
        dst = mark;
        break;
    }
    *next = p;
    return dst;
}

typedef struct {
    Compact writer;
    char *dst;
    CompactFrame pending, frames[32];
    const Iron_Json *root_rows;
    unsigned sample_rows;
} JsonCompactCursor;

static inline JsonCompactCursor *json_compact_cursor(int64_t handle) {
    return (JsonCompactCursor *)(uintptr_t)handle;
}

static inline int64_t JsonCompactRoom(int64_t handle, int64_t output) {
    Compact *w = &json_compact_cursor(handle)->writer;
    char *dst = (char *)(uintptr_t)output;
    if (dst > w->limit) dst = compact_grow(w, dst, 64);
    return (int64_t)(uintptr_t)dst;
}

static inline int64_t JsonCompactNextNode(int64_t node) {
    return (int64_t)(uintptr_t)(((const Iron_Json *)(uintptr_t)node) + 1);
}

static inline int64_t JsonCompactNextKey(int64_t key) {
    return (int64_t)(uintptr_t)(((const Iron_String *)(uintptr_t)key) + 1);
}

static inline int64_t JsonCompactType(int64_t node) {
    return ((const Iron_Json *)(uintptr_t)node)->node.tag;
}

static inline bool JsonCompactTrue(int64_t node) {
    return ((const Iron_Json *)(uintptr_t)node)->node.data.Bool._0;
}

static inline int64_t JsonCompactInteger(int64_t output, int64_t input) {
    const Iron_Json *node = (const Iron_Json *)(uintptr_t)input;
    char *dst = compact_word_integer((char *)(uintptr_t)output, node->node.data.Int._0);
    *dst++ = ',';
    return (int64_t)(uintptr_t)dst;
}

static inline int64_t JsonCompactString(int64_t handle, int64_t output, int64_t input) {
    const Iron_Json *node = (const Iron_Json *)(uintptr_t)input;
    char *dst = compact_string(&json_compact_cursor(handle)->writer, (char *)(uintptr_t)output, &node->node.data.Str._0);
    if (dst) *dst++ = ',';
    return (int64_t)(uintptr_t)dst;
}

static inline int64_t JsonCompactLiteral(int64_t output, uint64_t spelling, int64_t count) {
    char *dst = (char *)(uintptr_t)output;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    spelling = __builtin_bswap64(spelling);
#endif
    memcpy(dst, &spelling, sizeof(spelling));
    return (int64_t)(uintptr_t)(dst + count);
}

static inline int64_t JsonCompactDelimiter(int64_t output, uint8_t close, bool overwrite) {
    char *dst = (char *)(uintptr_t)output - overwrite;
    *dst++ = (char)close;
    *dst++ = ',';
    return (int64_t)(uintptr_t)dst;
}

static inline int64_t JsonCompactKey(int64_t handle, int64_t output, int64_t input) {
    JsonCompactCursor *cursor = json_compact_cursor(handle);
    char *dst = (char *)(uintptr_t)output;
    const Iron_String *key = (const Iron_String *)(uintptr_t)input;
    if ((key->heap.flags & (1 | IRON_STRING_JSON_PLAIN)) == IRON_STRING_JSON_PLAIN) {
        *dst++ = '"';
        memcpy(dst, key->sso.data, sizeof key->sso.data);
        dst += key->sso.len;
        memcpy(dst, "\":", 2);
        dst += 2;
    } else {
        dst = compact_string(&cursor->writer, dst, key);
        if (!dst) return 0;
        *dst++ = ':';
        dst = compact_ensure(&cursor->writer, dst, 40);
        if (!dst) return 0;
    }

    return (int64_t)(uintptr_t)dst;
}

static inline int64_t JsonCompactFloats(int64_t handle, int64_t output, int64_t input, int64_t limit, int64_t keys) {
    JsonCompactCursor *cursor = json_compact_cursor(handle);
    char *dst = (char *)(uintptr_t)output;
    const Iron_Json *next = (const Iron_Json *)(uintptr_t)input;
    const Iron_Json *end = (const Iron_Json *)(uintptr_t)limit;
    const Iron_JsonNode *node = &next[-1].node;
    if (!keys && next != end && next->node.tag == Iron_JsonNode_TAG_Float) {
        const Iron_Json *first = next - 1;
        if (end - first >= 4 && first[2].node.tag == Iron_JsonNode_TAG_Float &&
            first[3].node.tag == Iron_JsonNode_TAG_Float) {
            if (end - first >= 8) {
                const Iron_Json *resume;
                dst = compact_long_floats(&cursor->writer, dst, first, end, &resume);
                if (!dst) return 0;
                next = resume;
                cursor->pending.next = next;
                return (int64_t)(uintptr_t)dst;
            }
            dst = compact_ensure(&cursor->writer, dst, 160);
            if (!dst) return 0;
            dst = compact_float_run(dst, first, 4);
            next = first + 4;
        } else {
            dst = compact_ensure(&cursor->writer, dst, 80);
            if (!dst) return 0;
            dst = compact_float_run(dst, first, 2);
            next = first + 2;
        }
    } else {
        dst += json_fmt_float(node->data.Float._0, dst);
        *dst++ = ',';
    }
    cursor->pending.next = next;
    return (int64_t)(uintptr_t)dst;
}

static inline int64_t JsonCompactOpen(int64_t handle, int64_t output, int64_t input, int64_t limit, int64_t depth,
                                  bool object_keys) {
    JsonCompactCursor *cursor = json_compact_cursor(handle);
    char *dst = (char *)(uintptr_t)output;
    const Iron_Json *next = (const Iron_Json *)(uintptr_t)input;
    const Iron_Json *end = (const Iron_Json *)(uintptr_t)limit;
    const Iron_List_Iron_Json *list;
    const Iron_String *keys = NULL;
    const Iron_Json *first;
    int64_t n;
    const Iron_JsonNode *node = &next[-1].node;
    if (!object_keys) {
        *dst++ = '[';
        list = &node->data.Arr._0->items;
        n = list->count;
        first = list->items;
        /* Emit a complete pair without saving a traversal frame. */
        if (n == 2 && first[0].node.tag == Iron_JsonNode_TAG_Float &&
            first[1].node.tag == Iron_JsonNode_TAG_Float) {
            dst = compact_ensure(&cursor->writer, dst, 82);
            if (!dst) return -1;
            dst = compact_float_run(dst, first, 2);
            cursor->dst = dst;
            return -2;
        }
        if (!depth && n >= 4 && first->node.tag == Iron_JsonNode_TAG_Obj)
            cursor->root_rows = first;
        if (n >= 2) {
            const Iron_Json *end = first + n;
            Iron_JsonNode_Tag kind = first->node.tag;
            if (kind == first[1].node.tag) {
                if (kind == Iron_JsonNode_TAG_Int && n >= 4)
                    dst = compact_integer_run(&cursor->writer, dst, &first, end);
                else if (kind == Iron_JsonNode_TAG_Obj)
                    dst = compact_record_run(&cursor->writer, dst, &first, end);
                else if (kind == Iron_JsonNode_TAG_Arr && n >= 4)
                    dst = compact_pair_run(&cursor->writer, dst, &first, end);
                if (!dst) return -1;
                if (first == end) {
                    cursor->dst = dst;
                    return -2;
                }
                n = end - first;
            }
        }
    } else {
        *dst++ = '{';
        /* The next sibling's object header can straddle two cache
         * lines. Bring in both lists while writing this object. */
        if (next != end && next->node.tag == Iron_JsonNode_TAG_Obj) {
            const Iron_JsonObject *sibling = next->node.data.Obj._0;
            __builtin_prefetch(&sibling->keys);
            __builtin_prefetch(&sibling->values.count);
        }
        const Iron_JsonObject *obj = node->data.Obj._0;
        keys = obj->keys.items;
        list = &obj->values;
        first = list->items;
        n = obj->keys.count;
        if (n > list->count) return -1;
    }
    cursor->dst = dst;
    if (n) cursor->pending = (CompactFrame){first, first + n, keys, 0};
    return n;
}

static inline int64_t JsonCompactChild(int64_t handle) {
    return (int64_t)(uintptr_t)json_compact_cursor(handle)->pending.next;
}

static inline int64_t JsonCompactEnd(int64_t handle) {
    return (int64_t)(uintptr_t)json_compact_cursor(handle)->pending.end;
}

static inline int64_t JsonCompactKeys(int64_t handle) {
    return (int64_t)(uintptr_t)json_compact_cursor(handle)->pending.keys;
}

static inline int64_t JsonCompactOutput(int64_t handle) {
    return (int64_t)(uintptr_t)json_compact_cursor(handle)->dst;
}

static inline void JsonCompactSave(int64_t handle, int64_t depth, int64_t next, int64_t end, int64_t keys, uint8_t close) {
    json_compact_cursor(handle)->frames[depth] = (CompactFrame){(const Iron_Json *)(uintptr_t)next,
        (const Iron_Json *)(uintptr_t)end, (const Iron_String *)(uintptr_t)keys, (char)close};
}

static inline uint8_t JsonCompactRestore(int64_t handle, int64_t depth) {
    JsonCompactCursor *cursor = json_compact_cursor(handle);
    cursor->pending = cursor->frames[depth];
    return (uint8_t)cursor->pending.close;
}

static inline int64_t JsonCompactSample(int64_t handle, int64_t output, int64_t input, int64_t limit) {
    JsonCompactCursor *cursor = json_compact_cursor(handle);
    char *dst = (char *)(uintptr_t)output;
    const Iron_Json *next = (const Iron_Json *)(uintptr_t)input;
    const Iron_Json *end = (const Iron_Json *)(uintptr_t)limit;
    /* After one, two, four and eight complete root records, use
     * actual output per record to size the next reservation. Never
     * promote a stack result or speculate more than 128 KiB. */
    if (cursor->root_rows) {
        size_t done = (size_t)(next - cursor->root_rows);
        if (done == cursor->sample_rows) {
            size_t used = (size_t)((uintptr_t)dst - (uintptr_t)cursor->writer.sb.data);
            size_t rate = used / done;
            size_t remaining = (size_t)(end - next);
            size_t limit = used < 16384 ? used * 8 : 128 * 1024;
            size_t extra = rate && remaining > limit / rate ? limit : rate * remaining;
            if (!cursor->writer.scratch && extra > (size_t)(cursor->writer.end - dst)) {
                dst = compact_grow(&cursor->writer, dst, (int64_t)extra);
                if (!dst) return 0;
            }
            cursor->sample_rows *= 2;
        }
        if (done > cursor->sample_rows || cursor->sample_rows > 8) cursor->root_rows = NULL;
    }
    return (int64_t)(uintptr_t)dst;
}

/* The Iron traversal borrows initialized fields only. Pending holds the
 * frame just opened or restored, or the next node after a bulk float run. */
_Static_assert(Iron_JsonNode_TAG_Null == 0 && Iron_JsonNode_TAG_Bool == 1 &&
               Iron_JsonNode_TAG_Int == 2 && Iron_JsonNode_TAG_Float == 3 &&
               Iron_JsonNode_TAG_Str == 4 && Iron_JsonNode_TAG_Arr == 5 &&
               Iron_JsonNode_TAG_Obj == 6, "JSON compact kernel tag layout");
static int64_t Iron_json_compact_walk(int64_t writer, int64_t root, int64_t output);
Iron_String Iron_jsonnative_compact_tree(Iron_Json tree) {
    char local[768];
    JsonCompactCursor cursor;
    cursor.writer = (Compact){0};
    char *dst;
    /* Large containers already need more space than the local buffer.
     * Each array member needs at least a byte and a separator, and each
     * object member also needs two quotes and a colon. */
    if ((tree.node.tag == Iron_JsonNode_TAG_Arr &&
         tree.node.data.Arr._0->items.count > (int64_t)(sizeof local - 64) / 2) ||
        (tree.node.tag == Iron_JsonNode_TAG_Obj &&
         tree.node.data.Obj._0->keys.count > (int64_t)(sizeof local - 64) / 5)) {
        dst = compact_grow(&cursor.writer, NULL, 64);
    } else {
        cursor.writer.scratch = local;
        cursor.writer.sb.data = (int64_t)(uintptr_t)local;
        cursor.writer.sb.capacity = sizeof local;
        cursor.writer.end = local + sizeof local;
        cursor.writer.limit = cursor.writer.end - 64;
        dst = local;
    }
    cursor.root_rows = NULL;
    cursor.sample_rows = 1;
    dst = (char *)(uintptr_t)Iron_json_compact_walk((int64_t)(uintptr_t)&cursor,
            (int64_t)(uintptr_t)&tree, (int64_t)(uintptr_t)dst);
    if (!dst) {
        if (!cursor.writer.scratch) Iron_stringbuilder__release(cursor.writer.sb.data);
        return (Iron_String){0};
    }
    cursor.writer.sb.length = (int64_t)((uintptr_t)dst - (uintptr_t)cursor.writer.sb.data) - 1;
    if (cursor.writer.scratch) {
        /* The result owns exactly its output bytes. Its Unicode length
         * is computed on demand, as for strings returned by the builder. */
        return Iron_jsonnative_copy_string((Iron_View_uint8_t){(uint8_t *)local, cursor.writer.sb.length});
    }
    /* With a bounded tail the builder can transfer its allocation. Keep
     * the normal 4 KiB allowance on small strings. */
    int64_t slack = cursor.writer.sb.length / 4;
    return iron_sb_finish_with_slack(&cursor.writer.sb, slack > 4096 ? slack : 4096);
}

/* Separator and indentation before a value; panics on misuse. */
static void jw_before_value(JsonWriter *w) {
    if (w->depth == 0) {
        if (w->root_done)
            jw_panic("JsonWriter: a document has one top-level value; call finish() before writing another");
        return;
    }
    unsigned char *top = &w->st[w->depth - 1];
    if (*top & JW_OBJECT) {
        if (!(*top & JW_WANT_VALUE))
            jw_panic("JsonWriter: write key() before each value inside an object");
        *top &= (unsigned char)~JW_WANT_VALUE;
        return;
    }
    if (*top & JW_HAS_ITEMS) jw_ch(w, ',');
    *top |= JW_HAS_ITEMS;
    if (w->indent > 0) jw_newline(w, w->depth);
}

static void jw_after_value(JsonWriter *w) {
    if (w->depth == 0) w->root_done = 1;
}

int64_t Iron_jsonnative_w_new(int64_t indent) {
    JsonWriter *w = (JsonWriter *)calloc(1, sizeof(JsonWriter));
    if (!w) iron_oom_abort("json writer");
    w->indent = indent < 0 ? 0 : (indent > 16 ? 16 : (int)indent);
    return (int64_t)(intptr_t)w;
}

void Iron_jsonnative_w_free(int64_t h) {
    JsonWriter *w = jw(h);
    if (!w) return;
    Iron_stringbuilder__release(w->output.data);
    iron_mem_free(w->st);
    free(w);
}

static void jw_open(JsonWriter *w, unsigned char kind, char c) {
    jw_before_value(w);
    jw_ch(w, c);
    if (w->depth == w->capst)
        w->st = (unsigned char *)json_grow(w->st, &w->capst, w->depth + 1, 1, "json writer");
    w->st[w->depth++] = kind;
}

static void jw_close(JsonWriter *w, int object, char c) {
    if (w->depth == 0 || ((w->st[w->depth - 1] & JW_OBJECT) != 0) != object)
        jw_panic(object ? "JsonWriter: end_object() without a matching begin_object()"
                        : "JsonWriter: end_array() without a matching begin_array()");
    unsigned char top = w->st[w->depth - 1];
    if (top & JW_WANT_VALUE) jw_panic("JsonWriter: key() without a value before end_object()");
    w->depth--;
    if (w->indent > 0 && (top & JW_HAS_ITEMS)) jw_newline(w, w->depth);
    jw_ch(w, c);
    jw_after_value(w);
}

void Iron_jsonnative_w_begin_object(int64_t h) { jw_open(jw(h), JW_OBJECT, '{'); }
void Iron_jsonnative_w_end_object(int64_t h) { jw_close(jw(h), 1, '}'); }
void Iron_jsonnative_w_begin_array(int64_t h) { jw_open(jw(h), 0, '['); }
void Iron_jsonnative_w_end_array(int64_t h) { jw_close(jw(h), 0, ']'); }

void Iron_jsonnative_w_key(int64_t h, Iron_String key) {
    JsonWriter *w = jw(h);
    if (w->depth == 0 || !(w->st[w->depth - 1] & JW_OBJECT))
        jw_panic("JsonWriter: key() outside an object");
    unsigned char *top = &w->st[w->depth - 1];
    if (*top & JW_WANT_VALUE) jw_panic("JsonWriter: two keys in a row (write the value first)");
    if (*top & JW_HAS_ITEMS) jw_ch(w, ',');
    *top |= JW_HAS_ITEMS | JW_WANT_VALUE;
    if (w->indent > 0) jw_newline(w, w->depth);
    jw_quote(&w->output, (const unsigned char *)iron_string_cstr(&key), iron_string_byte_len(&key));
    if (w->indent > 0) jw_put(w, ": ", 2);
    else jw_ch(w, ':');
}

void Iron_jsonnative_w_string(int64_t h, Iron_String s) {
    JsonWriter *w = jw(h);
    jw_before_value(w);
    jw_quote(&w->output, (const unsigned char *)iron_string_cstr(&s), iron_string_byte_len(&s));
    jw_after_value(w);
}

static void jw_int(JsonWriter *w, int64_t v) {
    char buf[24];
    char *e = buf + sizeof(buf);
    uint64_t u = v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
    char *b = json_uint_digits(u, e);
    if (v < 0) *--b = '-';
    jw_put(w, b, (size_t)(e - b));
}

void Iron_jsonnative_w_int(int64_t h, int64_t v) {
    JsonWriter *w = jw(h);
    jw_before_value(w);
    jw_int(w, v);
    jw_after_value(w);
}

void Iron_jsonnative_w_float(int64_t h, double v) {
    JsonWriter *w = jw(h);
    jw_before_value(w);
    if (w->output.capacity - w->output.length >= 40) {
        char *dst = (char *)(uintptr_t)w->output.data + w->output.length;
        w->output.length += (int64_t)json_fmt_float(v, dst);
    } else {
        char buf[40];
        jw_put(w, buf, json_fmt_float(v, buf));
    }
    jw_after_value(w);
}

void Iron_jsonnative_w_bool(int64_t h, bool v) {
    JsonWriter *w = jw(h);
    jw_before_value(w);
    if (v) jw_put(w, "true", 4);
    else jw_put(w, "false", 5);
    jw_after_value(w);
}

void Iron_jsonnative_w_null(int64_t h) {
    JsonWriter *w = jw(h);
    jw_before_value(w);
    jw_put(w, "null", 4);
    jw_after_value(w);
}

void Iron_jsonnative_w_raw(int64_t h, Iron_String json) {
    JsonWriter *w = jw(h);
    jw_before_value(w);
    jw_put(w, iron_string_cstr(&json), iron_string_byte_len(&json));
    jw_after_value(w);
}

void Iron_jsonnative_w_field_string(int64_t h, Iron_String key, Iron_String s) {
    Iron_jsonnative_w_key(h, key);
    Iron_jsonnative_w_string(h, s);
}

void Iron_jsonnative_w_field_int(int64_t h, Iron_String key, int64_t v) {
    Iron_jsonnative_w_key(h, key);
    Iron_jsonnative_w_int(h, v);
}

void Iron_jsonnative_w_field_float(int64_t h, Iron_String key, double v) {
    Iron_jsonnative_w_key(h, key);
    Iron_jsonnative_w_float(h, v);
}

void Iron_jsonnative_w_field_bool(int64_t h, Iron_String key, bool v) {
    Iron_jsonnative_w_key(h, key);
    Iron_jsonnative_w_bool(h, v);
}

void Iron_jsonnative_w_field_null(int64_t h, Iron_String key) {
    Iron_jsonnative_w_key(h, key);
    Iron_jsonnative_w_null(h);
}

int64_t Iron_jsonnative_w_len(int64_t h) { return jw(h)->output.length; }
int64_t Iron_jsonnative_w_depth(int64_t h) { return (int64_t)jw(h)->depth; }

void Iron_jsonnative_w_reset(int64_t h) {
    JsonWriter *w = jw(h);
    w->output.length = 0;
    w->depth = 0;
    w->root_done = 0;
}

Iron_String Iron_jsonnative_w_finish(int64_t h) {
    JsonWriter *w = jw(h);
    if (w->depth != 0) jw_panic("JsonWriter: finish() with an unclosed object or array");
    Iron_String s = iron_sb_finish(&w->output);
    Iron_jsonnative_w_reset(h);
    return s;
}

Iron_String Iron_jsonnative_quote(Iron_String s) {
    JsonWriter w;
    memset(&w, 0, sizeof(w));
    jw_quote(&w.output, (const unsigned char *)iron_string_cstr(&s), iron_string_byte_len(&s));
    return iron_sb_finish(&w.output);
}

static uint64_t Iron_json_kernel_marks(Iron_View_uint8_t data, int64_t base, uint64_t *escape,
                                       uint64_t *string_mask, uint64_t *atom,
                                       uint64_t *special, uint64_t *special_quotes);

uint64_t Iron_jsonnative_marks(Iron_View_uint8_t data, int64_t base, uint64_t *escape,
                               uint64_t *string_mask, uint64_t *atom) {
    uint64_t special = 0, quotes = 0;
    return Iron_json_kernel_marks(data, base, escape, string_mask, atom, &special, &quotes);
}

uint64_t Iron_jsonnative_string_marks(Iron_View_uint8_t data, int64_t base, uint64_t *escape,
                                      uint64_t *string_mask, uint64_t *atom,
                                      uint64_t *special, uint64_t *special_quotes) {
    return Iron_json_kernel_marks(data, base, escape, string_mask, atom, special, special_quotes);
}

#include "kernels/json.generated.h"

#include "iron_json_object_sequence.h"

static int js_number(JsonScan *j, Iron_Json *value) {
    Iron_View_uint8_t data = {(uint8_t *)j->p, (int64_t)j->len};
    size_t start = j->pos;
    Iron_JsonNumberToken token = Iron_json_number_token(data, (int64_t)start);
    const char *error = NULL;
    switch (token.kind) {
    case Iron_JsonNumberKind_MissingFirstDigit: error = "expected a digit after '-'"; break;
    case Iron_JsonNumberKind_LeadingZero: error = "leading zeros are not allowed"; break;
    case Iron_JsonNumberKind_MissingFraction: error = "expected a digit after '.'"; break;
    case Iron_JsonNumberKind_MissingExponent: error = "expected a digit in the exponent"; break;
    case Iron_JsonNumberKind_Integer:
    case Iron_JsonNumberKind_Decimal:
        break;
    }
    if (error) {
        js_fail(j, IRON_ERR_JSON_BAD_NUMBER, start, error);
        return 0;
    }
    j->pos = (size_t)token.end;
    uint64_t mant = token.magnitude;
    bool neg = token.negative;
    if (token.kind == Iron_JsonNumberKind_Integer) {
        int64_t integer = (int64_t)(neg ? 0 - mant : mant);
        if (value) {
            value->node.tag = Iron_JsonNode_TAG_Int;
            value->node.data.Int._0 = integer;
        } else {
            js_op(j, IRON_JSON_OP_INT);
            js_op(j, integer);
        }
        return 1;
    }

    double d;
    int64_t e = token.exponent;
    if (!token.discarded_nonzero && mant <= (1ULL << 53) && e >= -22 && e <= 22) {
        /* Exact: both operands are representable, IEEE rounds once. */
        d = (double)mant;
        d = e < 0 ? d / json_pow10[-e] : d * json_pow10[e];
        if (neg) d = -d;
    } else if (mant == 0) {
        d = neg ? -0.0 : 0.0;
    } else {
        uint64_t bits = token.discarded_nonzero ? 0 : Iron_jsonnative_decimal_bits(mant, e, neg != 0);
        if (bits) {
            memcpy(&d, &bits, sizeof d);
        } else {
            bits = Iron_jsonnative_slow_decimal_bits((Iron_View_uint8_t){data.ptr + start, token.end - (int64_t)start});
            memcpy(&d, &bits, sizeof d);
        }
    }
    if (!isfinite(d)) {
        js_fail(j, IRON_ERR_JSON_BAD_NUMBER, start, "number is out of the range of a 64-bit float");
        return 0;
    }
    if (value) {
        value->node.tag = Iron_JsonNode_TAG_Float;
        value->node.data.Float._0 = d;
    } else {
        js_op(j, IRON_JSON_OP_FLOAT);
        if (j->nfl == j->capfl)
            j->fl = (double *)json_grow(j->fl, &j->capfl, j->nfl + 1, sizeof(double), "json floats");
        j->fl[j->nfl++] = d;
    }
    return 1;
}

// The Iron scanner decides the grammar and diagnostic position. This driver
// owns the tape storage and decodes each scalar directly into its final slot.
static void js_run(JsonScan *j) {
    Iron_View_uint8_t data = {(uint8_t *)j->p, (int64_t)j->len};
    Iron_JsonTapeAction action = Iron_JsonTapeAction_Begin;
    for (;;) {
        int64_t pos = (int64_t)j->pos;
        uint8_t opener = j->depth ? j->stack[j->depth - 1] : 0;
        action = Iron_json_tape_action(data, &pos, action, opener);
        j->pos = (size_t)pos;
        switch (action) {
        case Iron_JsonTapeAction_OpenObject:
        case Iron_JsonTapeAction_OpenArray:
            if (!js_push(j, j->p[j->pos])) return;
            js_op(j, action == Iron_JsonTapeAction_OpenArray ? IRON_JSON_OP_ARR : IRON_JSON_OP_OBJ);
            ++j->pos;
            break;
        case Iron_JsonTapeAction_Close:
            --j->depth;
            ++j->pos;
            js_op(j, IRON_JSON_OP_END);
            break;
        case Iron_JsonTapeAction_Key:
        case Iron_JsonTapeAction_StringValue:
            if (!js_string(j, action == Iron_JsonTapeAction_Key ? IRON_JSON_OP_KEY : IRON_JSON_OP_STR)) return;
            break;
        case Iron_JsonTapeAction_NumberValue:
            if (!js_number(j, NULL)) return;
            break;
        case Iron_JsonTapeAction_NullValue: js_op(j, IRON_JSON_OP_NULL); break;
        case Iron_JsonTapeAction_FalseValue: js_op(j, IRON_JSON_OP_FALSE); break;
        case Iron_JsonTapeAction_TrueValue: js_op(j, IRON_JSON_OP_TRUE); break;
        case Iron_JsonTapeAction_ExpectedKey: js_expected(j, "a string key"); return;
        case Iron_JsonTapeAction_ExpectedColon: js_expected(j, "':' after object key"); return;
        case Iron_JsonTapeAction_ExpectedValue: js_expected(j, "a value"); return;
        case Iron_JsonTapeAction_ExpectedObjectEnd: js_expected(j, "',' or '}'"); return;
        case Iron_JsonTapeAction_ExpectedArrayEnd: js_expected(j, "',' or ']'"); return;
        case Iron_JsonTapeAction_ExpectedEnd: js_expected(j, "end of input after the top-level value"); return;
        case Iron_JsonTapeAction_EmptyInput:
            js_fail(j, IRON_ERR_JSON_SYNTAX, j->pos, "empty input (expected a JSON value)");
            return;
        case Iron_JsonTapeAction_InvalidLiteral:
            js_fail(j, IRON_ERR_JSON_SYNTAX, j->pos, "invalid literal (expected true, false or null)");
            return;
        case Iron_JsonTapeAction_TrailingArrayComma:
            js_fail(j, IRON_ERR_JSON_SYNTAX, j->pos, "trailing comma before closing bracket");
            return;
        case Iron_JsonTapeAction_TrailingObjectComma:
            js_fail(j, IRON_ERR_JSON_SYNTAX, j->pos, "trailing comma before closing brace");
            return;
        case Iron_JsonTapeAction_Begin:
        case Iron_JsonTapeAction_Done:
            return;
        }
    }
}
