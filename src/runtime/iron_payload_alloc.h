#ifndef IRON_PAYLOAD_ALLOC_H
#define IRON_PAYLOAD_ALLOC_H

#include "runtime/iron_runtime.h"
#include <stdlib.h>

/* Keep the public headers immediately before the payload. Only a padded
 * allocation needs an extra word, before both headers, for its malloc base. */
#define IRON_ALLOC_PADDED (UINT64_C(1) << 63)

static inline void *iron_payload_block(size_t header, size_t size, size_t align,
                                       uint64_t *encoded_size) {
    if (!align || (align & (align - 1)) || size > PTRDIFF_MAX ||
        size > SIZE_MAX - header) iron_oom_abort("payload allocation");
    size_t bytes = header + size;
    *encoded_size = size;
    /* (counted with the size of the value, without its header) */
    iron_alloc_enter(IRON_ALLOC_HEAP, size, false, "value");
    if (align <= _Alignof(max_align_t) && header % align == 0) {
        void *base = malloc(bytes);
        iron_alloc_leave();
        if (!base) iron_oom_abort("payload allocation");
        return base;
    }
    if (align - 1 > SIZE_MAX - sizeof(void *) ||
        bytes > SIZE_MAX - sizeof(void *) - (align - 1))
        iron_oom_abort("aligned payload allocation");
    char *base = malloc(bytes + sizeof(void *) + align - 1);
    iron_alloc_leave();
    if (!base) iron_oom_abort("aligned payload allocation");
    char *block = base + sizeof(void *);
    block += (-(uintptr_t)(block + header)) & (align - 1);
    ((void **)block)[-1] = base;
    *encoded_size |= IRON_ALLOC_PADDED;
    return block;
}

static inline void iron_payload_free(void *block, uint64_t encoded_size) {
    void *base = encoded_size & IRON_ALLOC_PADDED ? ((void **)block)[-1] : block;
    IRON_VIEW_FREE_CHECK(base);
    free(base);
}
#endif
