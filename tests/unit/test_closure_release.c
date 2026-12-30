/* The release of a share of a closure's environment (#3870).
 *
 * An env that captured a `var` has a cycle_break companion, asked when one
 * share besides the released one is left. That other share may belong to
 * another thread, which may end it at any moment: the env must be looked at
 * only while the releasing thread still holds its own share. */
#include "runtime/iron_runtime.h"
#include "unity.h"

#include <stdatomic.h>
#include <stdbool.h>

typedef struct {
    Iron_Closure *cell;   /* a capture cell that holds a closure, or NULL */
} Env;

static atomic_int s_env_drops;
static atomic_int s_cell_drops;
static int s_asked;
static uint64_t s_shares_when_asked;
static int s_drops_in_break;
static bool s_end_other;

void setUp(void) {
    atomic_store(&s_env_drops, 0);
    atomic_store(&s_cell_drops, 0);
    s_asked = 0;
    s_shares_when_asked = 0;
    s_drops_in_break = -1;
    s_end_other = false;
}
void tearDown(void) {}

static void body(void *env) { (void)env; }

static void env_drop(void *p) {
    atomic_fetch_add(&s_env_drops, 1);
    Env *env = (Env *)p;
    if (env->cell) iron_cell_release_closure(env->cell);
    iron_closure_env_free(env);
}

static bool env_holds(void *p, void *cell) { return (void *)((Env *)p)->cell == cell; }

static void cell_drop(void *value) {
    atomic_fetch_add(&s_cell_drops, 1);
    iron_closure_release(*(Iron_Closure *)value);
}

/* What the compiler emits for an env with a closure in a captured `var`. */
static void env_cycle_break(void *p) {
    Env *env = (Env *)p;
    if (iron_cell_count(env->cell) == 1 && env->cell->env == p) {
        Iron_Closure dead = *env->cell;
        env->cell->fn = NULL;
        env->cell->env = NULL;
        iron_closure_release(dead);
    }
}

/* Records how many shares are left when it is asked and, on request, ends the
 * other one there, as a second thread may. */
static void watching_break(void *p) {
    if (s_asked++) return;
    s_shares_when_asked = iron_cell_count(p);
    if (!s_end_other) return;
    iron_closure_release((Iron_Closure){ p, body });
    s_drops_in_break = atomic_load(&s_env_drops);
}

static Iron_Closure watched(void) {
    Env *env = (Env *)iron_closure_env_alloc(sizeof(Env), env_drop);
    env->cell = NULL;
    iron_closure_env_set_holds(env, env_holds, watching_break);
    Iron_Closure c = { env, body };
    iron_closure_retain(c);
    return c;
}

/* A closure stored in the `var` it captured; one share is the caller's. */
static Iron_Closure cyclic(void) {
    Env *env = (Env *)iron_closure_env_alloc(sizeof(Env), env_drop);
    iron_closure_env_set_holds(env, env_holds, env_cycle_break);
    env->cell = (Iron_Closure *)iron_cell_alloc(sizeof(Iron_Closure), cell_drop);
    Iron_Closure c = { env, body };
    iron_closure_retain(c);
    *env->cell = c;
    return c;
}

static void test_the_share_is_held_while_the_env_is_asked(void) {
    Iron_Closure c = watched();
    iron_closure_release(c);
    TEST_ASSERT_EQUAL_INT(1, s_asked);
    TEST_ASSERT_EQUAL_UINT64(2, s_shares_when_asked);
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&s_env_drops));
    iron_closure_release(c);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&s_env_drops));
}

static void test_the_other_share_ends_while_the_env_is_asked(void) {
    Iron_Closure c = watched();
    s_end_other = true;
    iron_closure_release(c);
    TEST_ASSERT_EQUAL_INT(0, s_drops_in_break);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&s_env_drops));
}

static void test_a_cycle_ends_with_its_last_outside_share(void) {
    Iron_Closure c = cyclic();
    iron_closure_retain(c);
    iron_closure_release(c);
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&s_env_drops));
    iron_closure_release(c);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&s_env_drops));
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&s_cell_drops));
}

enum { THREADS = 4, ROUNDS = 2000 };
static Iron_Closure s_round[ROUNDS];
static atomic_int s_ready;

static void *release_all(void *arg) {
    (void)arg;
    atomic_fetch_add(&s_ready, 1);
    while (atomic_load(&s_ready) < THREADS) { }   /* they start together */
    for (int i = 0; i < ROUNDS; i++) iron_closure_release(s_round[i]);
    return NULL;
}

/* The threads give up the outside shares of the same cycles: whichever comes
 * last ends each cycle, once. */
static void test_threads_end_each_cycle_once(void) {
    for (int i = 0; i < ROUNDS; i++) {
        s_round[i] = cyclic();
        for (int t = 1; t < THREADS; t++) iron_closure_retain(s_round[i]);
    }
    iron_thread_t threads[THREADS];
    atomic_store(&s_ready, 0);
    for (int t = 0; t < THREADS; t++)
        TEST_ASSERT_EQUAL_INT(0, iron_thread_create(&threads[t], release_all, NULL));
    for (int t = 0; t < THREADS; t++) iron_thread_join(threads[t]);
    TEST_ASSERT_EQUAL_INT(ROUNDS, atomic_load(&s_env_drops));
    TEST_ASSERT_EQUAL_INT(ROUNDS, atomic_load(&s_cell_drops));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_the_share_is_held_while_the_env_is_asked);
    RUN_TEST(test_the_other_share_ends_while_the_env_is_asked);
    RUN_TEST(test_a_cycle_ends_with_its_last_outside_share);
    RUN_TEST(test_threads_end_each_cycle_once);
    return UNITY_END();
}
