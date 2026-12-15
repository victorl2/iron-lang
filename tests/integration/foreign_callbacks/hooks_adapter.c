/* A stand-in for a C library that is given a record of callbacks and calls
 * them on threads of its own (#1981). The record is the Iron object
 *
 *     object Hooks {
 *         val onQuote: threadsafe func(Int, Int) -> Void
 *         val onClose: threadsafe func(Int) -> Void
 *         val threads: Int
 *     }
 *
 * mirrored field by field: a function value is an Iron_Closure, called
 * with the convention of the manual (5.8), the environment first. Every
 * thread is adopted before it enters Iron and joined before the call
 * returns, so the handlers lent for the call are never used after it. */
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "runtime/iron_runtime.h"

typedef struct {
    Iron_Closure onQuote;
    Iron_Closure onClose;
    int64_t threads;
} Hooks;

typedef void (*OnQuote)(void *env, int64_t lane, int64_t seq);
typedef void (*OnClose)(void *env, int64_t lane);

enum { MAX_THREADS = 8 };

typedef struct {
    const Hooks *hooks;
    int64_t lane, each;
    atomic_llong *sent;
} Lane;

static void require(bool ok, const char *why) {
    if (!ok) { fprintf(stderr, "foreign hooks fixture: %s\n", why); exit(2); }
}

static void *producer(void *arg) {
    Lane *lane = arg;
    require(iron_thread_adopt(), "adopting the calling thread");
    OnQuote quote;
    OnClose close;
    memcpy(&quote, &lane->hooks->onQuote.fn, sizeof quote);
    memcpy(&close, &lane->hooks->onClose.fn, sizeof close);
    for (int64_t seq = 0; seq < lane->each; seq++) {
        quote(lane->hooks->onQuote.env, lane->lane, seq);
        atomic_fetch_add(lane->sent, 1);
    }
    close(lane->hooks->onClose.env, lane->lane);
    return NULL;
}

/* The number of onQuote calls made, or -1 for a bad thread count. */
int64_t fhRunBehind(Hooks *hooks, int64_t each) {
    if (hooks->threads < 1 || hooks->threads > MAX_THREADS) return -1;
    pthread_t threads[MAX_THREADS];
    Lane lanes[MAX_THREADS];
    atomic_llong sent = 0;
    for (int64_t i = 0; i < hooks->threads; i++) {
        lanes[i] = (Lane){ .hooks = hooks, .lane = i, .each = each, .sent = &sent };
        require(pthread_create(&threads[i], NULL, producer, &lanes[i]) == 0, "starting a thread");
    }
    for (int64_t i = 0; i < hooks->threads; i++)
        require(pthread_join(threads[i], NULL) == 0, "joining a thread");
    return (int64_t)atomic_load(&sent);
}

int64_t fhRun(Hooks hooks, int64_t each) { return fhRunBehind(&hooks, each); }
