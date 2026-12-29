/* fault_inject.c -- faults the ml shim must report, for run_ml_tests.sh
 * (issue #1925). Built as one small shared library per fault and loaded
 * ahead of the program's own libraries (LD_PRELOAD), so its definition is
 * the one the program's calls reach:
 *
 *   -DFAULT_ABI     the bridge answers another ABI version
 *   -DFAULT_OPS     the bridge answers another operator digest
 *   -DFAULT_GUARD   the bridge cannot make a mode guard
 *   -DFAULT_GRAD    the bridge cannot hand over a gradient
 *   -DFAULT_SEED    LibTorch's CPU generator throws when it is seeded
 *   -DFAULT_REPORT  a hook reports a failure and returns 0, not -1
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
#include <string.h>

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

#ifdef FAULT_GRAD
EXPORT int32_t iron_ml_tensor_grad(const void *t, void **out, char **message) {
    (void)t;
    *out = 0;
    *message = strdup("out of memory");
    return 6; /* IRON_ML_ERR_OUT_OF_MEMORY */
}
#endif

#ifdef FAULT_SEED
/* at::CPUGeneratorImpl::set_current_seed(uint64_t), which every seeding
 * calls through the class's table, and libstdc++'s
 * std::__throw_runtime_error(const char *). */
extern void _ZSt21__throw_runtime_errorPKc(const char *what);
EXPORT void _ZN2at16CPUGeneratorImpl16set_current_seedEm(void *self, uint64_t seed) {
    (void)self;
    (void)seed;
    _ZSt21__throw_runtime_errorPKc("the generator cannot be seeded");
}
#endif

#ifdef FAULT_REPORT
static int64_t reports(void *ctx, int64_t arg) {
    static const char text[] = "the hook reported a failure";
    void (*fail)(int32_t, const char *, int64_t);
    (void)ctx;
    (void)arg;
    fail = (void (*)(int32_t, const char *, int64_t))dlsym(RTLD_DEFAULT, "iron_ml_callback_fail");
    fail(1, text, (int64_t)sizeof(text) - 1);
    return 0;
}

EXPORT int32_t iron_ml_tensor_register_hook(void *t, int64_t (*fn)(void *, int64_t), void *ctx,
                                            void (*release)(void *), int64_t *id, char **message) {
    typedef int32_t (*Real)(void *, int64_t (*)(void *, int64_t), void *, void (*)(void *), int64_t *,
                            char **);
    (void)fn;
    return ((Real)dlsym(RTLD_NEXT, "iron_ml_tensor_register_hook"))(t, reports, ctx, release, id, message);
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
