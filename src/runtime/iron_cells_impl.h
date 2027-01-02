/* iron_cells_impl.h: the allocator of small cells (iron_small_alloc and
 * iron_small_free, iron_runtime.h). Part of iron_os.c.
 *
 * A value that holds itself (`enum Tree { Empty, Node(Tree, Tree) }`) keeps
 * each child in a heap cell of a few words, and building and dropping such
 * values is mostly allocation. The C library's malloc finds the size class,
 * keeps a header in each block and hands freed blocks back through several
 * lists. Generated code knows the size of a cell where it makes it and
 * where it frees it, so here a cell has no header, and both are a few loads
 * and stores.
 *
 *   page    64 KiB, aligned to its size: a header, then cells of one size
 *           (a multiple of 16 bytes, up to CELL_MAX). The page of a cell is
 *           found from the cell's address. Only its owner touches the
 *           header and the free cells.
 *   heap    what a thread owns: for each size the page it takes cells from,
 *           the other pages with room, and `remote`, the cells other
 *           threads freed. They push there; the owner takes them all when a
 *           page runs out. A heap outlives its thread: the next thread that
 *           needs one goes on with it, and a thread that finds no free page
 *           looks first through what was freed to heaps without a thread.
 *   pool    empty pages, for any thread and any size. Past POOL_WARM of
 *           them, a page's memory goes back to the system.
 *
 * Tools that watch malloc do not see these cells: under valgrind, in a
 * build with a sanitizer and in one that counts allocations, each cell is a
 * block of the C library as before.
 * IRON_CELLS=off in the environment asks for the same, and IRON_CELLS=on
 * for the allocator under valgrind (to count instructions). Windows and the
 * web always use the C library. */

#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || \
    __has_feature(memory_sanitizer) || __has_feature(leak_sanitizer)
#define CELLS_SANITIZED 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define CELLS_SANITIZED 1
#endif

#if (defined(__linux__) || defined(__APPLE__)) && (defined(__x86_64__) || defined(__aarch64__)) && \
    !defined(__EMSCRIPTEN__) && !defined(CELLS_SANITIZED) && !defined(IRON_COUNT_ALLOCATIONS)

#include <sys/mman.h>
#include "runtime/iron_valgrind.h"

enum {
    CELL_GRAIN   = 16,
    CELL_CLASSES = 16,
    CELL_MAX     = CELL_GRAIN * CELL_CLASSES,
    CELL_HEADER  = 128,
    CELL_PAGE    = 64 * 1024,
    CELL_CHUNK   = 16 * CELL_PAGE,      /* what is asked of the system at once */
    CELL_STEP    = 4096,                /* bytes of a fresh page made into cells at once */
    POOL_WARM    = 16
};

typedef struct CellHeap CellHeap;
typedef struct CellPage CellPage;
struct CellPage {
    void     *free;             /* freed cells, linked through their first word */
    CellHeap *owner;
    uint32_t  used;             /* cells handed out */
    uint32_t  size;
    char     *fresh, *end;      /* cells never handed out */
    CellPage *next, *prev;      /* in `room`; `next` in the pool */
    uint32_t  cls;
    bool      full;             /* in no list: nothing was free when it was left */
};
struct CellHeap {
    CellPage       *page[CELL_CLASSES];
    CellPage       *room[CELL_CLASSES];
    _Atomic(void *) remote;
    CellHeap       *next_idle;
};
_Static_assert(sizeof(CellPage) <= CELL_HEADER, "the header of a page of cells");

/* The page of a size a heap has none for. It has no cell and is never
 * written; likewise the heap of a thread that has allocated nothing. */
static CellPage s_cell_none;
#define N4 &s_cell_none, &s_cell_none, &s_cell_none, &s_cell_none
static CellHeap s_cell_no_heap = { .page = { N4, N4, N4, N4 } };
#undef N4
static _Thread_local CellHeap *t_cells = &s_cell_no_heap;

enum { CELLS_UNDECIDED, CELLS_ON, CELLS_OFF };
static _Atomic int   s_cells_mode;
static pthread_key_t s_cells_key;
static bool          s_cells_key_ok;

/* Under this lock: the pool, the chunk pages are cut from, and the heaps
 * whose thread has ended. */
static iron_spin_t   s_cells_lock = IRON_SPIN_INIT;
static CellPage     *s_pool_warm, *s_pool_cold;
static _Atomic int   s_pool_warm_count;
static char         *s_chunk, *s_chunk_end;
static CellHeap     *s_cells_idle;

static inline CellPage *cell_page_of(const void *cell) {
    return (CellPage *)((uintptr_t)cell & ~(uintptr_t)(CELL_PAGE - 1));
}

static void cells_thread_exit(void *heap);

/* Decided once, before the first cell: every cell of the process comes from
 * one side. */
static int cells_decide(void) {
    iron_spin_lock(&s_cells_lock);
    int mode = atomic_load_explicit(&s_cells_mode, memory_order_relaxed);
    if (mode == CELLS_UNDECIDED) {
        const char *env = getenv("IRON_CELLS");
        bool on = env && !strcmp(env, "on"), off = env && !strcmp(env, "off");
        if (!on && !off) off = iron_valgrind_request(0x1001 /* RUNNING_ON_VALGRIND */, 0, 0) != 0;
        if (!off) s_cells_key_ok = pthread_key_create(&s_cells_key, cells_thread_exit) == 0;
        mode = off ? CELLS_OFF : CELLS_ON;
        atomic_store_explicit(&s_cells_mode, mode, memory_order_release);
    }
    iron_spin_unlock(&s_cells_lock);
    return mode;
}

/* An empty page goes to the pool. */
static void pool_put(CellPage *p) {
    bool cold = atomic_load_explicit(&s_pool_warm_count, memory_order_relaxed) >= POOL_WARM;
    if (cold) {
        size_t keep = (size_t)sysconf(_SC_PAGESIZE);    /* the header, for `next` */
        if (keep < CELL_PAGE)
#ifdef __APPLE__
            (void)madvise((char *)p + keep, CELL_PAGE - keep, MADV_FREE);
#else
            (void)madvise((char *)p + keep, CELL_PAGE - keep, MADV_DONTNEED);
#endif
    }
    iron_spin_lock(&s_cells_lock);
    CellPage **list = cold ? &s_pool_cold : &s_pool_warm;
    p->next = *list;
    *list = p;
    if (!cold) atomic_fetch_add_explicit(&s_pool_warm_count, 1, memory_order_relaxed);
    iron_spin_unlock(&s_cells_lock);
}

static void room_link(CellHeap *h, CellPage *p) {
    p->prev = NULL;
    p->next = h->room[p->cls];
    if (p->next) p->next->prev = p;
    h->room[p->cls] = p;
}
static void room_unlink(CellHeap *h, CellPage *p) {
    if (p->prev) p->prev->next = p->next;
    else h->room[p->cls] = p->next;
    if (p->next) p->next->prev = p->prev;
}

/* A cell of `p`, a page of `h`, was freed, and the page was full or is now
 * empty. */
static __attribute__((noinline)) void cell_page_changed(CellHeap *h, CellPage *p) {
    if (p->full) {
        p->full = false;
        room_link(h, p);
    }
    if (p->used == 0 && p != h->page[p->cls]) {
        room_unlink(h, p);
        pool_put(p);
    }
}
static inline void cell_free_own(CellHeap *h, CellPage *p, void *cell) {
    *(void **)cell = p->free;
    p->free = cell;
    if (__builtin_expect(--p->used == 0 || p->full, 0)) cell_page_changed(h, p);
}

/* Takes back what other threads freed. */
static void cells_take_remote(CellHeap *h) {
    if (!atomic_load_explicit(&h->remote, memory_order_relaxed)) return;
    void *cell = atomic_exchange_explicit(&h->remote, NULL, memory_order_acquire);
    while (cell) {
        void *next = *(void **)cell;
        cell_free_own(h, cell_page_of(cell), cell);
        cell = next;
    }
}

/* An empty page, or NULL when the system has none. */
static CellPage *pool_take(void) {
    iron_spin_lock(&s_cells_lock);
    /* Before the system is asked: what other threads freed to the heaps
     * without a thread. Such a heap is out of the list meanwhile. */
    for (CellHeap **at = &s_cells_idle; !s_pool_warm && !s_pool_cold && *at;) {
        CellHeap *h = *at;
        if (!atomic_load_explicit(&h->remote, memory_order_relaxed)) {
            at = &h->next_idle;
            continue;
        }
        *at = h->next_idle;
        iron_spin_unlock(&s_cells_lock);
        cells_take_remote(h);
        iron_spin_lock(&s_cells_lock);
        h->next_idle = s_cells_idle;
        s_cells_idle = h;
        at = &h->next_idle;
    }
    CellPage *p = s_pool_warm;
    if (p) {
        s_pool_warm = p->next;
        atomic_fetch_sub_explicit(&s_pool_warm_count, 1, memory_order_relaxed);
    } else if ((p = s_pool_cold) != NULL) {
        s_pool_cold = p->next;
    } else {
        if (s_chunk == s_chunk_end) {
            size_t size = CELL_CHUNK + CELL_PAGE;
            char *at = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (at != MAP_FAILED) {
                size_t before = (size_t)(-(uintptr_t)at & (CELL_PAGE - 1));
                if (before) munmap(at, before);
                munmap(at + before + CELL_CHUNK, CELL_PAGE - before);
                s_chunk = at + before;
                s_chunk_end = s_chunk + CELL_CHUNK;
            }
        }
        if (s_chunk != s_chunk_end) {
            p = (CellPage *)(void *)s_chunk;
            s_chunk += CELL_PAGE;
        }
    }
    iron_spin_unlock(&s_cells_lock);
    return p;
}

static CellHeap *cells_attach(void) {
    iron_spin_lock(&s_cells_lock);
    CellHeap *h = s_cells_idle;
    if (h) s_cells_idle = h->next_idle;
    iron_spin_unlock(&s_cells_lock);
    if (!h) {
        h = (CellHeap *)malloc(sizeof *h);
        if (!h) return NULL;
        *h = (CellHeap){ 0 };
        for (int c = 0; c < CELL_CLASSES; c++) h->page[c] = &s_cell_none;
    }
    t_cells = h;
    if (s_cells_key_ok) (void)pthread_setspecific(s_cells_key, h);
    return h;
}

/* The thread ends, and its heap waits for the next one. (The heap is the
 * key's value: on macOS the thread's own variables may be gone by now.) */
static void cells_thread_exit(void *heap) {
    CellHeap *h = (CellHeap *)heap;
    t_cells = &s_cell_no_heap;
    cells_take_remote(h);
    for (int c = 0; c < CELL_CLASSES; c++) {
        CellPage *p = h->page[c];
        if (p == &s_cell_none) continue;
        h->page[c] = &s_cell_none;
        if (p->used == 0) pool_put(p);
        else room_link(h, p);
    }
    iron_spin_lock(&s_cells_lock);
    h->next_idle = s_cells_idle;
    s_cells_idle = h;
    iron_spin_unlock(&s_cells_lock);
}

static __attribute__((noinline)) void *cell_alloc_slow(size_t size) {
    int mode = atomic_load_explicit(&s_cells_mode, memory_order_acquire);
    if (mode == CELLS_UNDECIDED) mode = cells_decide();
    if (mode == CELLS_OFF) return (iron_mem_alloc)(size);
    CellHeap *h = t_cells;
    if (h == &s_cell_no_heap && !(h = cells_attach())) return NULL;
    size_t c = (size - 1) / CELL_GRAIN;
    cells_take_remote(h);
    for (;;) {
        CellPage *p = h->page[c];
        if (p->free) {
            void *cell = p->free;
            p->free = *(void **)cell;
            p->used++;
            return cell;
        }
        if (p->fresh != p->end) {
            char *to = p->end - p->fresh > CELL_STEP ? p->fresh + CELL_STEP / p->size * p->size : p->end;
            char *at = p->fresh;
            p->free = at;
            for (; at + p->size != to; at += p->size) *(void **)(void *)at = at + p->size;
            *(void **)(void *)at = NULL;
            p->fresh = to;
            continue;
        }
        CellPage *next = h->room[c];
        if (next) {
            room_unlink(h, next);
        } else {
            next = pool_take();
            if (!next) return NULL;
            uint32_t cell = (uint32_t)(c + 1) * CELL_GRAIN;
            *next = (CellPage){ .owner = h, .size = cell, .cls = (uint32_t)c };
            next->fresh = (char *)next + CELL_HEADER;
            next->end = next->fresh + (CELL_PAGE - CELL_HEADER) / cell * cell;
        }
        if (p != &s_cell_none) p->full = true;
        h->page[c] = next;
    }
}

__attribute__((noinline)) void *(iron_small_alloc)(size_t size) {
    size_t c = (size - 1) / CELL_GRAIN;
    if (__builtin_expect(c >= CELL_CLASSES, 0)) return (iron_mem_alloc)(size);
    CellPage *p = t_cells->page[c];
    void *cell = p->free;
    if (__builtin_expect(!cell, 0)) return cell_alloc_slow(size);
    p->free = *(void **)cell;
    p->used++;
    return cell;
}

static __attribute__((noinline)) void cell_free_remote(CellPage *p, void *cell) {
    void *old = atomic_load_explicit(&p->owner->remote, memory_order_relaxed);
    do *(void **)cell = old;
    while (!atomic_compare_exchange_weak_explicit(&p->owner->remote, &old, cell, memory_order_release,
                                                  memory_order_relaxed));
}
static __attribute__((noinline)) void cell_free_slow(void *cell, size_t size) {
    if (!cell) return;
    if (size - 1 >= CELL_MAX || atomic_load_explicit(&s_cells_mode, memory_order_relaxed) != CELLS_ON) {
        iron_mem_free(cell);
        return;
    }
    /* The checks of iron_mem_free, which asks the C library how large the
     * block is. It does not know a cell: its size is given here. */
    IRON_LIST_PIN_CHECK(cell);
    if (atomic_load_explicit(&iron_view_pin_count, memory_order_relaxed)) iron_view_cell_check(cell, size);
    IRON_LENT_BYTES_GONE(cell, size);
    if (SOMETHING_POINTS()) iron_memory_leaves(cell, size, IRON_OWNER_BLOCK);
    CellHeap *h = t_cells;
    CellPage *p = cell_page_of(cell);
    if (p->owner == h) cell_free_own(h, p, cell);
    else cell_free_remote(p, cell);
}
__attribute__((noinline)) void (iron_small_free)(void *cell, size_t size) {
    if (__builtin_expect(!cell || size - 1 >= CELL_MAX ||
                         atomic_load_explicit(&s_cells_mode, memory_order_relaxed) != CELLS_ON ||
                         (SOMETHING_POINTS() |
                           atomic_load_explicit(&iron_view_pin_count, memory_order_relaxed)) != 0, 0)) {
        cell_free_slow(cell, size);
        return;
    }
    CellHeap *h = t_cells;
    CellPage *p = cell_page_of(cell);
    if (__builtin_expect(p->owner != h, 0)) cell_free_remote(p, cell);
    else cell_free_own(h, p, cell);
}

#else

void *(iron_small_alloc)(size_t size)           { return (iron_mem_alloc)(size); }
void  (iron_small_free)(void *cell, size_t size) { (void)size; iron_mem_free(cell); }

#endif
