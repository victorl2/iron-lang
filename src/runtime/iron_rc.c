/* iron_rc.c — Phase 26 POL-06: rc policy runtime substrate.
 *
 * Plan 26-01 Task 2 GREEN: replaces the Task 1 Wave 0 RED stubs with the
 * Iron_RcHeader-based implementation following Phase 19's atomic-ordering
 * discipline.
 *
 * Block layout: [Iron_RcHeader][IronAllocHdr][user payload].
 * User pointer = payload start (preserves Phase 19 ABI invariant — every
 * `*T` pointing into rc-allocated memory walks back via the same
 * `((IronAllocHdr *)addr) - 1` recipe used by Phase 19's deref check).
 *
 * Atomic discipline (Rust Arc canonical, cross-verified against
 * RustBelt-Relaxed paper + mara.nl "Building Our Own Arc"):
 *   retain:  IRON_ATOMIC_U64_FETCH_ADD_RELAXED(refcount, 1)
 *   release: prev = IRON_ATOMIC_U64_FETCH_SUB_RELEASE(refcount, 1)
 *   if (prev == 1) {
 *       IRON_ATOMIC_FENCE_ACQUIRE();
 *       if (drop_fn) drop_fn(user_ptr);
 *       iron_weak_rc_release(user_ptr);   // drop the collective weak;
 *                                         // weak 1→0 edge frees the block
 *   }
 *
 * weak_count starts at 1: the strong cohort collectively owns one weak ref
 * (Rust Arc scheme). The single weak counter linearizes the block free —
 * see iron_rc_alloc / iron_weak_rc_release for the race this prevents.
 *
 * Pitfall 1 (RESEARCH §271-281): UINT64_MAX-1 saturation on retain;
 *   underflow ICE on release in debug.
 * Pitfall 2 (RESEARCH §283-294): acquire fence MUST precede destructor so the
 *   user-side `drop {}` body observes writes from other holders.
 * Pitfall 4 (RESEARCH §309-319): no retain on already-released — the type
 *   system enforces this in Phase 26; Phase 27 weak-rc adds the strong→weak
 *   hard case via a separate weak_count field.
 *
 * Underflow detection (debug): asserts `prev > 0`; fires iron_oom_abort with
 *   a diagnostic message (iron_ice is compiler-only and not linkable from
 *   iron_runtime — see Plan 26-01 SUMMARY.md deviation note). Release builds
 *   silently wrap — the resulting leak is the defined cost over an undefined
 *   use-after-free.
 *
 * Overflow detection (debug): saturates at UINT64_MAX-1; fires iron_oom_abort
 *   deterministically. UINT64_MAX retains is physically unreachable
 *   (~5 billion years at 100M ops/sec) so the abort defines behavior over wrap.
 *
 * Lock-document: docs/dev/RC-LAYOUT.md (Phase 26 Plan 26-01 closeout).
 */

#include "runtime/iron_runtime.h"
#include "runtime/iron_rc_page.h"
#include "diagnostics/diagnostics.h"  /* iron_oom_abort — runtime canonical abort.
                                       *
                                       * NB: iron_ice lives in iron_compiler
                                       * (diagnostics.c) and is NOT linked into
                                       * iron_runtime — so the debug underflow
                                       * path below uses iron_oom_abort, matching
                                       * the Phase 19 heap_track.c:107
                                       * gen-overflow precedent. Documented as
                                       * a Plan 26-01 deviation in SUMMARY.md. */

#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>

/* ── Phase 29 OPT-08 input: opt-in rc-op counter ─────────────────────────────
 *
 * Behind IRON_RC_COUNT (OFF by default), a pair of `_Atomic uint64_t` counters
 * increment (relaxed) inside iron_rc_retain / iron_rc_release. They feed the
 * deferred OPT-08 measurement that informs the deferred OQ-07 `arc`-policy
 * decision (docs/dev/RC-ELISION.md). The macro must NOT alter the hot path in
 * normal builds — when undefined, IRON_RC_COUNT_BUMP_* expand to nothing and
 * the accessor reports zeros, so production refcount performance and the
 * deterministic phase-invariant test counts are unaffected.
 *
 * Relaxed ordering is correct for a pure observation counter: it tracks a
 * monotone op tally with no happens-before obligation toward the refcount
 * fields, mirroring the iron_rc_retain relaxed-inc discipline. */
#ifdef IRON_RC_COUNT
static _Atomic uint64_t s_rc_retain_count;
static _Atomic uint64_t s_rc_release_count;
#  define IRON_RC_COUNT_BUMP_RETAIN()  \
       (void)IRON_ATOMIC_U64_FETCH_ADD_RELAXED(s_rc_retain_count, 1)
#  define IRON_RC_COUNT_BUMP_RELEASE() \
       (void)IRON_ATOMIC_U64_FETCH_ADD_RELAXED(s_rc_release_count, 1)
#else
#  define IRON_RC_COUNT_BUMP_RETAIN()  ((void)0)
#  define IRON_RC_COUNT_BUMP_RELEASE() ((void)0)
#endif

/* iron_rc_op_counts — read the opt-in retain/release tallies.
 *
 * Always defined (stable symbol). When IRON_RC_COUNT is undefined both
 * out-params receive 0. NULL out-params are tolerated (partial read). */
void iron_rc_op_counts(uint64_t *retains, uint64_t *releases) {
#ifdef IRON_RC_COUNT
    if (retains)  *retains  = IRON_ATOMIC_U64_LOAD_ACQUIRE(s_rc_retain_count);
    if (releases) *releases = IRON_ATOMIC_U64_LOAD_ACQUIRE(s_rc_release_count);
#else
    if (retains)  *retains  = 0;
    if (releases) *releases = 0;
#endif
}

/* iron_rc_op_counts_reset — zero the tallies. No-op when the macro is off. */
void iron_rc_op_counts_reset(void) {
#ifdef IRON_RC_COUNT
    IRON_ATOMIC_U64_INIT(s_rc_retain_count, 0);
    IRON_ATOMIC_U64_INIT(s_rc_release_count, 0);
#endif
}

/* ── Phase 37 rc-balance: debug rc-block leak detector ───────────────────────
 *
 * Under IRON_DEBUG_ALLOCATOR (the `ironc build --debug-build` runtime flag —
 * the same switch that arms the heap-side leak registry in iron_heap_track.c),
 * iron_rc_alloc counts live rc blocks and iron_weak_rc_release's 1→0 free edge
 * counts them back down. An atexit dump (armed on first rc alloc) reports a
 * nonzero live count to STDERR — stdout stays byte-identical debug vs release
 * (iron_heap_track.c Pitfall 7 discipline), and a clean exit prints NOTHING.
 *
 * This closes the "rc/arena not tracked" hole the heap dump itself documents:
 * rc retain/release imbalances (leaked upgrade refs, unbalanced call-site
 * retains, un-torn-down closure envs) were invisible to the debug leak
 * detector because rc blocks never route through iron_heap_alloc. A block is
 * "live" until BOTH counts reach zero (the weak 1→0 edge frees), so a leaked
 * weak ref holding just the header is also reported. */
#ifdef IRON_DEBUG_ALLOCATOR
#include <stdio.h>

static _Atomic uint64_t s_rc_live_blocks;
static _Atomic uint64_t s_rc_dump_armed;

static void iron_rc_leak_dump(void) {
    /* Tasks were still running when main returned: the globals were kept
     * for them and they hold their own values, none of it a leak (#1929). */
    if (iron_runtime_exit_with_tasks()) return;
    uint64_t live = IRON_ATOMIC_U64_LOAD_ACQUIRE(s_rc_live_blocks);
    if (live == 0) return;   /* clean exit — print nothing */
    fprintf(stderr,
            "iron: %llu rc allocation(s) leaked at exit "
            "(refcount imbalance -- rc/weak-rc blocks still live)\n",
            (unsigned long long)live);
    fflush(stderr);
}

static void iron_rc_leak_track_alloc(void) {
    /* Arm the atexit dump once, on the first rc allocation. Bounded retry
     * absorbs spurious weak-CAS failures; the losing thread of a genuine
     * race observes armed != 0 and stops. */
    for (int i = 0; i < 64; i++) {
        uint64_t expected = 0;
        if (IRON_ATOMIC_U64_LOAD_ACQUIRE(s_rc_dump_armed) != 0) break;
        if (IRON_ATOMIC_U64_CAS_WEAK_RELAXED(s_rc_dump_armed, &expected, 1)) {
            atexit(iron_rc_leak_dump);
            break;
        }
    }
    (void)IRON_ATOMIC_U64_FETCH_ADD_RELAXED(s_rc_live_blocks, 1);
}

static void iron_rc_leak_track_free(void) {
    (void)IRON_ATOMIC_U64_FETCH_SUB_RELAXED(s_rc_live_blocks, 1);
}
#else
#define iron_rc_leak_track_alloc() ((void)0)
#define iron_rc_leak_track_free()  ((void)0)
#endif /* IRON_DEBUG_ALLOCATOR */

/* Block size: [Iron_RcHeader][IronAllocHdr][payload].
 *
 * The two-header prefix is recovered in O(1) by walking the user pointer back
 * by exactly this many bytes. The order (rc header FIRST, alloc header
 * SECOND, payload THIRD) is locked by RC-LAYOUT.md §1 and is required for
 * Phase 19's `((IronAllocHdr *)addr) - 1` deref-check arithmetic to survive
 * unchanged when applied to `*T` pointers derived from rc-allocated memory.
 */
#define IRON_RC_HEADER_TOTAL_SIZE (sizeof(Iron_RcHeader) + sizeof(IronAllocHdr))

/* ── iron_rc_header_of — O(1) recovery of the rc header ─────────────────────
 *
 * Walks the user pointer back by IRON_RC_HEADER_TOTAL_SIZE bytes. Returns
 * NULL for NULL input (Phase 19 NULL-discipline mirror).
 *
 * This is the inverse of the iron_rc_alloc pointer arithmetic:
 *   alloc:     block + Iron_RcHeader + IronAllocHdr -> user pointer
 *   recovery:  user pointer - IronAllocHdr - Iron_RcHeader -> block
 *
 * Exposed in the public API specifically so the test suite can probe the
 * refcount field directly (test_rc_layout, test_rc_atomic_ordering,
 * test_runtime_rc_concurrent). Production callers should NOT touch the
 * header directly — use iron_rc_retain / iron_rc_release.
 */
Iron_RcHeader *iron_rc_header_of(void *user_ptr) {
    if (!user_ptr) return NULL;
    return (Iron_RcHeader *)((char *)user_ptr - IRON_RC_HEADER_TOTAL_SIZE);
}

/* ── iron_rc_alloc — allocate refcounted block ──────────────────────────────
 *
 * Layout:
 *   block[0..16)        Iron_RcHeader  (refcount = 1, drop_fn = user)
 *   block[16..32)       IronAllocHdr   (gen = 1, size = `size`)
 *   block[32..32+size)  user payload
 *
 * Returns the user pointer (payload start). On allocation failure aborts
 * deterministically via iron_oom_abort (matches Phase 19's heap path).
 *
 * The Phase 19 IronAllocHdr fields gen + size are initialized so that any
 * `*T` pointer derived from this block walks through the standard deref
 * check unchanged (RC-LAYOUT.md §1 — Phase 19 ABI invariant preserved).
 */
void *iron_rc_alloc(size_t size, void (*drop_fn)(void *)) {
    return iron_rc_alloc_aligned(size, _Alignof(void *), drop_fn);
}

static inline void *rc_init_block(void *block, uint64_t encoded, uint64_t weak_count, void (*drop_fn)(void *)) {
    void *cell = iron_rc_init_fields(block, encoded, weak_count, drop_fn);
    iron_rc_leak_track_alloc();
    return cell;
}

void *iron_rc_alloc_aligned(size_t size, size_t align, void (*drop_fn)(void *)) {
    uint64_t encoded;
    void *block = iron_payload_block(IRON_RC_HEADER_TOTAL_SIZE, size, align, &encoded);
    return rc_init_block(block, encoded, 1, drop_fn);
}

/* The cell and each individually movable list share the same allocation.
 * A list owns a weak reference: moving it out of the cell keeps its bytes
 * alive even after the last strong handle drops the cell's fields. */
void *iron_rc_alloc_with_list(size_t size, size_t list_bytes, unsigned lists,
                              void (*drop)(void *), void **items) {
    if (size > PTRDIFF_MAX - sizeof(void *) - 7) iron_oom_abort("packed list allocation");
    size_t offset = (size + sizeof(void *) + 7) & ~(size_t)7;
    if (list_bytes > PTRDIFF_MAX - offset) iron_oom_abort("packed list allocation");
    uint64_t encoded;
    void *block = iron_payload_block(IRON_RC_HEADER_TOTAL_SIZE, offset + list_bytes, 8, &encoded);
    void *cell = rc_init_block(block, size | (encoded & IRON_ALLOC_PADDED), 1 + (uint64_t)lists, drop);
    *items = iron_rc_inline_items(cell, offset);
    return cell;
}

#if defined(__SANITIZE_ADDRESS__)
#define IRON_RC_PAGE_FRESH 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define IRON_RC_PAGE_FRESH 1
#endif
#endif

/* Each published container has its ordinary strong and weak counts. A
 * small backing page is reclaimed after its last independent cell dies,
 * including cells whose original inline list has moved elsewhere. */
enum { RC_PAGE_SIZE = 8192, RC_BATCH_PAGE_SIZE = 32768 };
_Static_assert(RC_BATCH_PAGE_SIZE <= UINT16_MAX, "page capacity must fit its header");
/* The allocating thread holds one reference and each outstanding batch page holds one.
 * The counter can outlive the parsing thread when a child moves to another. */
struct IronRcPageBatch {
    iron_atomic_u64 references;
};

void iron_rc_page_batch_release(IronRcPageBatch *batch) {
    if (batch && IRON_ATOMIC_U64_FETCH_SUB_RELEASE(batch->references, 1) == 1) {
        IRON_ATOMIC_FENCE_ACQUIRE();
        free(batch);
    }
}

struct IronRcPage {
    IronRcPageBatch *batch;
    iron_atomic_u64 live;
    iron_atomic_u64 exposed_weak;
    unsigned used;
    uint16_t issued;
    uint16_t capacity;
    _Alignas(8) unsigned char storage[];
};

static inline IronRcPage *rc_page_of(void *user_ptr, Iron_RcHeader *rch) {
    IronAllocHdr *ahd = (IronAllocHdr *)user_ptr - 1;
    if (!(ahd->size & IRON_ALLOC_PADDED)) return NULL;
    uintptr_t owner = ((uintptr_t *)rch)[-1];
    return owner & 1 ? (IronRcPage *)(owner & ~(uintptr_t)1) : NULL;
}

static inline void rc_page_expose_weak(void *user_ptr, Iron_RcHeader *rch) {
    IronRcPage *page = rc_page_of(user_ptr, rch);
    if (page) IRON_ATOMIC_U64_STORE_RELEASE(page->exposed_weak, 1);
}

static void rc_page_release(IronRcPage *page, uint64_t count) {
    if (IRON_ATOMIC_U64_FETCH_SUB_RELEASE(page->live, count) == count) {
        IRON_ATOMIC_FENCE_ACQUIRE();
        iron_rc_page_batch_release(page->batch);
        IRON_VIEW_FREE_CHECK(page);
        free(page);
    }
}

/* The caller owns one strong reference to every consecutive cell, beginning
 * at last and going backwards by stride. It checked each actual pointer in
 * its parent list before entering here. The callback handles a prefix whose
 * current payloads have no further cleanup beyond their owned inline lists.
 * A shared cell, weak handle or checked pointer keeps its ordinary release. */
size_t iron_rc_release_leaf_run(void *last, size_t count, size_t stride, unsigned inline_lists,
                                void (*drop)(void *), IronRcFinishLeaves finish) {
    if (!last || !finish || count < 2 || stride < IRON_RC_HEADER_TOTAL_SIZE) return 0;
    Iron_RcHeader *header = iron_rc_header_of(last);
    if (header->drop_fn != drop) return 0;
    IronRcPage *page = rc_page_of(last, header);
    if (!page) return 0;

    /* The allocation containing last is live for the whole walk. At most
     * this many of the caller's verified addresses can be on the same page. */
    uintptr_t first = (uintptr_t)page->storage + 8 + IRON_RC_HEADER_TOTAL_SIZE;
    size_t available = ((uintptr_t)last - first) / stride + 1;
    if (count > available) count = available;
    size_t n = 0;
    for (uintptr_t address = (uintptr_t)last; n < count; address -= stride) {
        void *cell = (void *)address;
        Iron_RcHeader *rch = iron_rc_header_of(cell);
        IronAllocHdr *allocation = (IronAllocHdr *)cell - 1;
        if (rch->drop_fn != drop || rc_page_of(cell, rch) != page ||
            IRON_ATOMIC_U64_LOAD_ACQUIRE(rch->refcount) != 1 ||
            IRON_ATOMIC_U64_LOAD_ACQUIRE(rch->weak_count) != 1 + (uint64_t)inline_lists ||
            IRON_ATOMIC_U64_LOAD_ACQUIRE(allocation->gen)) break;
        IRON_HB_AFTER(&rch->refcount);
        ++n;
    }
    /* Read the monotone flag after all strong-count acquires. A previous
     * holder's downgrade was sequenced before its release. With no published
     * weak reference there is no route to upgrade any of these sole owners. */
    if (!n || IRON_ATOMIC_U64_LOAD_ACQUIRE(page->exposed_weak)) return 0;
    size_t done = finish(last, stride, n);
    if (done > n) iron_oom_abort("invalid packed leaf release count");
    if (done) {
        /* No checked pointer can observe these cells and every weak credit
         * belongs to the retiring payload. Only the backing page is shared. */
        for (size_t i = 0; i < done; ++i) {
            IRON_RC_COUNT_BUMP_RELEASE();
            iron_rc_leak_track_free();
        }
        rc_page_release(page, done);
    }
    return done;
}

void iron_rc_page_seal(IronRcPage **cursor) {
    if (!*cursor) return;
    IronRcPage *page = *cursor;
    *cursor = NULL;
    /* Only the thread building this page changes issued. The initial
     * credit covers all possible cells while construction is in progress,
     * even when a partially built object is released on an error path. */
    rc_page_release(page, UINT32_MAX - page->issued);
}

/* A page whose every string was released is filled again from its start, so
 * a program that reads one string after another stays in the same memory.
 * Only the allocating thread, whose cursor this is, may ask. A view that
 * still reads the page stops the program here as it does when a page is
 * freed; AddressSanitizer is given a freed page to watch instead. */
void iron_rc_page_rewind(IronRcPage **cursor) {
    IronRcPage *page = *cursor;
    if (!page || !page->issued ||
        IRON_ATOMIC_U64_LOAD_ACQUIRE(page->live) != UINT32_MAX - page->issued) return;
#ifdef IRON_RC_PAGE_FRESH
    iron_rc_page_seal(cursor);
#else
    IRON_VIEW_FREE_CHECK(page);
    IRON_ATOMIC_U64_INIT(page->live, UINT32_MAX);
    page->used = 0;
    page->issued = 0;
#endif
}

void iron_page_retain(void *owner) {
    IronRcPage *page = owner;
    (void)IRON_ATOMIC_U64_FETCH_ADD_RELAXED(page->live, 1);
}

void iron_page_release(void *page) {
    rc_page_release(page, 1);
}

void iron_rc_release_page_references(void *page, size_t count) {
    rc_page_release(page, count);
}

static IronRcPage *rc_page_new(unsigned capacity, IronRcPageBatch *batch) {
    IronRcPage *page = malloc(capacity);
    if (!page) iron_oom_abort("packed container page");
    IRON_ATOMIC_U64_INIT(page->live, UINT32_MAX);
    IRON_ATOMIC_U64_INIT(page->exposed_weak, 0);
    page->batch = batch;
    if (batch) (void)IRON_ATOMIC_U64_FETCH_ADD_RELAXED(batch->references, 1);
    page->used = 0;
    page->issued = 0;
    page->capacity = (uint16_t)capacity;
    return page;
}

/* Independently owned objects created over many requests can share a
 * larger page when the application keeps most of its cells alive. */
void iron_rc_page_open_batch(IronRcPage **cursor) {
    if (!*cursor) *cursor = rc_page_new(RC_BATCH_PAGE_SIZE, NULL);
}

void iron_rc_page_try_batch(IronRcPage **cursor, IronRcPageBatch **slot) {
    if (*cursor) return;
    IronRcPageBatch *batch = *slot;
    if (!batch) {
        batch = malloc(sizeof *batch);
        if (!batch) return;
        IRON_ATOMIC_U64_INIT(batch->references, 1);
        *slot = batch;
    }
    if (IRON_ATOMIC_U64_LOAD_ACQUIRE(batch->references) == 1)
        *cursor = rc_page_new(RC_BATCH_PAGE_SIZE, batch);
}

IronPageOccupancy iron_rc_page_occupancy(IronRcPage *page) {
    if (!page || page->used < page->capacity / 2) return IRON_PAGE_FILLING;
    /* Only the allocating thread reads issued. The remaining construction
     * credit is constant while it samples the independently released cells. */
    uint64_t live = IRON_ATOMIC_U64_LOAD_ACQUIRE(page->live) - (UINT32_MAX - page->issued);
    return live * 4 >= (unsigned)page->issued * 3 ? IRON_PAGE_DENSE : IRON_PAGE_SPARSE;
}

/* Each returned allocation contributes one page reference; the caller
 * releases it only once its own object or string lifetime ends. */
void *iron_page_alloc(IronRcPage **cursor, size_t size, void **owner) {
    if (!cursor || !size || size > RC_PAGE_SIZE / 3) return NULL;
    const size_t stride = (size + 7) & ~(size_t)7;
    IronRcPage *page = *cursor;
    if (!page || page->used + stride > page->capacity - sizeof(*page)) {
        unsigned capacity = page ? page->capacity : RC_PAGE_SIZE;
        IronRcPage *next = rc_page_new(capacity, page ? page->batch : NULL);
        iron_rc_page_seal(cursor);
        *cursor = page = next;
    }
    char *block = (char *)page->storage + page->used;
    page->used += (unsigned)stride;
    ++page->issued;
    *owner = page;
    return block;
}

IronRcPayloadWindow iron_rc_open_payload_window(IronRcPage **cursor, size_t minimum) {
    void *owner;
    char *begin = iron_page_alloc(cursor, minimum, &owner);
    if (!begin) return (IronRcPayloadWindow){0};
    IronRcPage *page = owner;
    /* The page's construction credit keeps it alive until the cursor is
     * sealed. Charge the actual allocations together when the builder is
     * done, including cells released during a partially failed parse. */
    page->used -= (unsigned)((minimum + 7) & ~(size_t)7);
    --page->issued;
    return (IronRcPayloadWindow){page, begin, page->capacity - sizeof(*page) - page->used};
}

void iron_rc_finish_payload_window(IronRcPayloadWindow window, size_t bytes, unsigned cells, unsigned strings) {
    if (!window.page || bytes > window.available || cells > bytes || strings > bytes - cells)
        iron_oom_abort("invalid RC payload window commit");
    window.page->used += (unsigned)((bytes + 7) & ~(size_t)7);
    window.page->issued += cells + strings;
    for (unsigned i = 0; i < cells; ++i) iron_rc_leak_track_alloc();
}

IronRcCellWindow iron_rc_open_cell_window(IronRcPage **cursor, size_t stride, size_t maximum) {
    if (!maximum || stride % 8 || stride < 8 + IRON_RC_HEADER_TOTAL_SIZE)
        iron_oom_abort("invalid RC cell window");
    void *owner;
    char *block = iron_page_alloc(cursor, stride, &owner);
    if (!block) iron_oom_abort("RC cell window exceeds page allocation limit");
    IronRcPage *page = owner;
    const size_t available = page->capacity - sizeof(*page);
    size_t capacity = 1 + (page->used < available ? (available - page->used) / stride : 0);
    if (capacity > maximum) capacity = maximum;
    return (IronRcCellWindow){page, block, stride, capacity};
}

void iron_rc_finish_cell_window(IronRcCellWindow window, size_t rows, unsigned cells_per_row) {
    if (!rows || rows > window.capacity || !cells_per_row || cells_per_row > window.stride / IRON_RC_HEADER_TOTAL_SIZE)
        iron_oom_abort("invalid RC cell window commit");
    /* iron_page_alloc already charged the first row's bytes and one credit.
     * No pages or objects beyond the initialized prefix become live. */
    window.page->used += (unsigned)((rows - 1) * window.stride);
    unsigned cells = (unsigned)rows * cells_per_row;
    window.page->issued += cells - 1;
    for (unsigned i = 0; i < cells; ++i) iron_rc_leak_track_alloc();
}

void *iron_rc_page_alloc_with_list(IronRcPage **cursor, size_t size, size_t list_bytes,
                                  unsigned lists, void (*drop)(void *), void **items) {
    if (!lists && !list_bytes && !cursor) {
        *items = NULL;
        return iron_rc_alloc_aligned(size, 8, drop);
    }
    if (!cursor || size > 256 || list_bytes > RC_PAGE_SIZE / 4)
        return iron_rc_alloc_with_list(size, list_bytes, lists, drop, items);
    const size_t offset = lists ? (size + sizeof(void *) + 7) & ~(size_t)7 : size;
    void *page;
    char *p = iron_page_alloc(cursor, 8 + IRON_RC_HEADER_TOTAL_SIZE + offset + list_bytes, &page);
    if (!p) return iron_rc_alloc_with_list(size, list_bytes, lists, drop, items);
    void *cell = iron_rc_init_page_cell(p, page, size, lists, drop);
    iron_rc_leak_track_alloc();
    if (!lists) {
        *items = NULL;
        return cell;
    }
    *items = iron_rc_inline_items(cell, offset);
    return cell;
}

void *iron_list_aligned_grow(void *p, size_t old_bytes, size_t bytes, size_t align, uint16_t *stored) {
    if (align != IRON_LIST_PACKED) return iron_mem_realloc_aligned(p, old_bytes, bytes, align);
    void *dst = iron_mem_alloc(bytes);
    if (!dst) return NULL;
    if (p) {
        iron_mem_copy(dst, p, old_bytes < bytes ? old_bytes : bytes);
        iron_weak_rc_release(((void **)p)[-1]);
    }
    *stored = 0;
    return dst;
}

void iron_list_aligned_free(void *p, size_t align) {
    if (align != IRON_LIST_PACKED) iron_mem_free_aligned(p);
    else if (p) iron_weak_rc_release(((void **)p)[-1]);
}

/* Only the destructor calls this, after disposing of the contents of
 * every original list in place. Its collective weak reference still owns
 * the cell until the destructor returns. External weak handles can race. */
void iron_rc_finish_inline_lists(void *cell, unsigned lists) {
    Iron_RcHeader *rch = iron_rc_header_of(cell);
    IronRcPage *page = rc_page_of(cell, rch);
    // The destructor owns all original in-place lists and the collective
    // weak. The one-way mark disables this shortcut before any weak
    // handle can be published to another thread.
    if (page && !IRON_ATOMIC_U64_LOAD_ACQUIRE(page->exposed_weak))
        IRON_ATOMIC_U64_STORE_RELEASE(rch->weak_count, 1);
    else (void)IRON_ATOMIC_U64_FETCH_SUB_RELEASE(rch->weak_count, lists);
}

/* ── iron_rc_ptr_gen — the generation of a pointer into an rc object ───────
 *
 * `&r.field` takes the object's generation, created on first use and ended
 * when the last strong handle goes away (iron_rc_release). Two threads
 * taking the first pointer at once agree through the CAS. */
uint64_t iron_rc_ptr_gen(void *user_ptr) {
    if (!user_ptr) return 0;
    IronAllocHdr *ahd = (IronAllocHdr *)((char *)user_ptr - sizeof(IronAllocHdr));
    uint64_t g = IRON_ATOMIC_U64_LOAD_ACQUIRE(ahd->gen);
    if (g) return g;
    uint64_t fresh = iron_gen_new(false);
    uint64_t expect = 0;
    if (atomic_compare_exchange_strong_explicit(&ahd->gen, &expect, fresh,
                                                memory_order_acq_rel, memory_order_acquire))
        return fresh;
    (void)iron_gen_end(fresh);
    return expect;
}

/* ── iron_rc_retain — relaxed-inc refcount bump ─────────────────────────────
 *
 * Single relaxed atomic fetch_add on the refcount. Per Rust Arc convention,
 * copies don't observe ordering of unrelated writes — the only invariant the
 * retain operation must preserve is monotonicity, which relaxed semantics
 * provide.
 *
 * Pitfall 1 (debug guard): saturate at UINT64_MAX-1. If the current refcount
 * is already in the saturation band, the next retain would wrap to 0 and
 * trigger an immediate destructor invocation on a still-live value. We abort
 * deterministically instead.
 *
 * The acquire-load used for the overflow check is permissible in debug:
 * UINT64_MAX retains is physically unreachable, so the cost is irrelevant.
 * In release builds the check is compiled out — `iron_rc_retain` is a single
 * relaxed-inc instruction.
 */
void iron_rc_retain(void *user_ptr) {
    if (!user_ptr) return;  /* defensive — Phase 19 NULL-discipline mirror */
    Iron_RcHeader *rch = iron_rc_header_of(user_ptr);
#ifndef NDEBUG
    uint64_t cur = IRON_ATOMIC_U64_LOAD_ACQUIRE(rch->refcount);
    if (cur >= UINT64_MAX - 1) {
        iron_oom_abort("iron_rc_retain: refcount overflow (UINT64_MAX-1)");
    }
#endif
    (void)IRON_ATOMIC_U64_FETCH_ADD_RELAXED(rch->refcount, 1);
    IRON_RC_COUNT_BUMP_RETAIN();  /* Phase 29 OPT-08: no-op unless IRON_RC_COUNT */
}

/* ── iron_rc_release — release-dec with acquire-fence on final drop ─────────
 *
 * Per Rust Arc canonical pattern:
 *   1. fetch_sub with RELEASE semantics — caller's prior writes to fields
 *      synchronize-with the destructor that may eventually read them.
 *   2. If fetch_sub returned 1, this thread observed the linearization
 *      point (refcount transitioned to 0). Emit an acquire fence before
 *      invoking the destructor so writes from other holders (which
 *      synchronized-with the release in step 1) are visible.
 *   3. Invoke drop_fn(user_ptr) if non-NULL — primitive-payload rc
 *      allocations skip the trampoline cleanly.
 *   4. free the entire block (Iron_RcHeader + IronAllocHdr + payload).
 *
 * Pitfall 1 (debug underflow guard): prev == 0 means caller released on
 * an already-zero refcount — a programmer bug. Fires iron_ice with the
 * allocation-site message. In release builds the wrap is silent and the
 * resulting allocation is leaked (defined behavior over use-after-free).
 *
 * Reference: https://mara.nl/atomics/building-arc.html ;
 *            https://github.com/rust-lang/rust/issues/62230
 */
/* The count of an object while its drop glue runs: far from 0 and from
 * the overflow guard, so the retains and releases of that glue balance. */
#define IRON_RC_ENDING (UINT64_C(1) << 62)

void iron_rc_release(void *user_ptr) {
    if (!user_ptr) return;
    Iron_RcHeader *rch = iron_rc_header_of(user_ptr);

    IRON_HB_BEFORE(&rch->refcount);
    uint64_t prev;
    IronRcPage *page = rc_page_of(user_ptr, rch);
    // With one strong owner and no published weak handle there is no
    // source for another strong reference. Read the strong count first:
    // its acquire observes a previous owner's downgrade before release.
    if (page && IRON_ATOMIC_U64_LOAD_ACQUIRE(rch->refcount) == 1 &&
            !IRON_ATOMIC_U64_LOAD_ACQUIRE(page->exposed_weak)) {
        IRON_ATOMIC_U64_STORE_RELEASE(rch->refcount, 0);
        prev = 1;
    } else prev = IRON_ATOMIC_U64_FETCH_SUB_RELEASE(rch->refcount, 1);
    IRON_RC_COUNT_BUMP_RELEASE();  /* Phase 29 OPT-08: no-op unless IRON_RC_COUNT */

#ifndef NDEBUG
    if (prev == 0) {
        /* Programmer-bug semantic — caller released on already-zero refcount.
         * Would-be iron_ice, but iron_runtime cannot link the compiler-side
         * diagnostics module, so we route through iron_oom_abort following
         * Phase 19's heap_track.c:107 precedent. The abort message preserves
         * the diagnostic intent. */
        iron_oom_abort("iron_rc_release: refcount underflow (already at 0)");
    }
#endif

    if (prev == 1) {
        /* Last reference — acquire fence synchronizes with all prior
         * releases from other threads so the destructor observes their
         * writes to user fields. */
        IRON_ATOMIC_FENCE_ACQUIRE();
        IRON_HB_AFTER(&rch->refcount);

        if (rch->drop_fn) {
            /* The glue may run code of the program that still has a name for
             * the object (a global handle at the end of the program). What
             * that code retains it releases again: counted from 0, its
             * release was a last one too, and the object was destroyed
             * inside its own destruction (#2831). */
            IRON_ATOMIC_U64_STORE_RELEASE(rch->refcount, IRON_RC_ENDING);
            rch->drop_fn(user_ptr);
            if (IRON_ATOMIC_U64_LOAD_ACQUIRE(rch->refcount) != IRON_RC_ENDING)
                iron_ending_kept_panic();
            IRON_ATOMIC_U64_STORE_RELEASE(rch->refcount, 0);
        }
        IRON_LENT_HOME_GONE(user_ptr);
        IRON_LENT_OBJECT_GONE(user_ptr, ((IronAllocHdr *)((char *)user_ptr - sizeof(IronAllocHdr)))->size &
                                                ~IRON_ALLOC_PADDED);

        /* The object is gone: a checked pointer into it (`&r.field`) is
         * stale from here on, even while weak handles keep the block (#540). */
        {
            IronAllocHdr *ahd = (IronAllocHdr *)((char *)user_ptr - sizeof(IronAllocHdr));
            uint64_t g = IRON_ATOMIC_U64_LOAD_ACQUIRE(ahd->gen);
            if (g) (void)iron_gen_end(g);
        }

        /* Release the strong cohort's collective weak (initialized to 1 in
         * iron_rc_alloc — Rust Arc scheme). Whoever takes weak_count to 0
         * frees the block, so a SINGLE counter linearizes the free. If real
         * weak refs remain, the header persists and upgrade() observes
         * refcount==0 via the Rust-Arc-canonical CAS loop (returns NULL);
         * the last weak release then frees. The previous protocol
         * (dec refcount then load weak_count here, dec weak_count then load
         * refcount in iron_weak_rc_release) was a check-then-act race across
         * two atomics: a racing last-strong/last-weak pair could both read
         * the other counter as 0 and double-free, or the weak side could
         * free the block while drop_fn above was still executing. */
        iron_weak_rc_release(user_ptr);
    }
}

/* ===== Phase 27 weak rc API ============================================= */

/* ── iron_weak_rc_retain — relaxed-inc weak_count bump ──────────────────────
 *
 * Atomic discipline (Phase 27 GA1):
 *   weak_count fetch_add: RELAXED. Iron does not surface get_mut-style
 *   exclusive-access APIs so Mara Bos's Acquire-on-weak-inc pairing is
 *   unnecessary. The block-free guard (acquire-load on refcount in
 *   iron_weak_rc_release) carries the cross-counter synchronization edge.
 *
 * Pitfall 4 mitigation: iron_rc_alloc initialises weak_count (to 1 — the
 * strong cohort's collective weak) so the first call after alloc never
 * observes garbage.
 *
 * Debug saturation guard: UINT64_MAX-1 retain count fires iron_oom_abort;
 * matches the precedent in iron_rc_retain (physically unreachable but
 * defines behavior over wrap).
 */
void iron_weak_rc_retain(void *user_ptr) {
    if (!user_ptr) return;
    Iron_RcHeader *rch = iron_rc_header_of(user_ptr);
#ifndef NDEBUG
    uint64_t cur = IRON_ATOMIC_U64_LOAD_ACQUIRE(rch->weak_count);
    if (cur >= UINT64_MAX - 1) {
        iron_oom_abort("iron_weak_rc_retain: weak_count saturation (UINT64_MAX-1)");
    }
#endif
    rc_page_expose_weak(user_ptr, rch);
    (void)IRON_ATOMIC_U64_FETCH_ADD_RELAXED(rch->weak_count, 1);
}

/* ── iron_weak_rc_release — release-dec weak_count; frees on the 1→0 edge ───
 *
 * Atomic discipline (Rust Weak::drop, library/alloc/src/sync.rs):
 *   weak_count fetch_sub: RELEASE — the decrementing holder's prior header
 *                         accesses happen-before the eventual free.
 *   on prev == 1:         ACQUIRE fence — pairs with every earlier
 *                         release-dec on weak_count (including the final
 *                         strong holder's collective-weak release, which is
 *                         sequenced after drop_fn), so all other holders'
 *                         accesses — and the destructor — happen-before the
 *                         free below.
 *
 * Block free condition: weak_count transitioned 1→0. Because the strong
 * cohort owns a collective weak (iron_rc_alloc inits weak_count=1) that is
 * only released AFTER the final strong release runs drop_fn, weak_count
 * reaching 0 implies refcount == 0 and payload destruction has completed.
 * No cross-counter load is needed — the old scheme's dec-then-load-other
 * protocol was a check-then-act race (see iron_rc_release).
 *
 * Debug underflow guard: prev == 0 indicates a double-release programmer
 * bug; fires iron_oom_abort deterministically (matches iron_rc_release
 * underflow handling).
 */
void iron_weak_rc_release(void *user_ptr) {
    if (!user_ptr) return;
    Iron_RcHeader *rch = iron_rc_header_of(user_ptr);
    IRON_HB_BEFORE(&rch->weak_count);
    // The collective weak exists throughout the strong cohort's lifetime.
    // A final weak owner has no peer that could create another reference.
    IronRcPage *page = rc_page_of(user_ptr, rch);
    uint64_t prev = 1;
    if (!page || IRON_ATOMIC_U64_LOAD_ACQUIRE(rch->weak_count) != 1)
        prev = IRON_ATOMIC_U64_FETCH_SUB_RELEASE(rch->weak_count, 1);
#ifndef NDEBUG
    if (prev == 0) {
        iron_oom_abort("iron_weak_rc_release: weak_count underflow "
                       "(programmer bug — double release?)");
    }
#endif
    if (prev == 1) {
        /* Last weak (including the strong cohort's collective weak) gone —
         * strong is necessarily 0 and drop_fn has run. This thread frees. */
        IRON_ATOMIC_FENCE_ACQUIRE();
        IRON_HB_AFTER(&rch->weak_count);
        IronAllocHdr *hdr = (IronAllocHdr *)user_ptr - 1;
        if (page) {
            rc_page_release(page, 1);
        } else {
            iron_payload_free(rch, hdr->size);
        }
        /* Phase 37 rc-balance: debug leak detector — block fully released. */
        iron_rc_leak_track_free();
    }
}

/* ── iron_rc_downgrade — strong rc → weak rc by bumping weak_count ──────────
 *
 * Atomic discipline (Phase 27 CONTEXT.md GA1):
 *   weak_count fetch_add: RELAXED. Iron does not surface get_mut so
 *   Mara Bos's Acquire/Release weak_count pairing is not needed — see
 *   docs/dev/RC-LAYOUT.md §8 for the divergence rationale.
 *
 * Returns the SAME user pointer the strong rc had. `weak rc T` is an alias
 * into the same allocation block, distinguished only by the static type
 * IRON_TYPE_WEAK_RC at the compiler level (lands in Plan 27-02).
 *
 * NULL discipline: NULL input → NULL output (Phase 19/26 mirror).
 *
 * Debug saturation guard: UINT64_MAX-1 weak_count fires iron_oom_abort
 * deterministically; mirrors iron_rc_retain's overflow band.
 */
void *iron_rc_downgrade(void *strong_user_ptr) {
    if (!strong_user_ptr) return NULL;
    Iron_RcHeader *rch = iron_rc_header_of(strong_user_ptr);
#ifndef NDEBUG
    uint64_t cur = IRON_ATOMIC_U64_LOAD_ACQUIRE(rch->weak_count);
    if (cur >= UINT64_MAX - 1) {
        iron_oom_abort("iron_rc_downgrade: weak_count saturation (UINT64_MAX-1)");
    }
#endif
    rc_page_expose_weak(strong_user_ptr, rch);
    (void)IRON_ATOMIC_U64_FETCH_ADD_RELAXED(rch->weak_count, 1);
    return strong_user_ptr;
}

/* ── iron_rc_upgrade — Rust-Arc-canonical CAS loop reserving a strong ref ───
 *
 * Atomic discipline (Mara Bos "Building Our Own Arc" Ch. 6 +
 *                    Rust library/alloc/src/sync.rs Weak::upgrade):
 *   load:  ACQUIRE on refcount — synchronize-with prior release-dec from
 *          the holder that may have triggered destruction. This is the
 *          critical sync edge that lets Thread B (upgrader) observe Thread
 *          A's (strong-final-dropper) commitment to refcount=0.
 *   CAS:   RELAXED/RELAXED on both success and failure — the acquire-load
 *          above already established happens-before; the CAS itself does
 *          not need to be a synchronization point.
 *
 * Returns user_ptr (the strong rc T payload pointer) on successful CAS;
 * NULL when the loop observes refcount == 0 (covers mid-destructor race —
 * payload has been or is being destroyed; upgrade must return NULL).
 *
 * The Iron type system surfaces the NULL as T? (nullable strong rc) per
 * POL-09. Lands at parser/typecheck in Plan 27-02.
 *
 * Pitfall 1 (RESEARCH.md §7): the acquire-load + relaxed/relaxed CAS pattern
 * guarantees B never reserves a strong ref to a soon-to-be-destructed
 * payload. CAS-success implies B observed refcount > 0 strictly AFTER A's
 * release-dec (otherwise the acquire-load would have observed 0).
 *
 * Pitfall 10: u64 CAS macro is defined adjacent to IRON_ATOMIC_CAS_WEAK in
 * iron_runtime.h with POSIX (relaxed/relaxed) and Win32 (seq-cst via
 * InterlockedCompareExchange64) branches.
 */
void *iron_rc_upgrade(void *weak_user_ptr) {
    if (!weak_user_ptr) return NULL;   /* weak rc null → upgrade always null */
    Iron_RcHeader *rch = iron_rc_header_of(weak_user_ptr);
    uint64_t s = IRON_ATOMIC_U64_LOAD_ACQUIRE(rch->refcount);
    /* (an object whose glue is running is gone for a weak handle) */
    while (s != 0 && s < IRON_RC_ENDING / 2) {
        if (IRON_ATOMIC_U64_CAS_WEAK_RELAXED(rch->refcount, &s, s + 1)) {
            return weak_user_ptr;  /* race-won; new strong ref reserved */
        }
        /* CAS failed; the macro updated `s` to the observed value. Loop. */
    }
    return NULL;  /* refcount observed at 0 — payload destroyed (or in-flight). */
}
