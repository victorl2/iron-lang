/* test_runtime_match_hold.c: the holds an arm of a match has on the place
 * its subject was read from (iron_runtime.h, #1994).
 *
 * Generated code relies on each property: a release at a held place is
 * put off and the value handed to the last arm that was reading it, once;
 * a place nobody holds is released at once; an arm entered after the
 * replacement holds the new value; a hold follows an element that is
 * copied out to be released; an over-aligned value is parked aligned.
 *
 * The view of a type match arm (#2019): the whole binding is parked and
 * the arm's pointer goes to the copy; a view of an element that was copied
 * out to be released parks that copy, not what was stored in its place; an
 * element a list keeps in another form is parked as the value it is given.
 *
 * Elements shifted inside their buffer (`remove` and `insert` on a bounded
 * vector, #2045): each hold goes with its value, whichever way the ranges
 * overlap; a view whose binding lies in the element moves with it and the
 * generation of the pointers made from it ends; a view that reads a copy
 * outside the buffer stays.
 *
 * Elements reversed where they are (#2020): each hold goes with its value
 * to the mirrored index, at the same offset inside the value; the middle
 * of an odd count, a hold outside the range and a parked hold stay; a view
 * whose binding lies in the element moves with it and the generation of
 * the pointers made from it ends; a view that reads a copy outside the
 * list stays.
 *
 * The hold of a round of a `for` loop over a list of interface values
 * (#2218): a round that reads a copy of its element is given the element
 * again when a method that changed it where it is ends; a round whose
 * element was replaced keeps reading the value it started with; a round
 * without a copy and the rounds of other elements are left alone.
 *
 * The guard of the bytes an operation was given a copy of (#2320): while
 * its hold is armed it answers for a part of those bytes and not for bytes
 * that hold all of them (the guard of an object a list keeps: for any byte
 * of it); a guard is no hold; it stops answering when the value is parked and
 * ends with the hold; it ends on its own for a key with no hold; it
 * follows an element that is shifted, reversed, moved inside a list or
 * copied out to be released. */
#include "unity.h"
#include "runtime/iron_runtime.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

void setUp(void) {}
void tearDown(void) {}

typedef struct { int64_t tag; int64_t payload; } Val;

/* What a generated <Enum>_free does with the place it is given. */
static int released;
static void val_free(Val *v) {
    if (iron_match_park(v, sizeof(*v), _Alignof(Val))) return;
    released++;
}

static void end_arm(const void *key, int64_t want_payload) {
    void *p = iron_match_unhold(key);
    if (want_payload < 0) {
        TEST_ASSERT_NULL(p);
        return;
    }
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQUAL_INT64(want_payload, ((Val *)p)->payload);
    val_free((Val *)p);
    iron_match_parked_free(p, _Alignof(Val));
}

void test_unheld_place_is_released_at_once(void) {
    Val place = { 1, 10 };
    released = 0;
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
    val_free(&place);
    TEST_ASSERT_EQUAL_INT(1, released);
}

void test_release_waits_for_the_arm(void) {
    Val place = { 1, 10 }, copy = place;
    released = 0;
    iron_match_hold(&place, &copy);
    val_free(&place);                       /* the arm replaces its subject */
    place = (Val){ 1, 20 };
    TEST_ASSERT_EQUAL_INT(0, released);
    val_free(&place);                       /* and again: nobody reads 20 */
    place = (Val){ 0, 0 };
    TEST_ASSERT_EQUAL_INT(1, released);
    end_arm(&copy, 10);
    TEST_ASSERT_EQUAL_INT(2, released);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
}

void test_arm_without_a_release_parks_nothing(void) {
    Val place = { 1, 10 }, copy = place;
    released = 0;
    iron_match_hold(&place, &copy);
    end_arm(&copy, -1);
    TEST_ASSERT_EQUAL_INT(0, released);
    val_free(&place);
    TEST_ASSERT_EQUAL_INT(1, released);
}

void test_two_arms_of_one_value_share_it(void) {
    Val place = { 1, 10 }, outer = place, inner = place;
    released = 0;
    iron_match_hold(&place, &outer);
    iron_match_hold(&place, &inner);        /* a callee matches the place again */
    val_free(&place);
    place = (Val){ 1, 20 };
    end_arm(&inner, -1);                    /* not the last reader */
    TEST_ASSERT_EQUAL_INT(0, released);
    end_arm(&outer, 10);
    TEST_ASSERT_EQUAL_INT(1, released);
}

void test_arm_entered_after_the_change_holds_the_new_value(void) {
    Val place = { 1, 10 }, outer = place;
    released = 0;
    iron_match_hold(&place, &outer);
    val_free(&place);
    place = (Val){ 1, 20 };
    for (int round = 0; round < 3; round++) {
        Val inner = place;
        iron_match_hold(&place, &inner);
        val_free(&place);
        place = (Val){ 1, 30 + round };
        end_arm(&inner, round == 0 ? 20 : 30 + round - 1);
    }
    TEST_ASSERT_EQUAL_INT(3, released);     /* one parked value at a time for the loop */
    end_arm(&outer, 10);
    TEST_ASSERT_EQUAL_INT(4, released);
}

void test_same_key_twice_ends_the_newest(void) {
    /* A recursion that comes back to the same frame address is not
     * possible, but a key is looked up newest first all the same. */
    Val a = { 1, 1 }, b = { 1, 2 }, key = a;
    released = 0;
    iron_match_hold(&a, &key);
    iron_match_hold(&b, &key);
    val_free(&b);
    end_arm(&key, 2);
    val_free(&a);
    end_arm(&key, 1);
    TEST_ASSERT_EQUAL_INT(2, released);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
}

void test_hold_follows_a_moved_element(void) {
    struct { int64_t n; Val v; } elems[2] = { { 1, { 1, 10 } }, { 2, { 1, 20 } } }, old;
    Val copy = elems[0].v, other = elems[1].v;
    released = 0;
    iron_match_hold(&elems[0].v, &copy);
    iron_match_hold(&elems[1].v, &other);
    old = elems[0];                         /* `elems[0] = ...`: copied out, stored, */
    IRON_MATCH_MOVED(&elems[0], &old, sizeof(old));
    elems[0].v = (Val){ 1, 99 };
    val_free(&old.v);                       /* released from the copy */
    TEST_ASSERT_EQUAL_INT(0, released);
    val_free(&elems[0].v);                  /* the new element is not held */
    TEST_ASSERT_EQUAL_INT(1, released);
    end_arm(&copy, 10);
    end_arm(&other, -1);                    /* the neighbour was not moved */
    val_free(&elems[1].v);
    TEST_ASSERT_EQUAL_INT(3, released);
}

/* `remove(0)` on a bounded vector (#2045): the elements behind the one
 * that leaves shift down, and their holds with them. */
void test_hold_follows_a_shift_down(void) {
    struct { int64_t n; Val v; } elems[3] = { { 1, { 1, 10 } }, { 2, { 1, 20 } }, { 3, { 1, 30 } } };
    Val second = elems[1].v, third = elems[2].v;
    released = 0;
    iron_match_hold(&elems[1].v, &second);
    iron_match_hold(&elems[2].v, &third);
    TEST_ASSERT_FALSE(iron_match_held_in(&elems[0], sizeof(elems[0])));
    TEST_ASSERT_TRUE(iron_match_held_in(&elems[1], sizeof(elems[1])));
    memmove(&elems[0], &elems[1], 2 * sizeof(elems[0]));
    IRON_MATCH_SHIFTED(&elems[1], &elems[0], 2 * sizeof(elems[0]));
    TEST_ASSERT_TRUE(iron_match_held_in(&elems[0], sizeof(elems[0])));
    TEST_ASSERT_FALSE(iron_match_held_in(&elems[2], sizeof(elems[2])));
    val_free(&elems[0].v);                  /* `elems[0] = ...`: the second value */
    val_free(&elems[1].v);                  /* and the third, where they now are */
    TEST_ASSERT_EQUAL_INT(0, released);
    end_arm(&second, 20);
    end_arm(&third, 30);
    TEST_ASSERT_EQUAL_INT(2, released);
}

/* `insert(0, x)`: the elements shift up, the regions overlap the other way. */
void test_hold_follows_a_shift_up(void) {
    struct { int64_t n; Val v; } elems[3] = { { 1, { 1, 10 } }, { 2, { 1, 20 } }, { 0, { 0, 0 } } };
    Val first = elems[0].v, second = elems[1].v;
    released = 0;
    iron_match_hold(&elems[0].v, &first);
    iron_match_hold(&elems[1].v, &second);
    memmove(&elems[1], &elems[0], 2 * sizeof(elems[0]));
    IRON_MATCH_SHIFTED(&elems[0], &elems[1], 2 * sizeof(elems[0]));
    elems[0].v = (Val){ 1, 99 };
    val_free(&elems[0].v);                  /* the inserted element is not held */
    TEST_ASSERT_EQUAL_INT(1, released);
    val_free(&elems[2].v);                  /* the second value, two slots up */
    val_free(&elems[1].v);
    TEST_ASSERT_EQUAL_INT(1, released);
    end_arm(&first, 10);
    end_arm(&second, 20);
    TEST_ASSERT_EQUAL_INT(3, released);
}

/* The binding a view reads: an optional, whose value is the held place. */
typedef struct { Val value; int64_t has_value; } Opt;

void test_view_goes_to_the_parked_binding(void) {
    Opt binding = { { 1, 10 }, 1 };
    Opt *view = &binding, *again = &binding;
    released = 0;
    iron_match_hold_view(&binding.value, (void **)&view, &binding, sizeof(binding), NULL);
    iron_match_hold_view(&binding.value, (void **)&again, &binding, sizeof(binding), NULL);
    TEST_ASSERT_EQUAL_PTR(&binding, view);
    binding.value.payload = 11;             /* a change in place is seen */
    TEST_ASSERT_EQUAL_INT64(11, view->value.payload);
    val_free(&binding.value);               /* `binding = ...` */
    binding = (Opt){ { 2, 99 }, 0 };
    TEST_ASSERT_EQUAL_INT(0, released);
    TEST_ASSERT_TRUE(view != &binding);
    TEST_ASSERT_EQUAL_PTR(view, again);     /* one parked value for both arms */
    TEST_ASSERT_EQUAL_INT64(11, view->value.payload);
    TEST_ASSERT_EQUAL_INT64(1, view->has_value);
    val_free(&binding.value);               /* the new value is not held */
    TEST_ASSERT_EQUAL_INT(1, released);
    TEST_ASSERT_NULL(iron_match_unhold(&again));
    Opt *p = iron_match_unhold(&view);
    TEST_ASSERT_EQUAL_PTR(view, p);
    val_free(&p->value);
    iron_match_parked_free(p, _Alignof(Opt));
    TEST_ASSERT_EQUAL_INT(2, released);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
}

/* The pointers made from a view while it is at its subject (#2024): one
 * generation for all of them, made for the first, ended when the value is
 * parked (they refer to the place, which takes another value) and by the
 * arm when it ends; none is made for a view no pointer was made from. */
/* A view whose binding lies in an element that shifts (a `var` parameter
 * given the element, #2045): the arm goes on reading the value it
 * matched, at its new address, and a pointer made from the view at the
 * old address is stale. */
void test_view_in_a_shifted_element_moves_with_it(void) {
    struct { int64_t n; Opt o; } elems[2] = { { 1, { { 2, 20 }, 1 } }, { 2, { { 1, 10 }, 1 } } };
    Opt *view = &elems[1].o;
    uint64_t gen = 0;
    released = 0;
    iron_match_hold_view(&elems[1].o.value, (void **)&view, &elems[1].o, sizeof(Opt), &gen);
    uint64_t made = iron_match_view_gen(&gen);
    TEST_ASSERT_TRUE(made != 0);
    memmove(&elems[0], &elems[1], sizeof(elems[0]));        /* remove(0) */
    IRON_MATCH_SHIFTED(&elems[1], &elems[0], sizeof(elems[0]));
    TEST_ASSERT_EQUAL_PTR(&elems[0].o, view);
    TEST_ASSERT_EQUAL_INT64(10, view->value.payload);
    TEST_ASSERT_EQUAL_UINT64(0, gen);
    TEST_ASSERT_FALSE(iron_gen_live(made));
    val_free(&elems[0].o.value);                            /* the whole binding is parked from there */
    elems[0].o = (Opt){ { 2, 99 }, 1 };
    TEST_ASSERT_EQUAL_INT(0, released);
    TEST_ASSERT_EQUAL_INT64(10, view->value.payload);
    Opt *p = iron_match_unhold(&view);
    TEST_ASSERT_NOT_NULL(p);
    val_free(&p->value);
    iron_match_parked_free(p, _Alignof(Opt));
    TEST_ASSERT_EQUAL_INT(1, released);
}

/* The variable of a `for` loop is a copy of the element, held at the
 * element (#2192): the view stays at the variable when the element shifts. */
void test_view_of_a_copy_stays_when_its_element_shifts(void) {
    struct { int64_t n; Val v; } elems[2] = { { 1, { 1, 20 } }, { 2, { 1, 10 } } };
    Val variable = elems[1].v, *view = &variable;
    released = 0;
    iron_match_hold_view(&elems[1].v, (void **)&view, &variable, sizeof(variable), NULL);
    memmove(&elems[0], &elems[1], sizeof(elems[0]));
    IRON_MATCH_SHIFTED(&elems[1], &elems[0], sizeof(elems[0]));
    TEST_ASSERT_EQUAL_PTR(&variable, view);
    val_free(&elems[0].v);                  /* where the element went: parked */
    TEST_ASSERT_EQUAL_INT(0, released);
    TEST_ASSERT_TRUE(view != &variable);
    TEST_ASSERT_EQUAL_INT64(10, view->payload);
    Val *p = iron_match_unhold(&view);
    TEST_ASSERT_NOT_NULL(p);
    val_free(p);
    iron_match_parked_free(p, _Alignof(Val));
    TEST_ASSERT_EQUAL_INT(1, released);
}

void test_view_generation_ends_when_the_value_is_parked(void) {
    Val place = { 1, 10 };
    Val *view = &place, *other = &place, *quiet = &place;
    uint64_t gen = 0, other_gen = 0, quiet_gen = 0;
    released = 0;
    iron_match_hold_view(&place, (void **)&view, &place, sizeof(place), &gen);
    iron_match_hold_view(&place, (void **)&other, &place, sizeof(place), &other_gen);
    iron_match_hold_view(&place, (void **)&quiet, &place, sizeof(place), &quiet_gen);
    uint64_t g = iron_match_view_gen(&gen);
    TEST_ASSERT_TRUE(g != 0);
    TEST_ASSERT_EQUAL_UINT64(g, gen);
    TEST_ASSERT_EQUAL_UINT64(g, iron_match_view_gen(&gen));     /* one for the view */
    uint64_t og = iron_match_view_gen(&other_gen);
    TEST_ASSERT_TRUE(og != 0 && og != g);
    TEST_ASSERT_TRUE(iron_gen_live(g));
    TEST_ASSERT_TRUE(iron_gen_live(og));
    val_free(&place);                       /* the subject is replaced */
    place = (Val){ 2, 99 };
    TEST_ASSERT_FALSE(iron_gen_live(g));    /* of every view of the place */
    TEST_ASSERT_FALSE(iron_gen_live(og));
    TEST_ASSERT_EQUAL_UINT64(0, gen);
    TEST_ASSERT_EQUAL_UINT64(0, other_gen);
    TEST_ASSERT_EQUAL_UINT64(0, quiet_gen); /* none was made, none is ended */
    TEST_ASSERT_TRUE(view != &place);
    iron_match_view_gen_end(&gen);          /* the arm ends: nothing left to end */
    iron_match_view_gen_end(&quiet_gen);
    TEST_ASSERT_NULL(iron_match_unhold(&quiet));
    TEST_ASSERT_NULL(iron_match_unhold(&other));
    Val *p = iron_match_unhold(&view);
    TEST_ASSERT_NOT_NULL(p);
    val_free(p);
    iron_match_parked_free(p, _Alignof(Val));
    val_free(&place);
    TEST_ASSERT_EQUAL_INT(2, released);
}

void test_view_generation_ends_with_the_arm(void) {
    Val place = { 1, 10 };
    Val *view = &place;
    uint64_t gen = 0;
    iron_match_hold_view(&place, (void **)&view, &place, sizeof(place), &gen);
    uint64_t g = iron_match_view_gen(&gen);
    TEST_ASSERT_TRUE(iron_gen_live(g));
    iron_match_view_gen_end(&gen);          /* the arm ends, nothing was replaced */
    TEST_ASSERT_FALSE(iron_gen_live(g));
    TEST_ASSERT_EQUAL_UINT64(0, gen);
    TEST_ASSERT_NULL(iron_match_unhold(&view));
    /* the next round of a loop takes the view again and makes a new one */
    iron_match_hold_view(&place, (void **)&view, &place, sizeof(place), &gen);
    uint64_t g2 = iron_match_view_gen(&gen);
    TEST_ASSERT_TRUE(g2 != g && iron_gen_live(g2));
    TEST_ASSERT_FALSE(iron_gen_live(g));
    iron_match_view_gen_end(&gen);
    TEST_ASSERT_NULL(iron_match_unhold(&view));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
}

void test_view_of_a_moved_element_parks_the_copy(void) {
    /* `elems[0] = ...` with a view of elems[0].o: the old element is
     * copied out, the new one stored, the old one released from the copy. */
    struct { int64_t n; Opt o; } elems[1] = { { 1, { { 1, 10 }, 1 } } }, old;
    Opt *view = &elems[0].o;
    released = 0;
    iron_match_hold_view(&elems[0].o.value, (void **)&view, &elems[0].o, sizeof(Opt), NULL);
    old = elems[0];
    IRON_MATCH_MOVED(&elems[0], &old, sizeof(old));
    elems[0].o = (Opt){ { 2, 99 }, 1 };
    val_free(&old.o.value);
    TEST_ASSERT_EQUAL_INT(0, released);
    TEST_ASSERT_EQUAL_INT64(10, view->value.payload);   /* not 99 */
    TEST_ASSERT_EQUAL_INT64(1, view->value.tag);
    Opt *p = iron_match_unhold(&view);
    TEST_ASSERT_NOT_NULL(p);
    val_free(&p->value);
    iron_match_parked_free(p, _Alignof(Opt));
    TEST_ASSERT_EQUAL_INT(1, released);
}

void test_value_given_for_a_place_is_what_is_parked(void) {
    /* An element lent by its position: the view is held by the element's
     * entry in the order of its list, and the list hands over the element
     * as a value when it replaces it. */
    int64_t order_entry = 0;
    Val descriptor = { 77, 0 }, element = { 1, 10 };
    Val *view = &descriptor;
    TEST_ASSERT_FALSE(iron_match_held_any());
    TEST_ASSERT_FALSE(iron_match_park_value_slow(&order_entry, &element, sizeof(element), _Alignof(Val)));
    iron_match_hold_view(&order_entry, (void **)&view, &descriptor, sizeof(descriptor), NULL);
    TEST_ASSERT_TRUE(iron_match_held_any());
    TEST_ASSERT_TRUE(iron_match_park_value_slow(&order_entry, &element, sizeof(element), _Alignof(Val)));
    TEST_ASSERT_TRUE(view != &descriptor);
    TEST_ASSERT_EQUAL_INT64(1, view->tag);
    TEST_ASSERT_EQUAL_INT64(10, view->payload);
    /* a second replacement of the element is of a value the arm does not read */
    TEST_ASSERT_FALSE(iron_match_park_value_slow(&order_entry, &element, sizeof(element), _Alignof(Val)));
    Val *p = iron_match_unhold(&view);
    TEST_ASSERT_EQUAL_PTR(view, p);
    iron_match_parked_free(p, _Alignof(Val));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
}

void test_over_aligned_value_is_parked_aligned(void) {
    typedef struct { _Alignas(64) int64_t x[8]; } Wide;
    Wide place, copy;
    memset(&place, 7, sizeof(place));
    copy = place;
    iron_match_hold(&place, &copy);
    TEST_ASSERT_TRUE(iron_match_park(&place, sizeof(place), _Alignof(Wide)));
    void *p = iron_match_unhold(&copy);
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQUAL_UINT64(0, (uintptr_t)p % 64);
    TEST_ASSERT_EQUAL_INT(0, memcmp(p, &copy, sizeof(copy)));
    iron_match_parked_free(p, _Alignof(Wide));
}

void test_round_copy_is_refreshed_after_a_change_in_place(void) {
    Val order[2] = { { 0, 0 }, { 0, 1 } };      /* stands for the order entries */
    Val column[2] = { { 7, 10 }, { 7, 20 } };   /* the elements where the list keeps them */
    Val copy0 = column[0], copy1 = column[1], twin0 = column[0];
    int k0 = 0, k1 = 0, k2 = 0, k3 = 0;
    iron_round_hold(&order[0], &k0, &copy0, sizeof(copy0));
    iron_round_hold(&order[1], &k1, &copy1, sizeof(copy1));
    iron_round_hold(&order[0], &k2, &twin0, sizeof(twin0));     /* a loop in the loop */
    iron_round_hold(&order[0], &k3, NULL, 0);                   /* reads the column itself */
    column[0].payload = 11;                     /* a method changed element 0 */
    IRON_ROUND_REFRESH(&order[0], &column[0]);
    TEST_ASSERT_EQUAL_INT64(11, copy0.payload);
    TEST_ASSERT_EQUAL_INT64(11, twin0.payload);
    TEST_ASSERT_EQUAL_INT64(20, copy1.payload);
    TEST_ASSERT_NULL(iron_match_unhold(&k3));
    TEST_ASSERT_NULL(iron_match_unhold(&k2));
    TEST_ASSERT_NULL(iron_match_unhold(&k1));
    TEST_ASSERT_NULL(iron_match_unhold(&k0));
    /* No hold is left: the refresh does nothing. */
    column[0].payload = 12;
    IRON_ROUND_REFRESH(&order[0], &column[0]);
    TEST_ASSERT_EQUAL_INT64(11, copy0.payload);
}

void test_round_whose_element_was_replaced_keeps_its_copy(void) {
    Val order[1] = { { 0, 0 } };
    Val column[1] = { { 7, 10 } };
    Val copy = column[0];
    int key = 0;
    iron_round_hold(&order[0], &key, &copy, sizeof(copy));
    /* The element is assigned: the list hands the old value over. */
    Val old = column[0];
    TEST_ASSERT_TRUE(iron_match_park_value_slow(&order[0], &old, sizeof(old), _Alignof(Val)));
    column[0] = (Val){ 7, 30 };
    /* A method then changes the new element where it is. */
    column[0].payload = 31;
    IRON_ROUND_REFRESH(&order[0], &column[0]);
    TEST_ASSERT_EQUAL_INT64(10, copy.payload);
    void *p = iron_match_unhold(&key);
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQUAL_INT64(10, ((Val *)p)->payload);
    iron_match_parked_free(p, _Alignof(Val));
}

void test_many_holds(void) {
    enum { N = 200 };
    static Val places[N], copies[N];
    released = 0;
    for (int i = 0; i < N; i++) {
        places[i] = (Val){ 1, i };
        copies[i] = places[i];
        iron_match_hold(&places[i], &copies[i]);
    }
    for (int i = 0; i < N; i += 2) val_free(&places[i]);
    TEST_ASSERT_EQUAL_INT(0, released);
    for (int i = N - 1; i >= 0; i--) end_arm(&copies[i], i % 2 == 0 ? i : -1);
    TEST_ASSERT_EQUAL_INT(N / 2, released);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
}

/* What a generated reverse does: tell the holds, then swap. */
typedef struct { int64_t n; Val v; } Elem;
static void reverse_elems(Elem *e, size_t count) {
    IRON_MATCH_REVERSED(e, count, sizeof(Elem));
    for (size_t i = 0, j = count - 1; i < j; i++, j--) {
        Elem t = e[i];
        e[i] = e[j];
        e[j] = t;
    }
}

void test_hold_follows_a_reversed_element(void) {
    Elem elems[3] = { { 1, { 1, 10 } }, { 2, { 1, 20 } }, { 3, { 1, 30 } } };
    Val outside = { 1, 40 };
    Val first = elems[0].v, middle = elems[1].v, out = outside;
    released = 0;
    iron_match_hold(&elems[0].v, &first);
    iron_match_hold(&elems[1].v, &middle);
    iron_match_hold(&outside, &out);
    reverse_elems(elems, 3);
    TEST_ASSERT_EQUAL_INT64(10, elems[2].v.payload);
    val_free(&elems[0].v);                  /* the value that came to index 0 is not held */
    TEST_ASSERT_EQUAL_INT(1, released);
    val_free(&elems[2].v);                  /* the matched value, where it went */
    val_free(&elems[1].v);                  /* the middle stayed */
    val_free(&outside);
    TEST_ASSERT_EQUAL_INT(1, released);
    end_arm(&first, 10);
    end_arm(&middle, 20);
    end_arm(&out, 40);
    TEST_ASSERT_EQUAL_INT(4, released);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
}

void test_reverse_twice_brings_the_hold_back(void) {
    Elem elems[2] = { { 1, { 1, 10 } }, { 2, { 1, 20 } } };
    Val copy = elems[0].v;
    released = 0;
    iron_match_hold(&elems[0].v, &copy);
    reverse_elems(elems, 2);
    reverse_elems(elems, 2);
    val_free(&elems[1].v);
    TEST_ASSERT_EQUAL_INT(1, released);
    val_free(&elems[0].v);
    TEST_ASSERT_EQUAL_INT(1, released);
    end_arm(&copy, 10);
    TEST_ASSERT_EQUAL_INT(2, released);
}

void test_parked_hold_is_not_moved_by_a_reverse(void) {
    Elem elems[2] = { { 1, { 1, 10 } }, { 2, { 1, 20 } } };
    Val copy = elems[0].v;
    released = 0;
    iron_match_hold(&elems[0].v, &copy);
    val_free(&elems[0].v);                  /* replaced: the arm reads the parked value */
    elems[0].v = (Val){ 1, 11 };
    reverse_elems(elems, 2);
    val_free(&elems[1].v);                  /* 11, where it went: nobody reads it */
    val_free(&elems[0].v);
    TEST_ASSERT_EQUAL_INT(2, released);
    end_arm(&copy, 10);
    TEST_ASSERT_EQUAL_INT(3, released);
}

void test_view_in_a_reversed_element_moves_with_it(void) {
    struct { int64_t n; Opt o; } elems[2] = { { 1, { { 1, 10 }, 1 } }, { 2, { { 2, 20 }, 1 } } }, t;
    Opt *view = &elems[0].o;
    uint64_t gen = 0;
    released = 0;
    iron_match_hold_view(&elems[0].o.value, (void **)&view, &elems[0].o, sizeof(Opt), &gen);
    uint64_t made = iron_match_view_gen(&gen);
    TEST_ASSERT_TRUE(made != 0);
    IRON_MATCH_REVERSED(elems, 2, sizeof(elems[0]));
    t = elems[0];
    elems[0] = elems[1];
    elems[1] = t;
    TEST_ASSERT_EQUAL_PTR(&elems[1].o, view);           /* the value it matched, not tag 2 */
    TEST_ASSERT_EQUAL_INT64(10, view->value.payload);
    TEST_ASSERT_EQUAL_UINT64(0, gen);                   /* a pointer to the old address is stale */
    TEST_ASSERT_FALSE(iron_gen_live(made));
    val_free(&elems[1].o.value);                        /* the whole binding is parked from there */
    elems[1].o = (Opt){ { 2, 99 }, 1 };
    TEST_ASSERT_EQUAL_INT(0, released);
    TEST_ASSERT_EQUAL_INT64(10, view->value.payload);
    Opt *p = iron_match_unhold(&view);
    TEST_ASSERT_NOT_NULL(p);
    val_free(&p->value);
    iron_match_parked_free(p, _Alignof(Opt));
    TEST_ASSERT_EQUAL_INT(1, released);
}

void test_view_of_a_copy_stays_when_its_element_is_reversed(void) {
    /* The variable of a `for` loop: a copy of the element, held at the
     * element (#2192). */
    Elem elems[2] = { { 1, { 1, 10 } }, { 2, { 1, 20 } } };
    Val variable = elems[0].v, *view = &variable;
    released = 0;
    iron_match_hold_view(&elems[0].v, (void **)&view, &variable, sizeof(variable), NULL);
    reverse_elems(elems, 2);
    TEST_ASSERT_EQUAL_PTR(&variable, view);
    val_free(&elems[1].v);                  /* where the element went: parked */
    TEST_ASSERT_EQUAL_INT(0, released);
    TEST_ASSERT_TRUE(view != &variable);
    TEST_ASSERT_EQUAL_INT64(10, view->payload);
    Val *p = iron_match_unhold(&view);
    TEST_ASSERT_NOT_NULL(p);
    val_free(p);
    iron_match_parked_free(p, _Alignof(Val));
    TEST_ASSERT_EQUAL_INT(1, released);
}

/* ── Guards (#2320) ─────────────────────────────────────────────────────── */

void test_guard_answers_for_its_bytes_while_the_hold_is_armed(void) {
    Val place[3] = { {1, 10}, {1, 20}, {1, 30} };
    Val key = place[1];
    uint64_t holds = atomic_load(&iron_match_hold_count);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&place[1], sizeof(Val)));
    iron_match_hold(&place[1], &key);
    iron_lent_guard(&key, &place[1], sizeof(Val));
    TEST_ASSERT_EQUAL_UINT64(1, atomic_load(&iron_lent_guard_count));
    /* a part of the value: a field, its first and last byte, bytes that
     * reach into it from a neighbour */
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&place[1].payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&place[1].tag, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&place[1], 1));
    TEST_ASSERT_TRUE(iron_lent_guarded_in((char *)&place[1] + sizeof(Val) - 1, 1));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&place[0].payload, 2 * sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&place[1].payload, 2 * sizeof(int64_t)));
    /* bytes that hold the whole value are the place it lies in: what is
     * released there goes by the hold */
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&place[1], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(place, sizeof(place)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&place[1], 2 * sizeof(Val)));
    /* the neighbours, up to the first and from the last byte */
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&place[0], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&place[2], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&place[1], 0));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(NULL, 8));
    /* a guard is no hold: what asks for a hold in a part is not answered */
    TEST_ASSERT_FALSE(iron_match_held_in(&place[1].payload, sizeof(int64_t)));
    TEST_ASSERT_NULL(iron_match_unhold(&key));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&place[1].payload, sizeof(int64_t)));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_EQUAL_UINT64(holds, atomic_load(&iron_match_hold_count));
}

void test_guard_of_an_object_answers_for_all_of_it(void) {
    Val column[2] = { {1, 10}, {1, 20} };
    Val key = column[1];
    iron_match_hold(&key, &key);
    iron_lent_guard_object(&key, &column[1], sizeof(Val));
    /* the object is all of its only field: the same bytes */
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&column[1], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&column[1].payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(column, sizeof(column)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&column[0], sizeof(Val)));
    TEST_ASSERT_NULL(iron_match_unhold(&key));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&column[1], sizeof(Val)));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

void test_guard_of_a_parked_value_is_not_in_force(void) {
    Val place = {1, 10};
    Val key = place;
    released = 0;
    iron_match_hold(&place, &key);
    iron_lent_guard(&key, &place, sizeof(Val));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&place.payload, sizeof(int64_t)));
    /* The place is assigned: the value is parked, and the bytes at the
     * place are those of another value. */
    val_free(&place);
    TEST_ASSERT_EQUAL_INT(0, released);
    place.payload = 11;
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&place.payload, sizeof(int64_t)));
    TEST_ASSERT_FALSE(iron_match_held_in(&place, sizeof(Val)));
    end_arm(&key, 10);
    TEST_ASSERT_EQUAL_INT(1, released);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

void test_guard_without_a_hold_ends_when_it_is_taken_back(void) {
    Val place = {1, 10};
    Val key = place;
    uint64_t holds = atomic_load(&iron_match_hold_count);
    iron_lent_guard(&key, &place, sizeof(Val));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&place.payload, sizeof(int64_t)));
    iron_lent_unguard(&key);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&place.payload, sizeof(int64_t)));
    /* and with the end of a hold that was never taken */
    iron_lent_guard(&key, &place, sizeof(Val));
    TEST_ASSERT_NULL(iron_match_unhold(&key));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&place.payload, sizeof(int64_t)));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_EQUAL_UINT64(holds, atomic_load(&iron_match_hold_count));
}

void test_guard_follows_shift_reverse_and_move(void) {
    Val buf[4] = { {1, 10}, {1, 20}, {1, 30}, {1, 40} };
    Val out = {0, 0};
    Val key = buf[2];
    iron_match_hold(&buf[2], &key);
    iron_lent_guard(&key, &buf[2], sizeof(Val));
    /* remove(0): the elements behind it shift down */
    IRON_MATCH_SHIFTED(&buf[1], &buf[0], 3 * sizeof(Val));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[1].payload, sizeof(int64_t)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[2].payload, sizeof(int64_t)));
    /* reverse() of the four: index 1 goes to index 2 */
    IRON_MATCH_REVERSED(buf, 4, sizeof(Val));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[2].payload, sizeof(int64_t)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[1].payload, sizeof(int64_t)));
    /* a list of interface values moves the element inside its array */
    IRON_LENT_GUARD_MOVED(&buf[2], &buf[0], sizeof(Val));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0].payload, sizeof(int64_t)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[2].payload, sizeof(int64_t)));
    /* the element that holds the whole value is copied out to be
     * released: hold and guard go to the copy */
    IRON_MATCH_SHIFTED(&buf[0], &buf[2], sizeof(Val));
    IRON_MATCH_MOVED(&buf[2], &out, sizeof(Val));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&out.payload, sizeof(int64_t)));
    for (int i = 0; i < 4; i++)
        TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[i].payload, sizeof(int64_t)));
    TEST_ASSERT_NULL(iron_match_unhold(&key));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

void test_guards_of_two_keys_end_separately(void) {
    Val a = {1, 10}, b = {1, 20};
    Val ka = a, kb = b;
    iron_match_hold(&a, &ka);
    iron_lent_guard(&ka, &a, sizeof(Val));
    iron_match_hold(&b, &kb);
    iron_lent_guard(&kb, &b, sizeof(Val));
    iron_lent_guard(&kb, &b.payload, sizeof(int64_t));
    TEST_ASSERT_EQUAL_UINT64(3, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_NULL(iron_match_unhold(&kb));
    TEST_ASSERT_EQUAL_UINT64(1, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&b.payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&a.payload, sizeof(int64_t)));
    TEST_ASSERT_NULL(iron_match_unhold(&ka));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&a.payload, sizeof(int64_t)));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

/* The guard a round of a `for` loop has on its element (#2382): it counts
 * where a `drop` block would run (iron_lent_guarded_in), for the element
 * as a whole and for any part of it, and not for the release of a lock or
 * of an object without one (iron_lent_guarded_part). */
void test_round_guard_counts_only_where_a_drop_block_runs(void) {
    Val buf[3] = { { 1, 1 }, { 2, 2 }, { 3, 3 } };
    int key = 0;
    iron_lent_guard_round(&key, &buf[1], sizeof(Val));
    TEST_ASSERT_EQUAL_UINT64(1, atomic_load(&iron_lent_guard_count));
    /* the element itself, a part of it, and bytes that hold all of it */
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[1], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guard_hit_round());
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[1].payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(buf, sizeof(buf)));
    /* its neighbours are not guarded */
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[0], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[2], sizeof(Val)));
    /* a release that runs no `drop` block goes on */
    TEST_ASSERT_FALSE(iron_lent_guarded_part(&buf[1], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guarded_part(&buf[1].payload, sizeof(int64_t)));
    /* the guard of a lent value counts for both, and says so */
    int other = 0;
    iron_lent_guard_object(&other, &buf[0], sizeof(Val));
    TEST_ASSERT_TRUE(iron_lent_guarded_part(&buf[0].payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0].payload, sizeof(int64_t)));
    TEST_ASSERT_FALSE(iron_lent_guard_hit_round());
    iron_lent_unguard(&other);
    IRON_LENT_UNGUARD(&key);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[1], sizeof(Val)));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
}

/* The guard of a round follows its element: reversed where it is, and to
 * the copy an assignment releases it from, where the `drop` block would
 * run. Two rounds on one element end one by one. */
void test_round_guard_follows_its_element(void) {
    Val buf[3] = { { 1, 1 }, { 2, 2 }, { 3, 3 } };
    int outer = 0, inner = 0;
    iron_lent_guard_round(&outer, &buf[0], sizeof(Val));
    iron_lent_guard_round(&inner, &buf[0], sizeof(Val));
    IRON_MATCH_REVERSED(buf, 3, sizeof(Val));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[0], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[2], sizeof(Val)));
    IRON_LENT_UNGUARD(&inner);
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[2], sizeof(Val)));
    Val out = buf[2];
    IRON_MATCH_MOVED(&buf[2], &out, sizeof(Val));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[2], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&out, sizeof(Val)));
    IRON_LENT_UNGUARD(&outer);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&out, sizeof(Val)));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

/* The guard of a loop over an array of fixed size or a bounded vector
 * (#2398): every element the loop has not finished reading. The round
 * that reads an element takes it out, under a key of its own or for good. */
void test_span_guard_gives_up_one_element_a_round(void) {
    Val buf[4] = { { 1, 1 }, { 2, 2 }, { 3, 3 }, { 4, 4 } };
    int span = 0, round = 0;
    uint64_t holds = atomic_load(&iron_match_hold_count);
    iron_lent_guard_span(&span, buf, sizeof(Val), 3);
    TEST_ASSERT_EQUAL_UINT64(1, atomic_load(&iron_lent_guard_count));
    for (int i = 0; i < 3; i++) TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[i].payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guard_hit_round());
    /* what the loop did not copy is not guarded, and no release that runs
     * no `drop` block is stopped */
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[3], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guarded_part(&buf[1], sizeof(Val)));
    /* round 0 keeps its element under its own key */
    IRON_LENT_GUARD_SPAN_NEXT(&span, 0, &round);
    TEST_ASSERT_EQUAL_UINT64(2, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0], sizeof(Val)));
    IRON_LENT_UNGUARD(&round);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[0], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[1], sizeof(Val)));
    /* round 1 has no guard of its own: its element is free at once */
    IRON_LENT_GUARD_SPAN_NEXT(&span, 1, NULL);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[1], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[2], sizeof(Val)));
    /* the loop is left before round 2 */
    IRON_LENT_UNGUARD(&span);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_EQUAL_UINT64(holds, atomic_load(&iron_match_hold_count));
}

/* The elements of a bounded vector shift and are reversed one by one, and
 * one is copied out to be released: the guard of the loop follows each
 * element, and the round still finds its own by its index in the copy. */
void test_span_guard_follows_what_moves_element_by_element(void) {
    Val buf[6] = { { 1, 1 }, { 2, 2 }, { 3, 3 }, { 0, 0 }, { 0, 0 }, { 0, 0 } };
    Val out = { 0, 0 };
    int span = 0, round = 0;
    iron_lent_guard_span(&span, buf, sizeof(Val), 3);
    IRON_LENT_GUARD_SPAN_NEXT(&span, 0, NULL);
    /* insert(2, x): the last element moves up, the one before it stays */
    IRON_MATCH_SHIFTED(&buf[2], &buf[3], sizeof(Val));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[1], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[2], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[3], sizeof(Val)));
    /* reverse() of the four: 1 goes to 2, 3 goes to 0 */
    IRON_MATCH_REVERSED(buf, 4, sizeof(Val));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[1], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[2], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[3], sizeof(Val)));
    /* round 1 reads the element that was at index 1 and is at 2 now */
    IRON_LENT_GUARD_SPAN_NEXT(&span, 1, &round);
    IRON_LENT_UNGUARD(&round);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[2], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0], sizeof(Val)));
    /* the element of round 2 is assigned: copied out to be released, and
     * the guard is where the `drop` block would run */
    IRON_MATCH_MOVED(&buf[0], &out, sizeof(Val));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[0], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&out, sizeof(Val)));
    IRON_LENT_UNGUARD(&span);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&out, sizeof(Val)));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    /* the whole array moves with the buffer of the list it lies in */
    iron_lent_guard_span(&span, buf, sizeof(Val), 3);
    Val other[6];
    IRON_MATCH_SHIFTED(buf, other, sizeof(buf));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(buf, sizeof(buf)));
    for (int i = 0; i < 3; i++) TEST_ASSERT_TRUE(iron_lent_guarded_in(&other[i], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&other[3], sizeof(Val)));
    IRON_LENT_GUARD_SPAN_NEXT(&span, 0, NULL);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&other[0], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&other[1], sizeof(Val)));
    IRON_LENT_UNGUARD(&span);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

void test_span_guard_out_of_order_and_empty(void) {
    Val buf[4] = { { 1, 1 }, { 2, 2 }, { 3, 3 }, { 4, 4 } };
    int span = 0, round = 0;
    /* an empty vector has nothing to guard, and its rounds never start */
    iron_lent_guard_span(&span, buf, sizeof(Val), 0);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    iron_lent_guard_span_next(&span, 0, &round);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    /* an element in the middle leaves two runs behind */
    iron_lent_guard_span(&span, buf, sizeof(Val), 4);
    iron_lent_guard_span_next(&span, 2, &round);
    TEST_ASSERT_EQUAL_UINT64(3, atomic_load(&iron_lent_guard_count));
    IRON_LENT_UNGUARD(&round);
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[1], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[2], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[3], sizeof(Val)));
    /* an index the guard no longer has, or never had, changes nothing */
    iron_lent_guard_span_next(&span, 2, &round);
    iron_lent_guard_span_next(&span, 9, &round);
    TEST_ASSERT_EQUAL_UINT64(2, atomic_load(&iron_lent_guard_count));
    iron_lent_guard_span_next(&span, 3, NULL);
    iron_lent_guard_span_next(&span, 1, NULL);
    iron_lent_guard_span_next(&span, 0, NULL);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(buf, sizeof(buf)));
}

/* An element a loop has not read yet is assigned: its bytes are copied out
 * and released there. The guard answers for the copy while it is released
 * and ends with the release, and the other elements stay guarded. A part
 * of the element of a round that is copied out is guarded for the release
 * too, and the guard of the round stays (#2398). */
void test_span_guard_ends_with_the_release_of_the_copy(void) {
    Val buf[3] = { { 1, 1 }, { 2, 2 }, { 3, 3 } };
    Val out = { 0, 0 };
    int span = 0, round = 0;
    iron_lent_guard_span(&span, buf, sizeof(Val), 3);
    IRON_MATCH_MOVED(&buf[2], &out, sizeof(Val));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[2], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&out, sizeof(Val)));
    IRON_LENT_GUARD_RELEASED(&out, sizeof(Val));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&out, sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[1], sizeof(Val)));
    /* the round of the element that was replaced finds no guard to take */
    IRON_LENT_GUARD_SPAN_NEXT(&span, 0, NULL);
    IRON_LENT_GUARD_SPAN_NEXT(&span, 1, NULL);
    IRON_LENT_GUARD_SPAN_NEXT(&span, 2, &round);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    /* a part of the element a round guards */
    iron_lent_guard_round(&round, buf, sizeof(buf));
    int64_t part = 0;
    IRON_MATCH_MOVED(&buf[1].payload, &part, sizeof(part));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&part, sizeof(part)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(buf, sizeof(buf)));
    IRON_LENT_GUARD_RELEASED(&part, sizeof(part));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&part, sizeof(part)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(buf, sizeof(buf)));
    IRON_LENT_UNGUARD(&round);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

/* A held value that is replaced is parked, and released when its hold
 * ends. The guards of the rounds that read it go to the parked block with
 * it (#2398): the round under way and the loop still answer for it there,
 * until each is done with it, and what is left ends with the block. */
void test_round_guard_follows_a_parked_value(void) {
    Val buf[2] = { { 1, 1 }, { 2, 2 } };
    Val out = { 0, 0 };
    int span = 0, round = 0, arm = 0;
    iron_lent_guard_span(&span, buf, sizeof(Val), 2);
    IRON_LENT_GUARD_SPAN_NEXT(&span, 0, &round);
    /* an arm holds the element of the round, which is then assigned */
    iron_match_hold(&buf[0], &arm);
    IRON_MATCH_MOVED(&buf[0], &out, sizeof(Val));
    TEST_ASSERT_TRUE(iron_match_park(&out, sizeof(Val), _Alignof(Val)));
    IRON_LENT_GUARD_RELEASED(&out, sizeof(Val));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&out, sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[0], sizeof(Val)));
    void *parked = iron_match_unhold(&arm);
    TEST_ASSERT_NOT_NULL(parked);
    /* the round still reads the value: its release would be stopped */
    TEST_ASSERT_TRUE(iron_lent_guarded_in(parked, sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guard_hit_round());
    /* the round is done with its variable: the value can be released */
    IRON_LENT_UNGUARD(&round);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(parked, sizeof(Val)));
    iron_match_parked_free(parked, _Alignof(Val));
    TEST_ASSERT_EQUAL_UINT64(1, atomic_load(&iron_lent_guard_count));

    /* the element of a round to come, held and assigned in this round */
    iron_match_hold(&buf[1], &arm);
    IRON_MATCH_MOVED(&buf[1], &out, sizeof(Val));
    TEST_ASSERT_TRUE(iron_match_park(&out, sizeof(Val), _Alignof(Val)));
    IRON_LENT_GUARD_RELEASED(&out, sizeof(Val));
    parked = iron_match_unhold(&arm);
    TEST_ASSERT_NOT_NULL(parked);
    TEST_ASSERT_TRUE(iron_lent_guarded_in(parked, sizeof(Val)));
    /* its round takes it where it is now, and gives it up */
    IRON_LENT_GUARD_SPAN_NEXT(&span, 1, &round);
    TEST_ASSERT_TRUE(iron_lent_guarded_in(parked, sizeof(Val)));
    IRON_LENT_UNGUARD(&round);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(parked, sizeof(Val)));
    iron_match_parked_free(parked, _Alignof(Val));
    IRON_LENT_UNGUARD(&span);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));

    /* a guard that is still there when the block is given back (the value
     * held nothing with a `drop` block) ends with the block */
    iron_lent_guard_round(&round, &buf[0], sizeof(Val));
    iron_match_hold(&buf[0], &arm);
    TEST_ASSERT_TRUE(iron_match_park(&buf[0], sizeof(Val), _Alignof(Val)));
    parked = iron_match_unhold(&arm);
    TEST_ASSERT_NOT_NULL(parked);
    TEST_ASSERT_TRUE(iron_lent_guarded_in(parked, sizeof(Val)));
    iron_match_parked_free(parked, _Alignof(Val));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    IRON_LENT_UNGUARD(&round);
}

/* The held value is a part of the element a loop reads (a field): the
 * guard of the element stays where it is, and an entry on the parked
 * block stands for it, under its key and its index. */
void test_parked_part_is_guarded_for_the_element_it_was_in(void) {
    Val buf[2] = { { 1, 1 }, { 2, 2 } };
    int span = 0, round = 0, arm = 0;
    iron_lent_guard_span(&span, buf, sizeof(Val), 2);
    iron_match_hold(&buf[1].payload, &arm);
    TEST_ASSERT_TRUE(iron_match_park(&buf[1].payload, sizeof(int64_t), _Alignof(int64_t)));
    void *parked = iron_match_unhold(&arm);
    TEST_ASSERT_NOT_NULL(parked);
    TEST_ASSERT_TRUE(iron_lent_guarded_in(parked, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[1], sizeof(Val)));
    /* round 0 is not the round of that element */
    IRON_LENT_GUARD_SPAN_NEXT(&span, 0, NULL);
    TEST_ASSERT_TRUE(iron_lent_guarded_in(parked, sizeof(int64_t)));
    /* round 1 takes the element and what stands for it */
    IRON_LENT_GUARD_SPAN_NEXT(&span, 1, &round);
    TEST_ASSERT_TRUE(iron_lent_guarded_in(parked, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[1], sizeof(Val)));
    IRON_LENT_UNGUARD(&round);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(parked, sizeof(int64_t)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[1], sizeof(Val)));
    iron_match_parked_free(parked, _Alignof(int64_t));
    IRON_LENT_UNGUARD(&span);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));

    /* without a guard of its own the round lets the element go, and what
     * stands for it with it */
    iron_lent_guard_span(&span, buf, sizeof(Val), 2);
    iron_match_hold(&buf[0].payload, &arm);
    TEST_ASSERT_TRUE(iron_match_park(&buf[0].payload, sizeof(int64_t), _Alignof(int64_t)));
    parked = iron_match_unhold(&arm);
    TEST_ASSERT_TRUE(iron_lent_guarded_in(parked, sizeof(int64_t)));
    IRON_LENT_GUARD_SPAN_NEXT(&span, 0, NULL);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(parked, sizeof(int64_t)));
    iron_match_parked_free(parked, _Alignof(int64_t));
    IRON_LENT_UNGUARD(&span);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_unheld_place_is_released_at_once);
    RUN_TEST(test_release_waits_for_the_arm);
    RUN_TEST(test_arm_without_a_release_parks_nothing);
    RUN_TEST(test_two_arms_of_one_value_share_it);
    RUN_TEST(test_arm_entered_after_the_change_holds_the_new_value);
    RUN_TEST(test_same_key_twice_ends_the_newest);
    RUN_TEST(test_hold_follows_a_moved_element);
    RUN_TEST(test_hold_follows_a_shift_down);
    RUN_TEST(test_hold_follows_a_shift_up);
    RUN_TEST(test_view_in_a_shifted_element_moves_with_it);
    RUN_TEST(test_view_of_a_copy_stays_when_its_element_shifts);
    RUN_TEST(test_view_goes_to_the_parked_binding);
    RUN_TEST(test_view_generation_ends_when_the_value_is_parked);
    RUN_TEST(test_view_generation_ends_with_the_arm);
    RUN_TEST(test_view_of_a_moved_element_parks_the_copy);
    RUN_TEST(test_value_given_for_a_place_is_what_is_parked);
    RUN_TEST(test_over_aligned_value_is_parked_aligned);
    RUN_TEST(test_hold_follows_a_reversed_element);
    RUN_TEST(test_reverse_twice_brings_the_hold_back);
    RUN_TEST(test_parked_hold_is_not_moved_by_a_reverse);
    RUN_TEST(test_view_in_a_reversed_element_moves_with_it);
    RUN_TEST(test_view_of_a_copy_stays_when_its_element_is_reversed);
    RUN_TEST(test_round_copy_is_refreshed_after_a_change_in_place);
    RUN_TEST(test_round_whose_element_was_replaced_keeps_its_copy);
    RUN_TEST(test_guard_answers_for_its_bytes_while_the_hold_is_armed);
    RUN_TEST(test_guard_of_an_object_answers_for_all_of_it);
    RUN_TEST(test_guard_of_a_parked_value_is_not_in_force);
    RUN_TEST(test_guard_without_a_hold_ends_when_it_is_taken_back);
    RUN_TEST(test_guard_follows_shift_reverse_and_move);
    RUN_TEST(test_guards_of_two_keys_end_separately);
    RUN_TEST(test_round_guard_counts_only_where_a_drop_block_runs);
    RUN_TEST(test_round_guard_follows_its_element);
    RUN_TEST(test_span_guard_gives_up_one_element_a_round);
    RUN_TEST(test_span_guard_follows_what_moves_element_by_element);
    RUN_TEST(test_span_guard_out_of_order_and_empty);
    RUN_TEST(test_span_guard_ends_with_the_release_of_the_copy);
    RUN_TEST(test_round_guard_follows_a_parked_value);
    RUN_TEST(test_parked_part_is_guarded_for_the_element_it_was_in);
    RUN_TEST(test_many_holds);
    return UNITY_END();
}
