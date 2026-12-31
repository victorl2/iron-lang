/* A closure stored in the lock or the channel it captured (#2932).
 *
 * The release of a share of its env asks `cycle_break` when it reads two
 * shares, and that asks the handle whether the other share is the stored one.
 * Between the two another thread that runs the closure may store it, or be
 * inside the lock. The companions below do on another thread what that one
 * does, at exactly that point. */
#include "runtime/iron_runtime.h"
#include "unity.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>

typedef struct {
    Iron_Mutex   *m;
    Iron_Channel *c;
    struct RwCell *w;
} Env;

/* What the compiler emits for an RWLock[func() -> Void]. */
typedef struct RwCell {
    iron_rwlock_t   lk;
    iron_atomic_u64 refs;
    Iron_Closure    value;
} RwCell;

static atomic_int s_env_drops;
static atomic_int s_rw_ends;
static int  s_asked;
static bool s_ended;
static void *(*s_between)(void *env);   /* on another thread, joined */

void setUp(void) {
    atomic_store(&s_env_drops, 0);
    atomic_store(&s_rw_ends, 0);
    s_asked = 0;
    s_ended = false;
    s_between = NULL;
}
void tearDown(void) {}

static void body(void *env) { (void)env; }
static void elem_drop(void *p) { iron_closure_release(*(Iron_Closure *)p); }

static void rw_destroy(RwCell *w) {
    if (iron_rwlock_try_wrlock(&w->lk)) {
        Iron_Closure dead;
        bool done = iron_closure_left_alone(&w->value, w, &w->refs, &dead);
        IRON_RWLOCK_WRUNLOCK(w->lk);
        if (done) { iron_closure_release(dead); return; }
    }
    if (!iron_shared_release(&w->refs)) return;
    iron_closure_release(w->value);
    IRON_RWLOCK_DESTROY(w->lk);
    iron_mem_free(w);
    atomic_fetch_add(&s_rw_ends, 1);
}

static void env_drop(void *p) {
    Env *env = (Env *)p;
    atomic_fetch_add(&s_env_drops, 1);
    if (env->m) Iron_mutex_destroy_closure(env->m, elem_drop);
    if (env->c) Iron_channel_destroy_closures(env->c, elem_drop);
    if (env->w) rw_destroy(env->w);
    iron_closure_env_free(env);
}

static bool env_holds(void *p, void *handle) {
    Env *env = (Env *)p;
    return env->m == handle || env->c == handle || env->w == handle;
}

static void env_cycle_break(void *p) {
    Env *env = (Env *)p;
    s_asked++;
    void *(*between)(void *) = s_between;
    s_between = NULL;
    if (between) {
        iron_thread_t t;
        TEST_ASSERT_EQUAL_INT(0, IRON_THREAD_CREATE(t, between, p));
        IRON_THREAD_JOIN(t);
    }
    bool ended = (env->m && Iron_mutex_end_closure(env->m, p)) ||
                 (env->c && Iron_channel_end_closures(env->c, p)) ||
                 (env->w && iron_rwlock_end_closure(&env->w->lk, &env->w->refs, &env->w->value, p));
    if (ended) s_ended = true;
}

/* A closure with one share, the caller's, and the only reference to each
 * handle that is asked for. */
static Iron_Closure closure_on(bool m, bool c, bool w) {
    Iron_Closure none = {0};
    Env *env = (Env *)iron_closure_env_alloc(sizeof(Env), env_drop);
    memset(env, 0, sizeof(*env));
    iron_closure_env_set_holds(env, env_holds, env_cycle_break);
    if (m) env->m = Iron_mutex_create(&none, sizeof(none));
    if (c) env->c = Iron_channel_create_of(4, sizeof(Iron_Closure));
    if (w) {
        env->w = (RwCell *)iron_mem_alloc(sizeof(RwCell));
        TEST_ASSERT_NOT_NULL(env->w);
        IRON_RWLOCK_INIT(env->w->lk);
        IRON_ATOMIC_U64_INIT(env->w->refs, 1);
        env->w->value = none;
    }
    Iron_Closure f = { .env = env, .fn = body };
    return f;
}

/* `f` stored with a share of its own, as `lock().set(f)`, `write().set(f)`
 * and `send(f)` do. */
static void *store(void *p) {
    Env *env = (Env *)p;
    Iron_Closure f = { .env = p, .fn = body };
    iron_closure_retain(f);
    if (env->m) {
        *(Iron_Closure *)Iron_mutex_lock(env->m) = f;
        Iron_mutex_unlock(env->m);
    }
    if (env->w) {
        IRON_RWLOCK_WRLOCK(env->w->lk);
        env->w->value = f;
        IRON_RWLOCK_WRUNLOCK(env->w->lk);
    }
    if (env->c) TEST_ASSERT_TRUE(Iron_channel_put(env->c, &f));
    return NULL;
}

static void ends_with_its_handle(bool m, bool c, bool w) {
    Iron_Closure f = closure_on(m, c, w);
    store(f.env);
    iron_closure_release(f);
    TEST_ASSERT_TRUE(s_ended);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&s_env_drops));
    if (w) TEST_ASSERT_EQUAL_INT(1, atomic_load(&s_rw_ends));
}
static void test_mutex_ends(void)   { ends_with_its_handle(true, false, false); }
static void test_channel_ends(void) { ends_with_its_handle(false, true, false); }
static void test_rwlock_ends(void)  { ends_with_its_handle(false, false, true); }

/* Two shares, this thread's and the one of the thread that runs the closure,
 * which stores it after the count was read: what it stored stays. */
static void stored_in_between(bool m, bool c, bool w) {
    Iron_Closure f = closure_on(m, c, w);
    Iron_Closure running = f;
    iron_closure_retain(running);
    s_between = store;
    iron_closure_release(f);
    TEST_ASSERT_EQUAL_INT(1, s_asked);
    TEST_ASSERT_FALSE(s_ended);
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&s_env_drops));
    Env *env = (Env *)running.env;
    if (m) TEST_ASSERT_EQUAL_PTR(env, ((Iron_Closure *)env->m->value)->env);
    if (w) TEST_ASSERT_EQUAL_PTR(env, env->w->value.env);
    if (c) {
        Iron_Closure got = {0};
        TEST_ASSERT_TRUE(Iron_channel_recv_timeout(env->c, &got, 0));
        TEST_ASSERT_EQUAL_PTR(env, got.env);
        TEST_ASSERT_TRUE(Iron_channel_put(env->c, &got));
    }
    /* The other thread is done with it: now the pair ends. */
    iron_closure_release(running);
    TEST_ASSERT_TRUE(s_ended);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&s_env_drops));
}
static void test_mutex_stored_in_between(void)   { stored_in_between(true, false, false); }
static void test_channel_sent_in_between(void)   { stored_in_between(false, true, false); }
static void test_rwlock_stored_in_between(void)  { stored_in_between(false, false, true); }

/* The thread that runs the closure is inside the lock, and leaves it only
 * when the release here has returned. */
static Iron_Channel *s_entered, *s_may_leave;

static void *inside(void *p) {
    Env *env = (Env *)p;
    Iron_Closure f = { .env = p, .fn = body };
    Iron_Closure *at = NULL;
    if (env->m) at = (Iron_Closure *)Iron_mutex_lock(env->m);
    if (env->w) { IRON_RWLOCK_WRLOCK(env->w->lk); at = &env->w->value; }
    int word = 1;
    (void)Iron_channel_put(s_entered, &word);
    (void)Iron_channel_take(s_may_leave, &word);
    iron_closure_retain(f);
    *at = f;
    if (env->m) Iron_mutex_unlock(env->m);
    if (env->w) IRON_RWLOCK_WRUNLOCK(env->w->lk);
    return NULL;
}

static void does_not_wait(bool m, bool w) {
    Iron_Closure f = closure_on(m, false, w);
    Iron_Closure running = f;
    iron_closure_retain(running);
    s_entered = Iron_channel_create_of(1, sizeof(int));
    s_may_leave = Iron_channel_create_of(1, sizeof(int));
    int word = 0;
    iron_thread_t t;
    TEST_ASSERT_EQUAL_INT(0, IRON_THREAD_CREATE(t, inside, f.env));
    TEST_ASSERT_TRUE(Iron_channel_take(s_entered, &word));
    iron_closure_release(f);     /* waited here for ever */
    TEST_ASSERT_TRUE(Iron_channel_put(s_may_leave, &word));
    IRON_THREAD_JOIN(t);
    Iron_channel_destroy(s_entered);
    Iron_channel_destroy(s_may_leave);
    TEST_ASSERT_FALSE(s_ended);
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&s_env_drops));
    iron_closure_release(running);
    TEST_ASSERT_TRUE(s_ended);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&s_env_drops));
}
static void test_mutex_does_not_wait(void)  { does_not_wait(true, false); }
static void test_rwlock_does_not_wait(void) { does_not_wait(false, true); }

/* Somebody else has the handle: what is stored in it can still be read. */
static void test_a_handle_that_is_held_keeps_it(void) {
    Iron_Closure f = closure_on(true, true, true);
    Env *env = (Env *)f.env;
    Iron_Mutex *m = env->m;
    Iron_Channel *c = env->c;
    RwCell *w = env->w;
    Iron_mutex_retain(m);
    Iron_channel_retain(c);
    (void)IRON_ATOMIC_U64_FETCH_ADD_RELAXED(w->refs, 1);
    iron_closure_retain(f);
    TEST_ASSERT_TRUE(Iron_channel_put(c, &f));
    iron_closure_release(f);
    TEST_ASSERT_FALSE(s_ended);
    TEST_ASSERT_FALSE(Iron_mutex_end_closure(m, env));
    TEST_ASSERT_FALSE(iron_rwlock_end_closure(&w->lk, &w->refs, &w->value, env));
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&s_env_drops));
    /* The last use of the channel ends its item, and that the other two. */
    Iron_channel_destroy_closures(c, elem_drop);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&s_env_drops));
    Iron_mutex_destroy_closure(m, elem_drop);
    rw_destroy(w);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&s_rw_ends));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_mutex_ends);
    RUN_TEST(test_channel_ends);
    RUN_TEST(test_rwlock_ends);
    RUN_TEST(test_mutex_stored_in_between);
    RUN_TEST(test_channel_sent_in_between);
    RUN_TEST(test_rwlock_stored_in_between);
    RUN_TEST(test_mutex_does_not_wait);
    RUN_TEST(test_rwlock_does_not_wait);
    RUN_TEST(test_a_handle_that_is_held_keeps_it);
    return UNITY_END();
}
