/* iron_tasks_impl.h: tasks as virtual threads (IRON_TASKS=virtual, #3655,
 * docs/dev/virtual-threads.md). Included once, by the POSIX part of
 * iron_os.c, in place of its locks on the system's.
 *
 * A task has a stack of its own and runs on one of a few OS threads, the
 * carriers. The runtime's locks and conditions are the ones below: whoever
 * waits for one stands in a queue found by the address of the lock, as a
 * task, which leaves its carrier, or as an OS thread (`main`, a worker of a
 * pool, a foreign thread), which sleeps. Everything else that waits is
 * written over these, so it needs no second version.
 *
 * Two rules everything rests on:
 *
 * - One wait, one wake-up. Who takes a waiter out of its queue, a wake-up
 *   or a deadline, does it under the lock of the queue and wakes it exactly
 *   once; nothing else ends the wait.
 * - Who gives a lock back does not touch it after the step that makes it
 *   free: the next owner may release its memory at once. That is why the
 *   queues are not in the locks.
 *
 * Under IRON_SCHEDULE the carriers are threads of the schedule like all
 * others, and the points between the steps here are places to switch, so a
 * seed explores this scheduler too. No point lies under a spin lock.
 *
 * The thread sanitizer sees none of this code: a queue that every task goes
 * through would order every two tasks and hide the races between them. What
 * does order them (a lock, the start of a task) is told to it by name. */

#include <fcntl.h>
#include <signal.h>
#include <stddef.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include "iron_tasks_switch.h"

#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define VT_TSAN 1
#endif
#if __has_feature(address_sanitizer)
#define VT_ASAN 1
#endif
#endif
#ifdef VT_TSAN
void *__tsan_get_current_fiber(void);
void *__tsan_create_fiber(unsigned flags);
void  __tsan_destroy_fiber(void *fiber);
void  __tsan_switch_to_fiber(void *fiber, unsigned flags);
#define VT_FIBER_NO_SYNC 1u     /* a switch orders nothing */
void __tsan_acquire(void *addr);
void __tsan_release(void *addr);
void AnnotateIgnoreSyncBegin(const char *file, int line);
void AnnotateIgnoreSyncEnd(const char *file, int line);
void AnnotateIgnoreReadsBegin(const char *file, int line);
void AnnotateIgnoreReadsEnd(const char *file, int line);
void AnnotateIgnoreWritesBegin(const char *file, int line);
void AnnotateIgnoreWritesEnd(const char *file, int line);
/* OpenSSL keeps an error queue and random state for each OS thread. Tasks
 * use them one after the other, which this sanitizer cannot see. */
__attribute__((used, visibility("default"))) const char *__tsan_default_suppressions(void) {
    return "race:libcrypto.so\nrace:libssl.so\n";
}
/* What `p` stands for is given on here, and taken there. */
#define VT_GIVES(p) __tsan_release(p)
#define VT_TAKES(p) __tsan_acquire(p)
/* Between these the thread sanitizer sees neither the system's locks nor
 * the allocator: they are the scheduler's, and order no two tasks. */
#define VT_QUIET_BEGIN() (AnnotateIgnoreSyncBegin("", 0), AnnotateIgnoreReadsBegin("", 0), AnnotateIgnoreWritesBegin("", 0))
#define VT_QUIET_END()   (AnnotateIgnoreWritesEnd("", 0), AnnotateIgnoreReadsEnd("", 0), AnnotateIgnoreSyncEnd("", 0))
#else
#define VT_GIVES(p) IRON_HB_BEFORE(p)
#define VT_TAKES(p) IRON_HB_AFTER(p)
#define VT_QUIET_BEGIN() ((void)0)
#define VT_QUIET_END()   ((void)0)
#endif
#ifdef VT_ASAN
void __sanitizer_start_switch_fiber(void **fake_save, const void *bottom, size_t size);
void __sanitizer_finish_switch_fiber(void *fake, const void **bottom_old, size_t *size_old);
#endif

#if defined(__clang__)
#pragma clang attribute push(__attribute__((disable_sanitizer_instrumentation)), apply_to = function)
#pragma clang attribute push(__attribute__((no_sanitize("coverage"))), apply_to = function)
#endif

/* iron_spin.h, as unseen by the sanitizer as the rest of this file. */
static __attribute__((noinline)) void vt_lock_slow(iron_spin_t *l) {
    unsigned round = 0;
    do {
        iron_spin_wait(&round);
    } while (atomic_load_explicit(&l->held, memory_order_relaxed) ||
             atomic_exchange_explicit(&l->held, true, memory_order_acquire));
}
static inline void vt_lock(iron_spin_t *l) {
    if (__builtin_expect(atomic_exchange_explicit(&l->held, true, memory_order_acquire), 0)) vt_lock_slow(l);
}
static inline void vt_unlock(iron_spin_t *l) { atomic_store_explicit(&l->held, false, memory_order_release); }

_Thread_local IronTaskLocals iron_tl_own = { .stk = { [7] = IRON_STACK_GEN_INIT >> 56 } };
_Thread_local intptr_t       iron_tl_delta;

#define VT_NEVER        UINT64_MAX
#define VT_GUARD        ((size_t)64 * 1024)
#define VT_CARRIERS_MAX 1024
/* How long a carrier beyond the number of processors stays without work. (A
 * test sets less.) */
#ifndef VT_IDLE_NS
#define VT_IDLE_NS UINT64_C(5000000000)
#endif

/* ── Time ────────────────────────────────────────────────────────────────── */

static uint64_t vt_now(void) {
    uint64_t ns;
    if (iron_sched_clock(false, &ns)) return ns;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* ── How an OS thread sleeps ─────────────────────────────────────────────── */

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t  cond;
    bool            token;
} OsPark;
#define OS_PARK_INIT { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, false }

static void os_lock(pthread_mutex_t *m)   { if (!sched_mutex_lock(m)) pthread_mutex_lock(m); }
static void os_unlock(pthread_mutex_t *m) { if (!sched_mutex_unlock(m)) pthread_mutex_unlock(m); }

/* False when the deadline came first; the token is then still to come. */
static bool os_park(OsPark *p, uint64_t deadline) {
    bool got = true;
    VT_QUIET_BEGIN();
    os_lock(&p->lock);
    while (!p->token) {
        SchedThread *self = iron_sched_on ? t_sched : NULL;
        if (self) {
            uint64_t due = SCHED_NO_DEADLINE;
            if (deadline != VT_NEVER)
                due = deadline > SCHED_MONO_START ? deadline - SCHED_MONO_START : 0;
            sched_waits(self, SCHED_ON_COND, &p->cond, due);
            pthread_mutex_unlock(&p->lock);
            sched_let_go(self, &p->lock);
            bool expired = sched_wait(self);
            sched_lock(self, &p->lock);
            if (expired && !p->token) { got = false; break; }
        } else if (deadline == VT_NEVER) {
            pthread_cond_wait(&p->cond, &p->lock);
        } else {
            struct timespec ts = { (time_t)(deadline / 1000000000u), (long)(deadline % 1000000000u) };
#ifdef IRON_COND_CLOCKWAIT
            int rc = pthread_cond_clockwait(&p->cond, &p->lock, CLOCK_MONOTONIC, &ts);
#else
#error "a wait on the monotonic clock is needed"
#endif
            if (rc == ETIMEDOUT && !p->token) { got = false; break; }
        }
    }
    if (got) p->token = false;
    os_unlock(&p->lock);
    VT_QUIET_END();
    return got;
}

static void os_wake(OsPark *p) {
    VT_QUIET_BEGIN();
    os_lock(&p->lock);
    p->token = true;
    sched_cond_signal(&p->cond, false);
    pthread_cond_signal(&p->cond);
    os_unlock(&p->lock);
    VT_QUIET_END();
}

/* ── Tasks, stacks and carriers ──────────────────────────────────────────── */

/* IronVt.token: how a wake-up and a task that is about to sleep meet. */
enum { VT_NONE, VT_TOKEN, VT_PARKED };
/* Why a task gave its carrier back. */
enum { VT_PARK, VT_YIELD, VT_ENDED };

typedef struct IronVt {
    void            *sp;
    struct IronVt   *next;          /* in a queue of ready tasks */
    _Atomic uint32_t token;
    int              leaves;
    struct Carrier  *carrier;       /* while it runs */
    IronTaskLocals  *locals;        /* at the top of its stack; NULL: not started */
    char            *map;
    size_t           map_size;
    void          *(*fn)(void *);
    void            *arg;
    uint64_t         id;
    uint64_t         ready_at;      /* vt_ticks, when it was woken */
    iron_thread_name_t name;
    /* Under a schedule only: what it waits for, and the other tasks. */
    const char      *why, *why_name;
    struct IronVt   *all_next, **all_prev;
#ifdef VT_TSAN
    void            *fiber;
#endif
#ifdef VT_ASAN
    void            *fake;
#endif
} IronVt;

typedef struct {
    iron_spin_t      lock;
    _Atomic uint32_t count;         /* written under `lock` */
    IronVt          *head, *tail;
} VtQueue;

typedef struct FreeStack { struct FreeStack *next; char *map; size_t map_size; } FreeStack;

typedef struct Carrier {
    _Alignas(IRON_CACHELINE) VtQueue ready;     /* tasks this carrier woke */
    _Alignas(IRON_CACHELINE) void *sp;          /* of its own stack, while a task runs */
    _Atomic(IronVt *) current;
    _Atomic uint64_t picks;
    clockid_t        clock;                     /* the processor time it has used */
    _Atomic bool     clock_known;
    int              tid;                       /* set before clock_known */
    bool             to_fd;                     /* its last task waits for a descriptor now */
    uint64_t         seen_picks, seen_time;     /* by the monitor */
    uint64_t         asleep_since;              /* (also) */
    int              asleep;                    /* (also) VT_NOT_RUN ... */
    _Atomic uintptr_t in_call;                  /* the IronBlockSite its task is in, 0: none; + 1: handed over */
    uint64_t         handed_at;                 /* vt_ticks */
    int              index;
    bool             searching;
    bool             idle;                      /* under s_idle_lock */
    struct Carrier  *next_idle;
    uint64_t         armed;                     /* the deadline it sleeps to */
    FreeStack       *stacks;
    int              nstacks;
    uint32_t         random;
    OsPark           park;
    iron_thread_t    thread;
    char            *signal_stack;
#ifdef VT_TSAN
    void            *fiber;
#endif
#ifdef VT_ASAN
    void            *fake;
    const void      *bottom;
    size_t           size;
#endif
} Carrier;

static _Thread_local Carrier *t_carrier;

static VtQueue s_new;           /* tasks not started yet, in the order of their spawn */
static VtQueue s_woken;         /* woken by a thread that is no carrier */

static iron_spin_t      s_carriers_lock = IRON_SPIN_INIT;
static _Atomic(Carrier *) s_carriers[VT_CARRIERS_MAX];
static _Atomic int      s_ncarriers;        /* slots in use or used once */
static int              s_carriers_base;    /* as many as processors */
static int              s_carriers_max;
static Carrier         *s_left;             /* ended, to be joined; linked by next_idle */
/* Joined, for the next ones. Another carrier may be about to look into the
 * queue of one that has ended, or to give back the lock it was woken with, so
 * its memory goes only when no carrier is left. */
static Carrier         *s_spare;
static iron_spin_t      s_idle_lock = IRON_SPIN_INIT;
static Carrier         *s_idle;             /* the last to go idle first */
static _Atomic int      s_nidle;
static _Atomic int      s_nsearching;
static _Atomic int      s_ncoming;          /* threads started that have not looked yet */
static _Atomic int      s_alive;            /* carriers that have started and not ended */
static _Atomic int      s_handed;           /* of these, in a call that is known to block */
static _Atomic int      s_found;            /* and in one the monitor found blocking at its last look */
static _Atomic bool     s_stopping;
static _Atomic uint64_t s_live;             /* tasks started and not gone yet */
static OsPark           s_stop_park = OS_PARK_INIT;
static _Atomic bool     s_stop_waits;
static _Atomic uint64_t s_ids;

static iron_spin_t      s_stacks_lock = IRON_SPIN_INIT;
static FreeStack       *s_stacks;
static int              s_nstacks;

static struct { _Atomic uint64_t started, parks, taken, handed; _Atomic int carriers; } s_stats;

/* The carrier under the caller, NULL on another thread. Not inlined: a task
 * may be on another one after its next wait (iron_task_locals.h). */
static __attribute__((noinline)) Carrier *carrier_here(void) {
    __asm__ volatile("");
    return t_carrier;
}

/* The caller as a task that may leave its carrier. NULL on an OS thread and
 * below a call of a C library. */
static inline IronVt *vt_here(void) {
    IronTaskLocals *l = iron_tl();
    return l->vt && l->foreign == 0 ? l->vt : NULL;
}

/* A task that was just woken is left to the carrier that woke it for some
 * microseconds: that one often waits next itself, and what the two share (a
 * channel, its lock) is in its cache. Nothing is lost when it goes on
 * instead: a carrier that looks for work keeps looking until the time is
 * over, and takes the task then. */
#define VT_HERS 50000

static bool left_long(const VtQueue *q) {
    const IronVt *v = q->head;      /* (under the lock of the queue) */
    return iron_sched_on || (v && vt_ticks() - v->ready_at > VT_HERS);
}

static void queue_push(VtQueue *q, IronVt *v) {
    v->next = NULL;
    vt_lock(&q->lock);
    if (q->tail) q->tail->next = v;
    else q->head = v;
    q->tail = v;
    atomic_store(&q->count, atomic_load_explicit(&q->count, memory_order_relaxed) + 1);
    vt_unlock(&q->lock);
}

static IronVt *queue_take(VtQueue *q, bool others) {
    if (atomic_load(&q->count) == 0) return NULL;
    vt_lock(&q->lock);
    IronVt *v = others && !left_long(q) ? NULL : q->head;
    if (v) {
        q->head = v->next;
        if (!q->head) q->tail = NULL;
        atomic_store(&q->count, atomic_load_explicit(&q->count, memory_order_relaxed) - 1);
    }
    vt_unlock(&q->lock);
    return v;
}
static IronVt *queue_pop(VtQueue *q) { return queue_take(q, false); }

/* ── The switch ──────────────────────────────────────────────────────────── */

__attribute__((noreturn, used)) static void vt_main(void *task);

static __attribute__((noinline, unused)) void *vt_carrier_mark(void) {
    __asm__ volatile("");
    return &t_carrier;
}

/* Back to the carrier. Returns when the task goes on, maybe on another one. */
static __attribute__((noinline)) void vt_leave(IronVt *v, int why) {
    Carrier *c = v->carrier;
    v->leaves = why;
#ifdef VT_ASAN
    __sanitizer_start_switch_fiber(why == VT_ENDED ? NULL : &v->fake, c->bottom, c->size);
#endif
#ifdef VT_TSAN
    __tsan_switch_to_fiber(c->fiber, VT_FIBER_NO_SYNC);
#endif
    vt_switch(&v->sp, c->sp);
    VT_TAKES(vt_carrier_mark());
#ifdef VT_ASAN
    __sanitizer_finish_switch_fiber(v->fake, &v->carrier->bottom, &v->carrier->size);
#endif
}

static void vt_main(void *task) {
    IronVt *v = task;
#ifdef VT_ASAN
    __sanitizer_finish_switch_fiber(NULL, &v->carrier->bottom, &v->carrier->size);
#endif
    VT_TAKES(v);
    VT_TAKES(vt_carrier_mark());
    v->fn(v->arg);
    iron_stack_thread_exit();
    IronTaskLocals *l = v->locals;
    for (uint32_t i = 0; i < l->nslots; i++) free(l->slots[i]);
    free(l->slots);
    vt_leave(v, VT_ENDED);
    __builtin_trap();
}

/* ── Stacks ──────────────────────────────────────────────────────────────── */

#define VT_LOCALS_SIZE ((sizeof(IronTaskLocals) + 63) & ~(size_t)63)
/* A stack used further down than this gives its pages back when its task ends. */
#define VT_KEEP        ((size_t)32 * 1024)
#ifdef VT_TSAN                      /* it forgets who used a stack when it is unmapped */
#define VT_KEEP_HERE   0
#define VT_KEEP_ALL    0
#else
#define VT_KEEP_HERE   16           /* stacks a carrier keeps */
#define VT_KEEP_ALL    512          /* and all of them together */
#endif

/* valgrind takes a jump of the stack pointer for a large frame unless it
 * knows the stacks. The request does nothing outside valgrind. */
static uint64_t vt_valgrind(uint64_t request, uint64_t a, uint64_t b) {
    volatile uint64_t args[6] = { request, a, b, 0, 0, 0 };
    uint64_t result = 0;
#if defined(__x86_64__)
    __asm__ volatile("rolq $3, %%rdi; rolq $13, %%rdi\n\t"
                     "rolq $61, %%rdi; rolq $51, %%rdi\n\t"
                     "xchgq %%rbx, %%rbx"
                     : "=d"(result) : "a"(&args[0]), "0"(result) : "cc", "memory");
#else
    register uint64_t x3 __asm__("x3") = 0;
    register volatile uint64_t *x4 __asm__("x4") = args;
    __asm__ volatile("ror x12, x12, #3\n\tror x12, x12, #13\n\t"
                     "ror x12, x12, #51\n\tror x12, x12, #61\n\t"
                     "orr x10, x10, x10"
                     : "+r"(x3) : "r"(x4) : "cc", "memory");
    result = x3;
#endif
    return result;
}

static size_t vt_page(void) {
    static _Atomic size_t page;
    size_t p = atomic_load_explicit(&page, memory_order_relaxed);
    if (!p) atomic_store_explicit(&page, p = (size_t)sysconf(_SC_PAGESIZE), memory_order_relaxed);
    return p;
}

static void stack_unmap(FreeStack *f) {
    char *map = f->map;
    munmap(map, f->map_size);
}

static FreeStack *stack_new(void) {
    size_t size = VT_GUARD + IRON_THREAD_STACK_SIZE + VT_LOCALS_SIZE;
    size = (size + vt_page() - 1) & ~(vt_page() - 1);
    char *map = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (map == MAP_FAILED) return NULL;
    if (mprotect(map + VT_GUARD, size - VT_GUARD, PROT_READ | PROT_WRITE) != 0) {
        int e = errno;
        munmap(map, size);
        errno = e;
        return NULL;
    }
    /* (as for the stacks of threads: iron_thread_disable_stack_huge_pages) */
    (void)madvise(map + VT_GUARD, size - VT_GUARD, MADV_NOHUGEPAGE);
    (void)vt_valgrind(0x1501 /* VG_USERREQ__STACK_REGISTER */, (uint64_t)(uintptr_t)(map + VT_GUARD),
                      (uint64_t)(uintptr_t)(map + size - 1));
    FreeStack *f = (FreeStack *)(void *)(map + size - VT_LOCALS_SIZE);
    f->map = map;
    f->map_size = size;
    return f;
}

static void stack_take(Carrier *c, IronVt *v) {
    FreeStack *f = c->stacks;
    if (f) {
        c->stacks = f->next;
        c->nstacks--;
    } else {
        vt_lock(&s_stacks_lock);
        f = s_stacks;
        if (f) {
            s_stacks = f->next;
            s_nstacks--;
        }
        vt_unlock(&s_stacks_lock);
        if (!f) f = stack_new();
        if (!f) iron_thread_start_failed("task", v->name.text[0] ? v->name.text : NULL, errno);
    }
    v->map = f->map;
    v->map_size = f->map_size;
    IronTaskLocals *l = (IronTaskLocals *)(void *)f;
    /* (The scopes' own list is zero again when a task has ended.) */
    memset(l, 0, offsetof(IronTaskLocals, stk) + offsetof(IronStackTLS, ids));
    ((IronStackTLS *)(void *)l->stk)->gen = IRON_STACK_GEN_INIT;
    l->vt = v;
    l->id = v->id;
    v->locals = l;

    v->sp = vt_first_frame(l, vt_main, v);
}

static void stack_give(Carrier *c, IronVt *v) {
    FreeStack *f = (FreeStack *)(void *)v->locals;
    char *map = v->map;
    size_t size = v->map_size;
    f->map = map;
    f->map_size = size;
    if (c->nstacks < VT_KEEP_HERE) {
        /* One deep task must not leave its pages with the stack. A page is
         * looked at, and now and then nobody looks: a frame may have left a
         * hole there. */
        uintptr_t keep = ((uintptr_t)f - VT_KEEP) & ~(uintptr_t)(vt_page() - 1);
        const uint64_t *w = (const uint64_t *)keep;
        static _Atomic int valgrind;    /* to it, what lies below a stack is not to be read */
        if (atomic_load_explicit(&valgrind, memory_order_relaxed) == 0)
            atomic_store_explicit(&valgrind, vt_valgrind(0x1001 /* VG_USERREQ__RUNNING_ON_VALGRIND */, 0, 0) ? 1 : 2,
                                  memory_order_relaxed);
        bool deep = atomic_load_explicit(&valgrind, memory_order_relaxed) == 1 || (++c->random & 63) == 0;
        for (size_t i = 0; !deep && i < vt_page() / sizeof(*w); i++) deep = w[i] != 0;
        if (deep) (void)madvise(map + VT_GUARD, keep + vt_page() - (uintptr_t)(map + VT_GUARD), MADV_DONTNEED);
        f->next = c->stacks;
        c->stacks = f;
        c->nstacks++;
        return;
    }
    uintptr_t top = (uintptr_t)f & ~(uintptr_t)(vt_page() - 1);
    (void)madvise(map + VT_GUARD, top - (uintptr_t)(map + VT_GUARD), MADV_DONTNEED);
    vt_lock(&s_stacks_lock);
    bool kept = s_nstacks < VT_KEEP_ALL;
    if (kept) {
        f->next = s_stacks;
        s_stacks = f;
        s_nstacks++;
    }
    vt_unlock(&s_stacks_lock);
    if (!kept) stack_unmap(f);
}

/* ── Deadlines of tasks ──────────────────────────────────────────────────── */

typedef struct Waiter {
    struct Waiter    *next;
    const void       *addr;         /* NULL: in no queue, only its deadline ends the wait */
    IronVt           *vt;           /* who waits: a task, */
    OsPark           *os;           /* or an OS thread */
    _Atomic uint32_t *count;        /* of a condition: its waiters */
    bool              queued;       /* under the lock of the queue */
    bool              expired;
} Waiter;

typedef struct { uint64_t deadline, order; Waiter *waiter; size_t at; bool waits; } VtTimer;

static iron_spin_t      s_timers_lock = IRON_SPIN_INIT;
static VtTimer        **s_timers;           /* a heap, the earliest first */
static size_t           s_ntimers, s_timers_cap;
static uint64_t         s_timers_order;
static _Atomic uint64_t s_due = VT_NEVER;   /* the earliest deadline */
static _Atomic uint64_t s_armed = VT_NEVER; /* the earliest an idle carrier sleeps to */

static bool lot_remove(Waiter *w);
static void vt_enrol(IronVt *v);
static void vt_strike(IronVt *v);
static void vt_ready(IronVt *v);
static void vt_wake(IronVt *v);

static bool timer_before(const VtTimer *a, const VtTimer *b) {
    return a->deadline != b->deadline ? a->deadline < b->deadline : a->order < b->order;
}
static void timer_put(size_t i, VtTimer *t) { s_timers[i] = t; t->at = i; }
static void timer_up(size_t i, VtTimer *t) {
    while (i > 0 && timer_before(t, s_timers[(i - 1) / 2])) {
        timer_put(i, s_timers[(i - 1) / 2]);
        i = (i - 1) / 2;
    }
    timer_put(i, t);
}
static void timer_down(size_t i, VtTimer *t) {
    for (;;) {
        size_t k = 2 * i + 1;
        if (k >= s_ntimers) break;
        if (k + 1 < s_ntimers && timer_before(s_timers[k + 1], s_timers[k])) k++;
        if (!timer_before(s_timers[k], t)) break;
        timer_put(i, s_timers[k]);
        i = k;
    }
    timer_put(i, t);
}
static void timer_out(VtTimer *t) {
    size_t i = t->at;
    VtTimer *last = s_timers[--s_ntimers];
    t->waits = false;
    if (last != t) {
        if (i > 0 && timer_before(last, s_timers[(i - 1) / 2])) timer_up(i, last);
        else timer_down(i, last);
    }
    atomic_store(&s_due, s_ntimers ? s_timers[0]->deadline : VT_NEVER);
}

static void timer_add(VtTimer *t, Waiter *w, uint64_t deadline) {
    t->deadline = deadline;
    t->waiter = w;
    t->waits = true;
    vt_lock(&s_timers_lock);
    if (s_ntimers == s_timers_cap) {
        size_t cap = s_timers_cap ? s_timers_cap * 2 : 64;
        VT_QUIET_BEGIN();
        VtTimer **more = realloc(s_timers, cap * sizeof(*more));
        VT_QUIET_END();
        if (!more) iron_oom_abort("a task's deadline");
        s_timers = more;
        s_timers_cap = cap;
    }
    t->order = ++s_timers_order;
    timer_up(s_ntimers++, t);
    atomic_store(&s_due, s_timers[0]->deadline);
    vt_unlock(&s_timers_lock);
}

/* When this returns nobody looks at `t` any more: a deadline that is being
 * acted on holds the lock until it is done. */
static void timer_remove(VtTimer *t) {
    vt_lock(&s_timers_lock);
    if (t->waits) timer_out(t);
    vt_unlock(&s_timers_lock);
}

/* Wakes the tasks whose time has come. */
static void timers_run(void) {
    if (atomic_load(&s_due) == VT_NEVER) return;
    uint64_t now = vt_now();
    if (atomic_load(&s_due) > now) return;
    IronVt *first = NULL, **last = &first;
    vt_lock(&s_timers_lock);
    while (s_ntimers && s_timers[0]->deadline <= now) {
        VtTimer *t = s_timers[0];
        timer_out(t);
        Waiter *w = t->waiter;
        /* (a wake-up that took it out of its queue first has ended the wait) */
        if (w->addr && !lot_remove(w)) continue;
        w->expired = true;
        IronVt *v = w->vt;
        /* The task looks at `t` again only after it took the lock held here. */
        if (atomic_exchange(&v->token, VT_TOKEN) == VT_PARKED) {
            atomic_store(&v->token, VT_NONE);
            v->next = NULL;
            *last = v;
            last = &v->next;
        }
    }
    vt_unlock(&s_timers_lock);
    while (first) {
        IronVt *v = first;
        first = v->next;
        vt_ready(v);
    }
}

/* ── Carriers: work, sleep, more of them ─────────────────────────────────── */

static void carrier_start(bool searching);

static bool work_visible(void) {
    if (atomic_load(&s_new.count) || atomic_load(&s_woken.count)) return true;
    int n = atomic_load(&s_ncarriers);
    for (int i = 0; i < n; i++) {
        Carrier *c = atomic_load(&s_carriers[i]);
        if (c && atomic_load(&c->ready.count)) return true;
    }
    return false;
}

/* The monitor (below) sleeps while a carrier is idle. */
static OsPark        s_monitor_park = OS_PARK_INIT;
static _Atomic bool  s_monitor_sleeps;
static bool          s_monitor_on;
static iron_thread_t s_monitor;

static void monitor_wake(void) {
    if (atomic_load(&s_monitor_sleeps) && atomic_exchange(&s_monitor_sleeps, false))
        os_wake(&s_monitor_park);
}

/* Under s_idle_lock. */
static void idle_take(Carrier *c) {
    Carrier **p = &s_idle;
    while (*p != c) p = &(*p)->next_idle;
    *p = c->next_idle;
    c->idle = false;
    if (atomic_fetch_sub(&s_nidle, 1) == 1) monitor_wake();
}

#include "iron_tasks_fds.h"

/* Are there fewer carriers that do not block than processors? */
static bool carriers_short(void) {
    int alive = atomic_load(&s_alive);
    return alive < s_carriers_max && alive - atomic_load(&s_handed) - atomic_load(&s_found) < s_carriers_base;
}

/* There is something to do: an idle carrier is woken for it, or one more
 * is started, unless one is on its way to look already. That one looks at
 * every queue again after it has said that it stops looking, so it finds
 * what was put there before this read. */
static void carrier_wanted(void) {
    atomic_thread_fence(memory_order_seq_cst);
    iron_sched_point();
    if (atomic_load(&s_nsearching) != 0) {
        /* While there are fewer carriers than processors, the tasks that are
         * new do not wait until one thread after the other has come up: that
         * takes milliseconds each when the machine is busy. */
        if (atomic_load(&s_nidle) == 0 && carriers_short() &&
            (int64_t)atomic_load(&s_new.count) > atomic_load(&s_ncoming)) carrier_start(false);
        return;
    }
    if (atomic_load(&s_nidle) == 0 && !carriers_short()) return;
again:;
    int none = 0;
    if (!atomic_compare_exchange_strong(&s_nsearching, &none, 1)) return;
    vt_lock(&s_idle_lock);
    Carrier *c = s_idle;
    bool ring = false;
    if (c) {
        idle_take(c);
        c->searching = true;
    } else if (atomic_load(&s_watching) > 0) {
        atomic_fetch_sub(&s_watching, 1);
        s_rung++;
        ring = true;
        if (atomic_fetch_sub(&s_nidle, 1) == 1) monitor_wake();
    }
    vt_unlock(&s_idle_lock);
    if (c) os_wake(&c->park);
    else if (ring) fds_ring();
    else if (carriers_short()) carrier_start(true);
    else {
        /* Somebody else may have left it to this look, which finds nobody. */
        atomic_fetch_sub(&s_nsearching, 1);
        if (atomic_load(&s_nidle) > 0 && work_visible()) goto again;
    }
}

static void vt_ready(IronVt *v) {
    Carrier *c = carrier_here();
    v->ready_at = vt_ticks();
    queue_push(c ? &c->ready : &s_woken, v);
    carrier_wanted();
}

static void vt_wake(IronVt *v) {
    iron_sched_point();
    if (atomic_exchange(&v->token, VT_TOKEN) != VT_PARKED) return;
    /* (else the task found the token, may have ended, and is not looked at) */
    atomic_store(&v->token, VT_NONE);
    vt_ready(v);
}

static void vt_park(IronVt *v) {
    iron_sched_point();
    uint32_t token = VT_TOKEN;
    if (atomic_compare_exchange_strong(&v->token, &token, VT_NONE)) return;
    vt_leave(v, VT_PARK);
}

/* A call that is known to block, by a task that keeps its carrier for it:
 * somebody else takes over what the carrier would do next. With nobody idle
 * one more is started, also when nothing is ready: it is the one that sleeps
 * to the next deadline and wakes for descriptors.
 *
 * `credit` is how many short calls it takes until the place counts as one
 * that does not block again. A place becomes known by being found asleep
 * (carriers_look), so a call that never holds anybody up costs a load. */
#define VT_CREDIT 8
#define VT_SHORT  50000         /* ticks: about what the hand-over costs */

void iron_block_begin(IronTaskLocals *l, IronBlockSite *site) {
    Carrier *c = carrier_here();
    if (!c || atomic_load(&s_stopping)) return;
    VT_QUIET_BEGIN();
    c->handed_at = vt_ticks();
    atomic_fetch_add_explicit(&s_stats.handed, 1, memory_order_relaxed);
    atomic_store_explicit(l->in_call, (uintptr_t)site + 1, memory_order_relaxed);
    atomic_fetch_add(&s_handed, 1);
    if (work_visible()) carrier_wanted();
    else if (atomic_load(&s_nidle) == 0 && atomic_load(&s_ncoming) == 0 && carriers_short()) carrier_start(false);
    VT_QUIET_END();
}

void iron_block_end(IronBlockSite *site) {
    Carrier *c = carrier_here();
    if (!c) return;
    atomic_fetch_sub(&s_handed, 1);
    if (iron_sched_on) return;      /* (a schedule does not depend on the clock) */
    if (vt_ticks() - c->handed_at >= VT_SHORT) atomic_store_explicit(&site->credit, VT_CREDIT, memory_order_relaxed);
    else atomic_fetch_sub_explicit(&site->credit, 1, memory_order_relaxed);
}

static uint32_t carrier_random(Carrier *c) {
    if (iron_sched_on) return (uint32_t)sched_random();
    c->random ^= c->random << 13;
    c->random ^= c->random >> 17;
    c->random ^= c->random << 5;
    return c->random;
}

/* The oldest task another carrier has not come to. */
static IronVt *carrier_take(Carrier *c) {
    int n = atomic_load(&s_ncarriers);
    int from = (int)(carrier_random(c) % (uint32_t)n);
    for (int i = 0; i < n; i++) {
        Carrier *o = atomic_load(&s_carriers[(from + i) % n]);
        IronVt *v = o && o != c ? queue_take(&o->ready, true) : NULL;
        if (v) {
            atomic_fetch_add_explicit(&s_stats.taken, 1, memory_order_relaxed);
            return v;
        }
    }
    return NULL;
}

static IronVt *carrier_pick(Carrier *c) {
    timers_run();
    if (atomic_load_explicit(&c->picks, memory_order_relaxed) % 61 == 60) fds_look(false);
    uint64_t round = atomic_load_explicit(&c->picks, memory_order_relaxed);
    /* Tasks that go on waking each other do not hold up new ones for ever.
     * Under a schedule the seed says who is asked first. */
    unsigned first = iron_sched_on ? sched_below(4) : round % 61 == 60 ? 2 : 0;
    IronVt *v = NULL;
    for (unsigned i = 0; i < 4 && !v; i++) {
        switch ((first + i) % 4) {
        case 0:
            v = queue_pop(&c->ready);
            if (v) break;
            fds_look(false);
            v = queue_pop(&c->ready);
            break;
        case 1: v = queue_pop(&s_woken); break;
        case 2: v = queue_pop(&s_new); break;
        case 3: v = carrier_take(c); break;
        }
    }
    if (v) atomic_store_explicit(&c->picks, round + 1, memory_order_relaxed);
    return v;
}

/* Runs `v` until it leaves. On the carrier's own stack. */
static void carrier_run(Carrier *c, IronVt *v) {
    for (;;) {
        if (!v->locals) stack_take(c, v);
        v->carrier = c;
        v->locals->in_call = &c->in_call;
        atomic_store_explicit(&c->current, v, memory_order_relaxed);
#ifdef VT_TSAN
        if (!v->fiber) v->fiber = __tsan_create_fiber(0);
        __tsan_switch_to_fiber(v->fiber, VT_FIBER_NO_SYNC);
#endif
#ifdef VT_ASAN
        __sanitizer_start_switch_fiber(&c->fake, v->map + VT_GUARD, (size_t)((char *)v->locals - (v->map + VT_GUARD)));
#endif
        iron_tl_delta = (intptr_t)((uintptr_t)v->locals - (uintptr_t)&iron_tl_own);
        __asm__ volatile("" : : : "memory");
        vt_switch(&c->sp, v->sp);
        __asm__ volatile("" : : : "memory");
        iron_tl_delta = 0;
#ifdef VT_ASAN
        __sanitizer_finish_switch_fiber(c->fake, NULL, NULL);
#endif
        atomic_store_explicit(&c->current, NULL, memory_order_relaxed);
        if (v->leaves == VT_PARK) {
            iron_sched_point();
            uint32_t none = VT_NONE;
            atomic_fetch_add_explicit(&s_stats.parks, 1, memory_order_relaxed);
            /* From here on it may run elsewhere. */
            if (atomic_compare_exchange_strong(&v->token, &none, VT_PARKED)) return;
            atomic_store(&v->token, VT_NONE);   /* woken before it had left */
            continue;
        }
        if (v->leaves == VT_YIELD) {
            v->ready_at = vt_ticks();
            queue_push(&c->ready, v);
            return;
        }
#ifdef VT_TSAN
        __tsan_destroy_fiber(v->fiber);
#endif
        stack_give(c, v);
        vt_strike(v);
        free(v);
        if (atomic_fetch_sub(&s_live, 1) == 1 && atomic_load(&s_stop_waits)) os_wake(&s_stop_park);
        return;
    }
}

/* No watcher any more. True: carrier_wanted has given it something to do. */
static bool watcher_leave(Carrier *c) {
    vt_lock(&s_idle_lock);
    bool given = s_rung > 0;
    if (given) {
        s_rung--;
        c->searching = true;
    } else {
        atomic_fetch_sub(&s_watching, 1);
        if (atomic_fetch_sub(&s_nidle, 1) == 1) monitor_wake();
    }
    vt_unlock(&s_idle_lock);
    if (!atomic_load(&s_stopping)) watcher_wanted();
    return given;
}

/* Sleeps as a watcher. False: until the end of `until`. */
static bool carrier_watch(Carrier *c, uint64_t until) {
    struct epoll_event evs[FD_BATCH];
    for (;;) {
        int n = fds_sleep(evs, until);
        bool told = false;
        for (int i = 0; i < n; i++) told |= evs[i].data.u64 != FD_BELL;
        bool late = until != VT_NEVER && vt_now() >= until;
        vt_lock(&s_idle_lock);
        bool rung = s_rung > 0;
        vt_unlock(&s_idle_lock);
        if (!told && !rung && !late && !atomic_load(&s_stopping)) continue;
        if (!watcher_leave(c) && told) {
            /* It looks for work itself, so nobody else is woken for the
             * first task: the last to look wakes others for the rest. */
            c->searching = true;
            atomic_fetch_add(&s_nsearching, 1);
        }
        if (n > 0) fds_told(evs, n);
        return told || rung || !late;
    }
}

/* Sleeps until there is something to do. False: the carrier ends. */
static bool carrier_sleep(Carrier *c) {
    bool extra = c->index >= s_carriers_base, looked = c->searching;
    c->searching = false;           /* (from here on who wakes it writes that) */
    vt_lock(&s_idle_lock);
    bool watch = atomic_load(&s_fd_waits) > 0 && atomic_load(&s_watching) < FD_WATCHERS;
    if (watch) {
        atomic_fetch_add(&s_watching, 1);
    } else {
        c->idle = true;
        c->next_idle = s_idle;
        s_idle = c;
    }
    atomic_fetch_add(&s_nidle, 1);
    vt_unlock(&s_idle_lock);
    if (looked) atomic_fetch_sub(&s_nsearching, 1);
    atomic_thread_fence(memory_order_seq_cst);
    iron_sched_point();

    /* One idle carrier sleeps to the next deadline of a task. */
    uint64_t due = atomic_load(&s_due), armed = atomic_load(&s_armed);
    c->armed = VT_NEVER;
    while (due < armed && c->armed == VT_NEVER)
        if (atomic_compare_exchange_weak(&s_armed, &armed, due)) c->armed = due;
    uint64_t until = c->armed;
    bool may_end = false;
    if (extra && until == VT_NEVER) {
        until = vt_now() + VT_IDLE_NS;
        may_end = true;
    }
    bool ends = false, woken = false;
    if (!work_visible() && !atomic_load(&s_stopping) && atomic_load(&s_due) >= atomic_load(&s_armed)) {
        if (watch) {
            ends = !carrier_watch(c, until) && may_end;
        } else {
            iron_sched_why("work", NULL);
            woken = os_park(&c->park, until);
            ends = !woken && may_end;
        }
    } else if (watch) {
        (void)watcher_leave(c);
    }
    if (!watch && !woken) {
        vt_lock(&s_idle_lock);
        bool taken = !c->idle;      /* somebody woke it meanwhile: the token comes */
        if (!taken) idle_take(c);
        vt_unlock(&s_idle_lock);
        if (taken) {
            os_park(&c->park, VT_NEVER);
            ends = false;
        }
    }
    if (c->armed != VT_NEVER) {
        uint64_t mine = c->armed;
        (void)atomic_compare_exchange_strong(&s_armed, &mine, VT_NEVER);
    }
    if (atomic_load(&s_stopping)) return work_visible();
    return !ends;
}

static void carrier_signals(Carrier *c);

static void *carrier_main(void *arg) {
    Carrier *c = arg;
    t_carrier = c;
    VT_GIVES(&t_carrier);           /* the thread-locals of this thread are there */
    VT_QUIET_BEGIN();
    iron_thread_set_name("iron carrier");
    c->thread = iron_thread_self();
    carrier_signals(c);
    c->tid = (int)syscall(SYS_gettid);
    if (pthread_getcpuclockid(pthread_self(), &c->clock) == 0) atomic_store(&c->clock_known, true);
#ifdef VT_TSAN
    c->fiber = __tsan_get_current_fiber();
#endif
    atomic_fetch_sub(&s_ncoming, 1);
    for (;;) {
        IronVt *v = carrier_pick(c);
        if (!v) {
            /* A wake-up is often followed by the next: look for a moment
             * before the system is asked to sleep, a few carriers at most.
             * What a descriptor reports comes from outside, and is waited
             * for asleep. */
            if (!c->searching && 2 * (atomic_load(&s_nsearching) + 1) <= s_carriers_base) {
                c->searching = true;
                atomic_fetch_add(&s_nsearching, 1);
            }
            int rounds = c->searching && !iron_sched_on && !c->to_fd ? 40 : 0;
            for (int i = 0; i < rounds && !v; i++) {
                for (int k = 0; k < 16; k++) vt_pause();
                if (!work_visible()) {
                    fds_look(false);
                    if (!work_visible()) continue;
                }
                v = carrier_pick(c);
                i = 0;      /* (left to its carrier for the moment) */
            }
        }
        if (!v) {
            if (!carrier_sleep(c)) break;
            continue;
        }
        if (c->searching) {
            c->searching = false;
            /* The last one that looked has found something: there may be more. */
            if (atomic_fetch_sub(&s_nsearching, 1) == 1 && work_visible()) carrier_wanted();
        }
        /* Nobody sleeps to the next deadline, and this one is busy now. */
        if (atomic_load(&s_due) < atomic_load(&s_armed) && atomic_load(&s_nidle) > 0) carrier_wanted();
        c->to_fd = false;
        carrier_run(c, v);
    }
    atomic_fetch_sub(&s_alive, 1);
    while (c->stacks) {
        FreeStack *f = c->stacks;
        c->stacks = f->next;
        stack_unmap(f);
    }
    /* In one step: the end of the program waits until all places are empty
     * and nobody is left to be joined, and must not look in between. */
    vt_lock(&s_carriers_lock);
    c->next_idle = s_left;
    s_left = c;
    atomic_store(&s_carriers[c->index], NULL);
    vt_unlock(&s_carriers_lock);
    VT_QUIET_END();
    return NULL;
}

/* The carriers that have ended. */
static void carriers_join(void) {
    for (;;) {
        vt_lock(&s_carriers_lock);
        Carrier *c = s_left;
        if (c) s_left = c->next_idle;
        vt_unlock(&s_carriers_lock);
        if (!c) return;
        iron_thread_join(c->thread);
        if (c->signal_stack) munmap(c->signal_stack, 65536);
        c->signal_stack = NULL;
        vt_lock(&s_carriers_lock);
        c->next_idle = s_spare;
        s_spare = c;
        vt_unlock(&s_carriers_lock);
    }
}

/* A carrier that has not run. What others may still touch stays as it is:
 * the queue, which is empty, and the park, which has no token. */
static Carrier *carrier_new(void) {
    vt_lock(&s_carriers_lock);
    Carrier *c = s_spare;
    if (c) s_spare = c->next_idle;
    vt_unlock(&s_carriers_lock);
    if (!c) {
        c = iron_mem_alloc_aligned(sizeof(*c), IRON_CACHELINE);
        if (!c) iron_oom_abort("a carrier of tasks");
        memset(c, 0, sizeof(*c));
        c->park = (OsPark)OS_PARK_INIT;
    }
    atomic_store(&c->clock_known, false);
    c->seen_picks = c->seen_time = 0;
    atomic_store(&c->picks, 0);
    c->next_idle = NULL;
    c->idle = false;
    return c;
}

static void carrier_start(bool searching) {
    VT_QUIET_BEGIN();
    Carrier *c = carrier_new();
    c->searching = searching;
    c->index = -1;
    vt_lock(&s_carriers_lock);
    int n = atomic_load(&s_ncarriers);
    for (int i = 0; i < n && c->index < 0; i++)
        if (!atomic_load(&s_carriers[i])) c->index = i;
    if (c->index < 0 && n < s_carriers_max) {
        c->index = n;
        atomic_store(&s_ncarriers, n + 1);
        atomic_store(&s_stats.carriers, n + 1);
    }
    if (c->index >= 0) {
        c->random = 0x9E3779B9u * (uint32_t)(c->index + 1);
        atomic_store(&s_carriers[c->index], c);
    }
    vt_unlock(&s_carriers_lock);
    atomic_fetch_add(&s_ncoming, 1);
    atomic_fetch_add(&s_alive, 1);
    /* A carrier that has started may end, be joined and be started again
     * before this call is back, so it is not touched here any more. */
    iron_thread_t started;
    int rc = c->index < 0 ? EAGAIN : iron_thread_create(&started, carrier_main, c);
    if (rc == 0) {
        VT_QUIET_END();
        return;
    }
    atomic_fetch_sub(&s_ncoming, 1);
    atomic_fetch_sub(&s_alive, 1);
    if (c->index >= 0) atomic_store(&s_carriers[c->index], NULL);
    if (c->index == 0) iron_thread_start_failed("carrier of tasks", NULL, rc);
    vt_lock(&s_carriers_lock);
    c->next_idle = s_spare;
    s_spare = c;
    vt_unlock(&s_carriers_lock);
    VT_QUIET_END();
    if (searching) atomic_fetch_sub(&s_nsearching, 1);
}

/* ── The monitor ─────────────────────────────────────────────────────────────
 * A task that is inside a C call that blocks, or that computes for long,
 * keeps its carrier. With an OS thread for each task that held up nobody.
 * So while tasks are ready and no carrier is idle, the monitor looks at
 * the carriers: for each one that is in the same task as at the last look
 * and has used no processor time since, one more is started; and when none
 * has taken a task at all, some more are, for those that compute. Carriers
 * beyond the number of processors end when they have been idle for a while. */
#define VT_LOOK_NS  UINT64_C(10000000)
#define VT_LONG_NS  UINT64_C(100000000)     /* so long nobody waits for a lock of malloc */
#define VT_AGAIN_NS UINT64_C(1000000)       /* the first look, and while C code runs */

/* The start of a file of /proc about the thread of `c`. */
static bool carrier_file(const Carrier *c, const char *name, char *text, size_t size) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/task/%d/%s", c->tid, name);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, text, size - 1);
    close(fd);
    text[n > 0 ? n : 0] = 0;
    return n > 0;
}

/* What a thread does that has used no processor time for a moment. */
enum {
    VT_NOT_RUN,         /* it was not given any: another carrier would wait with it */
    VT_FOR_A_LOCK,      /* it may wait for a lock of malloc or of the kernel, whose
                         * owner was not given any: another would want it too */
    VT_IN_A_CALL        /* it is asleep in a system call */
};
static int carrier_asleep(const Carrier *c) {
    if (iron_sched_on || !atomic_load(&c->clock_known)) return VT_IN_A_CALL;
    /* Not run since it was seen asleep in a call: it still is. */
    if (c->asleep == VT_IN_A_CALL) return VT_IN_A_CALL;
    char text[256];
    if (!carrier_file(c, "stat", text, sizeof(text))) return VT_FOR_A_LOCK;
    const char *end = strrchr(text, ')');       /* (after the name) */
    char state = end && end[1] == ' ' ? end[2] : '?';
    if (state == 'R') return VT_NOT_RUN;
    /* What a C library waits for is its own matter. */
    if (atomic_load_explicit(&c->in_call, memory_order_relaxed)) return VT_IN_A_CALL;
    if (state != 'S' || !carrier_file(c, "syscall", text, sizeof(text))) return VT_FOR_A_LOCK;
    char *after;
    long call = strtol(text, &after, 10);
    return after != text && call != SYS_futex ? VT_IN_A_CALL : VT_FOR_A_LOCK;
}

/* How many carriers block. *picks: the tasks all of them have taken. *ran:
 * did those that are in a task and do not block have a processor for at least
 * half of the time since the last look? *calls: is any in C code? */
static int carriers_look(uint64_t *picks, bool *ran, bool *calls) {
    static uint64_t looked;             /* (only the monitor looks) */
    uint64_t now = vt_now(), time = now - looked, had = 0, wished = 0;
    looked = now;
    int blocked = 0, locked = 0, handed = 0, n = atomic_load(&s_ncarriers);
    *picks = 0;
    *calls = false;
    for (int i = 0; i < n; i++) {
        Carrier *c = atomic_load(&s_carriers[i]);
        if (!c) continue;
        uint64_t p = atomic_load_explicit(&c->picks, memory_order_relaxed), used = 0;
        bool in_task = atomic_load_explicit(&c->current, memory_order_relaxed) != NULL;
        struct timespec ts;
        /* (a schedule does not depend on how fast the machine is) */
        if (!iron_sched_on && atomic_load(&c->clock_known) && clock_gettime(c->clock, &ts) == 0)
            used = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
        *calls |= in_task && atomic_load_explicit(&c->in_call, memory_order_relaxed) != 0;
        int asleep = in_task && p == c->seen_picks && used == c->seen_time ? carrier_asleep(c) : VT_NOT_RUN;
        c->asleep = asleep;
        if (asleep == VT_NOT_RUN) {
            c->asleep_since = now;
            if (in_task && used >= c->seen_time) {
                had += used - c->seen_time;
                wished += time;
            }
        } else if (asleep == VT_IN_A_CALL || now - c->asleep_since >= VT_LONG_NS) {
            blocked++;
        } else if (now - c->asleep_since >= VT_LOOK_NS) {
            locked++;
        }
        if (asleep == VT_IN_A_CALL) {
            uintptr_t at = atomic_load_explicit(&c->in_call, memory_order_relaxed);
            IronBlockSite *site = (IronBlockSite *)(at & ~(uintptr_t)1);
            if (site) atomic_store_explicit(&site->credit, VT_CREDIT, memory_order_relaxed);
            handed += at & 1;
        }
        c->seen_picks = p;
        c->seen_time = used;
        *picks += p;
    }
    atomic_store(&s_found, blocked > handed ? blocked - handed : 0);
    *ran = iron_sched_on || had >= wished / 2;
    /* Not all of them: carriers that wait for the same lock would bring more
     * carriers that wait for it, and so on. */
    return blocked + (locked < s_carriers_base ? locked : s_carriers_base);
}

static int carriers_count(void) {
    int count = 0, n = atomic_load(&s_ncarriers);
    for (int i = 0; i < n; i++) count += atomic_load(&s_carriers[i]) != NULL;
    return count;
}

static void *monitor_main(void *arg) {
    (void)arg;
    iron_thread_set_name("iron monitor");
    uint64_t seen = 0, pause = VT_AGAIN_NS;
    int more = 1;
    uint64_t stuck_since = vt_now(), held_since = stuck_since, added_at = 0;
    bool told = false, ran, calls;
    while (!atomic_load(&s_stopping)) {
        if (atomic_load(&s_nidle) > 0) {
            atomic_store(&s_monitor_sleeps, true);
            iron_sched_point();
            if (atomic_load(&s_nidle) > 0 && !atomic_load(&s_stopping)) {
                iron_sched_why("work", NULL);
                os_park(&s_monitor_park, VT_NEVER);
            } else if (!atomic_exchange(&s_monitor_sleeps, false)) {
                os_park(&s_monitor_park, VT_NEVER);     /* (woken meanwhile: the token comes) */
            }
            more = 1;
            atomic_store(&s_found, 0);
            (void)carriers_look(&seen, &ran, &calls);
            stuck_since = held_since = vt_now();
            pause = VT_AGAIN_NS;
            continue;
        }
        iron_sched_why("work", NULL);
        (void)os_park(&s_monitor_park, vt_now() + pause);
        uint64_t picks;
        int blocked = carriers_look(&picks, &ran, &calls);
        if (atomic_load(&s_nidle) == 0) fds_look(true);
        bool held = atomic_load(&s_nidle) == 0 && (work_visible() || atomic_load(&s_due) <= vt_now());
        bool stuck = picks == seen;
        seen = picks;
        int count = carriers_count();
        /* The early looks are for calls that block. Where nothing does, tasks
         * that pass values to each other quickly are better off on the few
         * carriers they have than on as many as there are processors. */
        uint64_t now = vt_now();
        if (!held) held_since = now;
        int wanted = held && (blocked > 0 || now - held_since >= VT_LOOK_NS) ? s_carriers_base - (count - blocked) : 0;
        /* A millisecond in one task is no sign of a long one, ten are. But on a
         * machine that has too much to do not when the carriers were not run:
         * one more would wait with them. Ready tasks do not wait for ever
         * there either: with a thread each they had their turn. */
        if (!held || !stuck) stuck_since = now;
        if (!stuck) more = 1;
        uint64_t stuck_for = now - (stuck_since > added_at ? stuck_since : added_at);
        if (held && ((stuck_for >= VT_LOOK_NS && ran && count < 2 * s_carriers_base) || stuck_for >= VT_LONG_NS)) {
            if (wanted < more) wanted = more;
            if (more < 64) more *= 2;
            added_at = now;
        }
        /* While tasks wait, a call that has begun may be one that blocks, and
         * so may the calls of those that start. */
        pause = held && (blocked > 0 || calls) ? VT_AGAIN_NS : 2 * pause < VT_LOOK_NS ? 2 * pause : VT_LOOK_NS;
        if (wanted <= 0) continue;
        carriers_join();
        if (count >= s_carriers_max && !told) {
            told = true;
            fprintf(stderr, "iron: warning: %d threads are held by tasks that block in a C call or compute, "
                    "and other tasks wait (IRON_CARRIERS_MAX sets the limit)\n", s_carriers_max);
        }
        for (int i = 0; i < wanted && count + i < s_carriers_max; i++) carrier_start(false);
    }
    return NULL;
}

/* ── A stack that is used up ─────────────────────────────────────────────── */

static struct sigaction s_segv_before;

static void segv_write(const char *s) {
    ssize_t n = write(2, s, strlen(s));
    (void)n;
}

static void segv_handler(int sig, siginfo_t *info, void *context) {
    (void)context;
    const IronTaskLocals *l = iron_tl();
    const IronVt *v = l->vt;
    uintptr_t at = (uintptr_t)info->si_addr;
    if (v && at - (uintptr_t)v->map < VT_GUARD) {
        segv_write("iron: panic: the task '");
        segv_write(v->name.text);
        segv_write("' has used up its stack (a recursion without an end?)\n");
    }
    /* The same access again, and the end of the program as without this. */
    sigaction(sig, &s_segv_before, NULL);
}

static void carrier_signals(Carrier *c) {
#if !defined(VT_TSAN) && !defined(VT_ASAN)
    static _Atomic int state;       /* 0: not looked, 1: ours, 2: the program's own */
    if (atomic_load(&state) == 0) {
        static iron_spin_t once = IRON_SPIN_INIT;
        vt_lock(&once);
        if (atomic_load(&state) == 0) {
            struct sigaction now;
            bool ours = sigaction(SIGSEGV, NULL, &now) == 0 && now.sa_handler == SIG_DFL;
            if (ours) {
                s_segv_before = now;
                struct sigaction sa;
                memset(&sa, 0, sizeof(sa));
                sa.sa_sigaction = segv_handler;
                sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
                sigemptyset(&sa.sa_mask);
                ours = sigaction(SIGSEGV, &sa, NULL) == 0;
            }
            atomic_store(&state, ours ? 1 : 2);
        }
        vt_unlock(&once);
    }
    if (atomic_load(&state) != 1) return;
    char *at = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (at == MAP_FAILED) return;
    c->signal_stack = at;
    stack_t st;
    memset(&st, 0, sizeof(st));
    st.ss_sp = at;
    st.ss_size = 65536;
    (void)sigaltstack(&st, NULL);
#else
    (void)c;
    (void)segv_handler;
#endif
}

/* ── Starting and stopping ───────────────────────────────────────────────── */

static int vt_setting(const char *name, int low, int high, int otherwise) {
    const char *text = getenv(name);
    if (!text || !*text) return otherwise;
    char *end = NULL;
    long n = strtol(text, &end, 10);
    return end && *end == 0 && n >= low && n <= high ? (int)n : otherwise;
}

static void vt_print_stats(void) {
    fprintf(stderr, "iron: tasks are virtual threads: %llu started, %llu waits, %llu taken from another carrier, "
            "%llu calls handed over, up to %d carriers for %d processors\n",
            (unsigned long long)atomic_load(&s_stats.started), (unsigned long long)atomic_load(&s_stats.parks),
            (unsigned long long)atomic_load(&s_stats.taken), (unsigned long long)atomic_load(&s_stats.handed),
            atomic_load(&s_stats.carriers), s_carriers_base);
}

static void vt_first_start(void) {
    static iron_spin_t lock = IRON_SPIN_INIT;
    static _Atomic bool ready;
    if (atomic_load_explicit(&ready, memory_order_acquire)) return;
    vt_lock(&lock);
    if (!atomic_load(&ready)) {
        int cpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
#ifdef CPU_COUNT
        cpu_set_t set;
        if (sched_getaffinity(0, sizeof(set), &set) == 0) cpus = CPU_COUNT(&set);
#endif
        if (cpus < 1) cpus = 1;
        /* The same schedule on every machine. */
        if (iron_sched_on) cpus = 1 + (int)(s_sched_seed % 4);
        s_carriers_max = vt_setting("IRON_CARRIERS_MAX", 1, VT_CARRIERS_MAX, VT_CARRIERS_MAX);
        s_carriers_base = vt_setting("IRON_CARRIERS", 1, s_carriers_max, cpus < s_carriers_max ? cpus : s_carriers_max);
        const char *stats = getenv("IRON_TASKS_STATS");
        if (stats && strcmp(stats, "1") == 0) atexit(vt_print_stats);
        atomic_store_explicit(&ready, true, memory_order_release);
    }
    vt_unlock(&lock);
}

static void monitor_start(void) {
    if (__atomic_load_n(&s_monitor_on, __ATOMIC_ACQUIRE)) return;
    static iron_spin_t lock = IRON_SPIN_INIT;
    vt_lock(&lock);
    bool start = !s_monitor_on;
    __atomic_store_n(&s_monitor_on, true, __ATOMIC_RELEASE);
    vt_unlock(&lock);
    if (!start) return;
    int rc = iron_thread_create(&s_monitor, monitor_main, NULL);
    if (rc != 0) iron_thread_start_failed("monitor of tasks", NULL, rc);
}

void iron_task_start(void *(*fn)(void *), void *arg, const char *name) {
    vt_first_start();
    IronVt *v = calloc(1, sizeof(*v));
    if (!v) iron_oom_abort("a task");
    if (iron_sched_on) vt_enrol(v);
    v->fn = fn;
    v->arg = arg;
    v->id = (UINT64_C(1) << 62) + atomic_fetch_add_explicit(&s_ids, 1, memory_order_relaxed);
    if (name) {
        size_t n = strlen(name);
        if (n >= sizeof(v->name.text)) n = sizeof(v->name.text) - 1;
        memcpy(v->name.text, name, n);
    }
    atomic_fetch_add_explicit(&s_stats.started, 1, memory_order_relaxed);
    atomic_fetch_add(&s_live, 1);
    VT_GIVES(v);
    queue_push(&s_new, v);
    carrier_wanted();
    monitor_start();
}

/* At the end of the program, when no task runs any more: the last ones may
 * still be on their way out. Everything goes, for the reports of leaks. */
void iron_tasks_shutdown(void) {
    if (!s_monitor_on) return;
    atomic_store(&s_stop_waits, true);
    while (atomic_load(&s_live) != 0) {
        iron_sched_why("the end of the last tasks", NULL);
        os_park(&s_stop_park, VT_NEVER);
    }
    atomic_store(&s_stop_waits, false);
    atomic_store(&s_stopping, true);
    monitor_wake();
    iron_thread_join(s_monitor);
    for (;;) {
        vt_lock(&s_idle_lock);
        Carrier *c = s_idle;
        if (c) idle_take(c);
        vt_unlock(&s_idle_lock);
        if (c) os_wake(&c->park);
        if (atomic_load(&s_fd_set) >= 0) fds_ring();
        carriers_join();
        bool any = false;
        for (int i = 0; i < atomic_load(&s_ncarriers); i++) any |= atomic_load(&s_carriers[i]) != NULL;
        vt_lock(&s_carriers_lock);
        any |= s_left != NULL;
        vt_unlock(&s_carriers_lock);
        if (!any) break;
        if (!c && !iron_sched_sleep_ns(20000)) {
            struct timespec ts = { 0, 20000 };
            nanosleep(&ts, NULL);
        }
    }
    VT_QUIET_BEGIN();
    while (s_spare) {
        Carrier *c = s_spare;
        s_spare = c->next_idle;
        iron_mem_free_aligned(c);
    }
    VT_QUIET_END();
    while (s_stacks) {
        FreeStack *f = s_stacks;
        s_stacks = f->next;
        stack_unmap(f);
    }
    s_nstacks = 0;
    fds_close();
    free(s_timers);
    s_timers = NULL;
    s_timers_cap = 0;
    atomic_store(&s_ncarriers, 0);
    atomic_store(&s_nsearching, 0);
    atomic_store(&s_ncoming, 0);
    atomic_store(&s_monitor_sleeps, false);
    s_monitor_park.token = false;
    s_stop_park.token = false;
    s_monitor_on = false;
    atomic_store(&s_stopping, false);
}

/* ── Waiting at an address ───────────────────────────────────────────────── */

#define LOT_QUEUES 1024
static struct LotQueue {
    _Alignas(IRON_CACHELINE) iron_spin_t lock;
    Waiter *head, *tail;
} s_lot[LOT_QUEUES];

static struct LotQueue *lot_queue(const void *addr) {
    return &s_lot[((uint64_t)(uintptr_t)addr * UINT64_C(0x9E3779B97F4A7C15)) >> 54];
}

static _Thread_local OsPark t_park = OS_PARK_INIT;
static __attribute__((noinline)) OsPark *os_park_here(void) {
    __asm__ volatile("");
    return &t_park;
}

static void waiter_init(Waiter *w, const void *addr, _Atomic uint32_t *count) {
    w->next = NULL;
    w->addr = addr;
    w->vt = vt_here();
    w->os = w->vt ? NULL : os_park_here();
    w->count = count;
    w->queued = false;
    w->expired = false;
}

/* Under the lock of the queue. */
static void lot_put(struct LotQueue *q, Waiter *w) {
    if (q->tail) q->tail->next = w;
    else q->head = w;
    q->tail = w;
    w->queued = true;
    if (w->count) atomic_fetch_add_explicit(w->count, 1, memory_order_relaxed);
}

/* Takes the waiter after `before` (NULL: the first) out. */
static Waiter *lot_out(struct LotQueue *q, Waiter *before) {
    Waiter *w = before ? before->next : q->head;
    if (before) before->next = w->next;
    else q->head = w->next;
    if (q->tail == w) q->tail = before;
    w->next = NULL;
    w->queued = false;
    if (w->count) atomic_fetch_sub_explicit(w->count, 1, memory_order_relaxed);
    return w;
}

/* A deadline has come. False: a wake-up was first. */
static bool lot_remove(Waiter *w) {
    struct LotQueue *q = lot_queue(w->addr);
    vt_lock(&q->lock);
    bool queued = w->queued;
    if (queued) {
        Waiter *before = NULL;
        for (Waiter *i = q->head; i != w; i = i->next) before = i;
        lot_out(q, before);
    }
    vt_unlock(&q->lock);
    return queued;
}

/* Wakes the first waiter at `addr`, or all of them, in the order they came. */
static void lot_wake(const void *addr, bool all) {
    struct LotQueue *q = lot_queue(addr);
    Waiter *first = NULL, **last = &first, *before = NULL;
    vt_lock(&q->lock);
    for (Waiter *w = q->head; w;) {
        Waiter *next = w->next;
        if (w->addr == addr) {
            *last = lot_out(q, before);
            last = &w->next;
            if (!all) break;
        } else {
            before = w;
        }
        w = next;
    }
    vt_unlock(&q->lock);
    while (first) {
        Waiter *w = first;
        first = w->next;    /* (`w` is gone once it is woken) */
        if (w->vt) vt_wake(w->vt);
        else os_wake(w->os);
    }
}

/* Under a schedule, for the report of a program in which everybody waits. */
static iron_spin_t s_all_lock = IRON_SPIN_INIT;
static IronVt     *s_all;

static void vt_enrol(IronVt *v) {
    vt_lock(&s_all_lock);
    v->all_next = s_all;
    v->all_prev = &s_all;
    if (s_all) s_all->all_prev = &v->all_next;
    s_all = v;
    vt_unlock(&s_all_lock);
}

static void vt_strike(IronVt *v) {
    if (!v->all_prev) return;
    vt_lock(&s_all_lock);
    *v->all_prev = v->all_next;
    if (v->all_next) v->all_next->all_prev = v->all_prev;
    vt_unlock(&s_all_lock);
}

static bool vt_waits_for(const char *what, const char *name) {
    IronVt *v = vt_here();
    if (!v) return false;
    v->why = what;
    v->why_name = name;
    return true;
}

static void vt_print_waits(void) {
    for (const IronVt *v = s_all; v; v = v->all_next) {
        if (atomic_load(&v->token) != VT_PARKED) continue;
        fprintf(stderr, "  %s waits for ", v->name.text[0] ? v->name.text : "a task");
        if (v->why) sched_print_why(v->why, v->why_name);
        else fprintf(stderr, "a signal from another thread\n");
    }
}

/* ── For a debugger ──────────────────────────────────────────────────────── */

/* `call (void)iron_tasks_dump()` in a program that a debugger has stopped:
 * every task, what it does, and where one that is not running goes on. It
 * takes no lock, since the thread that has it is stopped too, so a list may
 * be in the middle of a change: hence the limits. Not for a program to call. */
#define DUMP_MOST 100000

static void dump_task(const IronVt *v, const char *what, const void *addr) {
    fprintf(stderr, "  task %llu '%s' %s", (unsigned long long)v->id, v->name.text, what);
    if (addr) fprintf(stderr, " %p", addr);
    if (v->locals && v->sp) {
        void *pc, *frame, *stack;
        vt_frame_at(v->sp, &pc, &frame, &stack);
        fprintf(stderr, "  pc=%p sp=%p fp=%p", pc, stack, frame);
    }
    fputc('\n', stderr);
}

static int dump_queue(const VtQueue *q, const char *what) {
    int n = 0;
    for (const IronVt *v = q->head; v && n < DUMP_MOST; v = v->next, n++) dump_task(v, what, NULL);
    return n;
}

#if defined(__has_attribute)
#if __has_attribute(retain)
__attribute__((retain))
#endif
#endif
__attribute__((used, noinline)) void iron_tasks_dump(void);
void iron_tasks_dump(void) {
    int running = 0, ready = 0, waiting = 0;
    fprintf(stderr, "iron: tasks\n");
    for (int i = 0; i < atomic_load(&s_ncarriers) && i < VT_CARRIERS_MAX; i++) {
        const Carrier *c = atomic_load(&s_carriers[i]);
        if (!c) continue;
        const IronVt *v = atomic_load(&c->current);
        if (v) {
            fprintf(stderr, "  task %llu '%s' runs on the thread %d%s\n", (unsigned long long)v->id, v->name.text,
                    atomic_load(&c->clock_known) ? c->tid : 0, atomic_load(&c->in_call) ? ", in a call of C code" : "");
            running++;
        }
        ready += dump_queue(&c->ready, "is ready");
    }
    ready += dump_queue(&s_woken, "is ready");
    ready += dump_queue(&s_new, "has not started");
    for (int i = 0; i < LOT_QUEUES; i++) {
        int n = 0;
        for (const Waiter *w = s_lot[i].head; w && n < DUMP_MOST; w = w->next, n++) {
            if (!w->vt) continue;
            dump_task(w->vt, "waits at", w->addr);
            waiting++;
        }
    }
    for (size_t i = 0; i < s_ntimers; i++) {
        const Waiter *w = s_timers[i]->waiter;
        if (!w || w->addr || !w->vt) continue;
        dump_task(w->vt, "sleeps", NULL);
        waiting++;
    }
    fprintf(stderr, "iron: %d running, %d ready, %d waiting; %llu alive\n", running, ready, waiting,
            (unsigned long long)atomic_load(&s_live));
}

static bool waiter_sleep_for(Waiter *w, uint64_t deadline);

/* The caller, in a queue already, sleeps. False: the deadline ended it. */
static bool waiter_sleep(Waiter *w, uint64_t deadline) {
    bool woken = waiter_sleep_for(w, deadline);
    if (__builtin_expect(iron_sched_on, 0) && w->vt) w->vt->why = NULL;
    return woken;
}

static bool waiter_sleep_for(Waiter *w, uint64_t deadline) {
    if (w->vt) {
        if (deadline == VT_NEVER) {
            vt_park(w->vt);
            return true;
        }
        VtTimer t;
        timer_add(&t, w, deadline);
        vt_park(w->vt);
        timer_remove(&t);
        return !w->expired;
    }
    if (os_park(w->os, deadline)) return true;
    if (w->addr && !lot_remove(w)) {
        os_park(w->os, VT_NEVER);       /* a wake-up was first: the token comes */
        return true;
    }
    return false;
}

/* Sleeps while `word` is `seen`, until it is changed and lot_wake called.
 * False: the deadline came first. */
static bool lot_sleep_if(_Atomic uint32_t *word, uint32_t seen, uint64_t deadline) {
    Waiter w;
    waiter_init(&w, word, NULL);
    struct LotQueue *q = lot_queue(word);
    vt_lock(&q->lock);
    bool sleeps = atomic_load(word) == seen;
    if (sleeps) lot_put(q, &w);
    vt_unlock(&q->lock);
    return !sleeps || waiter_sleep(&w, deadline);
}

/* Only under a schedule: the seed may put another task in front here. */
static __attribute__((noinline)) void vt_schedule_point(void) {
    iron_sched_point();
    IronVt *v = vt_here();
    if (v && t_sched && sched_below(8) == 0) vt_leave(v, VT_YIELD);
}

void iron_task_point(void) {
    if (__builtin_expect(iron_sched_on, 0)) vt_schedule_point();
}

bool iron_task_sleep_ns(int64_t ns) {
    IronVt *v = vt_here();
    if (!v) return false;
    if (ns <= 0) {
        iron_task_point();
        return true;
    }
    Waiter w;
    waiter_init(&w, NULL, NULL);
    uint64_t now = vt_now();
    (void)waiter_sleep(&w, (uint64_t)ns > UINT64_MAX / 2 - now ? UINT64_MAX / 2 : now + (uint64_t)ns);
    return true;
}

/* A task's name is its own; the thread below keeps the carrier's. */
static bool task_set_name(const char *name) {
    IronVt *v = iron_tl()->vt;
    if (!v) return false;
    size_t n = strlen(name);
    if (n >= sizeof(v->name.text)) n = sizeof(v->name.text) - 1;
    memcpy(v->name.text, name, n);
    v->name.text[n] = 0;
    return true;
}

/* ── What a task keeps under a name ──────────────────────────────────────── */

void *iron_task_slot_make(IronTaskSlot *slot, size_t size) {
    static _Atomic uint32_t used;
    uint32_t i = atomic_load_explicit(&slot->index, memory_order_acquire);
    if (__builtin_expect(i == 0, 0)) {
        uint32_t mine = atomic_fetch_add(&used, 1) + 1;
        if (atomic_compare_exchange_strong(&slot->index, &i, mine)) i = mine;
    }
    IronTaskLocals *l = iron_tl();
    if (__builtin_expect(i > l->nslots, 0)) {
        void **more = realloc(l->slots, (i + 8) * sizeof(*more));
        if (!more) iron_oom_abort("the state of a task");
        memset(more + l->nslots, 0, (i + 8 - l->nslots) * sizeof(*more));
        l->slots = more;
        l->nslots = i + 8;
    }
    void **at = &l->slots[i - 1];
    if (__builtin_expect(!*at, 0)) {
        *at = calloc(1, size);
        if (!*at) iron_oom_abort("the state of a task");
    }
    return *at;
}

/* An OS thread of the runtime ends. */
static void os_slots_free(void) {
    IronTaskLocals *l = iron_tl();
    for (uint32_t i = 0; i < l->nslots; i++) free(l->slots[i]);
    free(l->slots);
    l->slots = NULL;
    l->nslots = 0;
}

/* ── Locks ───────────────────────────────────────────────────────────────── */

/* 0: free, 1: taken, 2: taken and somebody may wait. */
typedef struct {
    _Atomic uint32_t state;
    /* Under a schedule: who has it. */
    char             holder[40];
    const void      *holder_id;
} VtMutex;
_Static_assert(sizeof(VtMutex) <= sizeof(iron_mutex_t), "fits");
typedef struct { _Atomic uint32_t waiters; } VtCond;
#define VT_MUTEX(m) ((VtMutex *)(void *)(m)->opaque)
#define VT_COND(c)  ((VtCond *)(void *)(c)->opaque)

void iron_mutex_init(iron_mutex_t *m) { atomic_store(&VT_MUTEX(m)->state, 0); }
void iron_mutex_destroy(iron_mutex_t *m) { (void)m; }

static const void *mutex_who(void) {
    const IronVt *v = vt_here();
    return v ? (const void *)v : t_sched;
}

/* The name of the caller, as the report gives it. */
static void mutex_name(char *out, size_t cap) {
    const IronVt *v = vt_here();
    if (v) snprintf(out, cap, "%s", v->name.text[0] ? v->name.text : "a task");
    else if (t_sched) {
        char number[32];
        snprintf(out, cap, "%s", sched_name(t_sched, number, sizeof(number)));
    }
    else out[0] = 0;
}

static __attribute__((noinline)) void mutex_lock_slow(VtMutex *m) {
    if (!iron_sched_on) {
        for (int i = 0; i < 40; i++) {
            uint32_t s = atomic_load_explicit(&m->state, memory_order_relaxed);
            if (s == 0 && atomic_compare_exchange_strong_explicit(&m->state, &s, 1, memory_order_acquire,
                                                                  memory_order_relaxed)) return;
            if (s == 2) break;
            vt_pause();
        }
    }
    for (;;) {
        if (atomic_exchange_explicit(&m->state, 2, memory_order_acquire) == 0) return;
        iron_sched_point();
        Waiter w;
        waiter_init(&w, m, NULL);
        struct LotQueue *q = lot_queue(m);
        vt_lock(&q->lock);
        /* (who gives it back sets 0 first and takes the queue's lock then) */
        bool wait = atomic_load(&m->state) == 2;
        if (wait) lot_put(q, &w);
        vt_unlock(&q->lock);
        if (wait) {
            if (iron_sched_on) {
                iron_sched_why(SCHED_LOCK_OF, m->holder_id == mutex_who() ? "itself" : m->holder);
            }
            waiter_sleep(&w, VT_NEVER);
        }
    }
}

void iron_mutex_lock(iron_mutex_t *lock) {
    VtMutex *m = VT_MUTEX(lock);
    iron_task_point();
    uint32_t free_ = 0;
    if (!atomic_compare_exchange_strong_explicit(&m->state, &free_, 1, memory_order_acquire,
                                                 memory_order_relaxed)) mutex_lock_slow(m);
    VT_TAKES(m);
    if (__builtin_expect(iron_sched_on, 0)) {
        mutex_name(m->holder, sizeof(m->holder));
        m->holder_id = mutex_who();
    }
}

bool iron_mutex_try_lock(iron_mutex_t *lock) {
    VtMutex *m = VT_MUTEX(lock);
    uint32_t free_ = 0;
    if (!atomic_compare_exchange_strong_explicit(&m->state, &free_, 1, memory_order_acquire,
                                                 memory_order_relaxed)) return false;
    VT_TAKES(m);
    if (__builtin_expect(iron_sched_on, 0)) {
        mutex_name(m->holder, sizeof(m->holder));
        m->holder_id = mutex_who();
    }
    return true;
}

void iron_mutex_unlock(iron_mutex_t *lock) {
    VtMutex *m = VT_MUTEX(lock);
    VT_GIVES(m);
    if (atomic_exchange(&m->state, 0) == 2) {
        iron_sched_point();
        lot_wake(m, false);
    }
}

void iron_cond_init(iron_cond_t *c) { atomic_store(&VT_COND(c)->waiters, 0); }
void iron_cond_destroy(iron_cond_t *c) { (void)c; }

static bool cond_wait(iron_cond_t *cond, iron_mutex_t *m, uint64_t deadline) {
    VtCond *c = VT_COND(cond);
    Waiter w;
    waiter_init(&w, c, &c->waiters);
    struct LotQueue *q = lot_queue(c);
    vt_lock(&q->lock);
    lot_put(q, &w);         /* before the lock is given back: no wake-up is lost */
    vt_unlock(&q->lock);
    iron_mutex_unlock(m);
    bool woken = waiter_sleep(&w, deadline);
    iron_mutex_lock(m);
    return woken;
}

void iron_cond_wait(iron_cond_t *c, iron_mutex_t *m) { (void)cond_wait(c, m, VT_NEVER); }

int iron_cond_timedwait_ms(iron_cond_t *c, iron_mutex_t *m, int timeout_ms) {
    if (timeout_ms < 0) timeout_ms = 0;
    return cond_wait(c, m, vt_now() + (uint64_t)timeout_ms * 1000000u) ? IRON_TIMEDWAIT_OK
                                                                      : IRON_TIMEDWAIT_EXPIRED;
}

void iron_cond_signal(iron_cond_t *c) {
    if (atomic_load(&VT_COND(c)->waiters)) lot_wake(VT_COND(c), false);
}
void iron_cond_broadcast(iron_cond_t *c) {
    if (atomic_load(&VT_COND(c)->waiters)) lot_wake(VT_COND(c), true);
}

/* A lock for readers and writers. Readers go in while no writer is inside,
 * also when one waits, as with the system's lock on Linux: a task may read
 * twice. */
#define RW_WRITER  1u
#define RW_WAITERS 2u
#define RW_READER  4u
typedef struct { _Atomic uint32_t state; _Atomic uint64_t writer; } VtRwLock;
#define VT_RW(l) ((VtRwLock *)(void *)(l)->opaque)

void iron_rwlock_init(iron_rwlock_t *l) { memset(l->opaque, 0, sizeof(l->opaque)); }
void iron_rwlock_destroy(iron_rwlock_t *l) { (void)l; }

static void rwlock_reentry(const char *how) {
    char kind[64];
    snprintf(kind, sizeof(kind), "RWLock %s", how);
    iron_panic_lock_reentry(kind);
}

/* Sleeps while the lock is as it was at `s`, held in the caller's way. */
static void rwlock_wait(VtRwLock *l, uint32_t s, bool write) {
    if (!(s & RW_WAITERS) && !atomic_compare_exchange_strong(&l->state, &s, s | RW_WAITERS)) return;
    iron_sched_point();
    Waiter w;
    waiter_init(&w, l, NULL);
    struct LotQueue *q = lot_queue(l);
    vt_lock(&q->lock);
    s = atomic_load(&l->state);
    bool wait = (s & RW_WAITERS) && (write ? (s & ~RW_WAITERS) != 0 : (s & RW_WRITER) != 0);
    if (wait) lot_put(q, &w);
    vt_unlock(&q->lock);
    if (wait) waiter_sleep(&w, VT_NEVER);
}

void iron_rwlock_rdlock(iron_rwlock_t *lock) {
    VtRwLock *l = VT_RW(lock);
    iron_task_point();
    for (;;) {
        uint32_t s = atomic_load(&l->state);
        if (!(s & RW_WRITER)) {
            if (atomic_compare_exchange_weak(&l->state, &s, s + RW_READER)) break;
            continue;
        }
        if (atomic_load(&l->writer) == iron_thread_os_id()) rwlock_reentry("read");
        rwlock_wait(l, s, false);
    }
    VT_TAKES(l);
}

void iron_rwlock_wrlock(iron_rwlock_t *lock) {
    VtRwLock *l = VT_RW(lock);
    iron_task_point();
    for (;;) {
        uint32_t s = atomic_load(&l->state);
        if ((s & ~RW_WAITERS) == 0) {
            if (atomic_compare_exchange_weak(&l->state, &s, s | RW_WRITER)) break;
            continue;
        }
        if ((s & RW_WRITER) && atomic_load(&l->writer) == iron_thread_os_id()) rwlock_reentry("write");
        rwlock_wait(l, s, true);
    }
    atomic_store(&l->writer, iron_thread_os_id());
    VT_TAKES(l);
    VT_TAKES((char *)l + 1);
}

bool iron_rwlock_try_wrlock(iron_rwlock_t *lock) {
    VtRwLock *l = VT_RW(lock);
    uint32_t s = 0;
    if (!atomic_compare_exchange_strong(&l->state, &s, RW_WRITER)) return false;
    atomic_store(&l->writer, iron_thread_os_id());
    VT_TAKES(l);
    VT_TAKES((char *)l + 1);
    return true;
}

void iron_rwlock_rdunlock(iron_rwlock_t *lock) {
    VtRwLock *l = VT_RW(lock);
    VT_GIVES((char *)l + 1);      /* readers are ordered with writers only */
    uint32_t s = atomic_load(&l->state), next;
    do {
        next = s - RW_READER;
        if (next == RW_WAITERS) next = 0;       /* the last one out wakes them */
    } while (!atomic_compare_exchange_weak(&l->state, &s, next));
    if (next == 0 && (s & RW_WAITERS)) lot_wake(l, true);
}

void iron_rwlock_wrunlock(iron_rwlock_t *lock) {
    VtRwLock *l = VT_RW(lock);
    VT_GIVES(l);
    atomic_store(&l->writer, 0);
    if (atomic_exchange(&l->state, 0) & RW_WAITERS) lot_wake(l, true);
}

#if defined(__clang__)
#pragma clang attribute pop
#pragma clang attribute pop
#endif
