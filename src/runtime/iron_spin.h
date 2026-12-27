/* iron_spin.h: the lock of the runtime's own tables (#2713).
 *
 * For a lock that is held for a few instructions, needs no initialization
 * and is almost always free: taking it is one atomic exchange. A thread that
 * finds it taken waits in iron_spin_wait, which soon stops using the
 * processor: with more threads ready to run than processors, the thread that
 * holds the lock is often the one that is not running, and waiters that only
 * spin keep it from running.
 *
 * Included by the runtime's and the library's .c files, not by generated
 * code. Do not write a loop around atomic_flag_test_and_set instead
 * (tests/integration/runtime_spin_locks.py looks for one). */
#ifndef IRON_SPIN_H
#define IRON_SPIN_H

#include <stdatomic.h>
#include <stdbool.h>

typedef struct { atomic_bool held; } iron_spin_t;
#define IRON_SPIN_INIT { false }

/* One step of waiting for another thread (iron_os.c). `*round` starts at 0
 * and counts the steps: the first ones pause the processor, the next ones
 * let another thread run, and the ones after that sleep, up to about a
 * millisecond each. */
void iron_spin_wait(unsigned *round);
/* The lock was found taken: wait for it and take it (iron_os.c). */
__attribute__((cold)) void iron_spin_lock_slow(iron_spin_t *l);

static inline void iron_spin_lock(iron_spin_t *l) {
    if (__builtin_expect(atomic_exchange_explicit(&l->held, true, memory_order_acquire), 0))
        iron_spin_lock_slow(l);
}
static inline void iron_spin_unlock(iron_spin_t *l) {
    atomic_store_explicit(&l->held, false, memory_order_release);
}

#endif /* IRON_SPIN_H */
