/* A stand-in for a C library that calls back on threads of its own, and the
 * adapter between it and Iron, in one file (#1452). It follows the rules of
 * docs/foreign-libraries.md: the handler is retained before the first
 * thread starts and released after the last one is joined, every thread is
 * adopted before it enters Iron, and every call into the "library" goes
 * through a reader lock and an open flag.
 *
 * The handler's C signature is the calling convention of the manual
 * (5.8): the environment first, then `Int` as int64_t. */
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "runtime/iron_runtime.h"

/* threadsafe func(Int, Int) -> Void */
typedef void (*Handler)(void *env, int64_t lane, int64_t seq);

enum { MAX_THREADS = 8, LANE_SNAPSHOT = 8, LANE_FINAL = 9 };

static Iron_Closure g_handler;
static pthread_rwlock_t g_door = PTHREAD_RWLOCK_INITIALIZER;
static bool g_open;                 /* written under the writer lock */
static pthread_t g_threads[MAX_THREADS];
static int g_thread_count;
static atomic_bool g_stop;
static atomic_bool g_closing;
static atomic_llong g_sent;         /* callbacks delivered since open */
static atomic_llong g_late;         /* of those, begun after close was entered */
static atomic_bool g_thread_late[MAX_THREADS];  /* this thread has begun one such */
static atomic_llong g_late_total;
static _Thread_local int tl_in_callback;

static void require(bool ok, const char *why) {
    if (!ok) { fprintf(stderr, "foreign callback fixture: %s\n", why); exit(2); }
}

static void fire(int64_t lane, int64_t seq) {
    bool late = atomic_load(&g_closing);
    if (late && lane < MAX_THREADS) atomic_store(&g_thread_late[lane], true);
    require(iron_thread_adopt(), "adopting the calling thread");
    Handler fn;
    memcpy(&fn, &g_handler.fn, sizeof fn);
    tl_in_callback++;
    fn(g_handler.env, lane, seq);
    tl_in_callback--;
    atomic_fetch_add(&g_sent, 1);
    if (late) atomic_fetch_add(&g_late, 1);
}

static void *producer(void *arg) {
    int64_t lane = (int64_t)(intptr_t)arg;
    for (int64_t seq = 0; !atomic_load(&g_stop); seq++) fire(lane, seq);
    return NULL;
}

/* 0, or -1 when the library is already open or `threads` is out of range. */
int64_t fcOpen(Iron_Closure handler, int64_t threads) {
    if (threads < 1 || threads > MAX_THREADS) return -1;
    pthread_rwlock_wrlock(&g_door);
    if (g_open) { pthread_rwlock_unlock(&g_door); return -1; }
    g_handler = handler;
    iron_closure_retain(g_handler);          /* before any thread can call it */
    atomic_store(&g_stop, false);
    atomic_store(&g_closing, false);
    atomic_store(&g_sent, 0);
    atomic_store(&g_late, 0);
    for (int i = 0; i < MAX_THREADS; i++) atomic_store(&g_thread_late[i], false);
    g_thread_count = (int)threads;
    g_open = true;                           /* callbacks may call back in at once */
    pthread_rwlock_unlock(&g_door);
    for (int i = 0; i < g_thread_count; i++)
        require(pthread_create(&g_threads[i], NULL, producer, (void *)(intptr_t)i) == 0,
                "starting a library thread");
    return 0;
}

/* Legal only inside a callback: fires a nested callback on the calling
 * thread before it returns. -1 when closed, -2 outside a callback. */
int64_t fcSnapshot(void) {
    pthread_rwlock_rdlock(&g_door);
    int64_t result = -1;
    if (g_open) {
        result = -2;
        if (tl_in_callback) {
            fire(LANE_SNAPSHOT, 0);
            result = 0;
        }
    }
    pthread_rwlock_unlock(&g_door);
    return result;
}

/* Returns once the library has delivered `count` callbacks. */
void fcWait(int64_t count) {
    while (atomic_load(&g_sent) < count) {
        struct timespec nap = { 0, 200000 };
        nanosleep(&nap, NULL);
    }
}

/* Stops and joins the library's threads. Callbacks keep arriving while it
 * runs: it waits until every thread has begun one after close was entered,
 * and fires the last callback itself, on the caller's thread. Returns the
 * number of callbacks delivered since open, or -1 when not open. */
int64_t fcClose(void) {
    pthread_rwlock_rdlock(&g_door);
    bool open = g_open;
    pthread_rwlock_unlock(&g_door);
    if (!open) return -1;
    /* The door lock is not held from here: the threads joined below may be
     * inside fcSnapshot. */
    atomic_store(&g_closing, true);
    for (int i = 0; i < g_thread_count; i++) {
        while (!atomic_load(&g_thread_late[i])) {
            struct timespec nap = { 0, 200000 };
            nanosleep(&nap, NULL);
        }
    }
    atomic_store(&g_stop, true);
    for (int i = 0; i < g_thread_count; i++) pthread_join(g_threads[i], NULL);
    fire(LANE_FINAL, 0);
    pthread_rwlock_wrlock(&g_door);
    g_open = false;
    pthread_rwlock_unlock(&g_door);
    atomic_fetch_add(&g_late_total, atomic_load(&g_late));
    iron_closure_release(g_handler);         /* nothing can call it any more */
    g_handler = (Iron_Closure){ 0 };
    return (int64_t)atomic_load(&g_sent);
}

/* Callbacks begun after a close call was entered, over every cycle. */
int64_t fcLate(void) { return (int64_t)atomic_load(&g_late_total); }
