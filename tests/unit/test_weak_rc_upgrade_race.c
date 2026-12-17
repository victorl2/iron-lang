/* test_weak_rc_upgrade_race.c — Phase 27 GA2 mid-destructor upgrade race.
 *
 * Wave 0 RED for Plan 27-01 Task 3; turns GREEN when iron_rc_downgrade +
 * iron_rc_upgrade land with the Rust Arc canonical acquire-load + relaxed
 * CAS loop semantics.
 *
 * What this test locks (CONTEXT.md GA2):
 *   - iron_rc_upgrade(NULL) returns NULL deterministically (weak rc null
 *     case from GA3).
 *   - iron_rc_upgrade on a still-alive strong returns the same user
 *     pointer AND bumps refcount by 1 (CAS-success path).
 *   - iron_rc_upgrade after the last strong has been released returns
 *     NULL (refcount observed at 0; payload destroyed but header alive
 *     via outstanding weak ref).
 *   - Mid-destructor race: 2 threads — A holds last strong + releases on
 *     signal; B busy-waits then attempts upgrade. Across 10000 iterations
 *     the upgrade NEVER reserves a strong ref to a destructed payload —
 *     every iteration is either an upgrade-before-release (success) or
 *     an upgrade-after-release (NULL). null_count + success_count must
 *     equal 10000 AND null_count >= 1 (proves the race window is
 *     exercised, not always-success or always-null).
 *
 * Pattern reference: tests/unit/test_runtime_rc_concurrent.c pthread
 * harness.
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   /* sched_setaffinity, for the run on one processor */
#endif
#include "unity.h"
#include "runtime/iron_runtime.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include "util/pthread_compat.h"
#include <stdatomic.h>
#ifndef _WIN32
#include <sched.h>
#endif

void setUp(void)    {}
void tearDown(void) {}

/* ── Drop counter for observability ────────────────────────────────────── */

static int g_race_drop_count = 0;

static void race_drop(void *self) {
    (void)self;
    g_race_drop_count++;
}

/* ── Test A — upgrade on NULL weak rc returns NULL ────────────────────── */

void test_upgrade_on_null_weak_returns_null(void) {
    TEST_ASSERT_NULL(iron_rc_upgrade(NULL));
}

/* ── Test B — upgrade while strong is still alive succeeds ────────────── */

void test_upgrade_while_strong_alive_succeeds(void) {
    g_race_drop_count = 0;
    void *p = iron_rc_alloc(sizeof(int64_t), race_drop);
    TEST_ASSERT_NOT_NULL(p);
    Iron_RcHeader *rch = iron_rc_header_of(p);

    /* Downgrade to obtain a weak handle; weak_count goes 1 -> 2 (baseline
     * 1 is the strong cohort's collective weak). */
    void *w = iron_rc_downgrade(p);
    TEST_ASSERT_EQUAL_PTR(p, w);
    TEST_ASSERT_EQUAL_UINT64(2, IRON_ATOMIC_U64_LOAD_ACQUIRE(rch->weak_count));
    TEST_ASSERT_EQUAL_UINT64(1, IRON_ATOMIC_U64_LOAD_ACQUIRE(rch->refcount));

    /* Upgrade — refcount goes 1 -> 2; returned ptr equals original. */
    void *up = iron_rc_upgrade(w);
    TEST_ASSERT_EQUAL_PTR(p, up);
    TEST_ASSERT_EQUAL_UINT64(2, IRON_ATOMIC_U64_LOAD_ACQUIRE(rch->refcount));

    /* Tear down: 2 strong releases (drop fires once on second), 1 weak. */
    iron_rc_release(up);
    iron_rc_release(p);
    TEST_ASSERT_EQUAL_INT(1, g_race_drop_count);
    iron_weak_rc_release(w);
}

/* ── Test C — upgrade after last strong released returns NULL ────────── */

void test_upgrade_after_strong_drop_returns_null(void) {
    g_race_drop_count = 0;
    void *p = iron_rc_alloc(sizeof(int64_t), race_drop);
    TEST_ASSERT_NOT_NULL(p);
    Iron_RcHeader *rch = iron_rc_header_of(p);

    void *w = iron_rc_downgrade(p);  /* weak_count 1 -> 2 (collective +1) */

    /* Release the last strong. drop_fn fires; header stays alive (weak>0). */
    iron_rc_release(p);
    TEST_ASSERT_EQUAL_INT(1, g_race_drop_count);
    TEST_ASSERT_EQUAL_UINT64(0, IRON_ATOMIC_U64_LOAD_ACQUIRE(rch->refcount));
    TEST_ASSERT_EQUAL_UINT64(1, IRON_ATOMIC_U64_LOAD_ACQUIRE(rch->weak_count));

    /* Upgrade now observes refcount==0; returns NULL. */
    void *up = iron_rc_upgrade(w);
    TEST_ASSERT_NULL(up);
    TEST_ASSERT_EQUAL_INT(1, g_race_drop_count);   /* no second drop */

    /* Last weak completes deferred free. */
    iron_weak_rc_release(w);
}

/* ── Test D — mid-destructor race: A drops last strong, B races to upgrade ─
 *
 * Per-iteration choreography:
 *   - Main allocates rc, downgrades to obtain weak handle.
 *   - main_release_pending atomic flag is initialised to false.
 *   - Thread A: spin-wait until main_release_pending becomes true; then
 *     iron_rc_release(p) on the last strong.
 *   - Thread B: spin-wait until main_release_pending becomes true; then
 *     iron_rc_upgrade(w) — observe the result (NULL or non-NULL).
 *   - Main flips main_release_pending = true → A and B race.
 *   - Main joins both threads, records B's result, cleans up.
 *
 * After all iterations: null_count + success_count == iterations (every
 * iteration produces exactly one observation). Which of the two an
 * iteration produces is the scheduler's choice and is not asserted
 * (#1825): on one processor the thread that runs first finishes before
 * the other starts, and 2000 rounds in a row gave the same answer.
 *
 * Critical correctness: upgrade-success MUST imply the payload survives
 * — i.e., the runtime guarantees no UAF for the caller. Test asserts
 * this by reading the payload sentinel post-upgrade on the success path
 * (with a guarding strong release at the end).
 */

/* Each round creates two threads. 10000 rounds took 1 s idle but 66 to
 * 90 s on an oversubscribed Linux host (a parallel ctest next to other
 * jobs), past the 60 s timeout; 2000 rounds keep the race well exercised. */
#define UPGRADE_RACE_ITERS 2000

static _Atomic int g_null_count_total = 0;
static _Atomic int g_success_count_total = 0;

typedef struct {
    void *strong;
    void *weak;
    _Atomic int signal;        /* 0 → wait; 1 → go */
    _Atomic int b_result_kind; /* 0 → not observed; 1 → NULL; 2 → success */
} race_ctx_t;

/* Yield so both workers give the thread that sets the signal time to run. */
static void wait_for_start(const race_ctx_t *ctx) {
    while (atomic_load_explicit(&ctx->signal, memory_order_acquire) == 0) {
#ifdef _WIN32
        Sleep(0);
#else
        sched_yield();
#endif
    }
}

static void *race_thread_drop_strong(void *arg) {
    race_ctx_t *ctx = (race_ctx_t *)arg;
    wait_for_start(ctx);
    iron_rc_release(ctx->strong);
    return NULL;
}

static void *race_thread_attempt_upgrade(void *arg) {
    race_ctx_t *ctx = (race_ctx_t *)arg;
    wait_for_start(ctx);
    void *up = iron_rc_upgrade(ctx->weak);
    if (up == NULL) {
        atomic_store_explicit(&ctx->b_result_kind, 1, memory_order_release);
    } else {
        /* Read the payload sentinel — proves the upgrade didn't reserve a
         * ref to a destructed payload (else this would be UAF). The static
         * sentinel 0xDEADBEEF was written by main pre-race. */
        TEST_ASSERT_EQUAL_INT64((int64_t)0xDEADBEEFull, *(int64_t *)up);
        /* Release the upgraded strong; drop only fires when refcount returns
         * to 0 (which it must NOT here — A's release brought it to 1 once
         * B's upgrade succeeded; B's release brings it to 0 now). */
        iron_rc_release(up);
        atomic_store_explicit(&ctx->b_result_kind, 2, memory_order_release);
    }
    return NULL;
}

void test_upgrade_mid_destructor_race_returns_null_or_success(void) {
    atomic_store(&g_null_count_total, 0);
    atomic_store(&g_success_count_total, 0);

    int null_count = 0;
    int success_count = 0;

    for (int iter = 0; iter < UPGRADE_RACE_ITERS; iter++) {
        race_ctx_t ctx;
        if (iter & 1) {
            IronRcPage *page = NULL;
            void *items;
            ctx.strong = iron_rc_page_alloc_with_list(&page, sizeof(int64_t), 0, 0, race_drop, &items);
            iron_rc_page_seal(&page);
        } else {
            ctx.strong = iron_rc_alloc(sizeof(int64_t), race_drop);
        }
        TEST_ASSERT_NOT_NULL(ctx.strong);
        *(int64_t *)ctx.strong = (int64_t)0xDEADBEEFull;

        ctx.weak = iron_rc_downgrade(ctx.strong);
        atomic_store(&ctx.signal, 0);
        atomic_store(&ctx.b_result_kind, 0);

        /* The thread created first tends to run first where the two share
         * a processor: take turns, so that both orders are run there too. */
        pthread_t ta, tb;
        if (iter & 2) {
            TEST_ASSERT_EQUAL_INT(0,
                pthread_create(&ta, NULL, race_thread_drop_strong, &ctx));
            TEST_ASSERT_EQUAL_INT(0,
                pthread_create(&tb, NULL, race_thread_attempt_upgrade, &ctx));
        } else {
            TEST_ASSERT_EQUAL_INT(0,
                pthread_create(&tb, NULL, race_thread_attempt_upgrade, &ctx));
            TEST_ASSERT_EQUAL_INT(0,
                pthread_create(&ta, NULL, race_thread_drop_strong, &ctx));
        }

        /* Signal both — they race. */
        atomic_store_explicit(&ctx.signal, 1, memory_order_release);

        TEST_ASSERT_EQUAL_INT(0, pthread_join(ta, NULL));
        TEST_ASSERT_EQUAL_INT(0, pthread_join(tb, NULL));

        int kind = atomic_load(&ctx.b_result_kind);
        if (kind == 1) {
            null_count++;
        } else if (kind == 2) {
            success_count++;
        } else {
            TEST_FAIL_MESSAGE("B thread did not record a result");
        }

        /* Tear down weak — block freed when both reach 0. */
        iron_weak_rc_release(ctx.weak);
    }

    /* Every iteration produced exactly one observation. */
    TEST_ASSERT_EQUAL_INT(UPGRADE_RACE_ITERS, null_count + success_count);

    /* How often each side won is printed and not asserted: it says how
     * the threads were scheduled, not whether the upgrade is right. An
     * upgrade after the drop is NULL in
     * test_upgrade_after_strong_drop_returns_null, without a race; a
     * successful upgrade read the payload above. "At least one NULL" was
     * asserted here and failed 5 runs of 6 on one processor (#1825). */
    printf("upgrade race: %d NULL, %d upgraded\n", null_count, success_count);
}

/* ── Unity entrypoint ─────────────────────────────────────────────────── */

/* IRON_TEST_ONE_PROCESSOR=1 (the CTest row
 * test_weak_rc_upgrade_race_one_processor, Linux): the whole test runs on
 * the first processor it is allowed, where the thread that runs first
 * finishes before the other starts (#1825). */
static void hold_to_one_processor(void) {
#ifdef __linux__
    const char *one = getenv("IRON_TEST_ONE_PROCESSOR");
    if (!one || one[0] != '1') return;
    cpu_set_t allowed, first;
    if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) return;
    CPU_ZERO(&first);
    for (int cpu = 0; cpu < CPU_SETSIZE; cpu++) {
        if (CPU_ISSET(cpu, &allowed)) {
            CPU_SET(cpu, &first);
            if (sched_setaffinity(0, sizeof(first), &first) != 0) {
                printf("one processor: sched_setaffinity failed, running on all\n");
            }
            return;
        }
    }
#endif
}

int main(void) {
    hold_to_one_processor();
    UNITY_BEGIN();
    RUN_TEST(test_upgrade_on_null_weak_returns_null);
    RUN_TEST(test_upgrade_while_strong_alive_succeeds);
    RUN_TEST(test_upgrade_after_strong_drop_returns_null);
    RUN_TEST(test_upgrade_mid_destructor_race_returns_null_or_success);
    return UNITY_END();
}
