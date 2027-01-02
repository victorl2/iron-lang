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
 * copied out to be released.
 *
 * The guards a thread keeps to itself (#3558): every thread that asks finds
 * them, they end wherever they lie by then, any number of them, also those
 * of a thread that is gone, and nothing is counted once they have ended. */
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

/* The hold of a round over a view (#2759, #2774). The value owns two
 * parts: one that is counted and one that the round has pinned. */
typedef struct { const void *counted; const void *pinned; } Owner;
static int s_walks;
static bool owner_same(const void *a, const void *b) {
    const Owner *x = a, *y = b;
    return x->counted == y->counted && x->pinned == y->pinned;
}
static bool owner_pins(const void *v, IronPartSeen seen, const void *arg) {
    const Owner *o = v;
    s_walks++;
    return o->pinned && seen(o->pinned, arg);
}
static bool owner_parks(Owner now, const char *as, size_t size) {
    static int text, list;
    Owner place = { &text, &list }, key = place;
    if (now.counted == (const void *)1) now.counted = &text;
    if (now.pinned == (const void *)1) now.pinned = &list;
    iron_match_hold_round_view(&place, &key, sizeof(Owner), owner_same, "Owner", owner_pins);
    place = now;
    bool parked = iron_match_park_as(&place, size, _Alignof(Owner), as);
    Owner *p = iron_match_unhold(&key);
    TEST_ASSERT_EQUAL_INT(parked, p != NULL);
    if (p) TEST_ASSERT_EQUAL_INT(0, memcmp(p, &now, sizeof(now)));
    if (p) iron_match_parked_free(p, _Alignof(Owner));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
    return parked;
}

void test_round_over_a_view_waits_for_the_value_it_read(void) {
    static int other, another;
    const void *const was = (const void *)1;     /* what the value owned at the start */
    TEST_ASSERT_TRUE(owner_parks((Owner){ was, was }, "Owner", sizeof(Owner)));
    /* changed where it is: the pinned part is still there, or it is not */
    TEST_ASSERT_TRUE(owner_parks((Owner){ &other, was }, "Owner", sizeof(Owner)));
    TEST_ASSERT_TRUE(owner_parks((Owner){ NULL, was }, "Owner", sizeof(Owner)));
    TEST_ASSERT_FALSE(owner_parks((Owner){ was, &another }, "Owner", sizeof(Owner)));
    TEST_ASSERT_FALSE(owner_parks((Owner){ was, NULL }, "Owner", sizeof(Owner)));
    TEST_ASSERT_FALSE(owner_parks((Owner){ &other, &another }, "Owner", sizeof(Owner)));
    /* the bytes of another type, or of none that is known, are not walked */
    s_walks = 0;
    TEST_ASSERT_FALSE(owner_parks((Owner){ &other, was }, "Other", sizeof(Owner)));
    TEST_ASSERT_FALSE(owner_parks((Owner){ &other, was }, NULL, sizeof(Owner)));
    TEST_ASSERT_FALSE(owner_parks((Owner){ &other, was }, "Owner", sizeof(Owner) / 2));
    TEST_ASSERT_EQUAL_INT(0, s_walks);
}

/* The hold of an operation on a part of what it is lent (#2974). `now` is
 * what the place has when it is given another value, `as` the type it is
 * released as. */
static bool s_handed_out;
static bool lent_parks(Owner now, const char *as, bool sure, bool in_round) {
    static int text, list;
    Owner buf[2] = { { &text, &list }, { &text, &list } }, key[2] = { buf[0], buf[1] }, slot = buf[0];
    if (now.counted == (const void *)1) now.counted = &text;
    if (now.pinned == (const void *)1) now.pinned = &list;
    if (in_round) iron_match_hold_round(&buf[0], &slot, sizeof(Owner));
    iron_match_hold_lent(&buf[0], &key[0], sizeof(Owner), owner_same, "Owner", owner_pins, key, sure);
    iron_lent_guard_object(key, &buf[0], sizeof(buf));
    if (s_handed_out) iron_match_left_slow(&buf[0], sizeof(Owner));
    buf[0] = now;
    bool waits = !iron_lent_guarded_held(&buf[0], sizeof(Owner), as);
    /* a part with no hold is guarded whatever the other one has */
    TEST_ASSERT_TRUE(iron_lent_guarded_held(&buf[1], sizeof(Owner), as));
    TEST_ASSERT_TRUE(iron_lent_guarded_held_parts(&buf[1], sizeof(Owner)));
    Owner out = buf[0];
    IRON_MATCH_MOVED(&buf[0], &out, sizeof(Owner));
    buf[0] = (Owner){ NULL, NULL };
    bool parked = iron_match_park_as(&out, sizeof(Owner), _Alignof(Owner), as);
    if (waits) {
        /* the value the place has now is not the one that was lent */
        TEST_ASSERT_TRUE(parked);
        TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[0], sizeof(Owner)));
        TEST_ASSERT_FALSE(iron_lent_guarded_in(&out, sizeof(Owner)));
        TEST_ASSERT_FALSE(iron_match_park_as(&buf[0], sizeof(Owner), _Alignof(Owner), as));
    }
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[1], sizeof(Owner)));
    IRON_LENT_UNGUARD(key);
    void *p = iron_match_unhold(&key[0]);
    if (waits && !in_round) TEST_ASSERT_NOT_NULL(p);
    if (p) iron_match_parked_free(p, _Alignof(Owner));
    if (in_round) {
        p = iron_match_unhold(&slot);
        if (p) iron_match_parked_free(p, _Alignof(Owner));
    }
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
    return waits;
}

void test_part_of_a_lent_value_waits_for_the_operation(void) {
    static int other, another;
    const void *const was = (const void *)1;
    TEST_ASSERT_TRUE(lent_parks((Owner){ was, was }, "Owner", true, false));
    TEST_ASSERT_TRUE(lent_parks((Owner){ was, was }, "Owner", false, false));
    /* all it owns was changed where it is: the place says it is the value */
    TEST_ASSERT_TRUE(lent_parks((Owner){ &other, &another }, "Owner", true, false));
    TEST_ASSERT_FALSE(lent_parks((Owner){ &other, &another }, "Owner", false, false));
    /* ... and so does a round that holds the place and has parked nothing */
    TEST_ASSERT_TRUE(lent_parks((Owner){ &other, &another }, "Owner", false, true));
    /* handed out (pop, take): another value may be there by now */
    s_handed_out = true;
    TEST_ASSERT_TRUE(lent_parks((Owner){ was, was }, "Owner", true, false));
    TEST_ASSERT_FALSE(lent_parks((Owner){ &other, &another }, "Owner", true, false));
    s_handed_out = false;
    /* the bytes of another type are not that value */
    TEST_ASSERT_FALSE(lent_parks((Owner){ &other, &another }, "Other", true, false));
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

/* The bytes an operation reads a copy of (#2391): a receiver that lies
 * inside them is in use, bytes that only hold them are not, and the entry
 * counts while the hold of its key is armed. */
void test_copy_guard_answers_for_what_lies_inside(void) {
    struct { int64_t tag; struct { int64_t a; int64_t b; } data; } place = { 1, { 2, 3 } };
    int key = 0;
    iron_match_hold(&place, &key);
    iron_lent_copy_guard(&key, &place.data, sizeof(place.data));
    TEST_ASSERT_TRUE(iron_lent_copy_holds(&place.data, sizeof(place.data)));    /* the implementor */
    TEST_ASSERT_TRUE(iron_lent_copy_holds(&place.data.b, sizeof(place.data.b))); /* a part of it */
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&place, sizeof(place)));             /* what holds the value */
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&place.tag, sizeof(place.tag)));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&key, sizeof(key)));
    /* It does not answer for a release. */
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&place.data.b, sizeof(place.data.b)));
    TEST_ASSERT_NULL(iron_match_unhold(&key));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&place.data, sizeof(place.data)));
}

void test_copy_guard_of_a_parked_value_is_not_in_force(void) {
    struct { int64_t tag; struct { int64_t a; } data; } place = { 1, { 2 } };
    int key = 0;
    iron_match_hold(&place, &key);
    iron_lent_copy_guard(&key, &place.data, sizeof(place.data));
    TEST_ASSERT_TRUE(iron_lent_copy_holds(&place.data, sizeof(place.data)));
    /* The whole value is assigned: the operation reads the parked one, and
     * the value that took its place may be changed. */
    TEST_ASSERT_TRUE(iron_match_park(&place, sizeof(place), _Alignof(int64_t)));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&place.data, sizeof(place.data)));
    void *p = iron_match_unhold(&key);
    TEST_ASSERT_NOT_NULL(p);
    iron_match_parked_free(p, _Alignof(int64_t));
}

void test_copy_guard_without_a_hold_ends_when_it_is_taken_back(void) {
    Val column[2] = { { 7, 10 }, { 7, 20 } };
    int key = 0;
    iron_lent_copy_guard(&key, &column[1], sizeof(column[1]));
    TEST_ASSERT_TRUE(iron_lent_copy_holds(&column[1], sizeof(column[1])));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&column[0], sizeof(column[0])));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&column[0], sizeof(column)));        /* the whole column */
    /* The element moves inside its list: the entry follows. */
    IRON_LENT_GUARD_MOVED(&column[1], &column[0], sizeof(column[1]));
    TEST_ASSERT_TRUE(iron_lent_copy_holds(&column[0], sizeof(column[0])));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&column[1], sizeof(column[1])));
    iron_lent_unguard(&key);
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&column[0], sizeof(column[0])));
}

void test_copy_guard_of_an_object_answers_for_its_replacement(void) {
    struct { int64_t n; struct { int64_t a, b; } part; int64_t m; } place = { 1, { 2, 3 }, 4 };
    int key = 0, other = 0;
    iron_lent_copy_guard_object(&key, &place.part, sizeof(place.part));
    TEST_ASSERT_TRUE(iron_lent_copy_holds(&place.part.b, sizeof(place.part.b)));
    TEST_ASSERT_TRUE(iron_lent_copy_replaced(&place.part, sizeof(place.part)));  /* the object */
    TEST_ASSERT_TRUE(iron_lent_copy_replaced(&place, sizeof(place)));            /* what holds it */
    TEST_ASSERT_FALSE(iron_lent_copy_replaced(&place.n, sizeof(place.n)));       /* a field beside it */
    TEST_ASSERT_FALSE(iron_lent_copy_replaced(&place.m, sizeof(place.m)));
    TEST_ASSERT_FALSE(iron_lent_copy_replaced(&place.part.a, sizeof(place.part.a))); /* a part of it */
    /* Bytes recorded for a value that is not such an object do not answer. */
    iron_lent_copy_guard(&other, &place.m, sizeof(place.m));
    TEST_ASSERT_FALSE(iron_lent_copy_replaced(&place.m, sizeof(place.m)));
    iron_lent_unguard(&other);
    iron_lent_unguard(&key);
    TEST_ASSERT_FALSE(iron_lent_copy_replaced(&place, sizeof(place)));
}

void test_copy_guard_of_a_place_answers_for_an_array_inside_it(void) {
    struct { int64_t n; int64_t arr[4]; int64_t m; } place = { 1, { 2, 3, 4, 5 }, 6 };
    int key = 0;
    iron_lent_copy_guard_place(&key, &place, sizeof(place));
    TEST_ASSERT_TRUE(iron_lent_copy_rearranged(&place.arr, sizeof(place.arr), 0));   /* an array in it */
    TEST_ASSERT_TRUE(iron_lent_copy_rearranged(&place, sizeof(place), 0));           /* the value itself */
    /* An array the value is an element of does not lie in it. */
    struct { int64_t before; int64_t all[8]; } around = { 0, { 0 } };
    TEST_ASSERT_FALSE(iron_lent_copy_rearranged(&around, sizeof(around), 0));
    TEST_ASSERT_FALSE(iron_lent_copy_rearranged((const char *)&place - 8, sizeof(place) + 16, 0));
    /* Such an entry is no record of an object: a method of the value, a
     * store into it and its replacement do not ask it. */
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&place, sizeof(place)));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&place.n, sizeof(place.n)));
    TEST_ASSERT_FALSE(iron_lent_copy_replaced(&place, sizeof(place)));
    iron_lent_unguard(&key);
    TEST_ASSERT_FALSE(iron_lent_copy_rearranged(&place.arr, sizeof(place.arr), 0));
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

/* A sort_by tells the holds the order it makes: from[i] is where the value
 * at i comes from. A rotation is no order of a reverse, and not its own
 * inverse (#4113). */
void test_hold_follows_a_rotated_element(void) {
    Elem elems[4] = { { 1, { 1, 10 } }, { 2, { 1, 20 } }, { 3, { 1, 30 } }, { 4, { 1, 40 } } };
    const Elem old[4] = { elems[0], elems[1], elems[2], elems[3] };
    const size_t from[4] = { 1, 2, 0, 3 };
    Val first = elems[0].v, last = elems[3].v;
    released = 0;
    iron_match_hold(&elems[0].v, &first);
    iron_match_hold(&elems[3].v, &last);
    iron_list_permuting(elems, 4, sizeof(Elem), from);
    for (size_t i = 0; i < 4; i++) elems[i] = old[from[i]];
    val_free(&elems[0].v);
    val_free(&elems[1].v);
    TEST_ASSERT_EQUAL_INT(2, released);     /* neither is held */
    val_free(&elems[2].v);                  /* the matched value, where it went */
    val_free(&elems[3].v);                  /* this one stayed */
    TEST_ASSERT_EQUAL_INT(2, released);
    end_arm(&first, 10);
    end_arm(&last, 40);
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

/* The guard of the cell a large implementor lies in, which a copy is read
 * from (#2891): keyed by the copy, any byte of the cell counts, as for an
 * object (the implementor can be all of its only field, and the cell is
 * released whole by the drop of an interface value nothing parks). `how`
 * is the guard of the place: that of an operation counts every release,
 * that of a round only where a `drop` block runs, and the copy of a loop
 * over an array that does not guard its elements guards nothing. */
void test_cell_guard_takes_the_kind_of_its_place(void) {
    Val cell[3] = { { 1, 1 }, { 2, 2 }, { 3, 3 } };
    Val copy = cell[1];
    iron_lent_guard_cell(&copy, &cell[1], sizeof(Val), IRON_LENT_CELL_OPERATION, NULL);
    TEST_ASSERT_EQUAL_UINT64(1, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&cell[1], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&cell[1].payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_part(&cell[1].payload, sizeof(int64_t)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&cell[0], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&cell[2], sizeof(Val)));
    IRON_LENT_UNGUARD(&copy);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&cell[1], sizeof(Val)));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));

    iron_lent_guard_cell(&copy, &cell[1], sizeof(Val), IRON_LENT_CELL_ROUND, NULL);
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&cell[1], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guard_hit_round());
    TEST_ASSERT_FALSE(iron_lent_guarded_part(&cell[1].payload, sizeof(int64_t)));
    IRON_LENT_UNGUARD(&copy);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));

    /* The cell of the value a type match is lent (#2972): as an operation. */
    iron_lent_guard_cell(&copy, &cell[1], sizeof(Val), IRON_LENT_CELL_SUBJECT, NULL);
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&cell[1], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guard_hit_round());
    TEST_ASSERT_TRUE(iron_lent_guarded_part(&cell[1].payload, sizeof(int64_t)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&cell[0], sizeof(Val)));
    IRON_LENT_UNGUARD(&copy);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));

    iron_lent_guard_cell(&copy, &cell[1], sizeof(Val), IRON_LENT_CELL_NONE, NULL);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&cell[1], sizeof(Val)));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
}

/* The cell a loop over an array of fixed size or a bounded vector copied
 * (IRON_LENT_CELL_LOOP, #2891) is guarded as the elements of the array are
 * (#2398): from the start of the loop, and by the guard of the round of
 * its element from the start of that round, until the round is done with
 * its variable; a round that keeps no guard ends it. The copy of a cell
 * may own a cell copied in turn, which goes with it, and so does what a
 * hold of a part of the element recorded under its key in the loop's
 * copy. The cells of the other elements are left alone. */
void test_cell_guard_of_a_loop_goes_to_the_round_of_its_element(void) {
    Val cell[3] = { { 1, 1 }, { 2, 2 }, { 3, 3 } };   /* where the array keeps them */
    Val copy[3] = { cell[0], cell[1], cell[2] };       /* the copies the loop reads */
    Val *loop[2] = { &copy[0], &copy[1] };             /* the loop's copy of the array */
    int round = 0;
    iron_lent_guard_cell(&copy[0], &cell[0], sizeof(Val), IRON_LENT_CELL_LOOP, &loop[0]);
    iron_lent_guard_cell(&copy[1], &cell[1], sizeof(Val), IRON_LENT_CELL_LOOP, &loop[1]);
    /* a cell owned from the copy of the first */
    iron_lent_guard_cell(&copy[2], &cell[2], sizeof(Val), IRON_LENT_CELL_LOOP, &copy[0].payload);
    TEST_ASSERT_EQUAL_UINT64(3, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&cell[0].payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guard_hit_round());
    TEST_ASSERT_FALSE(iron_lent_guarded_part(&cell[0].payload, sizeof(int64_t)));

    /* the round of the first element starts, with a guard of its own */
    IRON_LENT_GUARD_CELLS_NEXT(&loop[0], sizeof(loop[0]), &round);
    TEST_ASSERT_EQUAL_UINT64(3, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&cell[0].payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&cell[2].payload, sizeof(int64_t)));
    /* the round is done with its variable: its cells may be released, and
     * the cell of the element still to be read may not */
    IRON_LENT_UNGUARD(&round);
    TEST_ASSERT_EQUAL_UINT64(1, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&cell[0].payload, sizeof(int64_t)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&cell[2].payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&cell[1].payload, sizeof(int64_t)));
    /* the copies are freed when the round ends: nothing is left under them */
    IRON_LENT_UNGUARD(&copy[0]);
    IRON_LENT_UNGUARD(&copy[2]);
    TEST_ASSERT_EQUAL_UINT64(1, atomic_load(&iron_lent_guard_count));

    /* a round that keeps no guard ends that of its cell */
    IRON_LENT_GUARD_CELLS_NEXT(&loop[1], sizeof(loop[1]), NULL);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&cell[1].payload, sizeof(int64_t)));

    /* a cell that is not yet handed over ends with its copy (a way out of
     * the loop before the round of its element) */
    iron_lent_guard_cell(&copy[1], &cell[1], sizeof(Val), IRON_LENT_CELL_LOOP, &loop[1]);
    IRON_LENT_UNGUARD(&copy[1]);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));

    /* what a hold of a part of the element recorded under its key, which
     * lies in the loop's copy, goes to the round as well */
    iron_lent_copy_guard(&loop[0], &cell[0], sizeof(Val));
    iron_lent_copy_guard(&loop[1], &cell[1], sizeof(Val));
    IRON_LENT_GUARD_CELLS_NEXT(&loop[0], sizeof(loop[0]), &round);
    IRON_LENT_UNGUARD(&loop[0]);
    TEST_ASSERT_EQUAL_UINT64(2, atomic_load(&iron_lent_guard_count));
    IRON_LENT_UNGUARD(&round);
    TEST_ASSERT_EQUAL_UINT64(1, atomic_load(&iron_lent_guard_count));
    IRON_LENT_UNGUARD(&loop[1]);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
}

/* An enum or an interface value with a `drop` block in it asks the guards
 * of rounds alone before it is parked (iron_lent_guarded_round, #2382):
 * a part of the element a round guards is one, bytes beside it are not,
 * and the guard of a value lent to an operation is not asked, so what was
 * parked for an operation still is. */
void test_round_guard_is_asked_before_a_value_is_parked(void) {
    Val buf[3] = { { 1, 1 }, { 2, 2 }, { 3, 3 } };
    int round = 0, lent = 0;
    TEST_ASSERT_FALSE(iron_lent_guarded_round(&buf[1].payload, sizeof(int64_t)));
    iron_lent_guard_round(&round, &buf[1], sizeof(Val));
    iron_lent_guard_object(&lent, &buf[0], sizeof(Val));
    TEST_ASSERT_TRUE(iron_lent_guarded_round(&buf[1].payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guard_hit_round());
    TEST_ASSERT_TRUE(iron_lent_guarded_round(&buf[1], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guarded_round(&buf[2], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guarded_round(&buf[0].payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0].payload, sizeof(int64_t)));
    TEST_ASSERT_FALSE(iron_lent_guarded_round(NULL, sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guarded_round(&buf[1], 0));
    IRON_LENT_UNGUARD(&round);
    TEST_ASSERT_FALSE(iron_lent_guarded_round(&buf[1].payload, sizeof(int64_t)));
    iron_lent_unguard(&lent);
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

/* The hold of a list stage over an array (iron_match_hold_stage, #2670)
 * parks what is released at its place, and stops no move: a value that is
 * handed out takes the hold off the place, and what comes to lie there is
 * released at once. */
void test_stage_hold_parks_and_lets_a_value_be_handed_out(void) {
    Val buf[3] = { { 1, 1 }, { 2, 2 }, { 3, 3 } };
    Val slot[3] = { buf[0], buf[1], buf[2] };
    for (int i = 0; i < 3; i++) iron_match_hold_stage(&buf[i], &slot[i], sizeof(Val));
    /* the first is replaced: parked once, the next value there is not */
    TEST_ASSERT_TRUE(iron_match_park(&buf[0], sizeof(Val), _Alignof(Val)));
    TEST_ASSERT_FALSE(iron_match_park(&buf[0], sizeof(Val), _Alignof(Val)));
    /* the last is handed out */
    TEST_ASSERT_FALSE(iron_match_held_in(&buf[2], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_match_park(&buf[2], sizeof(Val), _Alignof(Val)));
    /* another hold on the same place stops the move all the same */
    Val arm = buf[1];
    iron_match_hold(&buf[1], &arm);
    TEST_ASSERT_TRUE(iron_match_held_in(&buf[1], sizeof(Val)));
    TEST_ASSERT_NULL(iron_match_unhold(&arm));
    void *p = iron_match_unhold(&slot[0]);
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQUAL_INT64(1, ((Val *)p)->payload);
    iron_match_parked_free(p, _Alignof(Val));
    TEST_ASSERT_NULL(iron_match_unhold(&slot[1]));
    TEST_ASSERT_NULL(iron_match_unhold(&slot[2]));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
}

/* A round that holds the place of an enum or an interface value in its
 * element (iron_match_hold_round) lets the value released there go: it is
 * parked for the round. The hold of another round says nothing for a
 * round that holds nothing, and the guard of a value that is parked ends
 * with the park instead of staying on the copy it was released from
 * (#2382 with #2326). */
void test_round_guard_lets_go_what_its_own_round_parks(void) {
    Val buf[2] = { { 1, 1 }, { 2, 2 } };
    Val slot_a = buf[0], slot_b = buf[0];
    int ga = 0, gb = 0, gc = 0;
    /* round A holds the place and guards it; round C guards and holds nothing */
    iron_match_hold_round(&buf[0], &slot_a, sizeof(Val));
    iron_lent_guard_round_held(&ga, &buf[0], sizeof(Val), &slot_a, sizeof(Val));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guarded_held(&buf[0], sizeof(Val), NULL));
    TEST_ASSERT_FALSE(iron_lent_guarded_round(&buf[0], sizeof(Val)));
    iron_lent_guard_round(&gc, &buf[0], sizeof(Val));
    TEST_ASSERT_TRUE(iron_lent_guarded_held(&buf[0], sizeof(Val), NULL));
    TEST_ASSERT_TRUE(iron_lent_guarded_round(&buf[0], sizeof(Val)));
    IRON_LENT_UNGUARD(&gc);
    /* round B holds and guards too: both let the value go */
    iron_match_hold_round(&buf[0], &slot_b, sizeof(Val));
    iron_lent_guard_round_held(&gb, &buf[0], sizeof(Val), &slot_b, sizeof(Val));
    TEST_ASSERT_FALSE(iron_lent_guarded_held(&buf[0], sizeof(Val), NULL));
    /* a guard whose slot holds another place counts */
    TEST_ASSERT_FALSE(iron_lent_guarded_held(&buf[1], sizeof(Val), NULL));
    iron_lent_guard_round_held(&gc, &buf[1], sizeof(Val), &slot_a, sizeof(Val));
    TEST_ASSERT_TRUE(iron_lent_guarded_held(&buf[1], sizeof(Val), NULL));
    IRON_LENT_UNGUARD(&gc);
    /* the assignment: moved to a copy, parked from there */
    Val out = buf[0];
    IRON_MATCH_MOVED(&buf[0], &out, sizeof(Val));
    TEST_ASSERT_FALSE(iron_lent_guarded_round(&out, sizeof(Val)));
    TEST_ASSERT_TRUE(iron_match_park(&out, sizeof(Val), _Alignof(Val)));
    /* nothing guards the copy any more, nor the place, which has another value */
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&out, sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[0], sizeof(Val)));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    IRON_LENT_UNGUARD(&gb);
    void *pb = iron_match_unhold(&slot_b);
    TEST_ASSERT_NULL(pb);                       /* round A still waits */
    IRON_LENT_UNGUARD(&ga);
    void *pa = iron_match_unhold(&slot_a);
    TEST_ASSERT_NOT_NULL(pa);
    TEST_ASSERT_EQUAL_INT64(1, ((Val *)pa)->payload);
    iron_match_parked_free(pa, _Alignof(Val));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
}

/* What a round that holds the places of its enums lets go besides them:
 * a second value at a place it has parked, and a value whose objects with
 * a `drop` block all lie in such parts (the guard inside it ends). A round
 * that holds nothing stops both, and `pop()` of what it guards (#2382). */
void test_round_guard_and_the_places_its_round_holds(void) {
    Val buf[2] = { { 1, 1 }, { 2, 2 } };
    Val slot = buf[0];
    int g = 0, view = 0;
    iron_match_hold_round(&buf[0].payload, &slot.payload, sizeof(int64_t));
    iron_lent_guard_round_held(&g, &buf[0], sizeof(Val), &slot, sizeof(Val));
    /* the whole element counts, the held part does not when it would be parked */
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0].payload, sizeof(int64_t)));
    TEST_ASSERT_FALSE(iron_lent_guarded_round(&buf[0].payload, sizeof(int64_t)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[1], sizeof(Val)));
    /* parked: what is at the place now is another value */
    TEST_ASSERT_TRUE(iron_match_park(&buf[0].payload, sizeof(int64_t), _Alignof(int64_t)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[0].payload, sizeof(int64_t)));
    TEST_ASSERT_FALSE(iron_lent_guarded_round(&buf[0].payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0].tag, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0], sizeof(Val)));
    /* a round that holds nothing guards the same element */
    iron_lent_guard_round(&view, &buf[0], sizeof(Val));
    TEST_ASSERT_TRUE(iron_lent_guarded_held_parts(&buf[0], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0].payload, sizeof(int64_t)));
    IRON_LENT_UNGUARD(&view);
    /* the whole value, with its objects in held parts alone: let go, and the guard ends */
    TEST_ASSERT_EQUAL_UINT64(1, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_FALSE(iron_lent_guarded_held_parts(&buf[0], sizeof(Val)));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[0], sizeof(Val)));
    IRON_LENT_UNGUARD(&g);
    void *p = iron_match_unhold(&slot.payload);
    TEST_ASSERT_NOT_NULL(p);
    iron_match_parked_free(p, _Alignof(int64_t));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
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

/* What is in the element when the round begins (#2659): an element of two
 * optionals, each of which may hold an object with a `drop` block. */
typedef struct { bool has; Val value; } Maybe;
typedef struct { Maybe a, b; } Couple;
static void pair_live(const void *value, IronLentLivePart part, void *to) {
    const Couple *p = value;
    if (p->a.has) part(to, &p->a.value, sizeof(Val), true);
    if (p->b.has) part(to, &p->b.value, sizeof(Val), true);
}

void test_round_guards_what_is_in_the_element(void) {
    Couple buf = { { false, { 0, 0 } }, { true, { 2, 2 } } };
    int round = 0;
    uint64_t holds = atomic_load(&iron_match_hold_count);
    iron_lent_guard_round_live(&round, &buf, sizeof(buf), NULL, 0, pair_live);
    TEST_ASSERT_EQUAL_UINT64(1, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf.a, sizeof(Maybe)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf.b, sizeof(Maybe)));
    TEST_ASSERT_TRUE(iron_lent_guard_hit_round());
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf, sizeof(buf)));
    /* what is stored there under the round is no value it reads */
    buf.a = (Maybe){ true, { 3, 3 } };
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf.a, sizeof(Maybe)));
    /* a part of the object is not the object */
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf.b.value.payload, sizeof(int64_t)));
    IRON_LENT_UNGUARD(&round);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_EQUAL_UINT64(holds, atomic_load(&iron_match_hold_count));
}

/* A loop over an array walks an element at the first change that touches
 * it, and the round of an element takes all that was found in it. */
void test_span_walks_an_element_before_it_changes(void) {
    Couple buf[4] = { { { true, { 1, 1 } }, { true, { 2, 2 } } }, { { false, { 0, 0 } }, { false, { 0, 0 } } },
                    { { true, { 3, 3 } }, { true, { 4, 4 } } }, { { false, { 0, 0 } }, { true, { 5, 5 } } } };
    int span = 0, round = 0;
    uint64_t holds = atomic_load(&iron_match_hold_count);
    iron_lent_guard_span_live(&span, buf, sizeof(Couple), 4, NULL, 0, pair_live);
    TEST_ASSERT_EQUAL_UINT64(1, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[1], sizeof(Couple)));
    TEST_ASSERT_EQUAL_UINT64(2, atomic_load(&iron_lent_guard_count));   /* before it and behind it */
    buf[1].a = (Maybe){ true, { 9, 9 } };
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[1], sizeof(Couple)));
    IRON_LENT_ROUND_SETTLE(&buf[2].a, sizeof(Maybe));
    buf[2].a.has = false;
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[2].a, sizeof(Maybe)));     /* (walked before) */
    TEST_ASSERT_EQUAL_UINT64(4, atomic_load(&iron_lent_guard_count));
    IRON_LENT_GUARD_SPAN_NEXT(&span, 2, &round);
    IRON_LENT_UNGUARD(&span);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[0], sizeof(Couple)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[3], sizeof(Couple)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[2].a, sizeof(Maybe)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[2].b, sizeof(Maybe)));
    IRON_LENT_UNGUARD(&round);
    /* a round takes an element that no change touched */
    iron_lent_guard_span_live(&span, buf, sizeof(Couple), 4, NULL, 0, pair_live);
    IRON_LENT_GUARD_SPAN_NEXT(&span, 3, &round);
    IRON_LENT_UNGUARD(&span);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[3].a, sizeof(Maybe)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[3].b, sizeof(Maybe)));
    IRON_LENT_UNGUARD(&round);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_EQUAL_UINT64(holds, atomic_load(&iron_match_hold_count));
}

/* An object with a `drop` block whose only field is assigned: the value of
 * the field leaves with bytes that are all of the object, which stays. */
void test_guard_stays_when_the_only_field_leaves(void) {
    Val buf = { 1, 1 }, out = { 0, 0 };
    int round = 0;
    uint64_t holds = atomic_load(&iron_match_hold_count);
    iron_lent_guard_round_own(&round, &buf, sizeof(buf), NULL, 0);
    IRON_REPLACED(&buf, &out, &out);
    IRON_REPLACED_END(&out);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&out, sizeof(out)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf, sizeof(buf)));
    /* the field is an enum: releasing it is not releasing the object */
    TEST_ASSERT_FALSE(iron_lent_guarded_round(&buf, sizeof(buf)));
    IRON_LENT_UNGUARD(&round);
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

/* Where the elements of a loop over an array are (#3042): a guard taken on
 * the loop variable goes to the element, wherever that lies by then. */
static bool lent_at(const Val *place) { return iron_lent_guarded_in(place, sizeof *place); }

void test_track_moves_a_guard_to_the_element(void) {
    Val buf[4] = { { 1, 1 }, { 2, 2 }, { 3, 3 }, { 0, 0 } }, var = { 1, 1 };
    int span = 0, round = 0, call = 0;
    iron_lent_track_span(&span, buf, sizeof(Val), 3, NULL, NULL);
    /* the note itself guards nothing */
    TEST_ASSERT_TRUE(atomic_load(&iron_lent_guard_count) > 0);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[3], sizeof(Val)));
    iron_lent_track_next(&span, 0, &round);
    IRON_MATCH_REVERSED(buf, 3, sizeof(Val));                       /* now at 2 */
    IRON_MATCH_SHIFTED(&buf[0], &buf[1], 3 * sizeof(Val));          /* now at 3 */
    iron_lent_guard_object(&call, &var, sizeof var);
    iron_lent_copy_guard_object(&call, &var.payload, sizeof var.payload);
    iron_lent_guard_to_round(&call, &var, sizeof var, &round);
    TEST_ASSERT_FALSE(lent_at(&var));
    TEST_ASSERT_TRUE(lent_at(&buf[3]));
    TEST_ASSERT_FALSE(lent_at(&buf[1]));
    TEST_ASSERT_TRUE(iron_lent_copy_replaced(&buf[3], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_copy_replaced(&buf[3].payload, sizeof buf[3].payload));
    TEST_ASSERT_FALSE(iron_lent_copy_replaced(&buf[3].tag, sizeof buf[3].tag));
    IRON_LENT_UNGUARD(&call);
    TEST_ASSERT_FALSE(lent_at(&buf[3]));
    IRON_LENT_UNGUARD(&round);
    IRON_LENT_UNGUARD(&span);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

/* A replaced element is no longer the one the round reads, and the part of
 * an element that was replaced is not either; what is left is guarded. */
void test_track_ends_with_what_is_replaced(void) {
    Val buf[2] = { { 1, 1 }, { 2, 2 } }, var = { 1, 1 };
    int span = 0, round = 0, call = 0;
    iron_lent_track_span(&span, buf, sizeof(Val), 2, NULL, NULL);
    iron_lent_track_next(&span, 0, &round);
    TEST_ASSERT_FALSE(iron_lent_copy_replaced(&buf[1], sizeof(Val)));   /* the other one */
    iron_lent_guard_object(&call, &var, sizeof var);
    iron_lent_guard_to_round(&call, &var, sizeof var, &round);
    TEST_ASSERT_TRUE(lent_at(&buf[0]));
    IRON_LENT_UNGUARD(&call);
    TEST_ASSERT_FALSE(iron_lent_copy_replaced(&buf[0].payload, sizeof buf[0].payload));
    iron_lent_guard_object(&call, &var, sizeof var);
    iron_lent_guard_to_round(&call, &var, sizeof var, &round);
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0].tag, sizeof buf[0].tag));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[0].payload, sizeof buf[0].payload));
    IRON_LENT_UNGUARD(&call);
    TEST_ASSERT_FALSE(iron_lent_copy_replaced(&buf[0], sizeof(Val)));   /* all of it goes */
    iron_lent_guard_object(&call, &var, sizeof var);
    iron_lent_guard_to_round(&call, &var, sizeof var, &round);
    TEST_ASSERT_FALSE(lent_at(&buf[0]));
    TEST_ASSERT_FALSE(lent_at(&var));
    IRON_LENT_UNGUARD(&call);
    /* the round of the replaced second element finds none */
    iron_lent_track_next(&span, 1, &round);
    iron_lent_guard_object(&call, &var, sizeof var);
    iron_lent_guard_to_round(&call, &var, sizeof var, &round);
    TEST_ASSERT_FALSE(lent_at(&buf[1]));
    IRON_LENT_UNGUARD(&call);
    IRON_LENT_UNGUARD(&round);
    IRON_LENT_UNGUARD(&span);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

/* An array in the variable of an outer loop is where the element of that
 * loop is. */
void test_track_of_an_array_in_an_outer_variable(void) {
    typedef struct { int64_t pad; Val xs[2]; } Row;
    Row rows[2] = { { 0, { { 1, 1 }, { 2, 2 } } }, { 0, { { 3, 3 }, { 4, 4 } } } }, o = rows[0];
    Val x = o.xs[1];
    int outer = 0, oround = 0, inner = 0, round = 0, call = 0;
    iron_lent_track_span(&outer, rows, sizeof(Row), 2, NULL, NULL);
    iron_lent_track_next(&outer, 0, &oround);
    IRON_MATCH_REVERSED(rows, 2, sizeof(Row));
    iron_lent_track_part(&inner, o.xs, sizeof(Val), 2, &o, &oround, NULL);
    IRON_MATCH_REVERSED(rows[1].xs, 2, sizeof(Val));
    iron_lent_track_next(&inner, 1, &round);
    iron_lent_guard_object(&call, &x, sizeof x);
    iron_lent_guard_to_round(&call, &x, sizeof x, &round);
    TEST_ASSERT_TRUE(lent_at(&rows[1].xs[0]));
    TEST_ASSERT_FALSE(lent_at(&rows[1].xs[1]));
    TEST_ASSERT_FALSE(lent_at(&rows[0].xs[0]));
    IRON_LENT_UNGUARD(&call);
    IRON_LENT_UNGUARD(&round);
    IRON_LENT_UNGUARD(&inner);
    IRON_LENT_UNGUARD(&oround);
    IRON_LENT_UNGUARD(&outer);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

/* The note ends with the block the array lies in, and the block is not let
 * go while a call reads a copy of what is in it. */
void test_track_ends_with_its_block(void) {
    Val *buf = malloc(2 * sizeof(Val)), var = { 1, 1 };
    memset(buf, 0, 2 * sizeof(Val));
    int span = 0, round = 0, call = 0;
    iron_lent_track_span(&span, buf, sizeof(Val), 2, buf, NULL);
    TEST_ASSERT_EQUAL_UINT64(1, atomic_load(&iron_list_pin_count));
    iron_lent_track_next(&span, 0, &round);
    TEST_ASSERT_EQUAL_UINT64(2, atomic_load(&iron_list_pin_count));
    iron_lent_guard_object(&call, &var, sizeof var);
    iron_lent_guard_to_round(&call, &var, sizeof var, &round);
    TEST_ASSERT_TRUE(iron_list_is_pinned(buf));
    IRON_LENT_UNGUARD(&call);
    /* asking whether the list may let go of its buffer ends the notes */
    TEST_ASSERT_FALSE(iron_list_is_pinned(buf));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_list_pin_count));
    iron_lent_track_span(&span, buf, sizeof(Val), 2, buf, NULL);
    IRON_LENT_HOME_GONE(buf);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_list_pin_count));
    free(buf);
}

/* An element that is handed out by value is found by its bytes when it is
 * about to be changed, wherever it was stored (#3104). */
static int same_val(const void *a, const void *b, bool fixed) {
    const Val *x = a, *y = b;
    if (x->tag != y->tag) return 0;
    return fixed || x->payload == y->payload;
}
static void parts_val(const void *el, IronLentPart part, void *to) {
    (void)el;
    part(to, 0, sizeof(Val), _Alignof(Val), same_val, "Val");
}
static void lend(int *call, const Val *var, int *round) {
    iron_lent_copy_guard_object(call, var, sizeof *var);
    iron_lent_guard_to_round(call, var, sizeof *var, round);
}
void test_track_finds_an_object_that_was_handed_out(void) {
    Val buf[3] = { { 1, 1 }, { 2, 2 }, { 3, 3 } }, var = buf[0];
    int span = 0, round = 0, call = 0;
    iron_lent_track_span(&span, buf, sizeof(Val), 3, NULL, parts_val);
    iron_lent_track_next(&span, 0, &round);
    TEST_ASSERT_FALSE(iron_lent_guarded_out(&buf[0], sizeof(Val), true));   /* remove(0) */
    Val there = buf[0], other = { 9, 1 };
    IRON_MATCH_SHIFTED(&buf[1], &buf[0], 2 * sizeof(Val));
    buf[0] = buf[1];
    lend(&call, &var, &round);
    TEST_ASSERT_TRUE(iron_lent_copy_holds(&there, sizeof there));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&other, sizeof other));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&buf[0], sizeof(Val)));
    IRON_LENT_UNGUARD(&call);
    /* changed while no call reads it: known by what cannot change */
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&there, sizeof there));
    there.payload = 50;
    lend(&call, &var, &round);
    TEST_ASSERT_TRUE(iron_lent_copy_holds(&there, sizeof there));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&other, sizeof other));
    IRON_LENT_UNGUARD(&call);
    IRON_LENT_UNGUARD(&round);
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&there, sizeof there));
    IRON_LENT_UNGUARD(&span);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

/* An object that was changed after it left can have the value another one
 * left with: it is told by the place it was changed at, and where it moved
 * on by what the two own. */
static int same_loose(const void *a, const void *b, bool fixed) {
    return fixed || ((const Val *)a)->payload == ((const Val *)b)->payload;
}
static int same_owner(const void *a, const void *b, bool fixed) {
    return same_loose(a, b, fixed) ? IRON_LENT_SAME_OWNS : 0;
}
static IronLentSame s_same;
static void parts_any(const void *el, IronLentPart part, void *to) {
    (void)el;
    part(to, 0, sizeof(Val), _Alignof(Val), s_same, "Any");
}

/* The walks of a value of those two types that is about to be replaced. */
static void ends_any(const void *v, IronLentEnds *to) {
    iron_lent_ends_object(to, v, sizeof(Val), s_same, "Any");
}
static void ends_val(const void *v, IronLentEnds *to) {
    iron_lent_ends_object(to, v, sizeof(Val), same_val, "Val");
}
static void changed_into_the_other(IronLentSame same, bool other_stops) {
    s_same = same;
    Val buf[2] = { { 0, 1 }, { 0, 2 } }, var = buf[0];
    int span = 0, round = 0, call = 0;
    iron_lent_track_span(&span, buf, sizeof(Val), 2, NULL, parts_any);
    iron_lent_track_next(&span, 0, &round);
    TEST_ASSERT_FALSE(iron_lent_guarded_out(buf, sizeof buf, true));
    Val there[2] = { buf[0], buf[1] };
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&there[0], sizeof(Val)));
    there[0].payload = 2;
    lend(&call, &var, &round);
    TEST_ASSERT_TRUE(iron_lent_copy_holds(&there[0], sizeof(Val)));
    TEST_ASSERT_EQUAL(other_stops, iron_lent_copy_holds(&there[1], sizeof(Val)));
    IRON_LENT_UNGUARD(&call);
    IRON_LENT_UNGUARD(&round);
    IRON_LENT_UNGUARD(&span);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}
void test_track_tells_a_changed_object_from_its_neighbour(void) {
    changed_into_the_other(same_owner, false);
    changed_into_the_other(same_loose, true);
}

/* An assignment that replaces the object where it was stored knows its type,
 * so it is found when it owns nothing and when it was changed (#3233). A
 * variable that holds no object, only zeroes, is not taken for a changed
 * one. */
void test_track_finds_a_replaced_object_that_was_handed_out(void) {
    s_same = same_loose;
    Val buf[2] = { { 0, 1 }, { 0, 2 } }, var = buf[0];
    int span = 0, round = 0, call = 0;
    iron_lent_track_span(&span, buf, sizeof(Val), 2, NULL, parts_any);
    iron_lent_track_next(&span, 0, &round);
    TEST_ASSERT_FALSE(iron_lent_guarded_out(&buf[0], sizeof(Val), true));
    Val there = buf[0], other = { 0, 9 }, empty = { 0, 0 };
    /* no call reads it yet */
    TEST_ASSERT_FALSE(iron_lent_gone_replaced(&there, ends_any, false));
    lend(&call, &var, &round);
    TEST_ASSERT_TRUE(iron_lent_gone_replaced(&there, ends_any, false));
    TEST_ASSERT_TRUE(iron_lent_gone_replaced(&there, ends_any, true));
    TEST_ASSERT_FALSE(iron_lent_gone_replaced(&other, ends_any, false));
    TEST_ASSERT_FALSE(iron_lent_gone_replaced(&empty, ends_any, true));
    TEST_ASSERT_FALSE(iron_lent_gone_replaced(&buf[1], ends_any, false));   /* the loop finds it */
    /* another type with the same bytes */
    TEST_ASSERT_FALSE(iron_lent_gone_replaced(&there, ends_val, false));
    /* the question marks nothing: the others are still told from it */
    TEST_ASSERT_FALSE(iron_lent_gone_replaced(&other, ends_any, false));
    IRON_LENT_UNGUARD(&call);
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&there, sizeof there));           /* changed before the call */
    there.payload = 5;
    lend(&call, &var, &round);
    TEST_ASSERT_TRUE(iron_lent_gone_replaced(&there, ends_any, true));
    TEST_ASSERT_FALSE(iron_lent_gone_replaced(&empty, ends_any, true));
    TEST_ASSERT_TRUE(iron_lent_gone_replaced(&other, ends_any, true));      /* nothing tells them apart */
    IRON_LENT_UNGUARD(&call);
    IRON_LENT_UNGUARD(&round);
    IRON_LENT_UNGUARD(&span);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

/* A call was lent an interface value and reads a copy of its bytes. The
 * object in them is handed out: it is known by its type and its value
 * wherever it is stored, and the record does not stay where it lay (#4254). */
typedef struct { int64_t tag; Val data; } Face;
static void parts_face(const void *v, IronLentPart part, void *to) {
    if (((const Face *)v)->tag == 1) part(to, offsetof(Face, data), sizeof(Val), _Alignof(Val), s_same, "Any");
}
static void lend_face(const void *key, const Face *f) {
    iron_lent_copy_guard_in(key, &f->data, sizeof f->data, f, parts_face);
}

void test_record_of_a_value_that_is_handed_out(void) {
    s_same = same_loose;
    Face list[2] = { { 1, { 0, 1 } }, { 1, { 0, 2 } } };
    int call = 0;
    lend_face(&call, &list[1]);
    TEST_ASSERT_TRUE(iron_lent_copy_holds_of(&list[1].data, sizeof(Val), "Any"));
    TEST_ASSERT_FALSE(iron_lent_guarded_out(&list[1], sizeof(Face), true));     /* pop() */
    Face there = list[1];
    list[1].data.payload = 7;                                                   /* another one is pushed */
    TEST_ASSERT_TRUE(iron_lent_copy_holds_of(&there.data, sizeof(Val), "Any"));
    TEST_ASSERT_TRUE(iron_lent_copy_holds(&there.data, sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_copy_holds_of(&there.data, sizeof(Val), "Other"));
    TEST_ASSERT_FALSE(iron_lent_copy_holds_of(&list[0].data, sizeof(Val), "Any"));
    TEST_ASSERT_FALSE(iron_lent_copy_holds_of(&list[1].data, sizeof(Val), "Any"));
    /* replacing it stops nothing */
    TEST_ASSERT_FALSE(iron_lent_gone_replaced(&there.data, ends_any, false));
    TEST_ASSERT_TRUE(iron_lent_copy_holds_of(&there.data, sizeof(Val), "Any"));
    IRON_LENT_UNGUARD(&call);
    TEST_ASSERT_FALSE(iron_lent_copy_holds_of(&there.data, sizeof(Val), "Any"));
    /* a value with no such object: nothing is left of its record */
    Face none = { 2, { 0, 1 } };
    lend_face(&call, &none);
    iron_lent_value_out(&none, sizeof none);
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&none.data, sizeof(Val)));
    IRON_LENT_UNGUARD(&call);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

/* What is handed out by a statement that throws it away ends with it, unless
 * something was handed out while it was released. */
void test_record_of_a_value_that_is_thrown_away(void) {
    s_same = same_loose;
    Face f = { 1, { 0, 1 } }, other = { 1, { 0, 5 } };
    int call = 0;
    for (int hands_on = 0; hands_on < 2; hands_on++) {
        lend_face(&call, &f);
        iron_lent_value_out(&f, sizeof f);
        iron_lent_out_waits();
        TEST_ASSERT_TRUE(iron_lent_copy_holds(&f.data, sizeof(Val)));       /* its `drop` block */
        if (hands_on) iron_lent_value_out(&other, sizeof other);
        iron_lent_out_ends();
        TEST_ASSERT_EQUAL(hands_on, iron_lent_copy_holds(&f.data, sizeof(Val)));
        IRON_LENT_UNGUARD(&call);
    }
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

/* The value an assignment replaces waits somewhere else until it is released:
 * its record goes with it, and out of there too. */
void test_record_of_a_replaced_value_goes_with_it(void) {
    s_same = same_loose;
    Face place = { 1, { 0, 1 } }, old = { 0 };
    int call = 0, slot = 0;
    lend_face(&call, &place);
    IRON_REPLACED(&place, &old, &slot);
    place.data.payload = 8;
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&place.data, sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_copy_holds(&old.data, sizeof(Val)));
    iron_lent_value_out(&old, sizeof old);          /* the `drop` block hands it on */
    Face kept = old;
    IRON_REPLACED_END(&slot);
    TEST_ASSERT_TRUE(iron_lent_copy_holds(&kept.data, sizeof(Val)));
    IRON_LENT_UNGUARD(&call);
    /* and with nothing handed on the record ends */
    lend_face(&call, &place);
    IRON_REPLACED(&place, &old, &slot);
    IRON_REPLACED_END(&slot);
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&place.data, sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&old.data, sizeof(Val)));
    IRON_LENT_UNGUARD(&call);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

/* A list, a handle and a chain of handles: what a replaced value owns ends
 * with it, a counted block only with its last share (#3234). */
typedef struct { Val *items; int64_t count; } Vals;
typedef struct Link { Val v; struct Link *next; uint64_t shares; } Link;
static void ends_vals(const void *v, IronLentEnds *to) {
    const Vals *l = v;
    iron_lent_ends_behind(to, l->items, l->count, sizeof(Val), ends_any);
}
static void ends_link(const void *v, IronLentEnds *to) {
    const Link *l = v;
    ends_any(&l->v, to);
    if (l->next && iron_lent_ends_last(to, l->next, l->next->shares))
        iron_lent_ends_behind(to, l->next, 1, 0, ends_link);
}
static void ends_handles(const void *v, IronLentEnds *to) {
    Link *const *h = v;
    for (int i = 0; i < 20; i++)
        if (h[i] && iron_lent_ends_last(to, h[i], h[i]->shares))
            iron_lent_ends_behind(to, h[i], 1, 0, ends_link);
}
void test_track_finds_an_object_behind_a_replaced_owner(void) {
    s_same = same_loose;
    Val buf[2] = { { 0, 1 }, { 0, 2 } }, var = buf[0];
    int span = 0, round = 0, call = 0;
    iron_lent_track_span(&span, buf, sizeof(Val), 2, NULL, parts_any);
    iron_lent_track_next(&span, 0, &round);
    TEST_ASSERT_FALSE(iron_lent_guarded_out(&buf[0], sizeof(Val), true));
    Val items[3] = { { 0, 8 }, { 0, 9 }, buf[0] };
    Vals list = { items, 3 }, some = { items, 2 }, none = { NULL, 0 };
    lend(&call, &var, &round);
    TEST_ASSERT_TRUE(iron_lent_gone_replaced(&list, ends_vals, false));
    TEST_ASSERT_FALSE(iron_lent_gone_replaced(&some, ends_vals, false));
    TEST_ASSERT_FALSE(iron_lent_gone_replaced(&none, ends_vals, true));
    /* a chain no stack would hold */
    enum { LONG = 1000000 };
    Link *chain = calloc(LONG, sizeof(Link));
    TEST_ASSERT_NOT_NULL(chain);
    for (int i = 0; i < LONG; i++) {
        chain[i].v = items[0];
        chain[i].shares = 1;
        chain[i].next = i + 1 < LONG ? &chain[i + 1] : NULL;
    }
    TEST_ASSERT_FALSE(iron_lent_gone_replaced(&chain[0], ends_link, false));
    chain[LONG - 1].v = buf[0];
    TEST_ASSERT_TRUE(iron_lent_gone_replaced(&chain[0], ends_link, false));
    /* a handle that is shared outside keeps the object */
    chain[LONG - 1].shares = 2;
    TEST_ASSERT_FALSE(iron_lent_gone_replaced(&chain[0], ends_link, false));
    /* all the shares end with the value, among enough others for the table
     * to grow */
    Link *hs[20] = { 0 };
    for (int i = 0; i < 18; i++) {
        hs[i] = &chain[i];
        chain[i].next = NULL;
        chain[i].shares = 3;
    }
    hs[18] = &chain[LONG - 1];
    TEST_ASSERT_FALSE(iron_lent_gone_replaced(hs, ends_handles, false));
    hs[19] = &chain[LONG - 1];
    TEST_ASSERT_TRUE(iron_lent_gone_replaced(hs, ends_handles, false));
    free(chain);
    IRON_LENT_UNGUARD(&call);
    TEST_ASSERT_FALSE(iron_lent_gone_replaced(&list, ends_vals, false));
    IRON_LENT_UNGUARD(&round);
    IRON_LENT_UNGUARD(&span);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

/* An owner that is replaced before the call has ended: a later object at
 * the same address is not taken for it. */
void test_track_ends_a_replaced_owner(void) {
    s_same = same_owner;
    Val buf[2] = { { 0, 1 }, { 0, 2 } }, var = buf[0];
    int span = 0, round = 0, call = 0;
    iron_lent_track_span(&span, buf, sizeof(Val), 2, NULL, parts_any);
    iron_lent_track_next(&span, 0, &round);
    TEST_ASSERT_FALSE(iron_lent_guarded_out(&buf[0], sizeof(Val), true));
    Val there = buf[0];
    TEST_ASSERT_FALSE(iron_lent_gone_replaced(&there, ends_any, false));
    lend(&call, &var, &round);
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&there, sizeof there));
    IRON_LENT_UNGUARD(&call);
    IRON_LENT_UNGUARD(&round);
    IRON_LENT_UNGUARD(&span);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

/* An element handed out before its round keeps its place in the order of
 * the loop, and equal elements the loop still finds are not taken for it. */
void test_track_hands_what_left_to_its_round(void) {
    Val buf[3] = { { 1, 1 }, { 7, 7 }, { 7, 7 } }, var = buf[1];
    int span = 0, round = 0, call = 0;
    iron_lent_track_span(&span, buf, sizeof(Val), 3, NULL, parts_val);
    iron_lent_track_next(&span, 0, &round);
    TEST_ASSERT_FALSE(iron_lent_guarded_out(&buf[1], sizeof(Val), false));
    Val there = buf[1];
    IRON_LENT_UNGUARD(&round);
    iron_lent_track_next(&span, 1, &round);
    lend(&call, &var, &round);
    TEST_ASSERT_TRUE(iron_lent_copy_holds(&there, sizeof there));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&buf[2], sizeof(Val)));
    IRON_LENT_UNGUARD(&call);
    IRON_LENT_UNGUARD(&round);
    IRON_LENT_UNGUARD(&span);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

/* A list kept in columns moves its members one by one into another block,
 * and an element leaves it: the notes follow, and nothing stops. */
void test_track_follows_the_columns_of_a_list(void) {
    Val *a = malloc(3 * sizeof(Val)), *b = malloc(3 * sizeof(Val)), var = { 2, 2 };
    memset(a, 0, 3 * sizeof(Val));
    int span = 0, round = 0, call = 0;
    iron_lent_track_span(&span, &a[1], sizeof(Val), 1, a, NULL);
    iron_lent_track_next(&span, 0, &round);
    TEST_ASSERT_FALSE(iron_list_is_held(a));
    TEST_ASSERT_EQUAL_UINT64(1, atomic_load(&iron_lent_guard_count));
    IRON_LIST_COLUMN_GROWN(a, b, 3 * sizeof(Val));
    IRON_LIST_COLUMNS_GROWN(a, b);
    IRON_LENT_HOME_GONE(a);
    free(a);
    IRON_LENT_TRACK_LEFT(&b[0], sizeof(Val));            /* remove(0) */
    IRON_MATCH_SHIFTED(&b[1], &b[0], 2 * sizeof(Val));
    iron_lent_guard_object(&call, &var, sizeof var);
    iron_lent_guard_to_round(&call, &var, sizeof var, &round);
    TEST_ASSERT_TRUE(lent_at(&b[0]));
    TEST_ASSERT_TRUE(iron_list_is_held(b));
    IRON_LENT_UNGUARD(&call);
    IRON_LENT_TRACK_LEFT(&b[0], sizeof(Val));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_list_pin_count));
    IRON_LENT_UNGUARD(&round);
    IRON_LENT_UNGUARD(&span);
    free(b);
}

/* A round of a loop over a list in columns notes each member of its row
 * where its column has it (#3106): what is taken on the variable, of the
 * whole value too, goes to the members, and not to what lies behind the
 * first one. */
void test_track_of_a_row_in_columns(void) {
    Val *cols = malloc(4 * sizeof(Val)), var = { 2, 2 };
    memset(cols, 0, 4 * sizeof(Val));
    char *base = (char *)cols, *first = base, *second = base + 2 * sizeof(Val);
    size_t half = sizeof(Val) / 2;
    int round = 0, call = 0;
    iron_lent_track_row(&round, first, half, 0, sizeof var, cols, NULL);
    iron_lent_track_row(&round, second, half, half, sizeof var, cols, NULL);
    iron_lent_copy_guard(&call, &var, sizeof var);
    iron_lent_guard_to_round(&call, &var, sizeof var, &round);
    TEST_ASSERT_TRUE(iron_lent_copy_holds(first, half));
    TEST_ASSERT_TRUE(iron_lent_copy_holds(second, half));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(first + half, half));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&var, sizeof var));
    IRON_LENT_UNGUARD(&call);
    TEST_ASSERT_FALSE(iron_lent_copy_holds(first, half));
    IRON_LENT_UNGUARD(&round);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_list_pin_count));
    free(cols);
}

/* One member of a row in columns is handed out by value (`take()` of a
 * field, #3104, #3106): the object in it is found by its bytes. */
static int same_half(const void *a, const void *b, bool fixed) {
    (void)fixed;
    return memcmp(a, b, sizeof(Val) / 2) == 0 ? IRON_LENT_SAME_OWNS : 0;
}
static void parts_half(const void *el, IronLentPart part, void *to) {
    (void)el;
    part(to, sizeof(Val) / 2, sizeof(Val) / 2, 1, same_half, "Member");
}
void test_track_of_a_member_handed_out_of_a_row(void) {
    Val *cols = malloc(2 * sizeof(Val)), var = { 4, 5 };
    size_t half = sizeof(Val) / 2;
    char *first = (char *)cols, *second = first + sizeof(Val), there[sizeof(Val) / 2];
    memset(cols, 0, 2 * sizeof(Val));
    memcpy(first, &var, half);
    memcpy(second, (char *)&var + half, half);
    int round = 0, call = 0;
    iron_lent_track_row(&round, first, half, 0, sizeof var, cols, parts_half);
    iron_lent_track_row(&round, second, half, half, sizeof var, cols, parts_half);
    TEST_ASSERT_FALSE(iron_lent_guarded_out(second, half, true));
    memcpy(there, second, half);
    memset(second, 0, half);
    iron_lent_copy_guard_object(&call, (char *)&var + half, half);
    iron_lent_guard_to_round(&call, &var, sizeof var, &round);
    TEST_ASSERT_TRUE(iron_lent_copy_holds(there, half));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(second, half));
    IRON_LENT_UNGUARD(&call);
    /* lent as the loop's copy: releasing the object stops nothing */
    iron_lent_copy_guard_object(&call, (char *)&var + half, half);
    iron_lent_copy_ends_replaced(&call);
    iron_lent_guard_to_round(&call, &var, sizeof var, &round);
    TEST_ASSERT_TRUE(iron_lent_copy_holds(there, half));
    TEST_ASSERT_FALSE(iron_lent_guarded_part(there, half));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(there, half));
    IRON_LENT_UNGUARD(&call);
    IRON_LENT_UNGUARD(&round);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_list_pin_count));
    free(cols);
}

/* A round of a loop over a view (#3105) notes its element where the view
 * reads it. The block is not known: the note ends with the bytes, and they
 * are not given back while a call reads a copy of what lies there. */
void test_track_of_an_element_of_a_view(void) {
    Val *buf = malloc(4 * sizeof(Val)), var = { 2, 2 };
    memset(buf, 0, 4 * sizeof(Val));
    int round = 0, call = 0;
    iron_lent_track_at(&round, &buf[1], sizeof(Val), NULL);
    IRON_MATCH_SHIFTED(&buf[1], &buf[0], 3 * sizeof(Val));          /* remove(0) */
    iron_lent_guard_object(&call, &var, sizeof var);
    iron_lent_guard_to_round(&call, &var, sizeof var, &round);
    TEST_ASSERT_TRUE(lent_at(&buf[0]));
    TEST_ASSERT_FALSE(lent_at(&buf[1]));
    IRON_LENT_BYTES_GONE(&buf[1], 3 * sizeof(Val));                 /* beside it */
    TEST_ASSERT_TRUE(lent_at(&buf[0]));
    IRON_LENT_UNGUARD(&call);
    TEST_ASSERT_EQUAL_UINT64(1, atomic_load(&iron_lent_guard_count));
    IRON_LENT_BYTES_GONE(buf, 4 * sizeof(Val));                     /* clear() */
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    iron_lent_track_at(&round, &buf[2], sizeof(Val), NULL);
    iron_lent_block_gone(buf);                                      /* freed */
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    iron_lent_track_at(&round, &buf[2], sizeof(Val), NULL);
    IRON_LENT_OBJECT_GONE(buf, 4 * sizeof(Val));                    /* an object */
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_list_pin_count));
    free(buf);
}

/* A view of an array in the variable of a loop reads a copy: the element is
 * where the element of that loop is by then, or what is left of it. */
void test_track_of_a_view_of_a_loop_variable(void) {
    typedef struct { int64_t pad; Val xs[2]; } Row;
    Row rows[2] = { { 0, { { 1, 1 }, { 2, 2 } } }, { 0, { { 3, 3 }, { 4, 4 } } } }, o = rows[0];
    Val x = o.xs[1];
    int outer = 0, oround = 0, round = 0, call = 0;
    iron_lent_track_span(&outer, rows, sizeof(Row), 2, NULL, NULL);
    iron_lent_track_next(&outer, 0, &oround);
    IRON_MATCH_REVERSED(rows, 2, sizeof(Row));
    TEST_ASSERT_FALSE(iron_lent_copy_replaced(&rows[1].pad, sizeof rows[1].pad));
    iron_lent_track_var(&oround, &o);
    iron_lent_track_at(&round, &o.xs[1], sizeof(Val), NULL);
    iron_lent_guard_object(&call, &x, sizeof x);
    iron_lent_guard_to_round(&call, &x, sizeof x, &round);
    TEST_ASSERT_TRUE(lent_at(&rows[1].xs[1]));
    TEST_ASSERT_FALSE(lent_at(&rows[1].xs[0]));
    TEST_ASSERT_FALSE(lent_at(&o.xs[1]));
    IRON_LENT_UNGUARD(&call);
    IRON_LENT_UNGUARD(&round);
    IRON_LENT_UNGUARD(&oround);
    IRON_LENT_UNGUARD(&outer);
    /* and in the round of a loop over a list kept in columns */
    iron_lent_track_row(&oround, rows[0].xs, sizeof o.xs, offsetof(Row, xs), sizeof(Row), rows, NULL);
    iron_lent_track_var(&oround, &o);
    iron_lent_track_at(&round, &o.xs[0], sizeof(Val), NULL);
    iron_lent_guard_object(&call, &x, sizeof x);
    iron_lent_guard_to_round(&call, &x, sizeof x, &round);
    TEST_ASSERT_TRUE(lent_at(&rows[0].xs[0]));
    TEST_ASSERT_FALSE(lent_at(&rows[0].xs[1]));
    IRON_LENT_UNGUARD(&call);
    /* an element of the view lent by its index, in the next round (what was
     * asked above ended the note of the other element) */
    IRON_LENT_UNGUARD(&round);
    IRON_LENT_UNGUARD(&oround);
    iron_lent_track_row(&oround, rows[0].xs, sizeof o.xs, offsetof(Row, xs), sizeof(Row), rows, NULL);
    iron_lent_track_var(&oround, &o);
    iron_lent_guard_object(&call, &o.xs[1], sizeof(Val));
    IRON_LENT_GUARD_OF_VIEW(&call, &o.xs[1], sizeof(Val));
    TEST_ASSERT_TRUE(lent_at(&rows[0].xs[1]));
    TEST_ASSERT_FALSE(lent_at(&o.xs[1]));
    IRON_LENT_UNGUARD(&call);
    iron_lent_guard_object(&call, &rows[1].xs[1], sizeof(Val));     /* of no variable */
    IRON_LENT_GUARD_OF_VIEW(&call, &rows[1].xs[1], sizeof(Val));
    TEST_ASSERT_TRUE(lent_at(&rows[1].xs[1]));
    IRON_LENT_UNGUARD(&call);
    IRON_LENT_UNGUARD(&round);
    IRON_LENT_UNGUARD(&oround);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_list_pin_count));
}

/* A lambda that captured the variable of a loop has its address alone
 * (#3107): what is recorded there goes to the element the round named. */
void test_guard_of_a_captured_loop_variable(void) {
    typedef struct { int64_t pad; Val xs[2]; } Row;
    Row rows[2] = { { 0, { { 1, 1 }, { 2, 2 } } }, { 0, { { 3, 3 }, { 4, 4 } } } }, o = rows[0];
    int round = 0, inner = 0, iround = 0, call = 0;
    /* a loop over a list, and a part of the variable */
    iron_lent_track_at(&round, &rows[0], sizeof o, NULL);
    iron_lent_track_var(&round, &o);
    iron_lent_guard_object(&call, &o.xs[1], sizeof(Val));
    iron_lent_guard_to_element(&call);
    TEST_ASSERT_TRUE(lent_at(&rows[0].xs[1]));
    TEST_ASSERT_FALSE(lent_at(&o.xs[1]));
    IRON_LENT_UNGUARD(&call);
    /* a loop in the lambda over the array in the variable */
    Val x = o.xs[0];
    iron_lent_track_span(&inner, o.xs, sizeof(Val), 2, NULL, NULL);
    iron_lent_track_next(&inner, 0, &iround);
    iron_lent_guard_object(&call, &x, sizeof x);
    iron_lent_guard_to_round(&call, &x, sizeof x, &iround);
    TEST_ASSERT_TRUE(lent_at(&rows[0].xs[0]));
    TEST_ASSERT_FALSE(lent_at(&rows[0].xs[1]));
    IRON_LENT_UNGUARD(&call);
    IRON_LENT_UNGUARD(&iround);
    IRON_LENT_UNGUARD(&inner);
    /* the element was replaced: nothing in the list is meant */
    TEST_ASSERT_FALSE(iron_lent_copy_replaced(&rows[0], sizeof rows[0]));
    iron_lent_guard_object(&call, &o.xs[1], sizeof(Val));
    iron_lent_guard_to_element(&call);
    TEST_ASSERT_FALSE(lent_at(&rows[0].xs[1]));
    IRON_LENT_UNGUARD(&call);
    IRON_LENT_UNGUARD(&round);
    /* a variable of no loop is the value itself */
    iron_lent_guard_object(&call, &x, sizeof x);
    iron_lent_guard_to_element(&call);
    TEST_ASSERT_TRUE(lent_at(&x));
    IRON_LENT_UNGUARD(&call);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_list_pin_count));
}

/* Whether what a view reads is the loop's copy (#3688): asked by the address,
 * and the order of the elements of a view, whose bytes are not those of the
 * whole array. */
void test_view_in_the_variable_of_a_round(void) {
    typedef struct { Val xs[2]; int64_t len; } Vec;
    typedef struct { int64_t pad; Vec v; } Row;
    Row rows[2] = { { 0, { { { 1, 1 }, { 2, 2 } }, 2 } }, { 0, { { { 3, 3 }, { 4, 4 } }, 2 } } }, o = rows[0];
    Val items[1] = { { 5, 5 } };
    struct { int64_t tag; Val v; } iface = { 0, items[0] };
    int round = 0, other = 0, call = 0;
    TEST_ASSERT_FALSE(IRON_LENT_IN_ROUND(&o.v.xs[0], sizeof(Val)));
    iron_lent_track_at(&round, &rows[0], sizeof o, NULL);
    /* a round that has not said what its variable stands for */
    TEST_ASSERT_FALSE(IRON_LENT_IN_ROUND(&o.v.xs[0], sizeof(Val)));
    iron_lent_track_var(&round, &o);
    TEST_ASSERT_TRUE(IRON_LENT_IN_ROUND(&o.v.xs[1], sizeof(Val)));
    TEST_ASSERT_TRUE(IRON_LENT_IN_ROUND(o.v.xs, sizeof o.v.xs));
    TEST_ASSERT_FALSE(IRON_LENT_IN_ROUND(o.v.xs, 0));
    TEST_ASSERT_FALSE(IRON_LENT_IN_ROUND(&rows[0].v.xs[0], sizeof(Val)));   /* the element itself */
    TEST_ASSERT_FALSE(IRON_LENT_IN_ROUND(&o + 1, sizeof(Val)));
    /* the variable of a loop over interface values follows its element */
    iron_lent_track_object(&other, &iface.v, &items[0], sizeof(Val));
    TEST_ASSERT_FALSE(IRON_LENT_IN_ROUND(&iface.v, sizeof(Val)));
    /* a view of one element: its array, and no array around it, is changed */
    iron_lent_copy_guard_view(&call, &o.v.xs[1], sizeof(Val), 1);
    IRON_LENT_GUARD_OF_VIEW(&call, &o.v.xs[1], sizeof(Val));
    TEST_ASSERT_TRUE(iron_lent_copy_rearranged(&rows[0].v, sizeof(Vec), sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_copy_rearranged(&rows[1].v, sizeof(Vec), sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_copy_rearranged(rows, sizeof rows, sizeof(Row)));
    TEST_ASSERT_FALSE(iron_lent_copy_rearranged(&o.v, sizeof(Vec), sizeof(Val)));
    IRON_LENT_UNGUARD(&call);
    TEST_ASSERT_FALSE(iron_lent_copy_rearranged(&rows[0].v, sizeof(Vec), sizeof(Val)));
    IRON_LENT_UNGUARD(&other);
    IRON_LENT_UNGUARD(&round);
    TEST_ASSERT_FALSE(IRON_LENT_IN_ROUND(&o.v.xs[1], sizeof(Val)));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

/* The variable of a loop over interface values has room for the largest
 * implementor: the record is of the one in the list, not of the next. */
void test_record_of_a_captured_interface_value(void) {
    Val items[2] = { { 1, 1 }, { 2, 2 } };
    struct { int64_t tag; union { Val v; char room[4 * sizeof(Val)]; } data; } var = { 0, { items[0] } };
    int round = 0, call = 0;
    iron_lent_track_object(&round, &var.data, &items[0], sizeof(Val));
    iron_lent_guard(&call, &var, sizeof var);
    iron_lent_copy_guard(&call, &var.data, sizeof var.data);
    iron_lent_guard_to_element(&call);
    TEST_ASSERT_TRUE(iron_lent_copy_holds(&items[0], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&items[1], sizeof(Val)));
    /* the hold of the round parks an implementor that is replaced */
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&items[0], sizeof(Val)));
    IRON_LENT_UNGUARD(&call);
    IRON_LENT_UNGUARD(&round);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

/* A list in columns keeps the members of an element apart: a record of the
 * whole variable is of each member where it lies, and not of the bytes
 * behind the first one, which are the next element's. */
void test_record_of_a_captured_row_of_columns(void) {
    typedef struct { Val a, b; } Row;
    Val as[2] = { { 1, 1 }, { 2, 2 } }, bs[2] = { { 3, 3 }, { 4, 4 } };
    Row var = { as[0], bs[0] };
    int round = 0, call = 0;
    iron_lent_track_row(&round, &as[0], sizeof(Val), offsetof(Row, a), sizeof(Row), as, NULL);
    iron_lent_track_row(&round, &bs[0], sizeof(Val), offsetof(Row, b), sizeof(Row), as, NULL);
    iron_lent_track_var(&round, &var);
    iron_lent_copy_guard(&call, &var, sizeof var);
    iron_lent_guard_to_element(&call);
    TEST_ASSERT_TRUE(iron_lent_copy_holds(&as[0], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_copy_holds(&bs[0], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&as[1], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&bs[1], sizeof(Val)));
    IRON_LENT_UNGUARD(&call);
    IRON_LENT_UNGUARD(&round);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
}

/* The element left the array by value before the lambda lends the captured
 * variable: the object is known by its bytes, for a call and for a loop in
 * the lambda over an array in the variable (#3107, #3104). */
void test_captured_loop_variable_whose_element_left(void) {
    Val buf[2] = { { 1, 1 }, { 2, 2 } }, kept, x = buf[0], y;
    int span = 0, round = 0, inner = 0, iround = 0, call = 0;
    iron_lent_track_span(&span, buf, sizeof(Val), 2, NULL, parts_val);
    iron_lent_track_next(&span, 0, &round);
    iron_lent_track_var(&round, &x);
    TEST_ASSERT_FALSE(iron_lent_guarded_out(&buf[0], sizeof(Val), true));
    kept = buf[0];
    memset(&buf[0], 0, sizeof buf[0]);
    iron_lent_copy_guard_object(&call, &x, sizeof x);
    iron_lent_guard_to_element(&call);
    TEST_ASSERT_TRUE(iron_lent_copy_holds(&kept, sizeof kept));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&buf[1], sizeof kept));
    IRON_LENT_UNGUARD(&call);
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&kept, sizeof kept));
    /* (asking marks it as changed, so a new element) */
    IRON_LENT_UNGUARD(&round);
    x = buf[1];
    iron_lent_track_next(&span, 1, &round);
    iron_lent_track_var(&round, &x);
    TEST_ASSERT_FALSE(iron_lent_guarded_out(&buf[1], sizeof(Val), true));
    kept = buf[1];
    memset(&buf[1], 0, sizeof buf[1]);
    iron_lent_track_span(&inner, &x, sizeof(Val), 1, NULL, parts_val);
    iron_lent_track_next(&inner, 0, &iround);
    y = x;
    iron_lent_copy_guard_object(&call, &y, sizeof y);
    iron_lent_guard_to_round(&call, &y, sizeof y, &iround);
    TEST_ASSERT_TRUE(iron_lent_copy_holds(&kept, sizeof kept));
    IRON_LENT_UNGUARD(&call);
    IRON_LENT_UNGUARD(&iround);
    IRON_LENT_UNGUARD(&inner);
    IRON_LENT_UNGUARD(&round);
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

/* The guard of a loop that also holds the places of the interface values
 * and enums in its elements, keyed by the same parts in its copy
 * (LOOP_COPY_HOLDS, #2398 with #2136): a release at a held place is parked
 * for the loop and is not stopped, for the element of the round under way
 * and for those of the rounds to come; the rest of an element still is.
 * The guard a round takes out of it keeps the slot. */
void test_span_guard_lets_go_what_the_loop_holds(void) {
    Val buf[3] = { { 1, 1 }, { 2, 2 }, { 3, 3 } };
    Val copy[3] = { buf[0], buf[1], buf[2] };
    int span = 0, round = 0, plain = 0;
    for (int i = 0; i < 3; i++) iron_match_hold_round(&buf[i].payload, &copy[i].payload, sizeof(int64_t));
    iron_lent_guard_span_held(&span, buf, sizeof(Val), 3, copy, sizeof(copy));
    /* the held part of a later element is about to be parked */
    TEST_ASSERT_FALSE(iron_lent_guarded_round(&buf[2].payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[2].tag, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[2], sizeof(Val)));
    /* a guard of the loop without the slot stops the same release */
    iron_lent_guard_span(&plain, buf, sizeof(Val), 3);
    TEST_ASSERT_TRUE(iron_lent_guarded_round(&buf[2].payload, sizeof(int64_t)));
    IRON_LENT_UNGUARD(&plain);
    /* round 0 guards its element under its own key, with the slot */
    IRON_LENT_GUARD_SPAN_NEXT(&span, 0, &round);
    TEST_ASSERT_FALSE(iron_lent_guarded_round(&buf[0].payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0].tag, sizeof(int64_t)));
    /* parked: what is at the place now is another value */
    TEST_ASSERT_TRUE(iron_match_park(&buf[1].payload, sizeof(int64_t), _Alignof(int64_t)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[1].payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[1].tag, sizeof(int64_t)));
    /* the whole of element 2, its objects in held parts alone: let go, and
     * its guard ends; the guards of the others stay */
    TEST_ASSERT_FALSE(iron_lent_guarded_held_parts(&buf[2], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[2], sizeof(Val)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[1].tag, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0].tag, sizeof(int64_t)));
    IRON_LENT_UNGUARD(&round);
    IRON_LENT_UNGUARD(&span);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_NULL(iron_match_unhold(&copy[0].payload));
    void *p = iron_match_unhold(&copy[1].payload);
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQUAL_INT64(2, *(int64_t *)p);
    iron_match_parked_free(p, _Alignof(int64_t));
    TEST_ASSERT_NULL(iron_match_unhold(&copy[2].payload));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
}

/* ── Guards on the shelf of a thread (#3558) ───────────────────────────── */
typedef struct { const void *place; size_t size; bool hit; } Question;
static void *ask(void *arg) {
    Question *q = arg;
    q->hit = iron_lent_guarded_in(q->place, q->size);
    return NULL;
}
static bool asked_elsewhere(const void *place, size_t size) {
    Question q = { place, size, false };
    iron_thread_t t;
    TEST_ASSERT_EQUAL_INT(0, iron_thread_create(&t, ask, &q));
    iron_thread_join(t);
    return q.hit;
}
static void nothing_counted(void) {
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
}

void test_another_thread_finds_a_guard(void) {
    Val v = { 1, 2 }, w = { 3, 4 };
    int key = 0, inner = 0;
    iron_lent_guard_object(&key, &v, sizeof v);
    TEST_ASSERT_NOT_EQUAL(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_NOT_EQUAL(0, atomic_load(&iron_match_hold_count));
    TEST_ASSERT_TRUE(asked_elsewhere(&v, sizeof v));
    TEST_ASSERT_TRUE(asked_elsewhere(&v.payload, sizeof v.payload));
    TEST_ASSERT_FALSE(asked_elsewhere(&w, sizeof w));
    /* One taken after the question, beside the one the question moved. */
    iron_lent_guard_object(&inner, &w, sizeof w);
    TEST_ASSERT_TRUE(asked_elsewhere(&w, sizeof w));
    iron_lent_unguard(&inner);
    TEST_ASSERT_FALSE(asked_elsewhere(&w, sizeof w));
    TEST_ASSERT_TRUE(asked_elsewhere(&v, sizeof v));
    iron_lent_unguard(&key);
    TEST_ASSERT_FALSE(asked_elsewhere(&v, sizeof v));
    nothing_counted();
}

void test_more_guards_than_a_shelf_has_room_for(void) {
    enum { N = 200 };
    static Val v[N];
    static int key[N];
    for (int i = 0; i < N; i++) iron_lent_guard_object(&key[i], &v[i], sizeof v[i]);
    for (int i = 0; i < N; i += 7) TEST_ASSERT_TRUE(asked_elsewhere(&v[i], sizeof v[i]));
    for (int i = 0; i < N; i++) {
        iron_lent_unguard(&key[N - 1 - i]);
        TEST_ASSERT_FALSE(iron_lent_guarded_in(&v[N - 1 - i], sizeof v[0]));
        if (i + 1 < N) TEST_ASSERT_TRUE(iron_lent_guarded_in(&v[0], sizeof v[0]));
    }
    nothing_counted();
}

void test_one_key_ends_all_its_guards(void) {
    Val a = { 1, 2 }, b = { 3, 4 }, c = { 5, 6 };
    int key = 0, other = 0;
    iron_lent_guard_object(&key, &a, sizeof a);
    iron_lent_guard_object(&other, &c, sizeof c);
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&a, sizeof a));   /* `a` and `c` go to the table */
    iron_lent_guard_object(&key, &b, sizeof b);             /* `b` lies on the shelf */
    iron_lent_copy_guard(&key, &b, sizeof b);
    iron_lent_unguard(&key);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&a, sizeof a));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&b, sizeof b));
    TEST_ASSERT_FALSE(iron_lent_copy_holds(&b, sizeof b));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&c, sizeof c));
    iron_lent_unguard(&other);
    nothing_counted();
}

void test_guard_on_a_shelf_ends_with_the_hold_of_its_key(void) {
    Val v = { 1, 2 };
    int key = 0;
    iron_match_hold(&v, &key);
    iron_lent_guard_object(&key, &v, sizeof v);
    TEST_ASSERT_NULL(iron_match_unhold(&key));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&v, sizeof v));
    nothing_counted();
}

void test_guard_on_a_shelf_follows_a_move(void) {
    Val xs[3] = { { 1, 1 }, { 2, 2 }, { 3, 3 } };
    int key = 0;
    iron_lent_guard_object(&key, &xs[2], sizeof xs[2]);
    IRON_MATCH_SHIFTED(&xs[1], &xs[0], 2 * sizeof xs[0]);
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&xs[1], sizeof xs[1]));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&xs[2], sizeof xs[2]));
    iron_lent_unguard(&key);
    nothing_counted();
}

static Val s_left_behind;
static int s_left_key;
static void *leave_a_guard(void *arg) {
    (void)arg;
    iron_lent_guard_object(&s_left_key, &s_left_behind, sizeof s_left_behind);
    return NULL;
}
void test_guard_of_a_thread_that_ended_still_answers(void) {
    /* (More threads one after another than there are shelves to begin with:
     * a shelf goes to the next one.) */
    for (int i = 0; i < 100; i++) {
        iron_thread_t t;
        TEST_ASSERT_EQUAL_INT(0, iron_thread_create(&t, leave_a_guard, NULL));
        iron_thread_join(t);
        TEST_ASSERT_TRUE(iron_lent_guarded_in(&s_left_behind, sizeof s_left_behind));
        iron_lent_unguard(&s_left_key);
        TEST_ASSERT_FALSE(iron_lent_guarded_in(&s_left_behind, sizeof s_left_behind));
        nothing_counted();
    }
}

/* Threads that take and end guards while others ask about them, about
 * their own and about bytes nobody guards. A guard that is in force is
 * found by its own thread and by the one it is handed to; one that ended
 * is not. More threads at once than there are shelves to begin with. */
enum { CROWD = 80, TURNS = 400 };
static Val s_crowd[CROWD];
static _Atomic int s_wrong;
static void *crowd(void *arg) {
    Val *v = arg, mine = { 0, 0 };
    int outer = 0, inner = 0;
    for (int i = 0; i < TURNS; i++) {
        iron_lent_guard_object(&outer, v, sizeof *v);
        iron_lent_guard_object(&inner, &mine, sizeof mine);
        if (i % 16 == 0 && !iron_lent_guarded_in(v, sizeof *v)) atomic_fetch_add(&s_wrong, 1);
        iron_lent_unguard(&inner);
        if (i % 16 == 8 && iron_lent_guarded_in(&mine, sizeof mine)) atomic_fetch_add(&s_wrong, 1);
        if (i % 100 == 50) {
            Question q = { v, sizeof *v, false };
            iron_thread_t t;
            if (iron_thread_create(&t, ask, &q) == 0) {
                iron_thread_join(t);
                if (!q.hit) atomic_fetch_add(&s_wrong, 1);
            }
        }
        iron_lent_unguard(&outer);
        if (i % 16 == 4 && iron_lent_guarded_in(v, sizeof *v)) atomic_fetch_add(&s_wrong, 1);
    }
    return NULL;
}
void test_many_threads_guard_and_ask(void) {
    iron_thread_t t[CROWD];
    for (int i = 0; i < CROWD; i++) TEST_ASSERT_EQUAL_INT(0, iron_thread_create(&t[i], crowd, &s_crowd[i]));
    for (int i = 0; i < CROWD; i++) iron_thread_join(t[i]);
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&s_wrong));
    nothing_counted();
}

/* ── An operation given what a round has parked (#2517) ─────────────────── */

/* The round parked its element before the operation began: the hold of the
 * operation shares the parked value, and its guards do not count. */
void test_hold_of_an_operation_after_its_round_parked(void) {
    Val buf[1] = { { 1, 1 } };
    Val round = buf[0], call = { 0, 0 };
    iron_match_hold(&buf[0], &round);
    TEST_ASSERT_FALSE(iron_lent_left_round(&buf[0], &round, sizeof round));
    TEST_ASSERT_TRUE(iron_match_park(&buf[0], sizeof(Val), _Alignof(Val)));
    buf[0] = (Val){ 2, 2 };
    TEST_ASSERT_TRUE(iron_lent_left_round(&buf[0], &round, sizeof round));
    TEST_ASSERT_FALSE(iron_lent_left_round(&buf[0], &call, sizeof call));
    iron_match_hold(&buf[0], &call);
    iron_lent_guard_object(&call, &buf[0], sizeof(Val));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0], sizeof(Val)));
    iron_lent_of_round(&call, &round, sizeof round);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[0], sizeof(Val)));
    /* the value in the element now waits for nobody */
    TEST_ASSERT_FALSE(iron_match_park(&buf[0], sizeof(Val), _Alignof(Val)));
    TEST_ASSERT_NULL(iron_match_unhold(&round));            /* the operation reads it */
    Val *p = iron_match_unhold(&call);
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQUAL_INT64(1, p->payload);
    iron_match_parked_free(p, _Alignof(Val));
    TEST_ASSERT_FALSE(iron_lent_left_round(&buf[0], &round, sizeof round));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
}

/* Another round has parked its element: nothing of this one is taken back. */
void test_hold_of_an_operation_whose_round_parked_nothing(void) {
    Val buf[1] = { { 1, 1 } };
    Val outer = buf[0], inner, call = { 0, 0 };
    iron_match_hold(&buf[0], &outer);
    TEST_ASSERT_TRUE(iron_match_park(&buf[0], sizeof(Val), _Alignof(Val)));
    buf[0] = (Val){ 2, 2 };
    inner = buf[0];
    iron_match_hold(&buf[0], &inner);
    iron_match_hold(&buf[0], &call);
    iron_lent_guard_object(&call, &buf[0], sizeof(Val));
    iron_lent_of_round(&call, &inner, sizeof inner);
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0], sizeof(Val)));
    TEST_ASSERT_NULL(iron_match_unhold(&call));
    TEST_ASSERT_NULL(iron_match_unhold(&inner));
    iron_match_parked_free(iron_match_unhold(&outer), _Alignof(Val));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
}

/* An operation without a hold of its own guards the whole element, of which
 * the round has parked one part: the guards stay on the rest. */
void test_guards_stay_on_what_the_round_did_not_park(void) {
    typedef struct { int64_t a; int64_t part; int64_t b; } Row;
    Row buf[1] = { { 1, 2, 3 } }, slot = buf[0];
    int call = 0;
    iron_match_hold_round(&buf[0].part, &slot.part, sizeof(int64_t));
    TEST_ASSERT_TRUE(iron_match_park(&buf[0].part, sizeof(int64_t), _Alignof(int64_t)));
    buf[0].part = 20;
    iron_lent_guard_object(&call, &buf[0], sizeof(Row));
    iron_lent_copy_guard(&call, &buf[0].part, sizeof(int64_t));
    iron_lent_of_round(&call, &slot, sizeof slot);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[0].part, sizeof(int64_t)));
    TEST_ASSERT_FALSE(iron_lent_copy_replaced(&buf[0].part, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0].a, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[0].b, sizeof(int64_t)));
    IRON_LENT_UNGUARD(&call);
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[0], sizeof(Row)));
    iron_match_parked_free(iron_match_unhold(&slot.part), _Alignof(int64_t));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
}

/* The value that took the place of a parked one is no concern of the round
 * wherever the list moves it, and a value the round reads that comes to lie
 * where it was is one (#4266). */
void test_what_took_a_parked_place_is_followed(void) {
    Val buf[4] = { { 1, 1 }, { 2, 2 }, { 3, 3 }, { 4, 4 } };
    Val copy[3] = { buf[0], buf[1], buf[2] };
    int span = 0;
    for (int i = 0; i < 3; i++) iron_match_hold_round(&buf[i], &copy[i], sizeof(Val));
    iron_lent_guard_span_held(&span, &buf[0], sizeof(Val), 3, &copy[0], sizeof(copy));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[2].payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_match_park(&buf[2], sizeof(Val), _Alignof(Val)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[2].payload, sizeof(int64_t)));
    /* reversed: the first lies there now, and the new one where it was */
    IRON_MATCH_REVERSED(&buf[0], 3, sizeof(Val));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[2].payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[1].payload, sizeof(int64_t)));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[0].payload, sizeof(int64_t)));
    /* one is put in front: each is one place on */
    IRON_MATCH_SHIFTED(&buf[0], &buf[1], 3 * sizeof(Val));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&buf[1].payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[2].payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[3].payload, sizeof(int64_t)));
    /* the new one is removed: the second lies where it was */
    IRON_MATCH_SHIFTED(&buf[2], &buf[1], 2 * sizeof(Val));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[1].payload, sizeof(int64_t)));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&buf[2].payload, sizeof(int64_t)));
    IRON_LENT_UNGUARD(&span);
    for (int i = 0; i < 3; i++) iron_match_parked_free(iron_match_unhold(&copy[i]), _Alignof(Val));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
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
    RUN_TEST(test_hold_follows_a_rotated_element);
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
    RUN_TEST(test_copy_guard_answers_for_what_lies_inside);
    RUN_TEST(test_copy_guard_of_a_parked_value_is_not_in_force);
    RUN_TEST(test_copy_guard_without_a_hold_ends_when_it_is_taken_back);
    RUN_TEST(test_stage_hold_parks_and_lets_a_value_be_handed_out);
    RUN_TEST(test_round_guard_counts_only_where_a_drop_block_runs);
    RUN_TEST(test_round_guard_follows_its_element);
    RUN_TEST(test_cell_guard_takes_the_kind_of_its_place);
    RUN_TEST(test_cell_guard_of_a_loop_goes_to_the_round_of_its_element);
    RUN_TEST(test_round_guard_is_asked_before_a_value_is_parked);
    RUN_TEST(test_round_guard_lets_go_what_its_own_round_parks);
    RUN_TEST(test_round_guard_and_the_places_its_round_holds);
    RUN_TEST(test_copy_guard_of_an_object_answers_for_its_replacement);
    RUN_TEST(test_copy_guard_of_a_place_answers_for_an_array_inside_it);
    RUN_TEST(test_span_guard_gives_up_one_element_a_round);
    RUN_TEST(test_round_guards_what_is_in_the_element);
    RUN_TEST(test_span_walks_an_element_before_it_changes);
    RUN_TEST(test_guard_stays_when_the_only_field_leaves);
    RUN_TEST(test_span_guard_follows_what_moves_element_by_element);
    RUN_TEST(test_track_moves_a_guard_to_the_element);
    RUN_TEST(test_track_ends_with_what_is_replaced);
    RUN_TEST(test_track_of_an_array_in_an_outer_variable);
    RUN_TEST(test_track_ends_with_its_block);
    RUN_TEST(test_track_follows_the_columns_of_a_list);
    RUN_TEST(test_track_finds_an_object_that_was_handed_out);
    RUN_TEST(test_track_hands_what_left_to_its_round);
    RUN_TEST(test_track_tells_a_changed_object_from_its_neighbour);
    RUN_TEST(test_track_finds_a_replaced_object_that_was_handed_out);
    RUN_TEST(test_record_of_a_value_that_is_handed_out);
    RUN_TEST(test_record_of_a_value_that_is_thrown_away);
    RUN_TEST(test_record_of_a_replaced_value_goes_with_it);
    RUN_TEST(test_track_finds_an_object_behind_a_replaced_owner);
    RUN_TEST(test_track_ends_a_replaced_owner);
    RUN_TEST(test_track_of_a_row_in_columns);
    RUN_TEST(test_track_of_a_member_handed_out_of_a_row);
    RUN_TEST(test_track_of_an_element_of_a_view);
    RUN_TEST(test_track_of_a_view_of_a_loop_variable);
    RUN_TEST(test_guard_of_a_captured_loop_variable);
    RUN_TEST(test_view_in_the_variable_of_a_round);
    RUN_TEST(test_record_of_a_captured_interface_value);
    RUN_TEST(test_record_of_a_captured_row_of_columns);
    RUN_TEST(test_captured_loop_variable_whose_element_left);
    RUN_TEST(test_span_guard_out_of_order_and_empty);
    RUN_TEST(test_span_guard_lets_go_what_the_loop_holds);
    RUN_TEST(test_many_holds);
    RUN_TEST(test_another_thread_finds_a_guard);
    RUN_TEST(test_more_guards_than_a_shelf_has_room_for);
    RUN_TEST(test_one_key_ends_all_its_guards);
    RUN_TEST(test_guard_on_a_shelf_ends_with_the_hold_of_its_key);
    RUN_TEST(test_guard_on_a_shelf_follows_a_move);
    RUN_TEST(test_guard_of_a_thread_that_ended_still_answers);
    RUN_TEST(test_round_over_a_view_waits_for_the_value_it_read);
    RUN_TEST(test_part_of_a_lent_value_waits_for_the_operation);
    RUN_TEST(test_many_threads_guard_and_ask);
    RUN_TEST(test_hold_of_an_operation_after_its_round_parked);
    RUN_TEST(test_hold_of_an_operation_whose_round_parked_nothing);
    RUN_TEST(test_guards_stay_on_what_the_round_did_not_park);
    RUN_TEST(test_what_took_a_parked_place_is_followed);
    return UNITY_END();
}
