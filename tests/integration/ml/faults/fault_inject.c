/* fault_inject.c -- faults the ml shim must report, for run_ml_tests.sh
 * (issue #1925). Built as one small shared library per fault and loaded
 * ahead of the program's own libraries (LD_PRELOAD), so its definition is
 * the one the program's calls reach:
 *
 *   -DFAULT_ABI     the bridge answers another ABI version
 *   -DFAULT_OPS     the bridge answers another operator digest
 *   -DFAULT_GUARD   the bridge cannot make a mode guard
 *   -DFAULT_ADOPT   the runtime cannot register the calling thread
 *                   (iron_thread_adopt's pthread_setspecific fails)
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>

#define EXPORT __attribute__((visibility("default")))

#ifdef FAULT_ABI
EXPORT int32_t iron_ml_abi_version(void) { return 999; }
#endif

#ifdef FAULT_OPS
EXPORT const char *iron_ml_ops_digest(void) { return "another-table"; }
#endif

#ifdef FAULT_GUARD
EXPORT void *iron_ml_guard_new(int32_t kind, int32_t on) {
    (void)kind;
    (void)on;
    return 0;
}
#endif

#ifdef FAULT_ADOPT
/* iron_thread_adopt marks a thread by storing 1 under its key; nothing
 * else in the process stores that value. */
EXPORT int pthread_setspecific(pthread_key_t key, const void *value) {
    static int (*real)(pthread_key_t, const void *);
    if (value == (const void *)1) return ENOMEM;
    if (!real) real = (int (*)(pthread_key_t, const void *))dlsym(RTLD_NEXT, "pthread_setspecific");
    return real(key, value);
}
#endif
