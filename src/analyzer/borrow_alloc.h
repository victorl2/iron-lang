/* Required arena storage for borrow analysis. */
#ifndef IRON_BORROW_ALLOC_H
#define IRON_BORROW_ALLOC_H

#include "diagnostics/diagnostics.h"
#include "util/arena.h"

static inline void *borrow_array_alloc(Iron_Arena *arena, size_t count, size_t width,
                                       size_t align, const char *where) {
    if (count > SIZE_MAX / width) iron_oom_abort(where);
    void *p = iron_arena_alloc(arena, count * width, align);
    if (!p) iron_oom_abort(where);
    return p;
}

#define BORROW_ARRAY(arena, type, count) \
    borrow_array_alloc((arena), (count), sizeof(type), _Alignof(type), __func__)

#endif
