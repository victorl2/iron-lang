/* test_arena_rt.c — Phase 28 arena runtime API happy-path coverage.
 *
 * Wave 0 RED for Plan 28-01 Task 1; flips GREEN as soon as Plan 28-02 lands
 * src/runtime/iron_arena_rt.{c,h} implementing the bump allocator API from
 * 28-RESEARCH.md §A. The signatures here are the contract Plan 28-02 fills:
 *
 *   Iron_Arena_RT *iron_arena_rt_new(uint64_t capacity, bool threadsafe,
 *                                 const char *name);
 *   Iron_FatPtr    iron_arena_rt_alloc(Iron_Arena_RT *a, uint64_t size);
 *   void           iron_arena_rt_reset(Iron_Arena_RT *a);            // ARENA-06
 *   Iron_ArenaSave iron_arena_rt_save(Iron_Arena_RT *a);             // ARENA-01
 *   void           iron_arena_rt_restore(Iron_Arena_RT *a, Iron_ArenaSave s); // ARENA-07
 *   uint64_t       iron_arena_rt_used(Iron_Arena_RT *a);             // ARENA-01
 *   uint64_t       iron_arena_rt_capacity(Iron_Arena_RT *a);         // ARENA-01
 *   void           iron_arena_rt_destroy(Iron_Arena_RT *a);
 *
 * Coverage (ARENA-01/05/06/07 + threadsafe variant ARENA-02):
 *   - new → used==0, capacity==requested
 *   - alloc bumps used by >= size (header included); distinct addresses
 *   - reset zeroes used (ARENA-06)
 *   - save/restore returns the bump offset to the save point (ARENA-07)
 *   - threadsafe-variant single-thread determinism: monotonic offsets, no
 *     overlap (true contention is the documented manual-only ARENA-02 check).
 *
 * RED note: `#include "runtime/iron_arena_rt.h"` does not exist until Plan
 * 28-02. The CMake header-existence guard keeps configure green meanwhile.
 */

#include "unity.h"
#include "runtime/iron_runtime.h"
#include "runtime/iron_arena_rt.h"

#include <stdbool.h>
#include <stdint.h>

void setUp(void)    {}
void tearDown(void) {}

/* ── ARENA-01 — new reports requested capacity and zero used ───────────── */

void test_arena_new_used_capacity(void) {
    Iron_Arena_RT *a = iron_arena_rt_new(4096, false, "t");
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_EQUAL_UINT64(4096, iron_arena_rt_capacity(a));
    TEST_ASSERT_EQUAL_UINT64(0, iron_arena_rt_used(a));
    iron_arena_rt_destroy(a);
}

/* ── ARENA-01 — alloc bumps used and returns distinct addresses ────────── */

void test_arena_alloc_bumps(void) {
    Iron_Arena_RT *a = iron_arena_rt_new(4096, false, "t");
    TEST_ASSERT_NOT_NULL(a);

    uint64_t u0 = iron_arena_rt_used(a);
    Iron_FatPtr p1 = iron_arena_rt_alloc(a, 64);
    uint64_t u1 = iron_arena_rt_used(a);
    Iron_FatPtr p2 = iron_arena_rt_alloc(a, 64);
    uint64_t u2 = iron_arena_rt_used(a);

    /* Each alloc grows used by at least the payload size (header included). */
    TEST_ASSERT_TRUE(u1 - u0 >= 64);
    TEST_ASSERT_TRUE(u2 - u1 >= 64);
    TEST_ASSERT_NOT_NULL(p1.addr);
    TEST_ASSERT_NOT_NULL(p2.addr);
    TEST_ASSERT_TRUE(p1.addr != p2.addr);

    iron_arena_rt_destroy(a);
}

/* ── ARENA-06 — reset zeroes used ──────────────────────────────────────── */

void test_arena_reset_zeroes_used(void) {
    Iron_Arena_RT *a = iron_arena_rt_new(4096, false, "t");
    TEST_ASSERT_NOT_NULL(a);

    (void)iron_arena_rt_alloc(a, 128);
    TEST_ASSERT_TRUE(iron_arena_rt_used(a) > 0);

    iron_arena_rt_reset(a);
    TEST_ASSERT_EQUAL_UINT64(0, iron_arena_rt_used(a));

    iron_arena_rt_destroy(a);
}

/* ── ARENA-07 — save/restore returns the bump offset to the save point ─── */

void test_arena_save_restore_offset(void) {
    Iron_Arena_RT *a = iron_arena_rt_new(4096, false, "t");
    TEST_ASSERT_NOT_NULL(a);

    (void)iron_arena_rt_alloc(a, 64);
    uint64_t o1 = iron_arena_rt_used(a);
    Iron_ArenaSave save = iron_arena_rt_save(a);

    (void)iron_arena_rt_alloc(a, 64);
    (void)iron_arena_rt_alloc(a, 64);
    TEST_ASSERT_TRUE(iron_arena_rt_used(a) > o1);

    iron_arena_rt_restore(a, save);
    TEST_ASSERT_EQUAL_UINT64(o1, iron_arena_rt_used(a));

    iron_arena_rt_destroy(a);
}

/* ── ARENA-02 — threadsafe variant single-thread determinism ───────────── */

void test_arena_threadsafe_variant(void) {
    /* Single-thread determinism for the atomic bump path: N allocations
     * yield monotonically increasing offsets with no overlap. True
     * multi-thread contention is the documented manual-only ARENA-02
     * check (see 28-RESEARCH.md §A); here we lock that the threadsafe
     * flag selects a path that is still correct under single-thread use. */
    Iron_Arena_RT *a = iron_arena_rt_new(1 << 20, true, "ts");
    TEST_ASSERT_NOT_NULL(a);

    const int N = 1000;
    uint64_t prev_used = iron_arena_rt_used(a);
    char *prev_addr = NULL;
    for (int i = 0; i < N; i++) {
        Iron_FatPtr fp = iron_arena_rt_alloc(a, 8);
        TEST_ASSERT_NOT_NULL(fp.addr);
        uint64_t cur_used = iron_arena_rt_used(a);
        /* Monotonic: used strictly grows each alloc. */
        TEST_ASSERT_TRUE(cur_used > prev_used);
        /* No overlap: addresses advance. */
        if (prev_addr) {
            TEST_ASSERT_TRUE((char *)fp.addr > prev_addr);
        }
        prev_used = cur_used;
        prev_addr = (char *)fp.addr;
    }
    /* used accounts for N allocations of (hdr + 8) each. */
    TEST_ASSERT_TRUE(iron_arena_rt_used(a) >= (uint64_t)N * 8);

    iron_arena_rt_destroy(a);
}

/* ── Unity entrypoint ─────────────────────────────────────────────────── */

static void test_aligned_storage(void) {
    for (int threadsafe = 0; threadsafe <= 1; threadsafe++) {
        Iron_Arena_RT *arena = iron_arena_rt_new(128 * 1024, threadsafe != 0, "aligned");
        for (size_t align = 16; align <= 4096; align *= 2) {
            Iron_FatPtr heap = iron_heap_alloc_aligned(__FILE__, __LINE__, 33, align);
            void *rc = iron_rc_alloc_aligned(33, align, NULL);
            Iron_FatPtr slot = iron_arena_rt_alloc_aligned(arena, 33, align);
            TEST_ASSERT_EQUAL_UINT64(0, (uintptr_t)heap.addr % align);
            TEST_ASSERT_EQUAL_UINT64(0, (uintptr_t)rc % align);
            TEST_ASSERT_EQUAL_UINT64(0, (uintptr_t)slot.addr % align);
            iron_heap_free(heap);
            iron_rc_release(rc);
        }
        iron_arena_rt_destroy(arena);
    }
}

/* ── #3157: the memory a view lies in is kept for an operation ─────────── */

static Iron_FatPtr put(Iron_Arena_RT *a, int64_t v) {
    Iron_FatPtr p = iron_arena_rt_alloc(a, 64);
    for (int i = 0; i < 8; i++) ((int64_t *)p.addr)[i] = v;
    return p;
}

void test_arena_keep_reset(void) {
    Iron_Arena_RT *a = iron_arena_rt_new(1024, false, "t");
    Iron_FatPtr p = put(a, 1);
    /* An address in the middle of a cell keeps the block too. */
    Iron_FatPtr mid = { (char *)p.addr + 24, p.gen };
    void *k = iron_arena_keep(mid);
    TEST_ASSERT_NOT_NULL(k);
    iron_arena_rt_reset(a);
    TEST_ASSERT_EQUAL_UINT64(0, iron_arena_rt_used(a));
    TEST_ASSERT_FALSE(iron_gen_live(p.gen));
    Iron_FatPtr q = put(a, 2);
    TEST_ASSERT_TRUE(q.addr != p.addr);
    TEST_ASSERT_EQUAL_INT64(1, ((int64_t *)p.addr)[3]);
    iron_arena_unkeep(k);
    /* Let go, the first block is used again, and no third one is made. */
    k = iron_arena_keep(q);
    iron_arena_rt_reset(a);
    Iron_FatPtr r = put(a, 3);
    TEST_ASSERT_TRUE(r.addr == p.addr);
    TEST_ASSERT_EQUAL_INT64(2, ((int64_t *)q.addr)[3]);
    iron_arena_unkeep(k);
    /* Nothing kept: the block in use is rewound. */
    iron_arena_rt_reset(a);
    TEST_ASSERT_TRUE(put(a, 4).addr == r.addr);
    iron_arena_rt_destroy(a);
}

/* A restore ends the cells above the save point only: the ones below stay
 * valid where they are, over any number of rounds, in two blocks. */
void test_arena_keep_restore(void) {
    Iron_Arena_RT *a = iron_arena_rt_new(1024, false, "t");
    Iron_FatPtr low = put(a, 7);
    Iron_ArenaSave s = iron_arena_rt_save(a);
    void *seen[3] = { NULL, NULL, NULL };
    int blocks = 0;
    for (int round = 0; round < 50; round++) {
        Iron_FatPtr p = put(a, round);
        bool known = false;
        for (int i = 0; i < blocks; i++) known = known || seen[i] == p.addr;
        if (!known) {
            TEST_ASSERT_TRUE(blocks < 3);
            seen[blocks++] = p.addr;
        }
        void *k = iron_arena_keep(p);
        iron_arena_rt_restore(a, s);
        TEST_ASSERT_FALSE(iron_gen_live(p.gen));
        (void)put(a, 1000);
        (void)put(a, 1001);
        iron_arena_rt_restore(a, s);
        TEST_ASSERT_EQUAL_INT64(round, ((int64_t *)p.addr)[7]);
        TEST_ASSERT_TRUE(iron_gen_live(low.gen));
        TEST_ASSERT_EQUAL_INT64(7, ((int64_t *)low.addr)[7]);
        iron_arena_unkeep(k);
        TEST_ASSERT_EQUAL_UINT64(s.offset, iron_arena_rt_used(a));
    }
    iron_arena_rt_reset(a);
    TEST_ASSERT_FALSE(iron_gen_live(low.gen));
    iron_arena_rt_destroy(a);
}

/* Deeper: a keep in each of several restores, one inside the other. */
static void nest(Iron_Arena_RT *a, Iron_ArenaSave s, int depth) {
    Iron_FatPtr p = put(a, depth);
    void *k = iron_arena_keep(p);
    iron_arena_rt_restore(a, s);
    if (depth < 6) nest(a, s, depth + 1);
    else iron_arena_rt_reset(a);
    TEST_ASSERT_EQUAL_INT64(depth, ((int64_t *)p.addr)[0]);
    TEST_ASSERT_EQUAL_INT64(depth, ((int64_t *)p.addr)[7]);
    iron_arena_unkeep(k);
}

void test_arena_keep_nested(void) {
    for (int safe = 0; safe < 2; safe++) {
        Iron_Arena_RT *a = iron_arena_rt_new(1024, safe != 0, "t");
        (void)put(a, 9);
        nest(a, iron_arena_rt_save(a), 0);
        (void)put(a, 10);
        iron_arena_rt_destroy(a);
    }
}

/* The arena ends while it is kept: its memory goes with the last keep. */
void test_arena_keep_outlives_arena(void) {
    Iron_Arena_RT *a = iron_arena_rt_new(1024, false, "t");
    Iron_FatPtr p = put(a, 5);
    void *k = iron_arena_keep(p), *k2 = iron_arena_keep(p);
    iron_arena_rt_destroy(a);
    TEST_ASSERT_FALSE(iron_gen_live(p.gen));
    iron_arena_unkeep(k);
    TEST_ASSERT_EQUAL_INT64(5, ((int64_t *)p.addr)[7]);
    iron_arena_unkeep(k2);
}

/* A pointer into anything else keeps nothing. */
void test_arena_keep_other_storage(void) {
    int64_t x = 1;
    Iron_FatPtr stack = { &x, IRON_STACK_TAG | IRON_GEN_SLOT_TAG | IRON_GEN_ARENA_BIT };
    Iron_FatPtr null = { NULL, 0 };
    TEST_ASSERT_NULL(iron_arena_keep(stack));
    TEST_ASSERT_NULL(iron_arena_keep(null));
    TEST_ASSERT_NULL(iron_arena_keep_slow(&x));
    iron_arena_unkeep(NULL);
}

/* A block goes on in its arena when the binding it was entered with is
 * given another one (#3168). */
void test_arena_block_keeps_arena(void) {
    Iron_Arena_RT *a = iron_arena_rt_new(256, false, "a");
    Iron_Arena_RT *b = iron_arena_rt_new(64, false, "b");
    iron_arena_rt_push(a);
    iron_arena_rt_destroy(a);
    TEST_ASSERT_EQUAL_PTR(a, iron_arena_rt_current());
    Iron_FatPtr p = iron_arena_rt_alloc(iron_arena_rt_current(), 16);
    iron_arena_rt_push(b);
    iron_arena_rt_push(NULL);
    TEST_ASSERT_NULL(iron_arena_rt_current());
    iron_arena_rt_pop();
    iron_arena_rt_pop();
    iron_check_arena_pointer_gen(p, __FILE__, __LINE__);
    TEST_ASSERT_EQUAL_UINT64(1, IRON_ATOMIC_U64_LOAD_ACQUIRE(a->refs));
    TEST_ASSERT_EQUAL_UINT64(1, IRON_ATOMIC_U64_LOAD_ACQUIRE(b->refs));
    iron_arena_rt_pop();
    TEST_ASSERT_NULL(iron_arena_rt_current());
    iron_arena_rt_destroy(b);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_aligned_storage);
    RUN_TEST(test_arena_new_used_capacity);
    RUN_TEST(test_arena_alloc_bumps);
    RUN_TEST(test_arena_reset_zeroes_used);
    RUN_TEST(test_arena_save_restore_offset);
    RUN_TEST(test_arena_threadsafe_variant);
    RUN_TEST(test_arena_keep_reset);
    RUN_TEST(test_arena_keep_restore);
    RUN_TEST(test_arena_keep_nested);
    RUN_TEST(test_arena_keep_outlives_arena);
    RUN_TEST(test_arena_keep_other_storage);
    RUN_TEST(test_arena_block_keeps_arena);
    return UNITY_END();
}
