/* C functions for virtual_tasks.py.
 *
 * vtheldcall calls back while it holds what belongs to the OS thread
 * it was called on: a lock that only its owner may give back. vtmeet blocks
 * its OS thread until `all` calls are inside. */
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

int64_t vtmeet(int64_t all) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static pthread_cond_t full = PTHREAD_COND_INITIALIZER;
    static int64_t here;
    pthread_mutex_lock(&lock);
    if (++here == all) pthread_cond_broadcast(&full);
    while (here < all) pthread_cond_wait(&full, &lock);
    pthread_mutex_unlock(&lock);
    return 1;
}
