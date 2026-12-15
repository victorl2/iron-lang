/* A stand-in for a C library that is given a value it cannot look into
 * (an Iron interface value, or an object that holds one: the manual gives
 * neither a C layout) together with a function to call with it (#2001).
 * It keeps the pointer and hands it back to the function on threads of its
 * own, which is where the methods of the value run. A function value is an
 * Iron_Closure, called with the convention of the manual (5.8), the
 * environment first. Every thread is adopted before it enters Iron and
 * joined before the call returns, so what was lent for the call is never
 * used after it. */
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "runtime/iron_runtime.h"

typedef void (*Call)(void *env, void *value, int64_t lane, int64_t seq);

enum { MAX_THREADS = 8 };

typedef struct {
    void *value;
    Iron_Closure call;
    int64_t lane, each;
    atomic_llong *sent;
} Lane;

static void require(bool ok, const char *why) {
    if (!ok) { fprintf(stderr, "foreign listener fixture: %s\n", why); exit(2); }
}

static void *producer(void *arg) {
    Lane *lane = arg;
    require(iron_thread_adopt(), "adopting the calling thread");
    Call call;
    memcpy(&call, &lane->call.fn, sizeof call);
    for (int64_t seq = 0; seq < lane->each; seq++) {
        call(lane->call.env, lane->value, lane->lane, seq);
        atomic_fetch_add(lane->sent, 1);
    }
    return NULL;
}

/* The number of calls made, or -1 for a bad thread count. */
static int64_t run(void *value, Iron_Closure call, int64_t count, int64_t each) {
    if (count < 1 || count > MAX_THREADS) return -1;
    pthread_t threads[MAX_THREADS];
    Lane lanes[MAX_THREADS];
    atomic_llong sent = 0;
    for (int64_t i = 0; i < count; i++) {
        lanes[i] = (Lane){ .value = value, .call = call, .lane = i, .each = each, .sent = &sent };
        require(pthread_create(&threads[i], NULL, producer, &lanes[i]) == 0, "starting a thread");
    }
    for (int64_t i = 0; i < count; i++)
        require(pthread_join(threads[i], NULL) == 0, "joining a thread");
    return (int64_t)atomic_load(&sent);
}

int64_t flRunListener(void *listener, Iron_Closure call, int64_t threads, int64_t each) {
    return run(listener, call, threads, each);
}

int64_t flRunRegistration(void *registration, Iron_Closure call, int64_t threads, int64_t each) {
    return run(registration, call, threads, each);
}
