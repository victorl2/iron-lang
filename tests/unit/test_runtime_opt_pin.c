/* test_runtime_opt_pin.c: the pins of a thread on the places its calls are
 * using where they are: the flag of an optional (#2336) and the length of
 * a bounded vector with the index of an element (#2483).
 *
 * Generated code relies on each property: an entry of a vector is gone
 * exactly when the length is at or below its index, an entry of an
 * optional when its flag is clear; the check names the newest entry that
 * is gone; a pin is let go by its address, the newest entry with that
 * address first, also when it is not the last one; a nest of calls deeper
 * than the entries kept in place moves on to the heap and comes back. An
 * operation that takes elements out of a vector or shifts them finds the
 * pins of exactly the elements that leave their slot (#3000), of every thread
 * and whenever they were taken (#4377). Who frees a `Box` marks the
 * pins in its cell, of every thread and whenever they were taken, and nothing
 * is read at a marked one (#4373). */
#include "unity.h"
#include "runtime/iron_runtime.h"
#include "runtime/iron_spin.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

void setUp(void) {}
void tearDown(void) {}

typedef struct { uint32_t len; int64_t data[4]; } Vec;
typedef struct { bool has_value; int64_t value; } Opt;

void test_element_is_gone_when_the_length_reaches_its_index(void) {
    Vec v = { 3, { 1, 2, 3, 0 } };
    TEST_ASSERT_EQUAL_UINT32(0, iron_opt_pin_count);
    iron_bvec_pin(&v.len, 1);
    TEST_ASSERT_EQUAL_UINT32(1, iron_opt_pin_count);
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    v.len = 2;                                   /* a later element left */
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    v.len = 4;                                   /* the vector grew */
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    v.len = 1;                                   /* the element left */
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    TEST_ASSERT_TRUE(iron_opt_pinned_was_element());
    v.len = 0;
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    v.len = 2;
    iron_opt_unpin(&v.len);
    TEST_ASSERT_EQUAL_UINT32(0, iron_opt_pin_count);
    v.len = 0;                                   /* nothing is pinned */
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
}

void test_first_element_and_last_element(void) {
    Vec v = { 4, { 1, 2, 3, 4 } };
    iron_bvec_pin(&v.len, 0);
    v.len = 1;
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    v.len = 0;
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    iron_opt_unpin(&v.len);
    v.len = 4;
    iron_bvec_pin(&v.len, 3);
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    v.len = 3;
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    iron_opt_unpin(&v.len);
    TEST_ASSERT_EQUAL_UINT32(0, iron_opt_pin_count);
}

void test_the_newest_entry_that_is_gone_is_named(void) {
    /* A vector in the value of an optional: the call pins the element,
     * then the optional. One write leaves both gone. */
    struct { bool has_value; Vec v; } o = { true, { 3, { 1, 2, 3, 0 } } };
    iron_bvec_pin(&o.v.len, 2);
    iron_opt_pin(&o.has_value);
    TEST_ASSERT_EQUAL_UINT32(2, iron_opt_pin_count);
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    memset(&o, 0, sizeof(o));
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    TEST_ASSERT_FALSE(iron_opt_pinned_was_element());
    o.has_value = true;                          /* the optional holds a value again */
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    TEST_ASSERT_TRUE(iron_opt_pinned_was_element());
    o.v.len = 3;
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    iron_opt_unpin(&o.has_value);
    iron_opt_unpin(&o.v.len);
    TEST_ASSERT_EQUAL_UINT32(0, iron_opt_pin_count);
}

void test_two_elements_of_one_vector_and_an_entry_that_is_not_the_last(void) {
    Vec v = { 3, { 1, 2, 3, 0 } };
    Vec w = { 2, { 1, 2, 0, 0 } };
    iron_bvec_pin(&v.len, 0);                    /* the call further out */
    iron_bvec_pin(&v.len, 2);                    /* a call under it, on the same vector */
    iron_opt_unpin(&v.len);                      /* lets go the newest: index 2 */
    v.len = 1;
    TEST_ASSERT_FALSE(iron_opt_pinned_null());   /* index 0 is still there */
    v.len = 0;
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    v.len = 3;
    /* Out of order: the entry let go is not the last one. */
    iron_bvec_pin(&w.len, 1);
    TEST_ASSERT_EQUAL_UINT32(2, iron_opt_pin_count);
    iron_opt_unpin(&v.len);
    TEST_ASSERT_EQUAL_UINT32(1, iron_opt_pin_count);
    v.len = 0;
    TEST_ASSERT_FALSE(iron_opt_pinned_null());   /* only w is pinned now */
    w.len = 1;
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    iron_opt_unpin(&w.len);
    TEST_ASSERT_EQUAL_UINT32(0, iron_opt_pin_count);
    /* An address that is not pinned changes nothing. */
    iron_opt_unpin(&w.len);
    TEST_ASSERT_EQUAL_UINT32(0, iron_opt_pin_count);
}

void test_a_deep_nest_moves_to_the_heap_and_back(void) {
    enum { DEPTH = 3 * IRON_OPT_PINS_INLINE + 5 };
    static Vec vs[DEPTH];
    static Opt os[DEPTH];
    for (int i = 0; i < DEPTH; i++) {
        vs[i].len = 2;
        os[i].has_value = true;
        iron_bvec_pin(&vs[i].len, 1);
        iron_opt_pin(&os[i].has_value);
    }
    TEST_ASSERT_EQUAL_UINT32(2 * DEPTH, iron_opt_pin_count);
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    vs[DEPTH - 1].len = 1;                       /* an entry kept on the heap */
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    TEST_ASSERT_TRUE(iron_opt_pinned_was_element());
    vs[DEPTH - 1].len = 2;
    vs[3].len = 0;                               /* an entry kept in place */
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    vs[3].len = 2;
    os[DEPTH / 2].has_value = false;
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    TEST_ASSERT_FALSE(iron_opt_pinned_was_element());
    os[DEPTH / 2].has_value = true;
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    for (int i = DEPTH - 1; i >= 0; i--) {
        iron_opt_unpin(&os[i].has_value);
        iron_opt_unpin(&vs[i].len);
        TEST_ASSERT_EQUAL_UINT32((uint32_t)(2 * i), iron_opt_pin_count);
        TEST_ASSERT_FALSE(iron_opt_pinned_null());
    }
    /* And again from empty: the entries in place are used as before. */
    iron_bvec_pin(&vs[0].len, 1);
    vs[0].len = 1;
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    iron_opt_unpin(&vs[0].len);
    TEST_ASSERT_EQUAL_UINT32(0, iron_opt_pin_count);
}

static bool shift(const Vec *v, int64_t index, int64_t gone) {
    return iron_bvec_shift_hits(&v->len, v->data, sizeof(v->data[0]), index, gone);
}

void test_a_shift_finds_the_elements_that_leave_their_slot(void) {
    Vec v = { 3, { 1, 2, 3, 0 } };
    Vec w = { 3, { 1, 2, 3, 0 } };
    TEST_ASSERT_FALSE(shift(&v, 0, 1));          /* nothing is pinned */
    iron_bvec_pin(&v.len, 1);
    TEST_ASSERT_TRUE(shift(&v, 0, 1));           /* remove(0) */
    TEST_ASSERT_TRUE(iron_opt_pinned_was_moved());
    TEST_ASSERT_TRUE(shift(&v, 1, 1));           /* remove(1) */
    TEST_ASSERT_TRUE(iron_opt_pinned_was_element());
    TEST_ASSERT_FALSE(iron_opt_pinned_was_moved());
    TEST_ASSERT_FALSE(shift(&v, 2, 1));          /* remove(2), pop() */
    TEST_ASSERT_TRUE(shift(&v, 1, 0));           /* insert(1, x) */
    TEST_ASSERT_TRUE(iron_opt_pinned_was_moved());
    TEST_ASSERT_FALSE(shift(&v, 2, 0));          /* insert(2, x) */
    TEST_ASSERT_TRUE(shift(&v, 0, 3));           /* clear() */
    TEST_ASSERT_FALSE(iron_opt_pinned_was_moved());
    TEST_ASSERT_FALSE(shift(&w, 0, 1));          /* another vector */
    iron_opt_unpin(&v.len);
    TEST_ASSERT_FALSE(shift(&v, 0, 1));
}

void test_a_shift_finds_what_lies_in_an_element(void) {
    static struct { uint32_t len; struct { Opt o; Vec v; } data[3]; } out;
    out.len = 2;
    for (int i = 0; i < 3; i++) out.data[i].v.len = 2;
    out.data[1].o.has_value = true;
    size_t size = sizeof(out.data[0]);
    iron_bvec_pin(&out.data[1].v.len, 0);
    TEST_ASSERT_TRUE(iron_bvec_shift_hits(&out.len, out.data, size, 0, 1));
    TEST_ASSERT_TRUE(iron_opt_pinned_was_moved());
    TEST_ASSERT_TRUE(iron_bvec_shift_hits(&out.len, out.data, size, 1, 1));
    TEST_ASSERT_FALSE(iron_opt_pinned_was_moved());
    iron_opt_unpin(&out.data[1].v.len);
    iron_opt_pin(&out.data[1].o.has_value);
    TEST_ASSERT_TRUE(iron_bvec_shift_hits(&out.len, out.data, size, 0, 0));
    iron_opt_unpin(&out.data[1].o.has_value);
    iron_bvec_pin(&out.data[0].v.len, 0);        /* before what moves */
    TEST_ASSERT_FALSE(iron_bvec_shift_hits(&out.len, out.data, size, 1, 1));
    iron_opt_unpin(&out.data[0].v.len);
    iron_bvec_pin(&out.data[2].v.len, 0);        /* in no element of the vector */
    TEST_ASSERT_FALSE(iron_bvec_shift_hits(&out.len, out.data, size, 0, 1));
    iron_opt_unpin(&out.data[2].v.len);
}

/* A thread that was running before anything was pinned asks. */
typedef struct { Vec *v; int64_t index, gone; bool hit, moved; _Atomic int go, done; } Ask;
static void ask_elsewhere(void *arg) {
    Ask *a = arg;
    for (int turn = 1;; turn++) {
        unsigned round = 0;
        while (atomic_load(&a->go) != turn) iron_spin_wait(&round);
        if (!a->v) break;
        a->hit = shift(a->v, a->index, a->gone);
        a->moved = iron_opt_pinned_was_moved();
        atomic_store(&a->done, turn);
    }
}
static bool ask(Ask *a, Vec *v, int64_t index, int64_t gone) {
    unsigned round = 0;
    a->v = v, a->index = index, a->gone = gone;
    int turn = atomic_fetch_add(&a->go, 1) + 1;
    while (v && atomic_load(&a->done) != turn) iron_spin_wait(&round);
    return a->hit;
}

void test_pins_are_seen_by_a_thread_that_was_running_until_they_end(void) {
    enum { MANY = 40 };
    static Vec vs[MANY], far[600];
    Ask a = { 0 };
    Iron_Handle *h = Iron_handle_create(ask_elsewhere, &a, "ask");
    TEST_ASSERT_FALSE(ask(&a, &vs[0], 0, 1));
    for (int i = 0; i < MANY; i++) {
        vs[i].len = 3;
        iron_bvec_pin(&vs[i].len, 1);
        TEST_ASSERT_TRUE(ask(&a, &vs[i], 0, 1));         /* the entries in place, then those on the heap */
        TEST_ASSERT_TRUE(a.moved);
    }
    TEST_ASSERT_TRUE(ask(&a, &vs[0], 0, 1));
    TEST_ASSERT_TRUE(ask(&a, &vs[0], 1, 1));
    TEST_ASSERT_FALSE(a.moved);
    TEST_ASSERT_FALSE(ask(&a, &vs[0], 2, 1));
    TEST_ASSERT_TRUE(shift(&vs[5], 0, 1));               /* and by this one */
    vs[7].len = 1;                                       /* the check by the length reads it too */
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    vs[7].len = 3;
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    /* One in the middle ends: those after it move. */
    iron_opt_unpin(&vs[3].len);
    TEST_ASSERT_FALSE(ask(&a, &vs[3], 0, 1));
    for (int i = MANY - 1; i >= 0; i--) {
        if (i == 3) continue;
        TEST_ASSERT_TRUE(ask(&a, &vs[i], 0, 1));
        iron_opt_unpin(&vs[i].len);
        TEST_ASSERT_FALSE(ask(&a, &vs[i], 0, 1));
    }
    /* More places than the bits of a thread tell apart: they start again. */
    for (int i = 0; i < 600; i++) {
        far[i].len = 3;
        iron_bvec_pin(&far[i].len, 1);
        TEST_ASSERT_TRUE(ask(&a, &far[i], 0, 1));
        iron_opt_unpin(&far[i].len);
        TEST_ASSERT_FALSE(ask(&a, &far[i], 0, 1));
    }
    TEST_ASSERT_EQUAL_UINT32(0, iron_opt_pin_count);
    (void)ask(&a, NULL, 0, 0);
    Iron_handle_wait(h);
    Iron_handle_destroy(h);
}

/* A thread that pins the middle one of three, which a reverse leaves where it
 * is, and a far index of another vector in turn: the index of one pin is never
 * read with the address of the other. */
static Vec s_three = { 3, { 1, 2, 3, 0 } };
static Vec s_four = { 4, { 1, 2, 3, 4 } };
static _Atomic int s_stop;
static void pin_in_turn(void *arg) {
    (void)arg;
    while (!atomic_load_explicit(&s_stop, memory_order_relaxed)) {
        iron_bvec_pin(&s_three.len, 1);
        iron_opt_unpin(&s_three.len);
        iron_bvec_pin(&s_four.len, 3);
        iron_opt_unpin(&s_four.len);
    }
}
void test_an_index_is_read_with_its_own_address(void) {
    Iron_Handle *hs[2];
    int wrong = 0;
    for (int i = 0; i < 2; i++) hs[i] = Iron_handle_create(pin_in_turn, NULL, "turns");
    for (int i = 0; i < 200000; i++)
        wrong += iron_elems_reordered_hit(&s_three.len, s_three.data, sizeof(s_three.data[0]), true);
    atomic_store(&s_stop, 1);
    for (int i = 0; i < 2; i++) {
        Iron_handle_wait(hs[i]);
        Iron_handle_destroy(hs[i]);
    }
    TEST_ASSERT_EQUAL_INT(0, wrong);
}

/* A `Box` is freed by another thread: the cell is filled with what would stop
 * the check if it were read. */
typedef struct { void *cell; size_t size; _Atomic int go, done; } Free;
static void free_elsewhere(void *arg) {
    Free *f = arg;
    unsigned round = 0;
    while (!atomic_load(&f->go)) iron_spin_wait(&round);
    iron_cell_gone(f->cell, f->size);
    memset(f->cell, 0, f->size);
    atomic_store(&f->done, 1);
}
static void let_go(Free *f) {
    unsigned round = 0;
    atomic_store(&f->go, 1);
    while (!atomic_load(&f->done)) iron_spin_wait(&round);
}

void test_a_freed_box_takes_the_pins_taken_after_the_task_started(void) {
    static struct { Opt o; Vec v; } cell, kept;
    cell.o.has_value = kept.o.has_value = true;
    cell.v.len = kept.v.len = 3;
    Free f = { &cell, sizeof cell, 0, 0 };
    Iron_Handle *h = Iron_handle_create(free_elsewhere, &f, "free");
    iron_opt_pin(&kept.o.has_value);
    iron_opt_pin(&cell.o.has_value);
    iron_bvec_pin(&cell.v.len, 2);
    iron_bvec_pin(&kept.v.len, 1);
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    let_go(&f);
    TEST_ASSERT_FALSE(iron_opt_pinned_null());   /* the cell is not read */
    cell.v.len = 3;                              /* another vector, at the address of the old one */
    TEST_ASSERT_FALSE(shift(&cell.v, 0, 1));
    kept.v.len = 1;                              /* what stays is asked as before */
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    TEST_ASSERT_TRUE(iron_opt_pinned_was_element());
    kept.v.len = 3;
    kept.o.has_value = false;
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    kept.o.has_value = true;
    cell.v.len = 0;
    /* One that is not the last ends: the marks stay with the others. */
    iron_opt_unpin(&kept.o.has_value);
    TEST_ASSERT_EQUAL_UINT32(3, iron_opt_pin_count);
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    iron_opt_unpin(&kept.v.len);
    iron_opt_unpin(&cell.v.len);                 /* a marked one ends by its address */
    iron_opt_unpin(&cell.o.has_value);
    TEST_ASSERT_EQUAL_UINT32(0, iron_opt_pin_count);
    cell.o.has_value = true;                     /* and a new pin there has no mark */
    iron_opt_pin(&cell.o.has_value);
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    cell.o.has_value = false;
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    iron_opt_unpin(&cell.o.has_value);
    Iron_handle_wait(h);
    Iron_handle_destroy(h);
}

void test_a_freed_box_takes_the_pins_of_a_deep_nest(void) {
    enum { DEPTH = 2 * IRON_OPT_PINS_INLINE + 3 };
    static Vec vs[DEPTH];
    for (int i = 0; i < DEPTH; i++) vs[i].len = 2;
    Free f = { &vs[1], sizeof(Vec) * (DEPTH - 2), 0, 0 };
    Iron_Handle *h = Iron_handle_create(free_elsewhere, &f, "free");
    for (int i = 0; i < DEPTH; i++) iron_bvec_pin(&vs[i].len, 1);
    let_go(&f);
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    for (int i = 1; i < DEPTH - 1; i++) vs[i].len = 2;
    TEST_ASSERT_FALSE(shift(&vs[1], 0, 1));
    TEST_ASSERT_FALSE(shift(&vs[DEPTH - 2], 0, 1));
    TEST_ASSERT_TRUE(shift(&vs[0], 0, 1));
    TEST_ASSERT_TRUE(shift(&vs[DEPTH - 1], 0, 1));
    vs[DEPTH - 1].len = 1;
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    vs[DEPTH - 1].len = 2;
    for (int i = DEPTH - 1; i >= 0; i--) iron_opt_unpin(&vs[i].len);
    TEST_ASSERT_EQUAL_UINT32(0, iron_opt_pin_count);
    Iron_handle_wait(h);
    Iron_handle_destroy(h);
}

/* Threads that pin and let go without a pause, while others free cells, among
 * them cells that lie where nothing is pinned. Nothing of a live place may be
 * marked: every place that is left null is found. */
static _Atomic int s_wrong;
static void pin_and_free(void *arg) {
    (void)arg;
    Vec v[3] = { { 3, { 0 } }, { 3, { 0 } }, { 3, { 0 } } };
    Opt o = { true, 1 };
    for (int i = 0; i < 20000; i++) {
        Opt *cell = malloc(sizeof *cell);
        if (!cell) abort();
        cell->has_value = true;
        iron_bvec_pin(&v[i % 3].len, 2);
        iron_opt_pin(&cell->has_value);
        iron_opt_pin(&o.has_value);
        iron_cell_gone(cell, sizeof *cell);
        free(cell);
        if (iron_opt_pinned_null()) atomic_fetch_add(&s_wrong, 1);
        o.has_value = false;
        if (!iron_opt_pinned_null()) atomic_fetch_add(&s_wrong, 1);
        o.has_value = true;
        if (i % 2) iron_opt_unpin(&o.has_value);
        v[i % 3].len = 2;
        if (!iron_opt_pinned_null()) atomic_fetch_add(&s_wrong, 1);
        v[i % 3].len = 3;
        iron_opt_unpin(cell);
        if (i % 2 == 0) iron_opt_unpin(&o.has_value);
        iron_opt_unpin(&v[i % 3].len);
        if (iron_opt_pin_count) atomic_fetch_add(&s_wrong, 1);
    }
}
void test_threads_that_pin_while_others_free(void) {
    Iron_Handle *hs[6];
    for (int i = 0; i < 6; i++) hs[i] = Iron_handle_create(pin_and_free, NULL, "pins");
    for (int i = 0; i < 6; i++) {
        Iron_handle_wait(hs[i]);
        Iron_handle_destroy(hs[i]);
    }
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&s_wrong));
}

int main(void) {
    iron_runtime_init(0, NULL);   /* the locks a task start takes: Windows has no static ones */
    UNITY_BEGIN();
    RUN_TEST(test_a_shift_finds_the_elements_that_leave_their_slot);
    RUN_TEST(test_a_shift_finds_what_lies_in_an_element);
    RUN_TEST(test_pins_are_seen_by_a_thread_that_was_running_until_they_end);
    RUN_TEST(test_an_index_is_read_with_its_own_address);
    RUN_TEST(test_element_is_gone_when_the_length_reaches_its_index);
    RUN_TEST(test_first_element_and_last_element);
    RUN_TEST(test_the_newest_entry_that_is_gone_is_named);
    RUN_TEST(test_two_elements_of_one_vector_and_an_entry_that_is_not_the_last);
    RUN_TEST(test_a_deep_nest_moves_to_the_heap_and_back);
    RUN_TEST(test_a_freed_box_takes_the_pins_taken_after_the_task_started);
    RUN_TEST(test_a_freed_box_takes_the_pins_of_a_deep_nest);
    RUN_TEST(test_threads_that_pin_while_others_free);
    int failed = UNITY_END();
    iron_runtime_shutdown();
    return failed;
}
