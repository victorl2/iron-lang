/* test_runtime_gen_table.c: the generation table, arena segments and the
 * stack scope registry (iron_runtime.h, #413 #432 #537 #538 #540 #541).
 *
 * Every property here is one a dereference check relies on: an ended
 * generation is never live again, even after its slot is reused; an arena
 * value allocated after a save point stays stale after a restore however
 * many allocations follow; a scope's pointers die with it at any depth and
 * on any thread, and a thread number given to a later thread does not
 * revive the earlier thread's pointers. */
#include "unity.h"
#include "runtime/iron_runtime.h"
#include "runtime/iron_arena_rt.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

void setUp(void) {}
void tearDown(void) {}

static bool fp_live(Iron_FatPtr fp) {
    if (fp.gen & IRON_STACK_TAG) return iron_stack_gen_live(fp.gen);
    return iron_gen_live(fp.gen);
}

void test_gen_end_and_reuse(void) {
    uint64_t first = iron_gen_new(false);
    TEST_ASSERT_TRUE(iron_gen_live(first));
    TEST_ASSERT_TRUE(iron_gen_end(first));
    TEST_ASSERT_FALSE(iron_gen_live(first));
    TEST_ASSERT_FALSE(iron_gen_end(first));          /* a second end: a double free */
    /* Reuse the slot many times over: the first generation stays dead. */
    for (int i = 0; i < 100000; i++) {
        uint64_t g = iron_gen_new(i & 1);
        TEST_ASSERT_TRUE(iron_gen_live(g));
        TEST_ASSERT_TRUE(g != first);
        TEST_ASSERT_TRUE(iron_gen_end(g));
        TEST_ASSERT_FALSE(iron_gen_live(first));
    }
    TEST_ASSERT_FALSE(iron_gen_live(0));             /* a null pointer */
}

void test_heap_interior_pointer(void) {
    Iron_FatPtr h = iron_heap_alloc("t.c", 1, 64);
    Iron_FatPtr inner = { (char *)h.addr + 40, h.gen };
    TEST_ASSERT_TRUE(fp_live(inner));
    iron_heap_free(h);
    TEST_ASSERT_FALSE(fp_live(inner));               /* no header is read (#413, #540) */
}

void test_rc_field_pointer(void) {
    void *obj = iron_rc_alloc(32, NULL);
    uint64_t g = iron_rc_ptr_gen(obj);
    TEST_ASSERT_EQUAL_UINT64(g, iron_rc_ptr_gen(obj));   /* one generation per object */
    TEST_ASSERT_TRUE(iron_gen_live(g));
    iron_rc_retain(obj);
    iron_rc_release(obj);
    TEST_ASSERT_TRUE(iron_gen_live(g));
    iron_rc_release(obj);                            /* the last strong handle */
    TEST_ASSERT_FALSE(iron_gen_live(g));
}

void test_arena_restore_never_revives(void) {
    Iron_Arena_RT *a = iron_arena_rt_new(4096, false, "t");
    Iron_FatPtr before = iron_arena_rt_alloc(a, 16);
    Iron_ArenaSave m1 = iron_arena_rt_save(a);
    Iron_FatPtr after = iron_arena_rt_alloc(a, 16);
    iron_arena_rt_restore(a, m1);
    TEST_ASSERT_TRUE(fp_live(before));
    TEST_ASSERT_FALSE(fp_live(after));
    for (int i = 0; i < 50; i++) {                   /* #432: new allocations reused it */
        Iron_FatPtr n = iron_arena_rt_alloc(a, 16);
        TEST_ASSERT_TRUE(fp_live(n));
        TEST_ASSERT_FALSE(fp_live(after));
    }
    iron_arena_rt_restore(a, m1);                    /* the same save point again */
    TEST_ASSERT_TRUE(fp_live(before));
    Iron_ArenaSave m2 = iron_arena_rt_save(a);
    Iron_FatPtr later = iron_arena_rt_alloc(a, 16);
    iron_arena_rt_restore(a, m2);
    TEST_ASSERT_FALSE(fp_live(later));
    TEST_ASSERT_TRUE(fp_live(before));
    iron_arena_rt_reset(a);
    TEST_ASSERT_FALSE(fp_live(before));
    Iron_FatPtr fresh = iron_arena_rt_alloc(a, 16);
    TEST_ASSERT_TRUE(fp_live(fresh));
    iron_arena_rt_destroy(a);
    TEST_ASSERT_FALSE(fp_live(fresh));               /* the arena's end (#540) */
}

void test_arena_save_without_allocation_shares_segment(void) {
    Iron_Arena_RT *a = iron_arena_rt_new(4096, false, "t");
    Iron_ArenaSave m1 = iron_arena_rt_save(a);
    Iron_ArenaSave m2 = iron_arena_rt_save(a);       /* nothing allocated between */
    Iron_FatPtr x = iron_arena_rt_alloc(a, 16);
    iron_arena_rt_restore(a, m1);
    TEST_ASSERT_FALSE(fp_live(x));
    iron_arena_rt_restore(a, m2);                    /* still valid: same point */
    iron_arena_rt_destroy(a);
}

/* Scopes: a pointer dies with its scope at every depth, including the
 * chunks past 1024 and the saturated 16 bit depth field. */
static Iron_FatPtr s_at[70000];

void test_stack_deep_scopes(void) {
    int local = 1;
    const int depth = 66000;
    uint64_t *saved = (uint64_t *)malloc(sizeof(uint64_t) * depth);
    TEST_ASSERT_NOT_NULL(saved);
    for (int d = 0; d < depth; d++) {
        saved[d] = iron_stack_enter();
        s_at[d] = (Iron_FatPtr){ &local, iron_stack_gen };
    }
    TEST_ASSERT_TRUE(fp_live(s_at[0]));
    TEST_ASSERT_TRUE(fp_live(s_at[1500]));
    TEST_ASSERT_TRUE(fp_live(s_at[65600]));          /* saturated depth: found by id */
    TEST_ASSERT_TRUE(fp_live(s_at[depth - 1]));
    for (int d = depth - 1; d >= 1200; d--) iron_stack_leave(saved[d]);
    TEST_ASSERT_TRUE(fp_live(s_at[1199]));
    TEST_ASSERT_FALSE(fp_live(s_at[1200]));
    TEST_ASSERT_FALSE(fp_live(s_at[65600]));
    /* re-enter the same depths: the old pointers stay dead */
    for (int d = 1200; d < 3000; d++) saved[d] = iron_stack_enter();
    TEST_ASSERT_FALSE(fp_live(s_at[1200]));
    TEST_ASSERT_FALSE(fp_live(s_at[2999]));
    for (int d = 2999; d >= 0; d--) iron_stack_leave(saved[d]);
    TEST_ASSERT_FALSE(fp_live(s_at[0]));
    free(saved);
}

/* Threads: a pointer into a thread's scope, read by another thread. */
typedef struct {
    Iron_FatPtr  ptr;          /* taken by the worker */
    Iron_FatPtr  check;        /* checked by the worker */
    bool         live;
    bool         check_live;
} ThreadCase;

static void *worker_take_and_exit(void *arg) {
    ThreadCase *c = (ThreadCase *)arg;
    static int cell;
    uint64_t s = iron_stack_enter();
    c->ptr = (Iron_FatPtr){ &cell, iron_stack_gen };
    c->live = fp_live(c->ptr);
    iron_stack_leave(s);
    s = iron_stack_enter();                      /* a scope left open at exit */
    c->ptr = (Iron_FatPtr){ &cell, iron_stack_gen };
    (void)s;
    return NULL;
}

static void *worker_check(void *arg) {
    ThreadCase *c = (ThreadCase *)arg;
    c->check_live = fp_live(c->check);
    return NULL;
}

void test_stack_cross_thread(void) {
    ThreadCase c;
    memset(&c, 0, sizeof c);
    iron_thread_t t;
    TEST_ASSERT_EQUAL_INT(0, iron_thread_create(&t, worker_take_and_exit, &c));
    iron_thread_join(t);
    TEST_ASSERT_TRUE(c.live);
    TEST_ASSERT_FALSE(fp_live(c.ptr));               /* its thread has ended */

    /* A later thread that takes the same number does not revive it. */
    ThreadCase c2;
    memset(&c2, 0, sizeof c2);
    TEST_ASSERT_EQUAL_INT(0, iron_thread_create(&t, worker_take_and_exit, &c2));
    iron_thread_join(t);
    TEST_ASSERT_FALSE(fp_live(c.ptr));
    TEST_ASSERT_FALSE(fp_live(c2.ptr));

    /* A pointer into this thread's open scope, checked on another thread. */
    int local = 3;
    uint64_t s = iron_stack_enter();
    ThreadCase c3;
    memset(&c3, 0, sizeof c3);
    c3.check = (Iron_FatPtr){ &local, iron_stack_gen };
    TEST_ASSERT_EQUAL_INT(0, iron_thread_create(&t, worker_check, &c3));
    iron_thread_join(t);
    TEST_ASSERT_TRUE(c3.check_live);
    iron_stack_leave(s);
    c3.check_live = true;
    TEST_ASSERT_EQUAL_INT(0, iron_thread_create(&t, worker_check, &c3));
    iron_thread_join(t);
    TEST_ASSERT_FALSE(c3.check_live);                /* the scope has ended */
}

void test_list_pins(void) {
    int buf[4] = {0};
    TEST_ASSERT_FALSE(iron_list_is_pinned(buf));
    uint64_t g1 = iron_list_pin(buf);
    uint64_t g2 = iron_list_pin(buf);                /* a nested borrow */
    TEST_ASSERT_TRUE(iron_list_is_pinned(buf));
    TEST_ASSERT_TRUE(iron_gen_live(g1) && iron_gen_live(g2));
    iron_list_unpin(buf, g2);
    TEST_ASSERT_TRUE(iron_list_is_pinned(buf));
    TEST_ASSERT_FALSE(iron_gen_live(g2));
    iron_list_unpin(buf, g1);
    TEST_ASSERT_FALSE(iron_list_is_pinned(buf));
    TEST_ASSERT_FALSE(iron_gen_live(g1));
    /* The pin of an element a call has where it is, is a pin of the list,
     * and is told from the others of the same list (#2884, #3153): a
     * reverse asks whether that element goes elsewhere. */
    iron_list_iter_pin(buf);
    TEST_ASSERT_FALSE(iron_list_row_moves(buf, 3, true));
    uint64_t r1 = iron_list_row_pin(buf, 1);
    TEST_ASSERT_TRUE(iron_gen_live(r1));
    TEST_ASSERT_FALSE(iron_list_row_moves(buf, 3, true));       /* the middle one */
    TEST_ASSERT_TRUE(iron_list_row_moves(buf, 4, true));        /* no longer, after a push */
    TEST_ASSERT_TRUE(iron_list_row_moves(buf, 3, false));       /* a sort may move it */
    TEST_ASSERT_FALSE(iron_list_row_moves(buf, 1, false));
    static const size_t kept[3] = { 2, 1, 0 }, moved[3] = { 1, 2, 0 };
    TEST_ASSERT_FALSE(iron_list_row_leaves(buf, 3, kept));      /* a sort_by knows its order */
    TEST_ASSERT_TRUE(iron_list_row_leaves(buf, 3, moved));
    TEST_ASSERT_FALSE(iron_list_row_leaves(&kept, 3, moved));
    iron_list_row_hold(buf, 0);
    iron_list_row_hold(buf, 0);
    TEST_ASSERT_TRUE(iron_list_row_moves(buf, 3, true));
    iron_list_row_unhold(buf, 0);
    iron_list_row_unpin(buf, r1, 1);
    TEST_ASSERT_FALSE(iron_gen_live(r1));
    TEST_ASSERT_TRUE(iron_list_row_moves(buf, 3, true));
    iron_list_row_unhold(buf, 0);
    TEST_ASSERT_FALSE(iron_list_row_moves(buf, 3, false));
    TEST_ASSERT_TRUE(iron_list_is_pinned(buf));
    iron_list_iter_unpin(buf);
    TEST_ASSERT_FALSE(iron_list_is_pinned(buf));
    iron_list_row_hold(buf, 2);
    TEST_ASSERT_TRUE(iron_list_is_pinned(buf));
    iron_list_row_unhold(buf, 2);
    TEST_ASSERT_FALSE(iron_list_is_pinned(buf));
    uint64_t g3 = iron_list_pin(NULL);               /* a stack array: no pin, a generation */
    TEST_ASSERT_TRUE(iron_gen_live(g3));
    iron_list_unpin(NULL, g3);
    TEST_ASSERT_FALSE(iron_gen_live(g3));
}

/* A thread that uses up the 2^35 scope ids of its thread number takes a
 * fresh number: scopes opened before stay live under the old one, a scope
 * that ended is never matched by a later scope at the same depth, and the
 * used-up number is not given out again. */
void test_stack_ids_never_repeat(void) {
    uint64_t s0 = iron_stack_enter();              /* keeps the thread attached */
    uint64_t g0 = iron_stack_gen;
    uint32_t old_no = iron_stack_thread_no();
    TEST_ASSERT_TRUE(old_no != 0);

    /* The last ids of this number. */
    iron_stk.next_id = IRON_STACK_ID_MASK - 2;
    uint64_t s1 = iron_stack_enter();
    uint64_t g1 = iron_stack_gen;                  /* id MASK-1, stays open */
    uint64_t s2 = iron_stack_enter();
    uint64_t g2 = iron_stack_gen;                  /* id MASK, the last one */
    iron_stack_leave(s2);
    TEST_ASSERT_FALSE(iron_stack_gen_live(g2));
    TEST_ASSERT_EQUAL_UINT32(old_no, iron_stack_thread_no());

    /* The next scope needs a new number; it sits at g2's depth. */
    uint64_t s3 = iron_stack_enter();
    uint64_t g3 = iron_stack_gen;
    uint32_t new_no = iron_stack_thread_no();
    TEST_ASSERT_TRUE(new_no != old_no);
    TEST_ASSERT_TRUE(iron_stack_gen_live(g3));
    TEST_ASSERT_FALSE(iron_stack_gen_live(g2));    /* same depth, ended */
    TEST_ASSERT_TRUE(iron_stack_gen_live(g1));     /* opened under the old number */
    TEST_ASSERT_TRUE(iron_stack_gen_live(g0));

    /* Every id the old number could give at this depth is gone: no later
     * scope of the new number has g2's key, whatever its id. */
    iron_stack_leave(s3);
    for (int i = 0; i < 1000; i++) {
        uint64_t s = iron_stack_enter();
        TEST_ASSERT_TRUE((iron_stack_gen & IRON_STACK_KEY_MASK) != (g2 & IRON_STACK_KEY_MASK));
        TEST_ASSERT_FALSE(iron_stack_gen_live(g2));
        TEST_ASSERT_FALSE(iron_stack_gen_live(g3));
        iron_stack_leave(s);
    }
    iron_stack_leave(s1);
    TEST_ASSERT_FALSE(iron_stack_gen_live(g1));
    TEST_ASSERT_TRUE(iron_stack_gen_live(g0));
    iron_stack_leave(s0);
    TEST_ASSERT_FALSE(iron_stack_gen_live(g0));

    /* After the thread lets go of its numbers, the used-up one is retired:
     * a new attach never gets it back. */
    iron_stack_thread_exit();
    for (int i = 0; i < 8; i++) {
        uint64_t s = iron_stack_enter();
        TEST_ASSERT_TRUE(iron_stack_thread_no() != old_no);
        TEST_ASSERT_FALSE(iron_stack_gen_live(g1));
        TEST_ASSERT_FALSE(iron_stack_gen_live(g2));
        iron_stack_leave(s);
        iron_stack_thread_exit();
    }
}

/* Payload generations of interface values (#2105): one per place and
 * owner, live while the owner is and the place was not written. */
void test_payload_gen_replaced_and_owner(void) {
    char bytes[80];
    char *place = bytes + 8;   /* with eight bytes before it to write */
    uint64_t owner = iron_gen_new(false);
    uint64_t g = iron_payload_gen(place, owner);
    TEST_ASSERT_TRUE(g != owner && iron_gen_live(g));
    TEST_ASSERT_EQUAL_UINT64(g, iron_payload_gen(place, owner));     /* the same one until it ends */
    /* a write next to the place leaves it alone, a write of it ends it */
    iron_payload_replaced(place + 1, 63);
    iron_payload_replaced(place - 8, 8);
    TEST_ASSERT_TRUE(iron_gen_live(g));
    iron_payload_replaced(place, 16);
    TEST_ASSERT_FALSE(iron_gen_live(g));
    uint64_t g2 = iron_payload_gen(place, owner);
    TEST_ASSERT_TRUE(g2 != g && iron_gen_live(g2));
    /* a second owner of the same address has its own; a write ends both */
    uint64_t other = iron_gen_new(false);
    uint64_t g3 = iron_payload_gen(place, other);
    TEST_ASSERT_TRUE(g3 != g2 && iron_gen_live(g3));
    /* the end of the owner ends what it owns and nothing else */
    TEST_ASSERT_TRUE(iron_gen_end(owner));
    TEST_ASSERT_FALSE(iron_gen_live(g2));
    TEST_ASSERT_TRUE(iron_gen_live(g3));
    /* an owner that ended is returned as it is: the pointer is as dead */
    TEST_ASSERT_EQUAL_UINT64(owner, iron_payload_gen(place, owner));
    iron_payload_replaced(place, 1);
    TEST_ASSERT_FALSE(iron_gen_live(g3));
    TEST_ASSERT_TRUE(iron_gen_end(other));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_payload_gen_count));
}

/* A write of many bytes finds every place inside it, in a table that grew,
 * and a generation that is itself an owner takes what it owns with it. */
void test_payload_gen_ranges_and_chains(void) {
    enum { N = 3000 };
    static char block[N * 24];
    static uint64_t gens[N];
    uint64_t owner = iron_gen_new(false);
    for (int i = 0; i < N; i++) gens[i] = iron_payload_gen(block + i * 24, owner);
    TEST_ASSERT_EQUAL_UINT64(N, atomic_load(&iron_payload_gen_count));
    iron_payload_replaced(block + 10 * 24, 5 * 24);                  /* places 10..14 */
    for (int i = 0; i < 20; i++)
        TEST_ASSERT_EQUAL_INT(i < 10 || i > 14, iron_gen_live(gens[i]));
    iron_payload_replaced(block + 100 * 24 + 1, 24);                 /* starts inside 100: only 101 */
    TEST_ASSERT_TRUE(iron_gen_live(gens[100]));
    TEST_ASSERT_FALSE(iron_gen_live(gens[101]));
    TEST_ASSERT_TRUE(iron_gen_live(gens[102]));
    /* a place inside the payload of another: owned by its generation */
    char inner[8];
    uint64_t chained = iron_payload_gen(inner, gens[200]);
    uint64_t deeper = iron_payload_gen(inner + 4, chained);
    TEST_ASSERT_TRUE(iron_gen_live(chained) && iron_gen_live(deeper));
    iron_payload_replaced(block + 200 * 24, 1);
    TEST_ASSERT_FALSE(iron_gen_live(gens[200]));
    TEST_ASSERT_FALSE(iron_gen_live(chained));
    TEST_ASSERT_FALSE(iron_gen_live(deeper));
    /* the whole block, more 64-byte blocks than the table has buckets */
    iron_payload_replaced(block, sizeof(block));
    for (int i = 0; i < N; i++) TEST_ASSERT_FALSE(iron_gen_live(gens[i]));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_payload_gen_count));
    TEST_ASSERT_TRUE(iron_gen_end(owner));
}

/* A place in a scope: its payload generation ends with the scope, at every
 * depth, and leaving deeper scopes that own none looks nothing up. */
void test_payload_gen_scopes(void) {
    char place[4][16];
    uint64_t glob = iron_payload_gen(place[3], IRON_STACK_GEN_INIT);  /* a global */
    uint64_t s0 = iron_stack_enter();
    uint64_t g0 = iron_payload_gen(place[0], iron_stack_gen);
    uint64_t s1 = iron_stack_enter();
    uint64_t g1 = iron_payload_gen(place[1], iron_stack_gen);
    uint64_t outer_seen_inside = iron_payload_gen(place[0], iron_stack_gen);
    TEST_ASSERT_TRUE(outer_seen_inside != g0);          /* another owner: the inner scope */
    uint64_t s2 = iron_stack_enter();                   /* owns none */
    iron_stack_leave(s2);
    TEST_ASSERT_TRUE(iron_gen_live(g0) && iron_gen_live(g1));
    iron_stack_leave(s1);
    TEST_ASSERT_FALSE(iron_gen_live(g1));
    TEST_ASSERT_FALSE(iron_gen_live(outer_seen_inside));
    TEST_ASSERT_TRUE(iron_gen_live(g0));
    /* the same depth again: a new scope, a new generation, the old one dead */
    s1 = iron_stack_enter();
    uint64_t g1b = iron_payload_gen(place[1], iron_stack_gen);
    TEST_ASSERT_TRUE(g1b != g1 && iron_gen_live(g1b));
    iron_stack_leave(s1);
    TEST_ASSERT_FALSE(iron_gen_live(g1b));
    iron_stack_leave(s0);
    TEST_ASSERT_FALSE(iron_gen_live(g0));
    TEST_ASSERT_TRUE(iron_gen_live(glob));              /* static storage never ends */
    iron_payload_replaced(place[3], 1);
    TEST_ASSERT_FALSE(iron_gen_live(glob));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_payload_gen_count));

    /* past the 1024 inline depths and past the saturated depth field */
    const int depth = 66000;
    uint64_t *saved = (uint64_t *)malloc(sizeof(uint64_t) * depth);
    uint64_t *gens = (uint64_t *)malloc(sizeof(uint64_t) * depth);
    TEST_ASSERT_NOT_NULL(saved);
    TEST_ASSERT_NOT_NULL(gens);
    static char deep[66000];
    for (int d = 0; d < depth; d++) {
        saved[d] = iron_stack_enter();
        gens[d] = (d % 500 == 0 || d > 65990) ? iron_payload_gen(deep + d, iron_stack_gen) : 0;
    }
    TEST_ASSERT_TRUE(iron_gen_live(gens[0]) && iron_gen_live(gens[1500]) && iron_gen_live(gens[65995]));
    for (int d = depth - 1; d >= 1500; d--) {
        iron_stack_leave(saved[d]);
        if (gens[d]) TEST_ASSERT_FALSE(iron_gen_live(gens[d]));
    }
    TEST_ASSERT_TRUE(iron_gen_live(gens[1000]));
    for (int d = 1499; d >= 0; d--) iron_stack_leave(saved[d]);
    TEST_ASSERT_FALSE(iron_gen_live(gens[1000]));
    TEST_ASSERT_FALSE(iron_gen_live(gens[0]));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_payload_gen_count));
    free(saved);
    free(gens);
}

/* A payload generation asked for on another thread for a place in this
 * thread's scope ends when this thread leaves the scope. */
typedef struct { const void *place; uint64_t owner, gen; } PayloadCase;

static void *worker_payload(void *arg) {
    PayloadCase *c = (PayloadCase *)arg;
    c->gen = iron_payload_gen(c->place, c->owner);
    return NULL;
}

void test_payload_gen_cross_thread(void) {
    char place[8];
    uint64_t s = iron_stack_enter();
    PayloadCase c = { place, iron_stack_gen, 0 };
    iron_thread_t t;
    TEST_ASSERT_EQUAL_INT(0, iron_thread_create(&t, worker_payload, &c));
    iron_thread_join(t);
    TEST_ASSERT_TRUE(c.gen != c.owner && iron_gen_live(c.gen));
    iron_stack_leave(s);
    TEST_ASSERT_FALSE(iron_gen_live(c.gen));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_payload_gen_count));
}

/* A receiver pin is found by a write of the bytes it lies in. */
void test_recv_pin_in_range(void) {
    char obj[48];
    iron_recv_pin(obj + 16);
    TEST_ASSERT_TRUE(iron_recv_pinned_in(obj, sizeof(obj)));
    TEST_ASSERT_TRUE(iron_recv_pinned_in(obj + 16, 1));
    TEST_ASSERT_FALSE(iron_recv_pinned_in(obj, 16));
    TEST_ASSERT_FALSE(iron_recv_pinned_in(obj + 17, 31));
    iron_recv_unpin(obj + 16);
    TEST_ASSERT_FALSE(iron_recv_pinned_in(obj, sizeof(obj)));
}

/* An element of a list of interface values lent by position is pinned at
 * its slot, where the first field of the object is too (#2316): the pin of
 * a row is found by what moves or replaces the row, and not by a write to a
 * place inside the object. */
void test_recv_pin_row_kind(void) {
    char slot[48];
    iron_recv_pin_at(slot, 1);
    TEST_ASSERT_TRUE(iron_recv_row_is_pinned(slot));
    TEST_ASSERT_TRUE(iron_recv_row_pinned(slot, sizeof(slot)));
    TEST_ASSERT_FALSE(iron_recv_row_pinned(slot + 8, 40));           /* not the row */
    TEST_ASSERT_FALSE(iron_recv_is_pinned(slot));                    /* the first field, written */
    TEST_ASSERT_FALSE(iron_recv_pinned_in(slot, 16));
    TEST_ASSERT_FALSE(iron_recv_pinned_in(slot, sizeof(slot)));
    /* a method running on an interface value kept in the row stops the
     * move of the row as well, wherever the value is in it */
    iron_recv_pin_at(slot + 16, 0);
    TEST_ASSERT_TRUE(iron_recv_is_pinned(slot + 16));
    TEST_ASSERT_FALSE(iron_recv_row_is_pinned(slot + 16));
    iron_recv_unpin_at(slot, 1);
    TEST_ASSERT_FALSE(iron_recv_row_is_pinned(slot));
    TEST_ASSERT_TRUE(iron_recv_row_pinned(slot, sizeof(slot)));
    TEST_ASSERT_FALSE(iron_recv_row_pinned(slot, 16));
    iron_recv_unpin_at(slot + 16, 0);
    TEST_ASSERT_FALSE(iron_recv_row_pinned(slot, sizeof(slot)));
    /* the two kinds at one address are counted apart */
    iron_recv_pin_at(slot, 1);
    iron_recv_pin(slot);
    iron_recv_unpin_at(slot, 1);
    TEST_ASSERT_FALSE(iron_recv_row_is_pinned(slot));
    TEST_ASSERT_TRUE(iron_recv_is_pinned(slot));
    iron_recv_unpin(slot);
    TEST_ASSERT_FALSE(iron_recv_is_pinned(slot));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_list_pin_count));
}

/* An interface value a call is using as one of its implementors (#2849) is
 * found by every check that finds a receiver a method is running on: at
 * its address, in the bytes of what it lies in, in a row that is moved.
 * The check says which of the two it found, for the text of the panic, and
 * the two kinds at one address are counted apart. */
void test_narrow_pin_kind(void) {
    char obj[48];
    iron_narrow_pin(obj + 16, true);
    TEST_ASSERT_TRUE(iron_recv_is_pinned(obj + 16));
    TEST_ASSERT_TRUE(iron_recv_pinned_was_narrowed());
    TEST_ASSERT_TRUE(iron_recv_pinned_in(obj, sizeof(obj)));
    TEST_ASSERT_TRUE(iron_recv_row_pinned(obj, sizeof(obj)));
    TEST_ASSERT_FALSE(iron_recv_is_pinned(obj));
    TEST_ASSERT_FALSE(iron_recv_pinned_in(obj, 16));                 /* before it */
    TEST_ASSERT_FALSE(iron_recv_pinned_in(obj + 17, 31));            /* inside the implementor */
    TEST_ASSERT_FALSE(iron_recv_row_is_pinned(obj + 16));
    /* a call under a call on the same value */
    iron_narrow_pin(obj + 16, true);
    iron_narrow_unpin(obj + 16);
    TEST_ASSERT_TRUE(iron_recv_is_pinned(obj + 16));
    /* a method running on the same value through the interface */
    iron_recv_pin(obj + 16);
    iron_narrow_unpin(obj + 16);
    TEST_ASSERT_TRUE(iron_recv_is_pinned(obj + 16));
    TEST_ASSERT_FALSE(iron_recv_pinned_was_narrowed());
    iron_recv_unpin(obj + 16);
    TEST_ASSERT_FALSE(iron_recv_is_pinned(obj + 16));
    TEST_ASSERT_FALSE(iron_recv_pinned_in(obj, sizeof(obj)));
    /* a reverse moves every element but the middle one of an odd number */
    iron_narrow_pin(obj + 16, true);
    TEST_ASSERT_FALSE(iron_recv_pinned_reversed(obj, 3, 16));
    TEST_ASSERT_TRUE(iron_recv_pinned_reversed(obj, 2, 24));
    TEST_ASSERT_TRUE(iron_recv_pinned_reversed(obj, 6, 8));
    TEST_ASSERT_TRUE(iron_recv_pinned_reversed(obj + 16, 2, 16));
    TEST_ASSERT_FALSE(iron_recv_pinned_reversed(obj, 1, 48));
    TEST_ASSERT_FALSE(iron_recv_pinned_reversed(obj, 0, 16));
    iron_narrow_unpin(obj + 16);
    iron_narrow_pin(NULL, true);
    iron_narrow_unpin(NULL);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_list_pin_count));
}

/* A reverse or a sort of an array of fixed size finds the element a call
 * has where it is (#3153), and what is pinned inside one. */
void test_array_reorder_finds_pinned_element(void) {
    struct { char pad[8]; uint32_t len; int64_t data[3]; } a = { {0}, 3, {0} };
    struct { uint32_t len; int64_t data[3]; } other = { 3, {0} };
    const size_t size = sizeof(a.data[0]);
    TEST_ASSERT_FALSE(iron_elems_reordered_hit(&a.len, a.data, size, false));
    iron_bvec_pin(&a.len, 0);
    TEST_ASSERT_TRUE(iron_elems_reordered_hit(&a.len, a.data, size, true));
    TEST_ASSERT_TRUE(iron_elems_reordered_hit(&a.len, a.data, size, false));
    a.len = 1;
    TEST_ASSERT_FALSE(iron_elems_reordered_hit(&a.len, a.data, size, false));
    a.len = 3;
    TEST_ASSERT_FALSE(iron_elems_reordered_hit(&other.len, other.data, size, false));      /* another array */
    iron_opt_unpin(&a.len);
    /* the middle one of an odd number stays under a reverse */
    iron_bvec_pin(&a.len, 1);
    TEST_ASSERT_FALSE(iron_elems_reordered_hit(&a.len, a.data, size, true));
    TEST_ASSERT_TRUE(iron_elems_reordered_hit(&a.len, a.data, size, false));
    iron_bvec_pin(&a.len, 2);
    TEST_ASSERT_TRUE(iron_elems_reordered_hit(&a.len, a.data, size, true));
    iron_opt_unpin(&a.len);
    iron_opt_unpin(&a.len);
    /* a vector inside an element, by the address of its own length */
    iron_bvec_pin(&a.data[2], 0);
    TEST_ASSERT_TRUE(iron_elems_reordered_hit(&a.len, a.data, size, true));
    iron_opt_unpin(&a.data[2]);
    iron_bvec_pin(&a.data[1], 0);
    TEST_ASSERT_FALSE(iron_elems_reordered_hit(&a.len, a.data, size, true));
    TEST_ASSERT_TRUE(iron_elems_reordered_hit(&a.len, a.data, size, false));
    iron_opt_unpin(&a.data[1]);
    /* other threads are told of the pins, and it is found by them and by
     * the thread that made it, until its call lets it go */
    iron_bvec_pin(&a.len, 0);
    iron_elem_pins_share();
    TEST_ASSERT_TRUE(iron_elems_reordered_hit(&a.len, a.data, size, true));
    uint32_t mine = iron_opt_pin_count;
    atomic_store(&iron_opt_pins->count, 0);     /* what another thread sees */
    TEST_ASSERT_TRUE(iron_elems_reordered_hit(&a.len, a.data, size, true));
    atomic_store(&iron_opt_pins->count, mine);
    iron_opt_unpin(&a.len);
    TEST_ASSERT_FALSE(iron_elems_reordered_hit(&a.len, a.data, size, false));
    TEST_ASSERT_EQUAL_UINT32(0, iron_opt_pin_count);
}

/* The payload generation of a row (#2316) ends where the row is replaced
 * or moved, and a write to the first field of the object leaves it. */
void test_payload_gen_row_kind(void) {
    char slot[48];
    uint64_t owner = iron_gen_new(false);
    uint64_t row = iron_payload_gen_at(slot, owner, 1);
    TEST_ASSERT_TRUE(row != owner && iron_gen_live(row));
    TEST_ASSERT_EQUAL_UINT64(row, iron_payload_gen_at(slot, owner, 1));
    /* the first field keeps an interface value of its own */
    uint64_t field = iron_payload_gen(slot, owner);
    TEST_ASSERT_TRUE(field != row && iron_gen_live(field));
    iron_payload_replaced(slot, 16);                                 /* the field is written */
    TEST_ASSERT_FALSE(iron_gen_live(field));
    TEST_ASSERT_TRUE(iron_gen_live(row));
    iron_payload_replaced(slot, sizeof(slot));                       /* every field is */
    TEST_ASSERT_TRUE(iron_gen_live(row));
    field = iron_payload_gen(slot + 16, owner);
    iron_payload_row_replaced_slow(slot + 16, 32);                   /* not a row: what is inside ends */
    TEST_ASSERT_FALSE(iron_gen_live(field));
    TEST_ASSERT_TRUE(iron_gen_live(row));
    field = iron_payload_gen(slot + 16, owner);
    iron_payload_row_replaced_slow(slot, sizeof(slot));              /* the row is replaced */
    TEST_ASSERT_FALSE(iron_gen_live(row));
    TEST_ASSERT_FALSE(iron_gen_live(field));
    /* the end of the owner ends a row like any other */
    row = iron_payload_gen_at(slot, owner, 1);
    TEST_ASSERT_TRUE(iron_gen_end(owner));
    TEST_ASSERT_FALSE(iron_gen_live(row));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_payload_gen_count));
}

/* The generation of a pointer to an element of a bounded vector (#2848):
 * live while the element has kept its slot. */
void test_bvec_elem_gen(void) {
    struct Inner { uint32_t len; int64_t data[2]; };
    struct { uint32_t len; struct Inner data[4]; } v;
    memset(&v, 0, sizeof(v));
    v.len = 3;
    v.data[1].len = 2;
    uint64_t owner = iron_gen_new(false);
    uint64_t g1 = iron_bvec_elem_gen(&v.len, &v.data[1], 1, owner);
    TEST_ASSERT_TRUE(g1 != owner && iron_gen_live(g1));
    TEST_ASSERT_EQUAL_UINT64(g1, iron_bvec_elem_gen(&v.len, &v.data[1], 1, owner));
    /* no element at the index: nothing is kept */
    TEST_ASSERT_EQUAL_UINT64(owner, iron_bvec_elem_gen(&v.len, &v.data[3], 3, owner));
    /* the element written where it is, with an interface value or not */
    iron_payload_replaced(&v.data[1], sizeof(v.data[1]));
    IRON_PLACE_WRITTEN(&v.data[1], sizeof(v.data[1]));
    TEST_ASSERT_TRUE(iron_gen_live(g1));
    /* an element of the vector kept in the element: owned by the element */
    uint64_t in = iron_bvec_elem_gen(&v.data[1].len, &v.data[1].data[1], 1, g1);
    TEST_ASSERT_TRUE(in != g1 && iron_gen_live(in));
    v.data[1].len = 1;                                               /* a shorter one written over it */
    IRON_PLACE_WRITTEN(&v.data[1], sizeof(v.data[1]));
    TEST_ASSERT_FALSE(iron_gen_live(in));
    TEST_ASSERT_TRUE(iron_gen_live(g1));
    /* the vector written with one at least as long */
    IRON_PLACE_WRITTEN(&v, sizeof(v));
    TEST_ASSERT_TRUE(iron_gen_live(g1));
    /* the last slot given up: the one before it stays */
    uint64_t g2 = iron_bvec_elem_gen(&v.len, &v.data[2], 2, owner);
    IRON_BVEC_ELEMS_LEFT(&v.data[2], sizeof(v.data[2]));
    v.len = 2;
    TEST_ASSERT_FALSE(iron_gen_live(g2));
    TEST_ASSERT_TRUE(iron_gen_live(g1));
    /* the vector written with a shorter one */
    v.len = 1;
    IRON_PLACE_WRITTEN(&v, sizeof(v));
    TEST_ASSERT_FALSE(iron_gen_live(g1));
    /* an element in the slot again: another generation */
    v.len = 2;
    v.data[1].len = 2;
    uint64_t g3 = iron_bvec_elem_gen(&v.len, &v.data[1], 1, owner);
    TEST_ASSERT_TRUE(g3 != g1 && iron_gen_live(g3));
    /* the slot given up: what was made into the element ends with it */
    in = iron_bvec_elem_gen(&v.data[1].len, &v.data[1].data[0], 0, g3);
    IRON_BVEC_ELEMS_LEFT(&v.data[1], sizeof(v.data[1]));
    v.len = 1;
    TEST_ASSERT_FALSE(iron_gen_live(g3));
    TEST_ASSERT_FALSE(iron_gen_live(in));
    /* the end of the storage */
    uint64_t g0 = iron_bvec_elem_gen(&v.len, &v.data[0], 0, owner);
    TEST_ASSERT_TRUE(iron_gen_end(owner));
    TEST_ASSERT_FALSE(iron_gen_live(g0));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_payload_gen_count));
}

/* A reverse of a bounded vector or of an array of fixed size ends the
 * pointers to the elements that change places and to what lies in them,
 * and leaves those to the middle one of an odd number (#3160). */
void test_bvec_elems_reversed(void) {
    struct Inner { uint32_t len; int64_t data[2]; };
    struct { uint32_t len; struct Inner data[4]; } v;
    memset(&v, 0, sizeof(v));
    const size_t size = sizeof(v.data[0]);
    uint64_t owner = iron_gen_new(false);
    for (uint32_t count = 1; count <= 4; count++) {
        uint64_t g[4], in[4];
        v.len = count;
        for (uint32_t i = 0; i < count; i++) {
            v.data[i].len = 2;
            g[i] = iron_bvec_elem_gen(&v.len, &v.data[i], i, owner);
            in[i] = iron_bvec_elem_gen(&v.data[i].len, &v.data[i].data[1], 1, g[i]);
        }
        IRON_BVEC_ELEMS_REVERSED(v.data, (size_t)v.len, size);
        for (uint32_t i = 0; i < count; i++) {
            bool stays = i == count - 1 - i;
            TEST_ASSERT_EQUAL(stays, iron_gen_live(g[i]));
            TEST_ASSERT_EQUAL(stays, iron_gen_live(in[i]));
        }
        IRON_BVEC_ELEMS_LEFT(v.data, sizeof(v.data));
    }
    IRON_BVEC_ELEMS_REVERSED(v.data, (size_t)0, size);
    TEST_ASSERT_TRUE(iron_gen_live(owner));
    TEST_ASSERT_TRUE(iron_gen_end(owner));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_payload_gen_count));
}

/* The generation of a pointer into the value of an optional (#2995): live
 * while the place has held a value all along. */
void test_opt_value_gen(void) {
    struct Opt { int64_t value; bool has_value; };
    struct { int64_t before; struct Opt o; struct { uint32_t len; struct Opt data[2]; } v; } s;
    memset(&s, 0, sizeof(s));
    uint64_t owner = iron_gen_new(false);
    /* no value: a generation no check accepts */
    TEST_ASSERT_EQUAL_UINT64(0, iron_opt_value_gen(&s.o.has_value, owner));
    s.o.has_value = true;
    uint64_t g = iron_opt_value_gen(&s.o.has_value, owner);
    TEST_ASSERT_TRUE(g != owner && iron_gen_live(g));
    TEST_ASSERT_EQUAL_UINT64(g, iron_opt_value_gen(&s.o.has_value, owner));
    /* another value, a write beside it, an interface value in the bytes */
    IRON_PLACE_WRITTEN(&s.o, sizeof(s.o));
    IRON_PLACE_WRITTEN(&s.before, sizeof(s.before));
    iron_payload_replaced(&s.o, sizeof(s.o));
    TEST_ASSERT_TRUE(iron_gen_live(g));
    /* left null, then given a value again: another generation */
    s.o.has_value = false;
    IRON_PLACE_WRITTEN(&s, sizeof(s));
    TEST_ASSERT_FALSE(iron_gen_live(g));
    s.o.has_value = true;
    uint64_t g2 = iron_opt_value_gen(&s.o.has_value, owner);
    TEST_ASSERT_TRUE(g2 != g && iron_gen_live(g2));
    /* in a slot of a bounded vector that is given up */
    s.v.len = 2;
    s.v.data[1].has_value = true;
    uint64_t e = iron_opt_value_gen(&s.v.data[1].has_value, owner);
    IRON_BVEC_ELEMS_LEFT(&s.v.data[1], sizeof(s.v.data[1]));
    TEST_ASSERT_FALSE(iron_gen_live(e));
    TEST_ASSERT_TRUE(iron_gen_live(g2));
    /* the end of the storage */
    TEST_ASSERT_TRUE(iron_gen_end(owner));
    TEST_ASSERT_FALSE(iron_gen_live(g2));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_payload_gen_count));
}

int main(void) {
    iron_runtime_init(0, NULL);
    UNITY_BEGIN();
    RUN_TEST(test_gen_end_and_reuse);
    RUN_TEST(test_heap_interior_pointer);
    RUN_TEST(test_rc_field_pointer);
    RUN_TEST(test_arena_restore_never_revives);
    RUN_TEST(test_arena_save_without_allocation_shares_segment);
    RUN_TEST(test_stack_deep_scopes);
    RUN_TEST(test_stack_cross_thread);
    RUN_TEST(test_list_pins);
    RUN_TEST(test_stack_ids_never_repeat);
    RUN_TEST(test_payload_gen_replaced_and_owner);
    RUN_TEST(test_payload_gen_ranges_and_chains);
    RUN_TEST(test_payload_gen_scopes);
    RUN_TEST(test_payload_gen_cross_thread);
    RUN_TEST(test_recv_pin_in_range);
    RUN_TEST(test_recv_pin_row_kind);
    RUN_TEST(test_narrow_pin_kind);
    RUN_TEST(test_payload_gen_row_kind);
    RUN_TEST(test_array_reorder_finds_pinned_element);
    RUN_TEST(test_bvec_elem_gen);
    RUN_TEST(test_bvec_elems_reversed);
    RUN_TEST(test_opt_value_gen);
    return UNITY_END();
}
