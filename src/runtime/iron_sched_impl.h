/* iron_sched_impl.h: the scheduler behind IRON_SCHEDULE (iron_sched.h,
 * docs/dev/schedules.md). Included once, by the POSIX part of iron_os.c,
 * whose lock and thread functions are its only callers.
 *
 * Every thread the runtime starts has a SchedThread. One of them runs; the
 * others are parked on their own `run` word. Only the running thread reads
 * or writes the scheduler's state, so the state has no lock, and it goes from
 * one thread to the next with the hand-over.
 *
 * The locks of the program are still taken, with the try forms: the thread
 * sanitizer sees them as always. It must not see the hand-over, which would
 * order every two accesses of the program and hide every race: the code here
 * is not instrumented, and on Linux threads park on a futex, which the
 * sanitizer does not know. (Elsewhere they park on a condition variable, and
 * a sanitized program under a schedule reports fewer races.)
 *
 * A thread the runtime did not start (a foreign library's) is not scheduled
 * and never touches this state. */

#if defined(__clang__)
/* (no_sanitize("thread") alone still instruments the atomics.) */
#pragma clang attribute push(__attribute__((disable_sanitizer_instrumentation)), apply_to = function)
#pragma clang attribute push(__attribute__((no_sanitize("coverage"))), apply_to = function)
#endif

#if defined(__linux__) && !defined(IRON_SCHED_PARK_COND)
/* Not <linux/futex.h>: musl, which the runtime bundles are compiled against,
 * has no kernel headers. The numbers are the kernel's interface. */
#ifndef FUTEX_WAIT_PRIVATE
#define FUTEX_WAIT_PRIVATE 128
#define FUTEX_WAKE_PRIVATE 129
#endif
#define SCHED_FUTEX 1
#else
#define SCHED_FUTEX 0
#endif

/* (SCHED_STARTS: the system has not made the thread yet.) */
typedef enum { SCHED_READY, SCHED_WAITS, SCHED_ENDED, SCHED_STARTS } SchedState;
/* What a waiting thread waits for. */
typedef enum { SCHED_ON_LOCK, SCHED_ON_COND, SCHED_ON_THREAD, SCHED_ON_TIME } SchedOn;

#define SCHED_HELD 32
#define SCHED_NO_DEADLINE UINT64_MAX

typedef struct SchedThread {
    struct SchedThread *next;       /* all threads, in the order they started */
    unsigned    id;
    SchedState  state;
    SchedOn     on;
    const void *addr;               /* the lock, condition or thread waited for */
    uint64_t    deadline;           /* SCHED_NO_DEADLINE without a limit */
    bool        expired;            /* the wait ended by its deadline */
    bool        detached;
    pthread_t   thread;
    const void *held[SCHED_HELD];   /* the locks it holds */
    bool        held_write[SCHED_HELD];
    int         nheld;
    bool        held_lost;          /* held more than SCHED_HELD once */
    const char *why;                /* what a wait is for, and its name */
    const char *why_name;
    char        name[48];
    uint32_t    run;                /* 1: this thread may go on */
    uint32_t    arrived;            /* 1: the thread has parked for the first time */
#if !SCHED_FUTEX
    pthread_mutex_t park_lock;
    pthread_cond_t  park_cond;
#endif
} SchedThread;

static _Thread_local SchedThread *t_sched;
static SchedThread *s_sched_threads;    /* in the order they started */
static SchedThread *s_sched_free;       /* never given back: a thread that was
                                         * just handed the run may still be
                                         * named by the one that handed it */
static unsigned s_sched_next_id;
static uint64_t s_sched_seed;
static uint64_t s_sched_rng;
static uint64_t s_sched_now;            /* nanoseconds since the start */
static uint64_t s_sched_wake_at = SCHED_NO_DEADLINE;   /* no deadline is earlier */
static unsigned s_sched_switch_in;      /* one point in this many switches */
static unsigned s_sched_shared_in;      /* and one access of a shared word in these */
static uint32_t s_sched_gap;            /* accesses of any word between switches */
static uint32_t s_sched_gap_left;
static uint64_t s_sched_switches;
static uint64_t s_sched_trace;
static long s_sched_leaving;            /* the system's number of a thread that ended */
static _Atomic bool s_sched_foreign;    /* a foreign library's thread was seen */

/* splitmix64 */
static uint64_t sched_random(void) {
    uint64_t z = (s_sched_rng += 0x9E3779B97F4A7C15u);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9u;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBu;
    return z ^ (z >> 31);
}
static unsigned sched_below(unsigned n) { return (unsigned)(sched_random() % n); }

/* ── Parking ─────────────────────────────────────────────────────────────── */

static void sched_unpark(SchedThread *t) {
#if SCHED_FUTEX
    __atomic_store_n(&t->run, 1, __ATOMIC_RELEASE);
    syscall(SYS_futex, &t->run, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
#else
    pthread_mutex_lock(&t->park_lock);
    t->run = 1;
    pthread_cond_signal(&t->park_cond);
    pthread_mutex_unlock(&t->park_lock);
#endif
}

static void sched_park(SchedThread *t) {
#if SCHED_FUTEX
    while (__atomic_load_n(&t->run, __ATOMIC_ACQUIRE) == 0)
        syscall(SYS_futex, &t->run, FUTEX_WAIT_PRIVATE, 0, NULL, NULL, 0);
    __atomic_store_n(&t->run, 0, __ATOMIC_RELAXED);
#else
    pthread_mutex_lock(&t->park_lock);
    while (t->run == 0) pthread_cond_wait(&t->park_cond, &t->park_lock);
    t->run = 0;
    pthread_mutex_unlock(&t->park_lock);
#endif
}

/* ── Stopping the program ────────────────────────────────────────────────── */

static const char *sched_name(const SchedThread *t, char *buf, size_t cap) {
    if (t->name[0]) return t->name;
    snprintf(buf, cap, "thread %u", t->id);
    return buf;
}

#ifdef IRON_TASKS_VIRTUAL
/* What a virtual thread waits for (iron_tasks_impl.h). */
static const char SCHED_LOCK_OF[] = "a lock held by";
static bool vt_waits_for(const char *what, const char *name);
static void vt_print_waits(void);
static void sched_print_why(const char *what, const char *name) {
    fprintf(stderr, what == SCHED_LOCK_OF ? "%s %s\n" : name ? "%s \"%s\"\n" : "%s\n", what, name);
}
#endif

__attribute__((cold)) static void sched_deadlock(void) {
    char a[32], b[32];
    fflush(stdout);
    fprintf(stderr, "iron: panic: every task waits and none can go on (IRON_SCHEDULE=%llu)\n",
            (unsigned long long)s_sched_seed);
    for (const SchedThread *t = s_sched_threads; t; t = t->next) {
        if (t->state != SCHED_WAITS) continue;
        /* A worker of a pool with nothing to do is not part of it. */
        if (t->why && strcmp(t->why, "work") == 0) continue;
        fprintf(stderr, "  %s waits for ", sched_name(t, a, sizeof(a)));
        if (t->on == SCHED_ON_LOCK) {
            const SchedThread *h = NULL;
            for (const SchedThread *o = s_sched_threads; o && !h; o = o->next)
                for (int i = 0; i < o->nheld; i++)
                    if (o->held[i] == t->addr) h = o;
            if (h) fprintf(stderr, "a lock held by %s\n", h == t ? "itself" : sched_name(h, b, sizeof(b)));
            else fprintf(stderr, "a lock\n");
        } else if (t->on == SCHED_ON_THREAD) {
            fprintf(stderr, "%s to end\n", sched_name((const SchedThread *)t->addr, b, sizeof(b)));
        } else if (t->why) {
#ifdef IRON_TASKS_VIRTUAL
            sched_print_why(t->why, t->why_name);
            continue;
#endif
            fprintf(stderr, t->why_name ? "%s \"%s\"\n" : "%s\n", t->why, t->why_name);
        } else {
            fprintf(stderr, "a signal from another thread\n");
        }
    }
#ifdef IRON_TASKS_VIRTUAL
    vt_print_waits();
#endif
    fflush(stderr);
    abort();
}

__attribute__((cold)) void iron_sched_refuse_slow(const char *what) {
    if (!iron_sched_on || !t_sched) return;
    fflush(stdout);
    fprintf(stderr, "iron: panic: this program waits for %s, which IRON_SCHEDULE cannot put in "
                    "an order: run it without a schedule\n", what);
    fflush(stderr);
    abort();
}

/* ── Choosing who runs ───────────────────────────────────────────────────── */

/* The waits whose time has come are over. */
static void sched_expire(void) {
    if (s_sched_now < s_sched_wake_at) return;
    s_sched_wake_at = SCHED_NO_DEADLINE;
    for (SchedThread *t = s_sched_threads; t; t = t->next) {
        if (t->state != SCHED_WAITS || t->deadline == SCHED_NO_DEADLINE) continue;
        if (t->deadline <= s_sched_now) {
            t->state = SCHED_READY;
            t->expired = true;
        } else if (t->deadline < s_sched_wake_at) {
            s_sched_wake_at = t->deadline;
        }
    }
}

/* One of the threads that can run, but for `not_this` when there is another. */
static SchedThread *sched_choose(const SchedThread *not_this) {
    for (;;) {
        unsigned n = 0;
        bool self = false;
        for (SchedThread *t = s_sched_threads; t; t = t->next) {
            if (t->state != SCHED_READY) continue;
            if (t == not_this) self = true;
            else n++;
        }
        if (n == 0 && self) return (SchedThread *)not_this;
        if (n > 0) {
            unsigned k = n == 1 ? 0 : sched_below(n);
            for (SchedThread *t = s_sched_threads; t; t = t->next)
                if (t->state == SCHED_READY && t != not_this && k-- == 0) return t;
        }
        if (s_sched_wake_at != SCHED_NO_DEADLINE) {
            /* (at once when the time is already past) */
            if (s_sched_now < s_sched_wake_at) s_sched_now = s_sched_wake_at;
            sched_expire();
            continue;
        }
        if (!atomic_load(&s_sched_foreign)) sched_deadlock();
        /* A foreign library's thread may signal any of the conditions: it
         * does not touch this state, so the threads look for themselves. */
        struct timespec ms = { 0, 1000000 };
        nanosleep(&ms, NULL);
        for (SchedThread *t = s_sched_threads; t; t = t->next)
            if (t->state == SCHED_WAITS && t->on == SCHED_ON_COND) t->state = SCHED_READY;
    }
}

/* A thread that ended gives back its stack and its malloc caches on its way
 * out. The one that runs next waits until it is gone, or which memory it gets
 * would depend on who is faster. (Linux; elsewhere such a run may differ in
 * the addresses it sees.) */
static void sched_see_off(void) {
#ifdef __linux__
    long tid = s_sched_leaving;
    if (tid == 0) return;
    s_sched_leaving = 0;
    long pid = (long)getpid();
    /* (Five seconds at most: a library's clean-up on the way out may wait for
     * a lock that a parked thread holds.) */
    struct timespec ms = { 0, 1000000 };
    for (int i = 0; i < 5200 && syscall(SYS_tgkill, pid, tid, 0) == 0; i++) {
        if (i < 200) sched_yield();
        else nanosleep(&ms, NULL);
    }
#endif
}

/* Hands the run to `next`; a thread that ended does not come back. */
static void sched_hand(SchedThread *self, SchedThread *next) {
    if (next == self) return;
    s_sched_switches++;
    s_sched_trace = (s_sched_trace ^ next->id ^ (s_sched_now << 16)) * 0x100000001B3u;
    bool ended = self->state == SCHED_ENDED;
    sched_unpark(next);
    if (ended) return;
    sched_park(self);
    sched_see_off();
}

static void sched_new_gap(void) {
    s_sched_gap_left = 1 + sched_below(2 * s_sched_gap);
}

/* `always`: the thread gives way to another when there is one. False when it
 * went on itself. */
static bool sched_point(bool always) {
    SchedThread *self = t_sched;
    if (!self) return false;
    /* A program that waits by asking the time again and again gets there. */
    s_sched_now += 100;
    sched_expire();
    if (!always && sched_below(s_sched_switch_in) != 0) return false;
    SchedThread *next = sched_choose(always ? self : NULL);
    sched_hand(self, next);
    return next != self;
}

void iron_sched_point_slow(void) { sched_point(false); }

/* Called by iron_spin_wait. False: wait as always (no schedule, or the lock
 * is held by a thread that is not scheduled). */
static bool sched_spin(void) { return iron_sched_on && sched_point(true); }

/* ── Loads and stores ────────────────────────────────────────────────────────
 * The program compiled with -fsanitize-coverage=func,trace-loads,trace-stores
 * (`iron test --schedules`) calls the functions below before each load and
 * store. Nearly all of them are of a thread's own locals, where a switch
 * shows nothing, so the scheduler remembers who used each word: one that two
 * threads have used is a likely place for a race, and gets most of the
 * switches. The rest are spread over all accesses, for a word that the second
 * thread has not reached yet. */

typedef struct { uintptr_t word; unsigned user; } SchedWord;
#define SCHED_SHARED (~0u)
/* Open addressing over every word seen, never full, so that which word is
 * known does not depend on where memory was allocated. */
static SchedWord *s_sched_words;
static size_t s_sched_words_cap, s_sched_words_used;

static SchedWord *sched_word_slot(SchedWord *words, size_t cap, uintptr_t word) {
    size_t i = (size_t)((uint64_t)word * 0x9E3779B97F4A7C15u >> 20) & (cap - 1);
    while (words[i].word != 0 && words[i].word != word) i = (i + 1) & (cap - 1);
    return &words[i];
}

static void sched_words_grow(void) {
    size_t cap = s_sched_words_cap ? s_sched_words_cap * 2 : 4096;
    SchedWord *grown = (SchedWord *)calloc(cap, sizeof(*grown));
    if (!grown) iron_oom_abort("schedule words");
    for (size_t i = 0; i < s_sched_words_cap; i++)
        if (s_sched_words[i].word)
            *sched_word_slot(grown, cap, s_sched_words[i].word) = s_sched_words[i];
    free(s_sched_words);
    s_sched_words = grown;
    s_sched_words_cap = cap;
}

/* Whether two threads have used the word at p, the caller one of them. */
static bool sched_word_is_shared(const void *p, unsigned self) {
    uintptr_t word = (uintptr_t)p >> 3;
    if (word == 0) return false;   /* a null pointer: the program stops there */
    if (s_sched_words_used * 2 >= s_sched_words_cap) sched_words_grow();
    SchedWord *w = sched_word_slot(s_sched_words, s_sched_words_cap, word);
    if (w->word == 0) {
        w->word = word;
        w->user = self;
        s_sched_words_used++;
    } else if (w->user != self) {
        w->user = SCHED_SHARED;
    }
    return w->user == SCHED_SHARED;
}

static void sched_access(const void *p) {
    if (!iron_sched_on || !t_sched) return;
    bool here = sched_word_is_shared(p, t_sched->id) && sched_below(s_sched_shared_in) == 0;
    if (--s_sched_gap_left == 0) {
        sched_new_gap();
        here = true;
    }
    if (here) sched_point(true);
}
#define SCHED_COV(name, type) \
    void name(type *p); \
    void name(type *p) { sched_access(p); }
SCHED_COV(__sanitizer_cov_load1, uint8_t)
SCHED_COV(__sanitizer_cov_load2, uint16_t)
SCHED_COV(__sanitizer_cov_load4, uint32_t)
SCHED_COV(__sanitizer_cov_load8, uint64_t)
SCHED_COV(__sanitizer_cov_load16, void)
SCHED_COV(__sanitizer_cov_store1, uint8_t)
SCHED_COV(__sanitizer_cov_store2, uint16_t)
SCHED_COV(__sanitizer_cov_store4, uint32_t)
SCHED_COV(__sanitizer_cov_store8, uint64_t)
SCHED_COV(__sanitizer_cov_store16, void)

/* ── Waiting and waking ──────────────────────────────────────────────────── */

/* The thread waits from here on: what comes next until sched_wait (giving
 * back a lock) may already wake it. */
static void sched_waits(SchedThread *self, SchedOn on, const void *addr, uint64_t deadline) {
    self->state = SCHED_WAITS;
    self->on = on;
    self->addr = addr;
    self->deadline = deadline;
    self->expired = false;
    if (deadline < s_sched_wake_at) s_sched_wake_at = deadline;
}

/* Whether the deadline ended the wait. */
static bool sched_wait(SchedThread *self) {
    sched_hand(self, sched_choose(NULL));
    self->why = NULL;
    return self->expired;
}

static void sched_wake(SchedOn on, const void *addr, bool all) {
    unsigned n = 0;
    for (SchedThread *t = s_sched_threads; t; t = t->next)
        if (t->state == SCHED_WAITS && t->on == on && t->addr == addr) n++;
    if (n == 0) return;
    /* A signal may wake any one of the threads that wait. */
    unsigned k = all || n == 1 ? 0 : sched_below(n);
    for (SchedThread *t = s_sched_threads; t; t = t->next) {
        if (t->state != SCHED_WAITS || t->on != on || t->addr != addr) continue;
        if (!all && k-- != 0) continue;
        t->state = SCHED_READY;
        if (!all) return;
    }
}

void iron_sched_why_slow(const char *what, const char *name) {
#ifdef IRON_TASKS_VIRTUAL
    if (vt_waits_for(what, name)) return;
#endif
    if (!t_sched) return;
    t_sched->why = what;
    t_sched->why_name = name;
}

/* The locks of virtual threads are not the system's and need less of this. */
#ifdef IRON_TASKS_VIRTUAL
#define SCHED_SYSTEM_LOCKS __attribute__((unused))
#else
#define SCHED_SYSTEM_LOCKS
#endif

/* ── Locks ───────────────────────────────────────────────────────────────── */

static void sched_holds(SchedThread *self, const void *lock, bool write) {
    if (self->nheld == SCHED_HELD) { self->held_lost = true; return; }
    self->held[self->nheld] = lock;
    self->held_write[self->nheld++] = write;
}

static void sched_let_go(SchedThread *self, const void *lock) {
    for (int i = self->nheld - 1; i >= 0; i--) {
        if (self->held[i] != lock) continue;
        self->nheld--;
        for (; i < self->nheld; i++) {
            self->held[i] = self->held[i + 1];
            self->held_write[i] = self->held_write[i + 1];
        }
        break;
    }
    sched_wake(SCHED_ON_LOCK, lock, true);
}

/* A lock that no scheduled thread holds is held by a foreign thread, or by
 * one that ended and is giving back its thread-local storage. */
static bool sched_lock_is_ours(const void *lock) {
    for (const SchedThread *t = s_sched_threads; t; t = t->next) {
        if (t->held_lost) return true;
        for (int i = 0; i < t->nheld; i++)
            if (t->held[i] == lock) return true;
    }
    return false;
}

static void sched_lock(SchedThread *self, pthread_mutex_t *m) {
    while (pthread_mutex_trylock(m) != 0) {
        if (!sched_lock_is_ours(m)) { pthread_mutex_lock(m); break; }
        sched_waits(self, SCHED_ON_LOCK, m, SCHED_NO_DEADLINE);
        sched_wait(self);
    }
    sched_holds(self, m, true);
}

static bool sched_mutex_lock(pthread_mutex_t *m) {
    if (!iron_sched_on || !t_sched) return false;
    sched_point(false);
    sched_lock(t_sched, m);
    return true;
}

static bool sched_mutex_unlock(pthread_mutex_t *m) {
    if (!iron_sched_on || !t_sched) return false;
    pthread_mutex_unlock(m);
    sched_let_go(t_sched, m);
    sched_point(false);   /* (the lock may be gone now) */
    return true;
}

/* 1: took it, with *rc; 0: not scheduled. A lock this thread holds for
 * writing goes to the system, which reports it. */
SCHED_SYSTEM_LOCKS static bool sched_rwlock_lock(pthread_rwlock_t *l, bool write, int *rc) {
    SchedThread *self = iron_sched_on ? t_sched : NULL;
    if (!self) return false;
    sched_point(false);
    for (;;) {
        *rc = write ? pthread_rwlock_trywrlock(l) : pthread_rwlock_tryrdlock(l);
        if (*rc == 0) break;
        bool own = false;
        for (int i = 0; i < self->nheld; i++)
            if (self->held[i] == l && self->held_write[i]) own = true;
        if (own || *rc != EBUSY || !sched_lock_is_ours(l)) {
            *rc = write ? pthread_rwlock_wrlock(l) : pthread_rwlock_rdlock(l);
            if (*rc != 0) return true;
            break;
        }
        sched_waits(self, SCHED_ON_LOCK, l, SCHED_NO_DEADLINE);
        sched_wait(self);
    }
    sched_holds(self, l, write);
    return true;
}

SCHED_SYSTEM_LOCKS static bool sched_rwlock_unlock(pthread_rwlock_t *l, int *rc) {
    if (!iron_sched_on || !t_sched) return false;
    *rc = pthread_rwlock_unlock(l);
    sched_let_go(t_sched, l);
    sched_point(false);
    return true;
}

/* ── Conditions and time ─────────────────────────────────────────────────── */

static uint64_t sched_deadline_ns(int64_t ns) {
    if (ns <= 0) return s_sched_now;
    if ((uint64_t)ns > UINT64_MAX / 2 - s_sched_now) return UINT64_MAX / 2;
    return s_sched_now + (uint64_t)ns;
}
static uint64_t sched_deadline(int64_t ms) {
    return sched_deadline_ns(ms > INT64_MAX / 1000000 ? INT64_MAX : ms * 1000000);
}

/* timeout_ms < 0: no limit. *expired when the limit ended the wait. */
SCHED_SYSTEM_LOCKS static bool sched_cond_wait(pthread_cond_t *c, pthread_mutex_t *m, int64_t timeout_ms,
                            bool *expired) {
    SchedThread *self = iron_sched_on ? t_sched : NULL;
    if (!self) return false;
    sched_waits(self, SCHED_ON_COND, c,
                timeout_ms < 0 ? SCHED_NO_DEADLINE : sched_deadline(timeout_ms));
    pthread_mutex_unlock(m);
    sched_let_go(self, m);
    *expired = sched_wait(self);
    sched_lock(self, m);
    return true;
}

/* The caller also signals the condition itself, for a thread that is not
 * scheduled. */
static void sched_cond_signal(pthread_cond_t *c, bool all) {
    if (iron_sched_on && t_sched) sched_wake(SCHED_ON_COND, c, all);
}

bool iron_sched_sleep_ns(int64_t ns) {
    SchedThread *self = iron_sched_on ? t_sched : NULL;
    if (!self) return false;
    if (ns <= 0) { sched_point(false); return true; }
    sched_waits(self, SCHED_ON_TIME, NULL, sched_deadline_ns(ns));
    sched_wait(self);
    return true;
}

#define SCHED_WALL_START UINT64_C(1767225600000000000)   /* 2026-01-01T00:00:00Z */
#define SCHED_MONO_START UINT64_C(1000000000)

bool iron_sched_clock(bool wall, uint64_t *ns) {
    if (!iron_sched_on || !t_sched) return false;
    s_sched_now += 100;   /* a loop that only reads the clock ends */
    *ns = s_sched_now + (wall ? SCHED_WALL_START : SCHED_MONO_START);
    return true;
}

/* ── Threads ─────────────────────────────────────────────────────────────── */

static SchedThread *sched_new_thread(void) {
    SchedThread *t = s_sched_free;
    if (t) {
        s_sched_free = t->next;
    } else {
        t = (SchedThread *)calloc(1, sizeof(*t));
        if (!t) iron_oom_abort("schedule thread");
#if !SCHED_FUTEX
        pthread_mutex_init(&t->park_lock, NULL);
        pthread_cond_init(&t->park_cond, NULL);
#endif
    }
    t->next = NULL;
    t->id = s_sched_next_id++;
    t->state = SCHED_STARTS;
    t->deadline = SCHED_NO_DEADLINE;
    t->expired = t->detached = t->held_lost = false;
    t->nheld = 0;
    t->arrived = 0;
    t->why = t->why_name = NULL;
    t->name[0] = 0;
    SchedThread **end = &s_sched_threads;
    while (*end) end = &(*end)->next;
    *end = t;
    return t;
}

static void sched_drop_thread(SchedThread *t) {
    SchedThread **p = &s_sched_threads;
    while (*p != t) p = &(*p)->next;
    *p = t->next;
    t->next = s_sched_free;
    s_sched_free = t;
}

/* The entry of the thread about to be started, NULL without a schedule. */
static SchedThread *sched_starts(void) {
    return iron_sched_on && t_sched ? sched_new_thread() : NULL;
}
/* pthread_create has answered. */
static void sched_started(SchedThread *t, pthread_t thread, bool ok) {
    if (!t) return;
    if (!ok) { sched_drop_thread(t); return; }
    /* What the new thread does before its turn (its stack, its first malloc)
     * is over before this one goes on. */
    while (!__atomic_load_n(&t->arrived, __ATOMIC_ACQUIRE)) sched_yield();
    t->thread = thread;
    t->state = SCHED_READY;
    sched_point(false);
}
/* In the new thread, before anything of the program: it waits for its turn. */
static void sched_thread_begin(SchedThread *t) {
    if (!t) return;
    t_sched = t;
    __atomic_store_n(&t->arrived, 1, __ATOMIC_RELEASE);
    sched_park(t);
    sched_see_off();
}
/* Last in the thread. */
static void sched_thread_end(void) {
    SchedThread *self = t_sched;
    if (!self) return;
    t_sched = NULL;
    self->state = SCHED_ENDED;
    sched_wake(SCHED_ON_THREAD, self, true);
    if (self->detached) sched_drop_thread(self);
    SchedThread *next = sched_choose(NULL);
#ifdef __linux__
    s_sched_leaving = (long)syscall(SYS_gettid);
#endif
    sched_hand(self, next);
}

static SchedThread *sched_find(pthread_t thread) {
    if (!iron_sched_on || !t_sched) return NULL;
    for (SchedThread *t = s_sched_threads; t; t = t->next)
        if (t->id != 0 && !t->detached && pthread_equal(t->thread, thread)) return t;
    return NULL;
}
/* Before pthread_join: returns when the thread has ended. */
static void sched_join(pthread_t thread) {
    SchedThread *t = sched_find(thread);
    if (!t) return;
    while (t->state != SCHED_ENDED) {
        sched_waits(t_sched, SCHED_ON_THREAD, t, SCHED_NO_DEADLINE);
        sched_wait(t_sched);
    }
    sched_drop_thread(t);
}
static void sched_detach(pthread_t thread) {
    SchedThread *t = sched_find(thread);
    if (!t) return;
    t->detached = true;
    if (t->state == SCHED_ENDED) sched_drop_thread(t);
}

static void sched_set_name(const char *name) {
    SchedThread *t = iron_sched_on ? t_sched : NULL;
    if (!t || t->id == 0) return;
    size_t i = 0;
    for (; name[i] && i + 1 < sizeof(t->name); i++) t->name[i] = name[i];
    t->name[i] = 0;
}

/* ── Start ───────────────────────────────────────────────────────────────── */

static void sched_print_trace(void) {
    fprintf(stderr, "schedule %llu: %llu switches, trace %016llx, %.3f ms\n",
            (unsigned long long)s_sched_seed, (unsigned long long)s_sched_switches,
            (unsigned long long)s_sched_trace, (double)s_sched_now / 1e6);
}

void iron_sched_init_from_env(void) {
    const char *text = getenv("IRON_SCHEDULE");
    if (iron_sched_on || !text || !*text) return;
    char *end = NULL;
    errno = 0;
    unsigned long long seed = strtoull(text, &end, 10);
    if (errno != 0 || *end || text[0] < '0' || text[0] > '9') {
        fprintf(stderr, "iron: IRON_SCHEDULE is a whole number from 0 to 18446744073709551615, "
                        "not \"%s\"\n", text);
        exit(2);
    }
    s_sched_seed = seed;
    s_sched_rng = seed;
    /* Some races need a switch at every point, others a long run between
     * two: the seed chooses that as well. */
    static const unsigned switch_in[] = { 1, 2, 4, 16 };
    static const unsigned shared_in[] = { 2, 3, 8, 32 };
    static const uint32_t gap[] = { 32, 256, 2048, 16384 };
    s_sched_switch_in = switch_in[sched_below(4)];
    s_sched_shared_in = shared_in[sched_below(4)];
    s_sched_gap = gap[sched_below(4)];
    sched_new_gap();
    t_sched = sched_new_thread();
    t_sched->state = SCHED_READY;
    memcpy(t_sched->name, "main", 5);
    iron_sched_on = true;
    const char *trace = getenv("IRON_SCHEDULE_TRACE");
    if (trace && strcmp(trace, "1") == 0) atexit(sched_print_trace);
}

#if defined(__clang__)
#pragma clang attribute pop
#pragma clang attribute pop
#endif
