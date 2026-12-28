/* A C function that calls back while it holds what belongs to the OS thread
 * it was called on: a lock that only its owner may give back. */
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include "runtime/iron_runtime.h"

int64_t vtheldcall(Iron_Closure handler) {
    pthread_mutex_t held;
    pthread_mutexattr_t kind;
    pthread_mutexattr_init(&kind);
    pthread_mutexattr_settype(&kind, PTHREAD_MUTEX_ERRORCHECK);
    pthread_mutex_init(&held, &kind);
    pthread_mutex_lock(&held);
    pthread_t before = pthread_self();
    void (*fn)(void *);
    memcpy(&fn, &handler.fn, sizeof fn);
    fn(handler.env);
    __asm__ volatile("" : : : "memory");
    int64_t bad = pthread_mutex_unlock(&held) != 0 || !pthread_equal(before, pthread_self());
    pthread_mutex_destroy(&held);
    return bad;
}
