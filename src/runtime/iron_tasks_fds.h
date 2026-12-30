/* Virtual tasks that wait for a descriptor (#3655): part of iron_tasks_impl.h.
 *
 * A task that would block in poll(2) gives its carrier back instead. All of
 * them share one epoll set. A descriptor is armed there for one report each
 * time somebody waits for it, so nothing has to be known about when it is
 * closed and its number given out again: a report that is left over from
 * before only makes a task look once more.
 *
 * Who looks at the set: up to two idle carriers sleep in it (the watchers)
 * instead of on their own park. Two, so that when one goes to run the task it
 * woke the other still watches, and nobody has to be woken for that. Busy
 * carriers look between two tasks, and the monitor when all of them stay in
 * theirs. */
#include <limits.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>

#define FD_READS  1u
#define FD_WRITES 2u
#define FD_PAGE   256
#define FD_PAGES  4096          /* numbers from 1048576 on are waited for in poll */
#define FD_BELL   UINT64_MAX
#define FD_BATCH  64
#ifndef FD_WATCHERS
#define FD_WATCHERS 2
#endif
/* A busy carrier asks the system at most this often (vt_ticks, some 10 us). */
#define FD_LOOK_TICKS 30000

typedef struct {
    iron_spin_t      lock;
    bool             known;     /* the set had it once: only which call is tried first */
    uint32_t         wanted;    /* FD_*: armed and not reported yet */
    _Atomic uint32_t seq[2];    /* reports for reading, for writing: tasks wait on them */
} VtFd;

static _Atomic(VtFd *)  s_fd_pages[FD_PAGES];
static _Atomic int      s_fd_set = -1;
static int              s_fd_bell = -1;
static _Atomic int      s_fd_waits;         /* tasks that wait for a descriptor */
static _Atomic uint64_t s_fd_looked;        /* vt_ticks of the last look */
/* Under s_idle_lock (read without it as a hint). A carrier that is in the set
 * is counted by one of the two: the second are the ones that were given work
 * by carrier_wanted and have not noticed yet, whichever they turn out to be. */
static _Atomic int      s_watching;
static int              s_rung;

static bool lot_sleep_if(_Atomic uint32_t *word, uint32_t seen, uint64_t deadline);
static void lot_wake(const void *addr, bool all);

static VtFd *fd_entry(int fd, bool make) {
    if (fd < 0 || fd >= FD_PAGE * FD_PAGES) return NULL;
    _Atomic(VtFd *) *at = &s_fd_pages[fd / FD_PAGE];
    VtFd *page = atomic_load(at);
    if (!page && make) {
        VT_QUIET_BEGIN();
        VtFd *made = calloc(FD_PAGE, sizeof(*made));
        if (made && !atomic_compare_exchange_strong(at, &page, made)) free(made);
        else page = made;
        VT_QUIET_END();
    }
    return page ? &page[fd % FD_PAGE] : NULL;
}

/* The set, made by the first task that waits. */
static bool fds_open(void) {
    static iron_spin_t lock = IRON_SPIN_INIT;
    if (atomic_load(&s_fd_set) >= 0) return true;
    vt_lock(&lock);
    if (atomic_load(&s_fd_set) < 0) {
        int set = epoll_create1(EPOLL_CLOEXEC), bell = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        struct epoll_event ev = { .events = EPOLLIN | EPOLLET, .data.u64 = FD_BELL };
        if (set >= 0 && bell >= 0 && epoll_ctl(set, EPOLL_CTL_ADD, bell, &ev) == 0) {
            s_fd_bell = bell;
            atomic_store(&s_fd_set, set);
        } else {
            if (set >= 0) close(set);
            if (bell >= 0) close(bell);
        }
    }
    vt_unlock(&lock);
    return atomic_load(&s_fd_set) >= 0;
}

/* Wakes one carrier that sleeps in the set. */
static void fds_ring(void) {
    uint64_t one = 1;
    VT_QUIET_BEGIN();
    ssize_t n = write(s_fd_bell, &one, sizeof(one));
    (void)n;
    VT_QUIET_END();
}

/* Under the lock of `e`. */
static bool fd_arm(VtFd *e, int fd) {
    struct epoll_event ev = {
        .events = EPOLLONESHOT | (e->wanted & FD_READS ? EPOLLIN | EPOLLRDHUP : 0) |
                  (e->wanted & FD_WRITES ? EPOLLOUT : 0),
        .data.u64 = (uint64_t)fd
    };
    int set = atomic_load(&s_fd_set);
    if (e->known && epoll_ctl(set, EPOLL_CTL_MOD, fd, &ev) == 0) return true;
    e->known = epoll_ctl(set, EPOLL_CTL_ADD, fd, &ev) == 0 ||
               (errno == EEXIST && epoll_ctl(set, EPOLL_CTL_MOD, fd, &ev) == 0);
    return e->known;
}

/* What the set has reported. */
static void fds_told(const struct epoll_event *evs, int n) {
    for (int i = 0; i < n; i++) {
        if (evs[i].data.u64 == FD_BELL) continue;
        VtFd *e = fd_entry((int)evs[i].data.u64, false);
        uint32_t ev = evs[i].events, both = ev & (EPOLLERR | EPOLLHUP);
        uint32_t is = (both || (ev & (EPOLLIN | EPOLLRDHUP)) ? FD_READS : 0) |
                      (both || (ev & EPOLLOUT) ? FD_WRITES : 0);
        VT_QUIET_BEGIN();
        vt_lock(&e->lock);
        is &= e->wanted;
        e->wanted &= ~is;
        if (e->wanted) (void)fd_arm(e, (int)evs[i].data.u64);
        vt_unlock(&e->lock);
        VT_QUIET_END();
        for (int k = 0; k < 2; k++) {
            if (!(is & (1u << k))) continue;
            atomic_fetch_add(&e->seq[k], 1);
            lot_wake(&e->seq[k], true);
        }
    }
}

/* A look without waiting, between two tasks. */
static void fds_look(bool now) {
    if (atomic_load_explicit(&s_fd_waits, memory_order_relaxed) == 0) return;
    uint64_t last = atomic_load_explicit(&s_fd_looked, memory_order_relaxed), at = vt_ticks();
    if (!now && at - last < FD_LOOK_TICKS) return;
    if (!atomic_compare_exchange_strong(&s_fd_looked, &last, at)) return;
    struct epoll_event evs[FD_BATCH];
    VT_QUIET_BEGIN();
    int n = epoll_wait(atomic_load(&s_fd_set), evs, FD_BATCH, 0);
    VT_QUIET_END();
    /* The bell is for a carrier that sleeps in the set, and rings once. */
    for (int i = 0; i < n; i++) if (evs[i].data.u64 == FD_BELL) fds_ring();
    if (n > 0) fds_told(evs, n);
}

/* Sleeps in the set until something is reported or `until`. */
static int fds_sleep(struct epoll_event *evs, uint64_t until) {
    static _Atomic bool coarse;         /* before Linux 5.11, and under valgrind */
    int n, set = atomic_load(&s_fd_set);
    uint64_t now = until == VT_NEVER ? 0 : vt_now(), left = until > now ? until - now : 0;
    VT_QUIET_BEGIN();
#ifdef SYS_epoll_pwait2
    if (!atomic_load_explicit(&coarse, memory_order_relaxed)) {
        struct timespec ts = { (time_t)(left / 1000000000u), (long)(left % 1000000000u) };
        n = (int)syscall(SYS_epoll_pwait2, set, evs, FD_BATCH, until == VT_NEVER ? NULL : &ts, NULL, (size_t)0);
        if (n >= 0 || errno == EINTR) goto done;
        atomic_store_explicit(&coarse, true, memory_order_relaxed);
    }
#endif
    uint64_t ms = (left + 999999) / 1000000;
    n = epoll_wait(set, evs, FD_BATCH, until == VT_NEVER ? -1 : ms > 1000000 ? 1000000 : (int)ms);
#ifdef SYS_epoll_pwait2
done:
#endif
    VT_QUIET_END();
    return n;
}

/* An idle carrier is woken to watch: a task is about to wait and its own
 * carrier may be busy for long. */
static void watcher_wanted(void) {
    if (atomic_load(&s_fd_waits) == 0 || atomic_load(&s_watching) > 0) return;
    vt_lock(&s_idle_lock);
    Carrier *c = atomic_load(&s_watching) == 0 ? s_idle : NULL;
    if (c) idle_take(c);
    vt_unlock(&s_idle_lock);
    if (c) os_wake(&c->park);
}

/* The end of the program: the descriptors go too. */
static void fds_close(void) {
    int set = atomic_exchange(&s_fd_set, -1);
    if (set < 0) return;
    VT_QUIET_BEGIN();
    close(set);
    close(s_fd_bell);
    s_fd_bell = -1;
    for (int i = 0; i < FD_PAGES; i++) free(atomic_exchange(&s_fd_pages[i], NULL));
    VT_QUIET_END();
}

/* An answer often comes within microseconds, and a thread that sleeps on its
 * own descriptor has it soonest: the set costs two more system calls and a
 * wake-up between carriers. So while this carrier has nothing else to do and
 * another one is idle, it waits itself for a moment. What becomes ready
 * meanwhile goes to the others, as in a call that blocks, and only half of the
 * carriers may do this at a time. */
#ifndef FD_DIRECT_NS
#define FD_DIRECT_NS 1000000
#endif
static _Atomic int s_fd_direct;

/* IRON_FD_SYSTEM: not now, or not ready yet. */
static int fd_direct(int fd, short events, int64_t timeout_ms) {
    Carrier *c = carrier_here();
    if (atomic_load(&s_nidle) == 0 || atomic_load(&c->ready.count) || atomic_load(&s_new.count) ||
        atomic_load(&s_woken.count)) return IRON_FD_SYSTEM;
    if (atomic_fetch_add(&s_fd_direct, 1) >= s_carriers_base / 2) {
        atomic_fetch_sub(&s_fd_direct, 1);
        return IRON_FD_SYSTEM;
    }
    static IronBlockSite site;
    struct pollfd p = { .fd = fd, .events = events };
    int64_t ns = timeout_ms > FD_DIRECT_NS / 1000000 ? FD_DIRECT_NS : timeout_ms * 1000000;
    struct timespec ts = { 0, (long)ns };
    VT_QUIET_BEGIN();
    atomic_store_explicit(&c->in_call, (uintptr_t)&site + 1, memory_order_relaxed);
    atomic_fetch_add(&s_handed, 1);
    int n = ppoll(&p, 1, &ts, NULL);
    atomic_fetch_sub(&s_handed, 1);
    atomic_store_explicit(&c->in_call, 0, memory_order_relaxed);
    VT_QUIET_END();
    atomic_fetch_sub(&s_fd_direct, 1);
    return n > 0 ? IRON_FD_READY : n < 0 ? IRON_FD_LOOK : IRON_FD_SYSTEM;
}

int iron_task_fd_wait(int fd, short events, int64_t timeout_ms, bool (*over)(const void *),
                      const void *what) {
    IronVt *v = vt_here();
    if (!v || iron_sched_on || timeout_ms <= 0 || (events != POLLIN && events != POLLOUT)) return IRON_FD_SYSTEM;
    VtFd *e = fds_open() ? fd_entry(fd, true) : NULL;
    if (!e) return IRON_FD_SYSTEM;
    uint64_t now = vt_now(), until = now + (uint64_t)timeout_ms * 1000000u;
    if (over && over(what)) return IRON_FD_OVER;
    int direct = fd_direct(fd, events, timeout_ms);
    if (direct != IRON_FD_SYSTEM) return direct;
    int k = events == POLLIN ? 0 : 1;
    uint32_t seen = atomic_load(&e->seq[k]);
    atomic_fetch_add(&s_fd_waits, 1);
    VT_QUIET_BEGIN();
    vt_lock(&e->lock);
    e->wanted |= 1u << k;
    bool armed = fd_arm(e, fd);
    if (!armed) e->wanted &= ~(1u << k);
    vt_unlock(&e->lock);
    VT_QUIET_END();
    int how = IRON_FD_SYSTEM;           /* (a file: epoll takes none) */
    if (armed) {
        watcher_wanted();
        /* Who ends the wait says so first and then wakes: a word said before
         * this look is seen here, one said after it changes `seq`. */
        how = IRON_FD_OVER;
        carrier_here()->to_fd = true;
        if (!over || !over(what)) how = lot_sleep_if(&e->seq[k], seen, until) ? IRON_FD_LOOK : IRON_FD_LATE;
    }
    atomic_fetch_sub(&s_fd_waits, 1);
    return how;
}

void iron_task_fd_wake(int fd) {
    if (atomic_load(&s_fd_set) < 0) return;
    VtFd *e = fd_entry(fd, false);
    if (!e) return;
    for (int k = 0; k < 2; k++) {
        atomic_fetch_add(&e->seq[k], 1);
        lot_wake(&e->seq[k], true);
    }
}

int iron_task_epoll_wait(int set, struct epoll_event *events, int max, int timeout_ms) {
    int n = epoll_wait(set, events, max, 0);
    if (n != 0 || timeout_ms == 0) return n;
    uint64_t start = vt_now();
    int64_t left = timeout_ms < 0 ? INT_MAX : timeout_ms;
    for (;;) {
        /* The set can be read when it has something to report. Another task
         * may have taken it. (A cancelled group does not end this wait: the
         * callers look at that themselves, between waits, or not at all.) */
        int how = iron_task_fd_wait(set, POLLIN, left, NULL, NULL);
        if (how == IRON_FD_SYSTEM) return epoll_wait(set, events, max, timeout_ms < 0 ? -1 : (int)left);
        n = epoll_wait(set, events, max, 0);
        if (n != 0 || (how != IRON_FD_LOOK && how != IRON_FD_READY)) return n;
        if (timeout_ms < 0) continue;
        int64_t gone = (int64_t)((vt_now() - start) / 1000000);
        if (gone >= timeout_ms) return 0;
        left = timeout_ms - gone;
    }
}
