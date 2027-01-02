#include "arena.h"
#include "vendor/stb_ds.h"

#include <stdlib.h>
#include <string.h>

/* In a build with AddressSanitizer the bytes of a chunk nobody has asked for
 * are poisoned, and a gap is left after each allocation. Without it a read
 * past the end of one (a small AST node read as a larger kind) is reported
 * only where the node happens to be the last of its chunk. */
#if defined(__SANITIZE_ADDRESS__)
#define IRON_ARENA_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define IRON_ARENA_ASAN 1
#endif
#endif
#ifdef IRON_ARENA_ASAN
#include <sanitizer/asan_interface.h>
#define IRON_ARENA_GAP 16
#else
#define ASAN_POISON_MEMORY_REGION(p, n)   ((void)0)
#define ASAN_UNPOISON_MEMORY_REGION(p, n) ((void)0)
#define IRON_ARENA_GAP 0
#endif

/* Allocate a new chunk with at least `min_capacity` usable bytes. */
static Iron_ArenaChunk *arena_new_chunk(size_t min_capacity, size_t default_chunk_size) {
    size_t cap = default_chunk_size > min_capacity ? default_chunk_size : min_capacity;
    if (cap > SIZE_MAX - offsetof(Iron_ArenaChunk, data)) return NULL;
    size_t alloc_size = offsetof(Iron_ArenaChunk, data) + cap;
    Iron_ArenaChunk *chunk = (Iron_ArenaChunk *)malloc(alloc_size);
    if (!chunk) return NULL;
    chunk->next     = NULL;
    chunk->used     = 0;
    chunk->capacity = cap;
    ASAN_POISON_MEMORY_REGION(chunk->data, cap);
    return chunk;
}

Iron_Arena iron_arena_create(size_t capacity) {
    Iron_Arena a;
    /* Initial chunk uses the requested capacity.
     * Subsequent chunks use IRON_ARENA_CHUNK_SIZE for amortized growth. */
    Iron_ArenaChunk *chunk = arena_new_chunk(capacity, capacity);
    a.head       = chunk;
    a.first      = chunk;
    a.chunk_size = IRON_ARENA_CHUNK_SIZE;  /* default size for future chunks */
    /* Sync legacy fields */
    a.base     = chunk ? chunk->data : NULL;
    a.used     = 0;
    a.capacity = chunk ? chunk->capacity : 0;
    /* Phase 50: Initialize tracked pointer registry */
    a.tracked_ptrs  = NULL;
    a.tracked_count = 0;
    a.tracked_cap   = 0;
    a.hooks      = NULL;
    a.hook_count = 0;
    a.hook_cap   = 0;
    return a;
}

void *iron_arena_alloc(Iron_Arena *a, size_t size, size_t align) {
    if (size == 0) {
        return NULL;
    }

    Iron_ArenaChunk *chunk = a->head;
    if (!chunk) return NULL;

    /* Align up within current chunk */
    if (!align || (align & (align - 1)) || chunk->used > SIZE_MAX - (align - 1))
        return NULL;
    size_t aligned = (chunk->used + align - 1) & ~(align - 1);
    if (IRON_ARENA_GAP && chunk->used > 0 && aligned <= chunk->capacity)
        aligned += (IRON_ARENA_GAP + align - 1) & ~(align - 1);

    if (aligned > chunk->capacity || size > chunk->capacity - aligned) {
        if (size > SIZE_MAX - align) return NULL;
        Iron_ArenaChunk *new_chunk = arena_new_chunk(size + align, a->chunk_size);
        if (!new_chunk) return NULL;
        new_chunk->next = chunk;
        a->head         = new_chunk;
        chunk           = new_chunk;
        aligned         = 0;
    }

    chunk->used = aligned + size;
    void *ptr = chunk->data + aligned;
    ASAN_UNPOISON_MEMORY_REGION(ptr, size);
    memset(ptr, 0, size);

    /* Sync legacy fields to head chunk */
    a->base     = a->head->data;
    a->used     = a->head->used;
    a->capacity = a->head->capacity;

    return ptr;
}

char *iron_arena_strdup(Iron_Arena *a, const char *src, size_t len) {
    char *dst = (char *)iron_arena_alloc(a, len + 1, 1);
    if (dst == NULL) {
        return NULL;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
    return dst;
}

void iron_arena_free(Iron_Arena *a) {
    /* Cleanup hooks first: their ctx may live in the chunks freed below. */
    for (int i = a->hook_count - 1; i >= 0; i--) {
        a->hooks[i].fn(a->hooks[i].ctx);
    }
    free(a->hooks);
    a->hooks      = NULL;
    a->hook_count = 0;
    a->hook_cap   = 0;

    /* Phase 50: Free all tracked pointers (collection sub-arrays) */
    for (int i = 0; i < a->tracked_count; i++) {
        free(a->tracked_ptrs[i]);
    }
    free(a->tracked_ptrs);
    a->tracked_ptrs = NULL;
    a->tracked_count = 0;
    a->tracked_cap = 0;

    /* Walk from head — new chunks are prepended, so head is newest, last is oldest.
     * The chain is: head -> newer -> ... -> first (oldest).
     * We simply walk and free every chunk in the chain. */
    Iron_ArenaChunk *chunk = a->head;
    while (chunk) {
        Iron_ArenaChunk *next = chunk->next;
        free(chunk);
        chunk = next;
    }
    a->head     = NULL;
    a->first    = NULL;
    a->base     = NULL;
    a->used     = 0;
    a->capacity = 0;
}

/* FIX-03 / AUDIT-04 §16: SAFETY — iron_arena_track aliasing contract.
 *
 * `iron_arena_track` adds `ptr` to the arena's tracked-pointer registry
 * (`a->tracked_ptrs`). At `iron_arena_free` time, every tracked pointer is
 * passed to the libc `free()` function (see loop at lines ~86-88 above).
 *
 * CALLER CONTRACT (enforced by convention, NOT by runtime assertion):
 *
 *   1. `ptr` MUST be a pointer returned by `malloc`, `calloc`, `realloc`,
 *      or `strdup` (anything free()-compatible). Passing a pointer
 *      obtained from any other allocator (stack, arena chunk data, mmap,
 *      aligned_alloc with non-power-of-two alignment, etc.) is undefined
 *      behavior at iron_arena_free time.
 *
 *   2. `ptr` MUST NOT alias any arena-internal memory — specifically, it
 *      MUST NOT point into any `Iron_ArenaChunk::data[]` byte range of
 *      this arena or any other arena. Aliasing would cause free() to be
 *      called on bytes that are ALSO freed by the chunk-walk loop at
 *      lines ~97-101, producing a double-free SIGSEGV.
 *
 *   3. `ptr` MUST have exclusive ownership handed to the arena: callers
 *      MUST NOT call free(ptr) themselves after tracking, MUST NOT pass
 *      the same pointer to two different arenas, and MUST NOT retain the
 *      pointer past iron_arena_free.
 *
 * Current callers (audited 2026-04-13):
 *   - Phase 50 SplitList sub-arrays allocated via `malloc` in the Iron
 *     runtime's collection scaffolding (src/runtime/iron_runtime.h
 *     IRON_LIST_IMPL / IRON_SPLITLIST sites) and tracked at insertion
 *     time so they're reclaimed when the compilation arena is freed.
 *   - Phase 50 iron_arena_realloc_tracked wraps this same registry for
 *     realloc-by-pointer substitution (see function below).
 *
 * Every current caller uses pure heap-malloc'd pointers disjoint from
 * arena chunks. The contract is upheld by convention. */
void *iron_arena_track(Iron_Arena *a, void *ptr) {
    if (!ptr) return NULL;
    if (a->tracked_count >= a->tracked_cap) {
        a->tracked_cap = a->tracked_cap ? a->tracked_cap * 2 : 8;
        a->tracked_ptrs = (void **)realloc(a->tracked_ptrs,
            (size_t)a->tracked_cap * sizeof(void *));
    }
    a->tracked_ptrs[a->tracked_count++] = ptr;
    return ptr;
}

void *iron_arena_realloc_tracked(Iron_Arena *a, void *old_ptr, size_t new_size) {
    void *new_ptr = realloc(old_ptr, new_size);
    if (!new_ptr) return NULL;
    if (old_ptr) {
        /* Update existing tracked entry */
        for (int i = 0; i < a->tracked_count; i++) {
            if (a->tracked_ptrs[i] == old_ptr) {
                a->tracked_ptrs[i] = new_ptr;
                return new_ptr;
            }
        }
    }
    /* Not found (or old_ptr was NULL) -- track as new */
    return iron_arena_track(a, new_ptr);
}

bool iron_arena_on_free(Iron_Arena *a, void (*fn)(void *ctx), void *ctx) {
    if (!a || !fn) return false;
    if (a->hook_count >= a->hook_cap) {
        int cap = a->hook_cap ? a->hook_cap * 2 : 16;
        Iron_ArenaHook *h = (Iron_ArenaHook *)realloc(
            a->hooks, (size_t)cap * sizeof(Iron_ArenaHook));
        if (!h) return false;
        a->hooks    = h;
        a->hook_cap = cap;
    }
    a->hooks[a->hook_count].fn  = fn;
    a->hooks[a->hook_count].ctx = ctx;
    a->hook_count++;
    return true;
}

static void free_owned_arr(void *ctx) {
    void **slot = (void **)ctx;
    arrfree(*slot);
}

void iron_arena_own_arr(Iron_Arena *a, void **slot) {
    if (slot) (void)iron_arena_on_free(a, free_owned_arr, slot);
}

/* Arena arrays carry an stb_ds-shaped header so arrlen() reads them
 * correctly. Header and elements share one arena block; the header is a
 * whole number of pointer-sized words, so the elements stay pointer aligned. */
void *iron_arena_arr_new(Iron_Arena *a, size_t count, size_t elem_size) {
    if (count == 0 || elem_size == 0) return NULL;
    if (count > (SIZE_MAX - sizeof(stbds_array_header)) / elem_size) return NULL;
    stbds_array_header *h = (stbds_array_header *)iron_arena_alloc(
        a, sizeof(stbds_array_header) + count * elem_size,
        _Alignof(stbds_array_header));
    if (!h) return NULL;
    h->length     = count;
    h->capacity   = count;
    h->hash_table = NULL;
    h->temp       = 0;
    return h + 1;
}

void *iron_arena_arr_adopt(Iron_Arena *a, void *stb_arr, size_t elem_size) {
    if (!stb_arr) return NULL;
    size_t n = stbds_arrlenu(stb_arr);
    void *out = iron_arena_arr_new(a, n, elem_size);
    if (out) memcpy(out, stb_arr, n * elem_size);
    stbds_arrfree(stb_arr);
    return out;
}

void *iron_arena_arr_append(Iron_Arena *a, const void *arr, size_t count,
                            const void *elem, size_t elem_size) {
    if (!arr) count = 0;
    char *out = (char *)iron_arena_arr_new(a, count + 1, elem_size);
    if (!out) return NULL;
    if (count) memcpy(out, arr, count * elem_size);
    memcpy(out + count * elem_size, elem, elem_size);
    return out;
}
