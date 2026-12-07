#ifndef IRON_RC_PAGE_H
#define IRON_RC_PAGE_H

#include "runtime/iron_payload_alloc.h"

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
