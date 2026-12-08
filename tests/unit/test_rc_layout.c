/* test_rc_layout.c — Phase 26 POL-06 + Phase 27 GA1 ABI layout invariants.
 *
 * Originally Wave 0 RED for Plan 26-01 Task 1; turned GREEN at Plan 26-01
 * Task 2 with the 16B Iron_RcHeader. Plan 27-01 Task 1 re-locks at 24B
 * (Phase 27 appended weak_count at offset 16 per CONTEXT.md GA1).
 *
 * Pattern reference: tests/unit/test_runtime_heap_track.c + Phase 19
 * sizeof+offsetof + initial-state probes. Wraps each assertion in its own
 * Unity test for granular RED reporting.
 *
 * What this test locks (Phase 26 GA1 + Phase 27 GA1):
 *   - sizeof(Iron_RcHeader) == 24  (Phase 27 ABI re-lock; also
 *     _Static_assert in src/runtime/iron_runtime.h)
 *   - offsetof(refcount)   == 0    (hot path; relaxed-inc on retain;
 *     ABI-frozen Phase 26)
 *   - offsetof(drop_fn)    == 8    (cold path; final-drop call site;
 *     ABI-frozen Phase 26)
 *   - offsetof(weak_count) == 16   (Phase 27 GA1 append; relaxed inc/dec)
 *   - iron_rc_alloc(size, drop_fn) returns non-NULL user pointer
 *   - Initial refcount == 1 (visible via iron_rc_header_of acquire load)
 *   - Balanced retain/release pairs leave refcount monotonic with no
 *     premature drop_fn invocation; final release fires drop_fn once.
 *
 * The probe_drop counter approach (drop_fn increments a static int) avoids
 * use-after-free reads of the freed block: drop_fn runs BEFORE free(block),
 * so the captured counter value is observable post-release.
 */

#include "unity.h"
#include "runtime/iron_runtime.h"
#include "runtime/iron_rc_page.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

void setUp(void)    {}
void tearDown(void) {}

/* ── Probe drop_fn — increments a static counter for invocation accounting ─ */

static int g_probe_drop_count = 0;

static void probe_drop(void *self) {
    (void)self;
    g_probe_drop_count++;
}

/* ── Test A — ABI layout invariants (size + offsets) ─────────────────────── */

void test_iron_rc_header_size_24_bytes(void) {
    /* Phase 27 GA1 ABI re-lock: 24B on 64-bit POSIX/Win32. Locked at TU
     * scope in iron_runtime.h via _Static_assert; this runtime probe
     * catches any accidental layout change that slips past the compile-
     * time guard (e.g., #pragma pack manipulation in a downstream TU). */
    TEST_ASSERT_EQUAL_UINT64(24, (uint64_t)sizeof(Iron_RcHeader));
}

void test_iron_rc_header_refcount_at_offset_0(void) {
    /* refcount must be the FIRST field — hot-path retain/release walks
     * the user pointer back by IronAllocHdr + Iron_RcHeader and expects
     * the refcount to sit at the block prefix. ABI-frozen Phase 26. */
    TEST_ASSERT_EQUAL_UINT64(0, (uint64_t)offsetof(Iron_RcHeader, refcount));
}

void test_iron_rc_header_drop_fn_at_offset_8(void) {
    /* drop_fn at offset 8 — cold path; only loaded on final drop.
     * ABI-frozen Phase 26. */
    TEST_ASSERT_EQUAL_UINT64(8, (uint64_t)offsetof(Iron_RcHeader, drop_fn));
}

void test_iron_rc_header_weak_count_at_offset_16(void) {
    /* weak_count at offset 16 — Phase 27 GA1 ABI lock. Starts at 1 (the
     * strong cohort's collective weak); the weak counter's 1→0 edge is the
     * single block-free linearization point (Rust Arc scheme). */
    TEST_ASSERT_EQUAL_UINT64(16, (uint64_t)offsetof(Iron_RcHeader, weak_count));
}

/* ── Test B — alloc returns non-NULL with initial refcount == 1 ──────────── */

void test_iron_rc_alloc_returns_non_null(void) {
    void *p = iron_rc_alloc(sizeof(int), NULL);
    TEST_ASSERT_NOT_NULL(p);
    iron_rc_release(p);
}

void test_iron_rc_alloc_initial_refcount_one(void) {
    void *p = iron_rc_alloc(sizeof(int), NULL);
    TEST_ASSERT_NOT_NULL(p);
    Iron_RcHeader *rch = iron_rc_header_of(p);
    TEST_ASSERT_NOT_NULL(rch);
    TEST_ASSERT_EQUAL_UINT64(1, IRON_ATOMIC_U64_LOAD_ACQUIRE(rch->refcount));
    iron_rc_release(p);
}

/* ── Test C — balanced retain/release leaves drop_fn unfired until last ──── */

void test_iron_rc_retain_release_balanced_one_drop(void) {
    g_probe_drop_count = 0;
    void *p = iron_rc_alloc(sizeof(int), probe_drop);
    TEST_ASSERT_NOT_NULL(p);

    /* retain x2 → refcount = 3 */
    iron_rc_retain(p);
    iron_rc_retain(p);
    Iron_RcHeader *rch = iron_rc_header_of(p);
    TEST_ASSERT_EQUAL_UINT64(3, IRON_ATOMIC_U64_LOAD_ACQUIRE(rch->refcount));

    /* release x2 → refcount = 1, drop_fn NOT yet invoked */
    iron_rc_release(p);
    iron_rc_release(p);
    TEST_ASSERT_EQUAL_UINT64(1, IRON_ATOMIC_U64_LOAD_ACQUIRE(rch->refcount));
    TEST_ASSERT_EQUAL_INT(0, g_probe_drop_count);

    /* final release → refcount = 0, drop_fn invoked exactly once.
     * NOTE: cannot read rch->refcount post-release because the block is
     * freed; assert drop_fn invocation count instead. */
    iron_rc_release(p);
    TEST_ASSERT_EQUAL_INT(1, g_probe_drop_count);
}

/* ── Unity entrypoint ────────────────────────────────────────────────────── */

static void finish_one_inline_list(void *cell) {
    iron_rc_finish_inline_lists(cell, 1);
    ++g_probe_drop_count;
}

void test_paged_cells_have_independent_weak_and_list_lifetimes(void) {
    g_probe_drop_count = 0;
    IronRcPage *page = NULL;
    void *items;
    int *a = iron_rc_page_alloc_with_list(&page, sizeof(*a), 24, 1, finish_one_inline_list, &items);
    int *b = iron_rc_page_alloc_with_list(&page, sizeof(*b), 24, 1, probe_drop, &items);
    *a = 17;
    *(int *)items = 29;
    void *weak = iron_rc_downgrade(a);
    uint64_t gen = iron_rc_ptr_gen(a);
    iron_rc_page_seal(&page);
    TEST_ASSERT_NULL(page);
    void *strong = iron_rc_upgrade(weak);
    TEST_ASSERT_EQUAL_PTR(a, strong);
    iron_rc_release(a);
    TEST_ASSERT_EQUAL_INT(17, *(int *)strong);
    iron_rc_release(strong);
    TEST_ASSERT_FALSE(iron_gen_live(gen));
    TEST_ASSERT_NULL(iron_rc_upgrade(weak));
    iron_weak_rc_release(weak);
    iron_rc_release(b);
    TEST_ASSERT_EQUAL_INT(2, g_probe_drop_count);
    /* This list outlives its owner and the weak handle to its neighbor. */
    TEST_ASSERT_EQUAL_INT(29, *(int *)items);
    iron_weak_rc_release(b);
}

void test_partial_page_release_before_seal(void) {
    g_probe_drop_count = 0;
    IronRcPage *page = NULL;
    for (int i = 0; i < 200; ++i) {
        void *items;
        void *cell = iron_rc_page_alloc_with_list(&page, 8, 0, 0, probe_drop, &items);
        TEST_ASSERT_NULL(items);
        iron_rc_release(cell);
    }
    iron_rc_page_seal(&page);
    TEST_ASSERT_NULL(page);
    TEST_ASSERT_EQUAL_INT(200, g_probe_drop_count);
}

void test_batch_page_samples_independently_live_allocations(void) {
    IronRcPage *page = NULL;
    void *owners[24];
    TEST_ASSERT_EQUAL_INT(IRON_PAGE_FILLING, iron_rc_page_occupancy(page));
    iron_rc_page_open_batch(&page);
    for (size_t i = 0; i < 24; ++i) {
        TEST_ASSERT_NOT_NULL(iron_page_alloc(&page, 1024, &owners[i]));
        TEST_ASSERT_EQUAL_PTR(page, owners[i]);
    }
    TEST_ASSERT_EQUAL_INT(IRON_PAGE_DENSE, iron_rc_page_occupancy(page));
    for (size_t i = 0; i < 6; ++i) iron_page_release(owners[i]);
    TEST_ASSERT_EQUAL_INT(IRON_PAGE_DENSE, iron_rc_page_occupancy(page));
    iron_page_release(owners[6]);
    TEST_ASSERT_EQUAL_INT(IRON_PAGE_SPARSE, iron_rc_page_occupancy(page));
    iron_rc_page_seal(&page);
    TEST_ASSERT_NULL(page);
    for (size_t i = 7; i < 24; ++i) iron_page_release(owners[i]);
}

void test_string_page_survives_seal_and_concat(void) {
    static const char original[] = "a heap string that shares a bounded page";
    IronRcPage *page = NULL;
    Iron_String parsed;
    char *dst;
    iron_string_alloc_paged(&parsed, sizeof(original) - 1, &dst, &page);
    memcpy(dst, original, sizeof(original) - 1);
    iron_string_seal_bytes(&parsed, sizeof(original) - 1);
    iron_rc_page_seal(&page);
    Iron_String alias = parsed;
    iron_string_retain(&alias);
    iron_string_release(&parsed);
    Iron_String suffix = iron_string_from_cstr("!", 1);
    Iron_String combined = iron_string_concat_append(&alias, &suffix);
    TEST_ASSERT_EQUAL_STRING(original, iron_string_cstr(&alias));
    TEST_ASSERT_EQUAL_STRING("a heap string that shares a bounded page!", iron_string_cstr(&combined));
    iron_string_release(&alias);
    iron_string_release(&combined);
    iron_string_release(&suffix);
}

static unsigned leaf_finishes;

static size_t finish_positive_leaves(void *last, size_t stride, size_t count) {
    size_t n = 0;
    for (uintptr_t address = (uintptr_t)last; n < count; address -= stride) {
        if (*(int *)address < 0) break;
        ++n;
    }
    leaf_finishes += (unsigned)n;
    return n;
}

void test_leaf_run_stops_at_alias_generation_and_changed_payload(void) {
    IronRcPage *page = NULL;
    int *cells[12];
    leaf_finishes = 0;
    g_probe_drop_count = 0;
    for (int i = 0; i < 12; ++i) {
        void *items;
        cells[i] = iron_rc_page_alloc_with_list(&page, sizeof(int), 24, 1, finish_one_inline_list, &items);
        *cells[i] = i;
    }
    size_t stride = (uintptr_t)cells[1] - (uintptr_t)cells[0];
    uint64_t gen = iron_rc_ptr_gen(cells[7]);
    iron_rc_retain(cells[4]);
    *cells[3] = -1;
    iron_rc_page_seal(&page);
    TEST_ASSERT_EQUAL_UINT(4, iron_rc_release_leaf_run(cells[11], 12, stride, 1, finish_one_inline_list, finish_positive_leaves));
    iron_rc_release(cells[7]);
    TEST_ASSERT_FALSE(iron_gen_live(gen));
    TEST_ASSERT_EQUAL_UINT(2, iron_rc_release_leaf_run(cells[6], 7, stride, 1, finish_one_inline_list, finish_positive_leaves));
    iron_rc_release(cells[4]);
    TEST_ASSERT_EQUAL_INT(4, *cells[4]);
    TEST_ASSERT_EQUAL_UINT(0, iron_rc_release_leaf_run(cells[3], 4, stride, 1, finish_one_inline_list, finish_positive_leaves));
    iron_rc_release(cells[3]);
    TEST_ASSERT_EQUAL_UINT(3, iron_rc_release_leaf_run(cells[2], 3, stride, 1, finish_one_inline_list, finish_positive_leaves));
    TEST_ASSERT_EQUAL_UINT(9, leaf_finishes);
    iron_rc_release(cells[4]);
    TEST_ASSERT_EQUAL_INT(3, g_probe_drop_count);
}

void test_leaf_run_preserves_published_weak_handles(void) {
    IronRcPage *page = NULL;
    int *cells[4];
    for (int i = 0; i < 4; ++i) {
        void *items;
        cells[i] = iron_rc_page_alloc_with_list(&page, sizeof(int), 24, 1, finish_one_inline_list, &items);
        *cells[i] = i;
    }
    void *weak = iron_rc_downgrade(cells[1]);
    size_t stride = (uintptr_t)cells[1] - (uintptr_t)cells[0];
    iron_rc_page_seal(&page);
    TEST_ASSERT_EQUAL_UINT(0, iron_rc_release_leaf_run(cells[3], 4, stride, 1, finish_one_inline_list, finish_positive_leaves));
    void *alias = iron_rc_upgrade(weak);
    TEST_ASSERT_EQUAL_PTR(cells[1], alias);
    for (int i = 0; i < 4; ++i) iron_rc_release(cells[i]);
    TEST_ASSERT_EQUAL_INT(1, *(int *)alias);
    iron_rc_release(alias);
    TEST_ASSERT_NULL(iron_rc_upgrade(weak));
    iron_weak_rc_release(weak);
}

void test_partial_window_owns_each_cell_and_reuses_its_unused_bytes(void) {
    g_probe_drop_count = 0;
    enum {
        bytes = (8 + sizeof(Iron_RcHeader) + sizeof(IronAllocHdr) + sizeof(int) + 7) & ~(size_t)7,
        row_stride = bytes * 2
    };
    IronRcPage *page = NULL;
    IronRcCellWindow window = iron_rc_open_cell_window(&page, row_stride, 8);
    TEST_ASSERT_EQUAL_UINT(8, window.capacity);
    int *cells[6];
    for (int i = 0; i < 6; ++i) {
        cells[i] = iron_rc_init_page_cell(window.block + i * bytes, window.page, sizeof(int), 0, probe_drop);
        *cells[i] = 100 + i;
    }
    iron_rc_finish_cell_window(window, 3, 2);
    IronRcCellWindow next = iron_rc_open_cell_window(&page, bytes, 1);
    TEST_ASSERT_EQUAL_PTR(window.block + 3 * row_stride, next.block);
    int *after = iron_rc_init_page_cell(next.block, next.page, sizeof(int), 0, probe_drop);
    *after = 42;
    iron_rc_finish_cell_window(next, 1, 1);
    void *weak = iron_rc_downgrade(cells[5]);
    iron_rc_page_seal(&page);
    for (int i = 0; i < 5; ++i) iron_rc_release(cells[i]);
    TEST_ASSERT_EQUAL_INT(5, g_probe_drop_count);
    TEST_ASSERT_EQUAL_INT(105, *cells[5]);
    TEST_ASSERT_EQUAL_INT(42, *after);
    iron_rc_release(after);
    iron_rc_release(cells[5]);
    TEST_ASSERT_NULL(iron_rc_upgrade(weak));
    iron_weak_rc_release(weak);
    TEST_ASSERT_EQUAL_INT(7, g_probe_drop_count);
}

void test_payload_window_keeps_a_string_live_after_early_cell_release(void) {
    static const char text[] = "independently retained immutable characters";
    const size_t cell_bytes = 8 + sizeof(Iron_RcHeader) + sizeof(IronAllocHdr) + sizeof(int);
    IronRcPage *page = NULL;
    IronRcPayloadWindow first = iron_rc_open_payload_window(&page, cell_bytes + sizeof(text));
    TEST_ASSERT_NOT_NULL(first.begin);
    g_probe_drop_count = 0;
    int *cell = iron_rc_init_page_cell(first.begin, first.page, sizeof(int), 0, probe_drop);
    *cell = 7;
    void *weak = iron_rc_downgrade(cell);
    char *data = first.begin + cell_bytes;
    memcpy(data, text, sizeof(text));
    Iron_String kept;
    iron_string_init_on_page(&kept, data, sizeof(text) - 1, first.page, sizeof(text) - 1, IRON_STRING_JSON_PLAIN);
    iron_rc_release(cell);
    size_t used = cell_bytes + sizeof(text);
    iron_rc_finish_payload_window(first, used, 1, 1);
    IronRcPayloadWindow second = iron_rc_open_payload_window(&page, 1);
    TEST_ASSERT_EQUAL_PTR(first.begin + ((used + 7) & ~(size_t)7), second.begin);
    iron_rc_finish_payload_window(second, 0, 0, 0);
    iron_rc_page_seal(&page);
    TEST_ASSERT_NULL(iron_rc_upgrade(weak));
    iron_weak_rc_release(weak);
    TEST_ASSERT_EQUAL_STRING(text, iron_string_cstr(&kept));
    iron_string_release(&kept);
    TEST_ASSERT_EQUAL_INT(1, g_probe_drop_count);
}

void test_document_batch_waits_for_an_independent_survivor(void) {
    IronRcPageBatch *batch = NULL;
    IronRcPage *cursor = NULL;
    iron_rc_page_try_batch(&cursor, &batch);
    TEST_ASSERT_NOT_NULL(cursor);

    // Keep the first allocation and roll over to another page. The survivor
    // must still prevent reuse after the builder seals the final page.
    void *survivor;
    char *text = iron_page_alloc(&cursor, 2048, &survivor);
    TEST_ASSERT_NOT_NULL(text);
    text[0] = 'x';
    void *last = survivor;
    for (unsigned i = 0; i < 32; ++i) {
        TEST_ASSERT_NOT_NULL(iron_page_alloc(&cursor, 2048, &last));
        iron_page_release(last);
    }
    TEST_ASSERT_TRUE(survivor != last);
    iron_rc_page_seal(&cursor);
    iron_rc_page_try_batch(&cursor, &batch);
    TEST_ASSERT_NULL(cursor);
    TEST_ASSERT_EQUAL_INT('x', text[0]);
    iron_page_release(survivor);

    iron_rc_page_try_batch(&cursor, &batch);
    TEST_ASSERT_NOT_NULL(cursor);
    TEST_ASSERT_NOT_NULL(iron_page_alloc(&cursor, 1, &survivor));
    iron_rc_page_seal(&cursor);
    // A parsing thread may exit before another owner releases its last page.
    iron_rc_page_batch_release(batch);
    iron_page_release(survivor);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_iron_rc_header_size_24_bytes);
    RUN_TEST(test_iron_rc_header_refcount_at_offset_0);
    RUN_TEST(test_iron_rc_header_drop_fn_at_offset_8);
    RUN_TEST(test_iron_rc_header_weak_count_at_offset_16);
    RUN_TEST(test_iron_rc_alloc_returns_non_null);
    RUN_TEST(test_iron_rc_alloc_initial_refcount_one);
    RUN_TEST(test_iron_rc_retain_release_balanced_one_drop);
    RUN_TEST(test_paged_cells_have_independent_weak_and_list_lifetimes);
    RUN_TEST(test_partial_page_release_before_seal);
    RUN_TEST(test_string_page_survives_seal_and_concat);
    RUN_TEST(test_leaf_run_stops_at_alias_generation_and_changed_payload);
    RUN_TEST(test_leaf_run_preserves_published_weak_handles);
    RUN_TEST(test_partial_window_owns_each_cell_and_reuses_its_unused_bytes);
    RUN_TEST(test_payload_window_keeps_a_string_live_after_early_cell_release);
    RUN_TEST(test_batch_page_samples_independently_live_allocations);
    RUN_TEST(test_document_batch_waits_for_an_independent_survivor);
    return UNITY_END();
}
