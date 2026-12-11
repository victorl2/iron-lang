/* Exercise the real platform code with deterministic failures at the two
 * OS calls. This executable supplies iron_os.c in place of its archive member. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
static int creates, sets;
#ifdef _WIN32
#include <windows.h>
static DWORD test_create(PFLS_CALLBACK_FUNCTION fn) {
    return ++creates == 1 ? FLS_OUT_OF_INDEXES : FlsAlloc(fn);
}
static BOOL test_set(DWORD slot, void *value) {
    return ++sets != 1 && FlsSetValue(slot, value);
}
#define FlsAlloc test_create
#define FlsSetValue test_set
#else
#include <pthread.h>
#include <errno.h>
static int test_create(pthread_key_t *key, void (*fn)(void *)) {
    return ++creates == 1 ? EAGAIN : pthread_key_create(key, fn);
}
static int test_set(pthread_key_t key, const void *value) {
    return ++sets == 1 ? ENOMEM : pthread_setspecific(key, value);
}
#define pthread_key_create test_create
#define pthread_setspecific test_set
#endif
#include "../../src/runtime/iron_os.c"

int main(void) {
    if (iron_thread_adopt() || creates != 1 || sets != 0) return 1;
    if (iron_thread_adopt() || creates != 2 || sets != 1) return 2;
    if (!iron_thread_adopt() || !iron_thread_adopt()) return 3;
    return creates == 2 && sets == 2 ? 0 : 4;
}
