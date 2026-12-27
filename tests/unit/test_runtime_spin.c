/* test_runtime_spin.c: the lock of the runtime's own tables (iron_spin.h,
 * #2713).
 *
 * It excludes, and a thread that waits for it gives the processor away: with
 * more threads ready to run than processors, waiters that only spin keep the
 * thread that holds the lock from running. */
#include "unity.h"
#include "runtime/iron_runtime.h"
#include "runtime/iron_spin.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#ifdef __linux__
#include <time.h>
#include <unistd.h>
#endif

void setUp(void) {}
void tearDown(void) {}

#define THREADS 8
#define ROUNDS  20000

static iron_spin_t s_lock = IRON_SPIN_INIT;
static int64_t     s_plain;    /* only the lock orders its writes */

static void *count_up(void *arg) {
    (void)arg;
    for (int i = 0; i < ROUNDS; i++) {
        iron_spin_lock(&s_lock);
        s_plain++;
        iron_spin_unlock(&s_lock);
    }
    return NULL;
}

void test_lock_excludes(void) {
    iron_thread_t t[THREADS];
    for (int i = 0; i < THREADS; i++) TEST_ASSERT_EQUAL_INT(0, IRON_THREAD_CREATE(t[i], count_up, NULL));
    for (int i = 0; i < THREADS; i++) IRON_THREAD_JOIN(t[i]);
    TEST_ASSERT_EQUAL_INT64((int64_t)THREADS * ROUNDS, s_plain);
}

#ifdef __linux__
/* How often thread `tid` gave the processor away to sleep. A thread that
 * spins, or that only yields, never does. */
static long sleeps_of(uint64_t tid) {
    char path[64], line[128];
    snprintf(path, sizeof path, "/proc/self/task/%llu/status", (unsigned long long)tid);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    long n = -1;
    while (fgets(line, sizeof line, f))
        if (sscanf(line, "voluntary_ctxt_switches: %ld", &n) == 1) break;
    fclose(f);
    return n;
}

static _Atomic uint64_t s_waiter;
static iron_spin_t      s_held = IRON_SPIN_INIT;
static iron_once_t      s_once = IRON_ONCE_INIT;
static atomic_bool      s_once_runs, s_once_ends;

static void *wait_for_lock(void *arg) {
    (void)arg;
    atomic_store(&s_waiter, iron_thread_os_id());
    iron_spin_lock(&s_held);
    iron_spin_unlock(&s_held);
    return NULL;
}

static void once_body(void) {
    atomic_store(&s_once_runs, true);
    unsigned round = 0;
    while (!atomic_load(&s_once_ends)) iron_spin_wait(&round);
}
static void *run_once(void *arg) { (void)arg; iron_once(&s_once, once_body); return NULL; }
static void *wait_for_once(void *arg) {
    (void)arg;
    atomic_store(&s_waiter, iron_thread_os_id());
    iron_once(&s_once, once_body);
    return NULL;
}

/* The waiter sleeps again and again while what it waits for is not there.
 * The number of tries only bounds a failure. */
static bool waiter_sleeps(void) {
    struct timespec ms = { 0, 1000000 };
    long first = -1;
    for (int i = 0; i < 30000; i++) {
        uint64_t tid = atomic_load(&s_waiter);
        long n = tid ? sleeps_of(tid) : -1;
        if (first < 0) first = n;
        else if (n >= first + 20) return true;
        nanosleep(&ms, NULL);
    }
    return false;
}

void test_waiter_for_the_lock_sleeps(void) {
    iron_thread_t t;
    atomic_store(&s_waiter, 0);
    iron_spin_lock(&s_held);
    TEST_ASSERT_EQUAL_INT(0, IRON_THREAD_CREATE(t, wait_for_lock, NULL));
    bool slept = waiter_sleeps();
    iron_spin_unlock(&s_held);
    IRON_THREAD_JOIN(t);
    TEST_ASSERT_TRUE_MESSAGE(slept, "a thread that waits for the lock keeps its processor");
}

void test_waiter_for_a_once_sleeps(void) {
    iron_thread_t runs, waits;
    atomic_store(&s_waiter, 0);
    TEST_ASSERT_EQUAL_INT(0, IRON_THREAD_CREATE(runs, run_once, NULL));
    unsigned round = 0;
    while (!atomic_load(&s_once_runs)) iron_spin_wait(&round);
    TEST_ASSERT_EQUAL_INT(0, IRON_THREAD_CREATE(waits, wait_for_once, NULL));
    bool slept = waiter_sleeps();
    atomic_store(&s_once_ends, true);
    IRON_THREAD_JOIN(runs);
    IRON_THREAD_JOIN(waits);
    TEST_ASSERT_TRUE_MESSAGE(slept, "a thread that waits for a once keeps its processor");
}
#endif

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_lock_excludes);
#ifdef __linux__
    RUN_TEST(test_waiter_for_the_lock_sleeps);
    RUN_TEST(test_waiter_for_a_once_sleeps);
#endif
    return UNITY_END();
}
