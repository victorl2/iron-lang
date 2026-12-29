#ifndef IRON_RC_PAGE_H
#define IRON_RC_PAGE_H

#include "runtime/iron_payload_alloc.h"
#include <string.h>

/* The single allocating thread owns the batch slot. A new parse uses larger
 * pages only once every page of its previous batch has been released. */
typedef struct IronRcPageBatch IronRcPageBatch;
void iron_rc_page_try_batch(IronRcPage **cursor, IronRcPageBatch **slot);
void iron_rc_page_batch_release(IronRcPageBatch *batch);

/* Starts a page over when nothing on it is in use. For cursors that hand out
 * strings only: a checked pointer may still ask a dead cell for its
 * generation. */
void iron_rc_page_rewind(IronRcPage **cursor);

/* A parser with exclusive use of a page cursor may construct ordinary RC
 * cells directly in this window. Finish the window before allocating on the
 * same cursor again. Only the initialized rows acquire page references. */
typedef struct {
    IronRcPage *page;
    char *block;
    size_t stride, capacity;
} IronRcCellWindow;

IronRcCellWindow iron_rc_open_cell_window(IronRcPage **cursor, size_t stride, size_t maximum);
void iron_rc_finish_cell_window(IronRcCellWindow window, size_t rows, unsigned cells_per_row);

/* An exclusive builder may pack differently sized cells and immutable
 * string bytes into the rest of its active page. Commit the initialized
 * prefix before any other allocation on that cursor or before sealing it. */
typedef struct {
    IronRcPage *page;
    char *begin;
    size_t available;
} IronRcPayloadWindow;

IronRcPayloadWindow iron_rc_open_payload_window(IronRcPage **cursor, size_t minimum);
void iron_rc_finish_payload_window(IronRcPayloadWindow window, size_t bytes, unsigned cells, unsigned strings);
void iron_rc_release_page_references(void *page, size_t count);

/* An exclusive cursor can initialize multiple different public cells or
 * strings in the window before publishing their individual page credits. */
typedef struct {
    IronRcPayloadWindow window;
    char *next;
    unsigned cells, strings;
} IronRcPayloadCursor;

static inline void iron_rc_commit_payload(IronRcPayloadCursor *cursor) {
    if (!cursor->window.page) return;
    iron_rc_finish_payload_window(cursor->window, (size_t)(cursor->next - cursor->window.begin),
                                  cursor->cells, cursor->strings);
    *cursor = (IronRcPayloadCursor){0};
}

/* Zero cells denotes a single immutable string. Compound cells each need
 * one backing credit. Only RC headers require eight-byte alignment. */
static inline char *iron_rc_reserve_payload(IronRcPayloadCursor *cursor, IronRcPage **page,
                                           size_t bytes, unsigned cells) {
    char *next = cursor->next;
    if (next && cells) next += (-(uintptr_t)next) & 7;
    if (!next || bytes > cursor->window.available - (size_t)(next - cursor->window.begin)) {
        iron_rc_commit_payload(cursor);
        cursor->window = iron_rc_open_payload_window(page, bytes);
        if (!cursor->window.page) return NULL;
        next = cursor->window.begin;
    }
    cursor->next = next + bytes;
    cursor->cells += cells;
    cursor->strings += cells == 0;
    return next;
}

/* Page-backed immutable strings store their owner offset after the concat
 * metadata byte. Their character pointer addresses ordinary terminated text. */
static inline void *iron_string_storage_page(const Iron_String *string) {
    uint32_t offset;
    memcpy(&offset, string->heap._padding + 1, sizeof(offset));
    return string->heap.data - offset;
}

static inline void iron_string_init_on_page(Iron_String *out, char *data, size_t length, void *page,
                                            uint32_t codepoints, uint8_t properties) {
    uint32_t offset = (uint32_t)(data - (char *)page);
    data[length] = 0;
    *out = (Iron_String){.heap = {.data = data, .byte_length = (uint32_t)length,
                                  .codepoint_count = codepoints,
                                  .flags = (uint8_t)(1 | IRON_STRING_PAGED | properties)}};
    memcpy(out->heap._padding + 1, &offset, sizeof(offset));
}

/* Frees the objects that ended while the globals were released (#2831). */
void iron_rc_free_ended(void);

static inline void *iron_rc_init_fields(void *block, uint64_t encoded_size, uint64_t weak_count,
                                        void (*drop)(void *)) {
    Iron_RcHeader *header = block;
    IRON_ATOMIC_U64_INIT(header->refcount, 1);
    header->drop_fn = drop;
    /* A collective weak keeps the allocation live throughout the strong
     * cohort's lifetime. Each individually movable inline list owns another. */
    IRON_ATOMIC_U64_INIT(header->weak_count, weak_count);
    IronAllocHdr *allocation = (IronAllocHdr *)(header + 1);
    /* Checked pointers acquire a generation on first use. */
    IRON_ATOMIC_U64_INIT(allocation->gen, 0);
    allocation->size = encoded_size;
    return allocation + 1;
}

static inline void *iron_rc_init_page_cell(char *block, IronRcPage *page, size_t size,
                                           unsigned lists, void (*drop)(void *)) {
    char *header = block + 8;
    ((uintptr_t *)header)[-1] = (uintptr_t)page | 1;
    return iron_rc_init_fields(header, size | IRON_ALLOC_PADDED, 1 + (uint64_t)lists, drop);
}

static inline void *iron_rc_inline_items(void *cell, size_t offset) {
    void *items = (char *)cell + offset;
    ((void **)items)[-1] = cell;
    return items;
}

#endif
