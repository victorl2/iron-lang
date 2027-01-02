/* iron_threads.c — Threading primitives for the Iron runtime.
 *
 * Implements:
 *   Iron_Pool    — fixed-size thread pool; jobs start in the order of their submits
 *   Iron_Handle  — future for the spawn/await pattern
 *   Iron_Channel — bounded ring-buffer with blocking send/recv
 *   Iron_Mutex   — value-wrapping mutex
 *   Lock/CondVar — thin pthread wrappers
 *
 * All synchronization is via POSIX pthreads.
 */

#include "iron_runtime.h"
#include "runtime/iron_sched.h"

#include <stdlib.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
  #include <windows.h>
#else
  #include <unistd.h>
  #include <time.h>
  #include <errno.h>
#endif

/* Cap global pool worker count under Emscripten (WEB-RUNTIME-03).
 *
 * navigator.hardwareConcurrency can report 12-16 on modern hardware,
 * and each Web Worker carries WASM memory + JS heap overhead on top of
 * a real OS thread. Firefox's default dom.workers.maxPerDomain is 20,
 * so spawning cpu_count-1 workers can exhaust the per-origin budget.
 *
 * 4 matches the default Iron_global_pool worker count that game
 * developers expect and covers typical parallel-for workloads without
 * saturating the browser's per-origin worker pool.
 *
 * Kept private to this translation unit (not exported from
 * iron_runtime.h) because no other compilation unit has a legitimate
 * reason to know the cap.
 */
#define IRON_WEB_MAX_WORKERS 4

/* ── Iron_monotonic_now_ms (INFRA-09 foundation) ─────────────────────────── */

#ifdef _WIN32
uint64_t Iron_monotonic_now_ms(void) {
    /* GetTickCount64 is monotonic (never goes backwards, unaffected by
     * wall-clock adjustments) and returns milliseconds since system boot. */
    return (uint64_t)GetTickCount64();
}
#else
uint64_t Iron_monotonic_now_ms(void) {
    uint64_t ns;
    if (iron_sched_clock(false, &ns)) return ns / 1000000u;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}
#endif

/* ── iron_cond_timedwait_ms — bounded condvar wait ────────────────────────── */

/* iron_cond_timedwait_ms lives in iron_os.c with the other lock primitives. */

/* ── Global pool instances ───────────────────────────────────────────────── */

Iron_Pool *Iron_global_pool = NULL;
Iron_Pool *Iron_io_pool     = NULL;

/* ── Iron_Pool internals ─────────────────────────────────────────────────── */

typedef struct IronTaskToken IronTaskToken;

/* The task this thread runs, or runs a turn of a parallel for of, when it
 * was started in a TaskGroup (#3348); NULL otherwise. */
#ifdef IRON_TASKS_VIRTUAL
/* What this file keeps for each task (iron_task_locals.h). The worker's pool
 * and lane stay thread-local: no virtual thread runs on a worker. */
struct RunningTask;
typedef struct {
    const void *lock;
    int64_t     rank;
    const char *kind;
    const char *file;
    int         line;
    bool        shared;
} RankHeldTl;
typedef struct {
    IronTaskToken      *token;
    struct RunningTask *running;
    RankHeldTl         *ranks;
    size_t              ranks_count;
    size_t              ranks_cap;
    RankHeldTl          ranks_first[8];
} ThreadsTl;
_Static_assert(sizeof(ThreadsTl) <= sizeof(IronTlThreads), "fits");
#define THREADS_TL ((ThreadsTl *)(void *)&iron_tl()->threads)
#define current_token (THREADS_TL->token)
#else
static _Thread_local IronTaskToken *current_token;
#endif

typedef struct {
    void          (*fn)(void *arg);
    void           *arg;
    Iron_PoolWait  *wait;  /* optional — Iron_pool_submit_wait binds this */
    Iron_PoolGroup *group; /* optional — Iron_pool_submit_group binds this */
    void           *lent;  /* a task without a handle: what its starter told (iron_lent_tell) */
    uint64_t        ticket; /* which submit it is: Iron_pool_mark_leaked names it */
    IronTaskToken  *token; /* a turn of a parallel for: the task the loop is in (#3348) */
} Iron_WorkItem;

/* What a worker of an elastic pool is running, on that worker's stack and
 * linked from the pool while the work runs, under the pool's lock. `leaked`
 * says that the work and its worker are counted out already. */
typedef struct Iron_PoolRunning {
    uint64_t                 ticket;
    bool                     leaked;
    struct Iron_PoolRunning *next;
} Iron_PoolRunning;

/* A circular buffer. */
typedef struct {
    Iron_WorkItem *items;
    int            head;
    int            tail;
    int            count;
    int            capacity;
} JobQueue;

/* One of the queues of a fixed pool (#3580): each worker has one for the
 * jobs that are submitted on it, and all other threads share the first.
 * What a taker reads without the lock, `oldest`, is on another cache line
 * than what only the worker writes. */
typedef struct PoolLane {
    _Alignas(IRON_CACHELINE) iron_mutex_t lock;
    JobQueue          jobs;
    bool              listed;    /* in pool->listed: it had a job once */
    _Atomic int       waiting;   /* jobs.count, for who has not the lock */
    _Atomic uint64_t  submitted; /* jobs ever put in */
    Iron_Pool        *pool;
    _Alignas(IRON_CACHELINE) _Atomic uint64_t oldest; /* the ticket at the head, or NO_JOB */
    _Alignas(IRON_CACHELINE) _Atomic uint64_t finished; /* jobs counted as done here */
} PoolLane;
#define NO_JOB UINT64_MAX

struct Iron_Pool {
    /* What every submit and every worker reads, and hardly anything writes. */
    const char      *name;
    iron_thread_t   *threads;
    int              thread_count;
    bool             is_elastic;
    _Atomic bool     started;    /* fixed pool: workers spawned (on first submit) */

    /* Fixed pool, from the first submit on. `lanes[0]` is that of the
     * threads that are not its workers. */
    PoolLane        *lanes;
    PoolLane       **listed;     /* the lanes that had a job, `nlisted` of them */
    _Atomic int      nlisted;
    _Atomic int      enders;     /* threads that wait for every job to end */

    /* Each submit writes this one, on a cache line that holds nothing else. */
    char             apart[IRON_CACHELINE];
    _Atomic uint64_t last_ticket;  /* of the newest submit */
    char             apart_too[IRON_CACHELINE];

    JobQueue         jobs;       /* elastic pool; a fixed pool has lanes */
    iron_mutex_t     lock;
    iron_cond_t      work_ready;
    iron_cond_t      work_done;
    int              pending;    /* elastic pool */
    bool             shutdown;

    /* ── Phase 59 P01b: elastic mode ─────────────────────────────────────
     * When is_elastic is true, workers are spawned on demand (0..max_threads)
     * and self-retire after idle_timeout_ms of no work. idle_threads counts
     * workers waiting for work_ready, in a fixed pool too: a submit wakes
     * one when there is one, and an elastic pool's submit spawns a worker
     * when there is none. thread_slots_cap is the
     * total capacity of the threads[] array; slots cleared to {0} when a
     * worker retires or leaks so replacements can reuse the slot.
     */
    int              max_threads;
    _Atomic int      idle_threads;
    int              waking;     /* of those, woken and not running yet */
    int              idle_timeout_ms;
    int              thread_slots_cap;
    int              leaked_count;
    Iron_PoolRunning *running;     /* elastic: what the workers are running */

    /* What the tasks of the pool that are done tell whoever ends the pool
     * and so waits for them (iron_lent_told_add, under `lock`), or NULL.
     * Only the program's own pools end. */
    void            *lent;
};

/* ── Iron_PoolWait internals (Phase 59 P01b) ─────────────────────────────── */

struct Iron_PoolWait {
    iron_mutex_t  lock;
    iron_cond_t   cond;
    bool          completed;
    bool          abandoned;
    void         *result;
    void        (*result_destructor)(void*);
};

/* ── Tasks still running at program end (#1929) ──────────────────────────────
 * Task bodies that have been started or queued and have not finished, in
 * two counts: the jobs of the program's own pools (`Pool(name, workers)`),
 * and the others, which are a spawn on its own thread and a job of the
 * global pool. The jobs of the runtime's io pool are its own blocking
 * calls, read no global of the program and are not counted.
 *
 * The generated `main` releases the program's globals only when both are
 * zero: a task that is still running reads them until the process ends.
 * A task counts as finished before the code that waits for it is woken
 * (an `await`, a pool's barrier or destructor, a parallel for), so a
 * program that waits for everything it started always sees zero. Once
 * main sees zero no task exists to start another one.
 *
 * A pool that is still open when main returns and has jobs left belongs
 * to a global: releasing the globals would end it, and its end waits for
 * its jobs. Those jobs are waited for first, while every global is
 * intact, unless one of the other tasks is running: such a task is
 * stopped with the program, and the program does not wait for it. */
static _Atomic uint64_t s_tasks_other;

/* Starting and finishing a pool job can happen on different workers, or
 * on a thread that is waiting for the result. Account at the same two
 * points as before, independently of the lifetime of a queue entry.
 * Spread writers across cache lines. Reusing one is safe, even if its
 * previous writer is still running. */
enum { TASK_LINES = 64 };
typedef struct {
    _Alignas(IRON_CACHELINE) _Atomic uint64_t started;
    _Atomic uint64_t finished;
} TaskLine;
static TaskLine s_pool_tasks[TASK_LINES];
static _Atomic unsigned s_next_line;

static inline TaskLine *task_line(void) {
    static _Thread_local TaskLine *line;
    if (!line) {
        unsigned i = atomic_fetch_add_explicit(&s_next_line, 1, memory_order_relaxed);
        line = &s_pool_tasks[i % TASK_LINES];
    }
    return line;
}

uint64_t iron_pool_test_starts(void) {
    return atomic_load(&task_line()->started);
}

/* Sample the other tasks between finishes and starts. At that instant
 * the number of starts is at most the sum we read and the number of
 * finishes at least the sum we read. Equality proves no job was live
 * then. A task counts its children before it ends, including a pool
 * job that starts an ordinary task or the other way around. */
typedef enum { TASKS_NONE, TASKS_POOL, TASKS_OTHER } TaskState;
static TaskState exit_task_state(void) {
    uint64_t finished = 0, started = 0;
    for (int i = 0; i < TASK_LINES; i++)
        finished += atomic_load(&s_pool_tasks[i].finished);
    if (atomic_load(&s_tasks_other)) return TASKS_OTHER;
    for (int i = 0; i < TASK_LINES; i++)
        started += atomic_load(&s_pool_tasks[i].started);
    return finished == started ? TASKS_NONE : TASKS_POOL;
}

static _Atomic bool s_exit_waiting;
static iron_mutex_t s_exit_lock;
static iron_cond_t  s_exit_cond;
static bool s_exit_with_tasks;

static void run_pool_handle(void *work);
static bool handle_claim(Iron_Handle *h);
static bool handle_claimed_by_waiter(const Iron_Handle *h);
static void handle_entry_gone(Iron_Handle *h);

static void exit_waiter_wake(void) {
    if (!atomic_load(&s_exit_waiting)) return;
    IRON_MUTEX_LOCK(s_exit_lock);
    IRON_COND_BROADCAST(s_exit_cond);
    IRON_MUTEX_UNLOCK(s_exit_lock);
}

/* `own_pool`: a job of one of the program's own pools. */
static inline void task_begin(bool own_pool) {
    if (own_pool) {
        atomic_fetch_add(&task_line()->started, 1);
    } else {
        atomic_fetch_add(&s_tasks_other, 1);
        exit_waiter_wake();
    }
}
static inline void task_end(bool own_pool) {
    if (own_pool) {
        atomic_fetch_add(&task_line()->finished, 1);
        exit_waiter_wake();
    } else {
        atomic_fetch_sub(&s_tasks_other, 1);
    }
}
static inline bool pool_is_own(const Iron_Pool *pool) {
    return pool && pool != Iron_global_pool;
}
/* A pool item is counted here unless it runs a task handle, which counts
 * itself (it ends before its `await` is woken, which is before the item
 * returns). */
static inline bool pool_item_counted(const Iron_Pool *pool, void (*fn)(void *)) {
    return pool != Iron_io_pool && fn != run_pool_handle;
}

bool iron_runtime_tasks_running(void) {
    TaskState state = exit_task_state();
    if (state == TASKS_POOL) {
        IRON_MUTEX_LOCK(s_exit_lock);
        atomic_store(&s_exit_waiting, true);
        while ((state = exit_task_state()) == TASKS_POOL) {
            iron_sched_why("the jobs of a pool that is a global", NULL);
            IRON_COND_WAIT(s_exit_cond, s_exit_lock);
        }
        atomic_store(&s_exit_waiting, false);
        IRON_MUTEX_UNLOCK(s_exit_lock);
    }
    if (state == TASKS_NONE) return false;
    s_exit_with_tasks = true;
    return true;
}

bool iron_runtime_exit_with_tasks(void) {
    return s_exit_with_tasks;
}

/* An item was queued: wakes a worker for it, unless as many are on their
 * way already as there are items, or none sleeps. Called with pool->lock
 * held. */
static void pool_wake_locked(Iron_Pool *pool, int queued) {
    if (pool->idle_threads <= pool->waking || queued <= pool->waking) return;
    pool->waking++;
    IRON_COND_SIGNAL(pool->work_ready);
}

/* A worker is back from its wait, for whatever reason. */
static void pool_awake_locked(Iron_Pool *pool) {
    pool->idle_threads--;
    if (pool->waking > 0) pool->waking--;
}

static void queue_init(JobQueue *q, int capacity) {
    q->head = q->tail = q->count = 0;
    q->capacity = capacity;
    q->items = (Iron_WorkItem *)malloc((size_t)capacity * sizeof(Iron_WorkItem));
    if (!q->items) iron_oom_abort("iron_threads.c:queue_init");
}

/* An entry of the queue whose task a waiting worker has run already
 * (help_queued_handle). */
static bool pool_item_spent(const Iron_WorkItem *item) {
    return item->fn == run_pool_handle && handle_claimed_by_waiter((const Iron_Handle *)item->arg);
}

/* Expand the circular-buffer work queue to double its capacity. */
static void queue_grow(JobQueue *q) {
    int new_cap = q->capacity * 2;
    /* FIX-02: replace silent-drop fallback with iron_oom_abort (AUDIT-06 §22). */
    Iron_WorkItem *new_q = (Iron_WorkItem *)malloc(
        (size_t)new_cap * sizeof(Iron_WorkItem));
    if (!new_q) iron_oom_abort("iron_threads.c:queue_grow");

    /* Copy items from circular buffer to linear new buffer */
    for (int i = 0; i < q->count; i++) {
        new_q[i] = q->items[(q->head + i) % q->capacity];
    }
    free(q->items);
    q->items    = new_q;
    q->head     = 0;
    q->tail     = q->count;
    q->capacity = new_cap;
}

/* Room for one more item; returns how many entries went. The entries at
 * the end of the queue whose task has run go first: a task that starts
 * another and awaits it leaves one each time. A full queue is swept of all
 * of them, and grows when half of it or more is still to run, so its size
 * follows the tasks that wait and not the ones that ran. */
static int queue_room(JobQueue *q) {
    int gone = 0;
    while (q->count > 0) {
        int last = q->tail == 0 ? q->capacity - 1 : q->tail - 1;
        if (!pool_item_spent(&q->items[last])) break;
        handle_entry_gone((Iron_Handle *)q->items[last].arg);
        gone++;
        q->tail = last;
        q->count--;
    }
    if (q->count < q->capacity) return gone;

    int kept = 0;
    for (int i = 0; i < q->count; i++) {
        Iron_WorkItem item = q->items[(q->head + i) % q->capacity];
        if (pool_item_spent(&item)) {
            handle_entry_gone((Iron_Handle *)item.arg);
            gone++;
        } else {
            q->items[(q->head + kept++) % q->capacity] = item;
        }
    }
    q->count = kept;
    q->tail  = (q->head + kept) % q->capacity;
    if (kept >= q->capacity / 2) queue_grow(q);
    return gone;
}

static void queue_put(JobQueue *q, const Iron_WorkItem *item) {
    q->items[q->tail] = *item;
    if (++q->tail == q->capacity) q->tail = 0;
    q->count++;
}

static Iron_WorkItem queue_take(JobQueue *q) {
    Iron_WorkItem item = q->items[q->head];
    if (++q->head == q->capacity) q->head = 0;
    q->count--;
    return item;
}

/* Remove an item out of FIFO order, for the waiter of its group. */
static Iron_WorkItem queue_take_at(JobQueue *q, int k) {
    Iron_WorkItem item = q->items[(q->head + k) % q->capacity];
    for (int j = k; j < q->count - 1; j++) {
        q->items[(q->head + j) % q->capacity] = q->items[(q->head + j + 1) % q->capacity];
    }
    q->tail = (q->tail + q->capacity - 1) % q->capacity;
    q->count--;
    return item;
}

/* Only a worker can help a nested await on its own named pool. An external
 * caller must not run queued tasks on its thread. */
static _Thread_local Iron_Pool *current_worker_pool;

/* What a task of `pool` that is done tells who ends the pool; `told` is
 * given up. */
static void pool_lent_add(Iron_Pool *pool, void *told) {
    if (!told) return;
    IRON_MUTEX_LOCK(pool->lock);
    iron_lent_told_add(&pool->lent, told);
    IRON_MUTEX_UNLOCK(pool->lock);
}

/* A task with a handle and a turn of a parallel `for` say themselves what
 * they were given and what they have to tell. */
static void pool_item_run(Iron_Pool *pool, Iron_WorkItem *item) {
    if (item->fn == run_pool_handle || item->group) {
        current_token = item->token;
        item->fn(item->arg);
        current_token = NULL;
        return;
    }
    IronLentTask was = iron_lent_task_begin(item->lent, false);
    item->fn(item->arg);
    void *told = iron_lent_task_end(was, item->lent);
    if (pool_is_own(pool)) pool_lent_add(pool, told);
    else iron_lent_told_free(told);
}

/* ── The lanes of a fixed pool (#3580) ────────────────────────────────────
 * Each worker puts the jobs it submits into a lane of its own, so the tasks
 * of a tree do not meet at one lock. A job is still started before every
 * job whose submit began after its own had ended:
 *
 * - all lanes number their jobs from one counter, under their own lock, and
 *   publish the number at their head;
 * - who takes a job reads what all lanes publish and picks the lowest, then
 *   reads them all again until two readings agree. One reading is not
 *   enough: a lane it has passed may get a job, and a later lane the next
 *   one, before it gets there. A job whose submit had ended before that of
 *   the picked one began is in sight for the whole second reading, or taken.
 *
 * The atomics here are sequentially consistent where two threads each write
 * one word and read the other's (sleeping, the end of the pool). */
static _Thread_local PoolLane *current_worker_lane;

/* After any change of the queue. Called with the lane's lock held. */
static void lane_publish(PoolLane *l) {
    atomic_store_explicit(&l->waiting, l->jobs.count, memory_order_relaxed);
    uint64_t head = l->jobs.count ? l->jobs.items[l->jobs.head].ticket : NO_JOB;
    if (atomic_load_explicit(&l->oldest, memory_order_relaxed) != head)
        atomic_store(&l->oldest, head);
}

static PoolLane *pool_oldest(Iron_Pool *pool, uint64_t *ticket) {
    PoolLane *found = NULL;
    uint64_t low = NO_JOB;
    int n = atomic_load(&pool->nlisted);
    for (int i = 0; i < n; i++) {
        iron_sched_point();
        uint64_t t = atomic_load(&pool->listed[i]->oldest);
        if (t < low) {
            low = t;
            found = pool->listed[i];
        }
    }
    *ticket = low;
    return found;
}

/* Every job that was submitted has ended. The finished ones are read first:
 * both counts only rise, and no job is finished before it is counted as
 * submitted, so when the sums agree nothing was left at a moment between
 * the two readings. */
static bool pool_all_done(Iron_Pool *pool) {
    if (!atomic_load(&pool->started)) return true;
    uint64_t finished = 0, submitted = 0;
    for (int i = 0; i <= pool->thread_count; i++) {
        iron_sched_point();
        finished += atomic_load(&pool->lanes[i].finished);
    }
    for (int i = 0; i <= pool->thread_count; i++) {
        iron_sched_point();
        submitted += atomic_load(&pool->lanes[i].submitted);
    }
    IRON_HB_AFTER(&pool->enders);
    return finished == submitted;
}

/* `n` jobs have ended, or their entries are gone (a waiter ran the task).
 * The last one wakes who waits for all: a waiter raises `enders` before it
 * counts, so one of the two sees the other. */
static void pool_jobs_ended(Iron_Pool *pool, PoolLane *l, int n) {
    IRON_HB_BEFORE(&pool->enders);
    atomic_fetch_add(&l->finished, (uint64_t)n);
    iron_sched_point();
    if (atomic_load(&pool->enders) == 0) return;
    IRON_MUTEX_LOCK(pool->lock);
    if (pool_all_done(pool)) IRON_COND_BROADCAST(pool->work_done);
    IRON_MUTEX_UNLOCK(pool->lock);
}

/* Takes the job at the head of the only lane that ever had one. An older
 * job in another lane would have put that lane on the list before the job
 * at this head was submitted, so the list is read after the head is held. */
static bool pool_take_only_lane(Iron_Pool *pool, Iron_WorkItem *item) {
    PoolLane *l = pool->listed[0];
    if (atomic_load(&l->oldest) == NO_JOB) return false;
    iron_sched_point();
    IRON_MUTEX_LOCK(l->lock);
    bool there = l->jobs.count > 0 && atomic_load(&pool->nlisted) == 1;
    if (there) {
        *item = queue_take(&l->jobs);
        lane_publish(l);
    }
    IRON_MUTEX_UNLOCK(l->lock);
    return there;
}

/* Takes the oldest job. False: there was none. */
static bool pool_take(Iron_Pool *pool, Iron_WorkItem *item) {
    if (atomic_load(&pool->nlisted) == 1 && pool_take_only_lane(pool, item)) return true;
    uint64_t ticket, again;
    PoolLane *l = pool_oldest(pool, &ticket);
    while (l) {
        PoolLane *l2 = pool_oldest(pool, &again);
        if (again != ticket) {
            l = l2;
            ticket = again;
            continue;
        }
        IRON_MUTEX_LOCK(l->lock);
        bool there = l->jobs.count > 0 && l->jobs.items[l->jobs.head].ticket == ticket;
        if (there) {
            *item = queue_take(&l->jobs);
            lane_publish(l);
        }
        IRON_MUTEX_UNLOCK(l->lock);
        if (there) return true;
        l = pool_oldest(pool, &ticket);
    }
    return false;
}

/* Worker thread entry point (fixed-size pools) */
static void *pool_worker(void *arg) {
    PoolLane *own = (PoolLane *)arg;
    Iron_Pool *pool = own->pool;
    current_worker_pool = pool;
    current_worker_lane = own;
    iron_thread_set_name(pool->name);

    for (;;) {
        Iron_WorkItem item;
        if (!pool_take(pool, &item)) {
            /* A named task leaves its name on the thread. The worker takes
             * the pool's name back before it sleeps, and not between two
             * tasks: a name is a system call. */
            iron_thread_set_name(pool->name);
            uint64_t ticket;
            bool work = false;
            IRON_MUTEX_LOCK(pool->lock);
            for (;;) {
                /* (raised before the lanes are read once more: a submit
                 * puts its job in and then reads this) */
                pool->idle_threads++;
                work = pool_oldest(pool, &ticket) != NULL;
                if (work || pool->shutdown) break;
                iron_sched_why("work", NULL);
                IRON_COND_WAIT(pool->work_ready, pool->lock);
                pool_awake_locked(pool);
            }
            pool->idle_threads--;
            IRON_MUTEX_UNLOCK(pool->lock);
            if (!work) return NULL;
            continue;
        }

        if (item.fn == run_pool_handle && !handle_claim((Iron_Handle *)item.arg)) {
            handle_entry_gone((Iron_Handle *)item.arg);
            pool_jobs_ended(pool, own, 1);
            continue;
        }

        /* Execute the work item (a named task renames the thread) */
        if (item.fn != run_pool_handle) iron_thread_set_name(pool->name);
        pool_item_run(pool, &item);
        if (pool_item_counted(pool, item.fn)) task_end(pool_is_own(pool));
        if (item.wait) {
            /* Treat ordinary submit on fixed pool as "worker finished the
             * work item" from the wait's perspective. NULL result since
             * the fn signature doesn't produce one. */
            Iron_poolwait_worker_finish(item.wait, NULL, NULL);
        }

        pool_jobs_ended(pool, own, 1);
        if (item.group) {
            IRON_MUTEX_LOCK(pool->lock);
            item.group->pending--;
            IRON_COND_BROADCAST(pool->work_done);
            IRON_MUTEX_UNLOCK(pool->lock);
        }
    }
}

/* Forward decl: elastic worker + spawn helper (defined below). */
static void *pool_worker_elastic(void *arg);
static void pool_spawn_elastic_worker_locked(Iron_Pool *pool);

/* ── Iron_Pool public API ────────────────────────────────────────────────── */

Iron_Pool *Iron_pool_create(const char *name, int thread_count) {
    if (thread_count < 1) thread_count = 1;

    /* FIX-02: replace Phase 65 soft-NULL returns with iron_oom_abort — callers
     * already dereference the result without a NULL guard. */
    Iron_Pool *pool = (Iron_Pool *)malloc(sizeof(Iron_Pool));
    if (!pool) iron_oom_abort("iron_threads.c:Iron_pool_create pool");

    pool->name             = name;
    pool->thread_count     = thread_count;
    pool->pending          = 0;
    pool->shutdown         = false;
    pool->is_elastic       = false;
    pool->max_threads      = thread_count;
    pool->idle_threads     = 0;
    pool->waking           = 0;
    pool->idle_timeout_ms  = 0;
    pool->thread_slots_cap = thread_count;
    pool->leaked_count     = 0;
    pool->running          = NULL;
    pool->last_ticket      = 0;
    pool->lent             = NULL;
    pool->lanes            = NULL;
    pool->listed           = NULL;
    atomic_init(&pool->nlisted, 0);
    atomic_init(&pool->enders, 0);

    memset(&pool->jobs, 0, sizeof pool->jobs);

    IRON_MUTEX_INIT(pool->lock);
    IRON_COND_INIT(pool->work_ready);
    IRON_COND_INIT(pool->work_done);

    pool->threads = (iron_thread_t *)malloc(
        (size_t)thread_count * sizeof(iron_thread_t));
    if (!pool->threads) iron_oom_abort("iron_threads.c:Iron_pool_create threads");

    /* The workers start with the first submit (pool_start), so a
     * program that never uses the pool stays single threaded: cheaper to
     * start, and LLDB on Windows crashes or hangs on `continue` in
     * multithreaded programs (#388). */
    pool->started = false;
    return pool;
}

/* Fixed pool: make the lanes and spawn the workers, with the first submit. */
static void pool_start(Iron_Pool *pool) {
    if (atomic_load_explicit(&pool->started, memory_order_acquire)) return;
    IRON_MUTEX_LOCK(pool->lock);
    if (!atomic_load_explicit(&pool->started, memory_order_relaxed)) {
        size_t n = (size_t)pool->thread_count + 1;
        pool->lanes = (PoolLane *)iron_mem_alloc_aligned(n * sizeof(PoolLane), IRON_CACHELINE);
        pool->listed = (PoolLane **)calloc(n, sizeof(PoolLane *));
        if (!pool->lanes || !pool->listed) iron_oom_abort("iron_threads.c:pool_start lanes");
        memset(pool->lanes, 0, n * sizeof(PoolLane));
        for (size_t i = 0; i < n; i++) {
            PoolLane *l = &pool->lanes[i];
            IRON_MUTEX_INIT(l->lock);
            l->pool = pool;
            atomic_store_explicit(&l->oldest, NO_JOB, memory_order_relaxed);
        }
        for (int i = 0; i < pool->thread_count; i++) {
            /* A thread the system refuses stops the program with the system's
             * reason and the pool's name; it used to be reported as out of
             * memory (#1878). */
            int rc = IRON_THREAD_CREATE(pool->threads[i], pool_worker, &pool->lanes[i + 1]);
            if (rc != 0) iron_thread_start_failed("pool", pool->name, rc);
        }
        atomic_store_explicit(&pool->started, true, memory_order_release);
    }
    IRON_MUTEX_UNLOCK(pool->lock);
}

/* The lane this thread submits to. */
static PoolLane *pool_own_lane(Iron_Pool *pool) {
    return current_worker_pool == pool ? current_worker_lane : &pool->lanes[0];
}

static uint64_t pool_submit_to_lane(Iron_Pool *pool, Iron_WorkItem item) {
    pool_start(pool);
    PoolLane *l = pool_own_lane(pool);
    if (pool_item_counted(pool, item.fn)) task_begin(pool_is_own(pool));

    IRON_MUTEX_LOCK(l->lock);
    int gone = 0;
    if (l->listed) {
        gone = queue_room(&l->jobs);
    } else {
        l->listed = true;
        queue_init(&l->jobs, 64);
        IRON_MUTEX_LOCK(pool->lock);
        int n = atomic_load_explicit(&pool->nlisted, memory_order_relaxed);
        pool->listed[n] = l;
        atomic_store(&pool->nlisted, n + 1);
        IRON_MUTEX_UNLOCK(pool->lock);
    }
    item.ticket = atomic_fetch_add(&pool->last_ticket, 1) + 1;
    queue_put(&l->jobs, &item);
    atomic_fetch_add(&l->submitted, 1);
    lane_publish(l);
    IRON_MUTEX_UNLOCK(l->lock);

    if (gone) pool_jobs_ended(pool, l, gone);
    iron_sched_point();
    /* (after the job is in sight; a worker that goes to sleep does the
     * reverse) */
    if (atomic_load(&pool->idle_threads) > 0) {
        IRON_MUTEX_LOCK(pool->lock);
        int queued = 0;
        for (int i = atomic_load(&pool->nlisted); i-- > 0;)
            queued += atomic_load_explicit(&pool->listed[i]->waiting, memory_order_relaxed);
        pool_wake_locked(pool, queued);
        IRON_MUTEX_UNLOCK(pool->lock);
    }
    return item.ticket;
}

static uint64_t pool_submit_elastic(Iron_Pool *pool, Iron_WorkItem item) {
    IRON_MUTEX_LOCK(pool->lock);
    pool->pending -= queue_room(&pool->jobs);
    item.ticket = ++pool->last_ticket;
    queue_put(&pool->jobs, &item);
    pool->pending++;
    if (item.group) item.group->pending++;
    if (pool_item_counted(pool, item.fn)) task_begin(pool_is_own(pool));

    /* Spawn a new worker on demand: if more items are queued than workers
     * parked in the timed wait AND we haven't hit max_threads, spawn now. A
     * worker that was woken for an earlier item still counts as parked
     * until it runs, and will take only that one (#3556). */
    if (pool->jobs.count > pool->idle_threads && pool->thread_count < pool->max_threads)
        pool_spawn_elastic_worker_locked(pool);
    pool_wake_locked(pool, pool->jobs.count);
    IRON_MUTEX_UNLOCK(pool->lock);
    return item.ticket;
}

static uint64_t pool_submit_item(Iron_Pool *pool, Iron_WorkItem item) {
    return pool->is_elastic ? pool_submit_elastic(pool, item) : pool_submit_to_lane(pool, item);
}

uint64_t Iron_pool_submit(Iron_Pool *pool, void (*fn)(void *), void *arg) {
    iron_elem_pins_share();
    if (!pool || !fn) return 0;
    /* (a task with a handle carries its own) */
    void *lent = NULL;
    if (fn != run_pool_handle) {
        (void)iron_lent_awaited_take();
        lent = iron_lent_tell();
    }
    return pool_submit_item(pool, (Iron_WorkItem){.fn = fn, .arg = arg, .lent = lent});
}

uint64_t Iron_pool_submit_wait(Iron_Pool *pool,
                               void (*fn)(void *),
                               void *arg,
                               Iron_PoolWait *wait) {
    iron_elem_pins_share();
    if (!pool || !fn) return 0;
    return pool_submit_item(pool, (Iron_WorkItem){.fn = fn, .arg = arg, .wait = wait});
}

void Iron_pool_submit_group(Iron_Pool *pool, void (*fn)(void *), void *arg,
                            Iron_PoolGroup *group) {
    iron_elem_pins_share();
    if (!pool || !fn) return;
    if (!pool->is_elastic) {
        IRON_MUTEX_LOCK(pool->lock);
        group->pending++;
        IRON_MUTEX_UNLOCK(pool->lock);
    }
    pool_submit_item(pool, (Iron_WorkItem){.fn = fn, .arg = arg, .group = group, .token = current_token});
}

/* Takes an item of `group` out of `q`. */
static bool queue_take_group(JobQueue *q, const Iron_PoolGroup *group, Iron_WorkItem *item) {
    for (int k = 0; k < q->count; k++) {
        if (q->items[(q->head + k) % q->capacity].group != group) continue;
        *item = queue_take_at(q, k);
        return true;
    }
    return false;
}

/* Wait until every item submitted with `group` has run. The waiter runs
 * the group's items still in the queue itself, so a parallel for nested in
 * another one (every worker busy in an outer chunk, each waiting on its
 * own inner loop) still makes progress. Only the group's own items are
 * taken: an unrelated item (a fire-and-forget spawn) may block for as long
 * as it likes. Pool-wide `pending` is not waited on, so a parallel for
 * inside a chunk, a spawned thread or alongside a running spawn does not
 * wait for work that is not its own. */
void Iron_pool_group_wait(Iron_Pool *pool, Iron_PoolGroup *group) {
    if (!pool || !group) return;
    IRON_MUTEX_LOCK(pool->lock);
    while (group->pending > 0) {
        Iron_WorkItem item;
        bool found;
        PoolLane *l = NULL;
        if (pool->is_elastic) {
            found = queue_take_group(&pool->jobs, group, &item);
            if (found) IRON_MUTEX_UNLOCK(pool->lock);
        } else {
            /* (submitted by this thread, so in its own lane) */
            IRON_MUTEX_UNLOCK(pool->lock);
            l = pool_own_lane(pool);
            IRON_MUTEX_LOCK(l->lock);
            found = queue_take_group(&l->jobs, group, &item);
            if (found) lane_publish(l);
            IRON_MUTEX_UNLOCK(l->lock);
            if (!found) IRON_MUTEX_LOCK(pool->lock);
        }
        if (!found) {
            /* every remaining item is running on a worker */
            if (group->pending == 0) break;
            iron_sched_why("the other turns of a parallel for", NULL);
            IRON_COND_WAIT(pool->work_done, pool->lock);
            continue;
        }

        item.fn(item.arg);
        if (pool_item_counted(pool, item.fn)) task_end(pool_is_own(pool));

        if (l) pool_jobs_ended(pool, l, 1);
        IRON_MUTEX_LOCK(pool->lock);
        group->pending--;
        if (!l && --pool->pending == 0) IRON_COND_BROADCAST(pool->work_done);
    }
    IRON_MUTEX_UNLOCK(pool->lock);
}

void Iron_pool_barrier(Iron_Pool *pool) {
    if (!pool) return;
    IRON_MUTEX_LOCK(pool->lock);
    atomic_fetch_add(&pool->enders, 1);
    while (pool->is_elastic ? pool->pending > 0 : !pool_all_done(pool)) {
        iron_sched_why("the jobs of the pool", pool->name);
        IRON_COND_WAIT(pool->work_done, pool->lock);
    }
    atomic_fetch_sub(&pool->enders, 1);
    IRON_MUTEX_UNLOCK(pool->lock);
}

int Iron_pool_thread_count(const Iron_Pool *pool) {
    return pool ? pool->thread_count : 0;
}

void Iron_pool_destroy(Iron_Pool *pool) {
    if (!pool) return;

    IRON_MUTEX_LOCK(pool->lock);
    pool->shutdown = true;
    IRON_COND_BROADCAST(pool->work_ready);
    IRON_MUTEX_UNLOCK(pool->lock);

    if (pool->is_elastic) {
        /* Elastic pools may have sparse threads[] because workers retire
         * themselves on idle timeout and NULL out their slot. Snapshot the
         * live threads under the lock, then join them. New workers cannot
         * spawn because shutdown is already set and Iron_pool_submit is
         * the only spawn site (user must not submit during destroy). */
        iron_thread_t *snapshot = NULL;
        int snapshot_count = 0;

        IRON_MUTEX_LOCK(pool->lock);
        /* FIX-02: replace silent-skip fallback with iron_oom_abort. AUDIT-06 §23. */
        snapshot = (iron_thread_t *)malloc(
            (size_t)pool->thread_slots_cap * sizeof(iron_thread_t));
        if (!snapshot) iron_oom_abort("iron_threads.c:Iron_pool_destroy snapshot");
        for (int i = 0; i < pool->thread_slots_cap; i++) {
            /* Empty-slot sentinel is (iron_thread_t)0 — works on all
             * three target platforms: HANDLE=NULL (Win32),
             * pthread_t=NULL pointer (macOS), pthread_t=0 (Linux glibc). */
            if (pool->threads[i].handle != 0) {
                snapshot[snapshot_count++] = pool->threads[i];
                pool->threads[i].handle = 0;
            }
        }
        IRON_MUTEX_UNLOCK(pool->lock);

        for (int i = 0; i < snapshot_count; i++) {
            IRON_THREAD_JOIN(snapshot[i]);
        }
        free(snapshot);
    } else if (pool->started) {
        for (int i = 0; i < pool->thread_count; i++) {
            IRON_THREAD_JOIN(pool->threads[i]);
        }
    }

    free(pool->threads);
    free(pool->jobs.items);
    if (pool->lanes) {
        for (int i = 0; i <= pool->thread_count; i++) {
            free(pool->lanes[i].jobs.items);
            IRON_MUTEX_DESTROY(pool->lanes[i].lock);
        }
        iron_mem_free_aligned(pool->lanes);
        free(pool->listed);
    }
    IRON_MUTEX_DESTROY(pool->lock);
    IRON_COND_DESTROY(pool->work_ready);
    IRON_COND_DESTROY(pool->work_done);
    free(pool);
}

/* ── Iron_Pool read accessors (Phase 59 P01b) ────────────────────────────── */

bool Iron_pool_is_elastic(const Iron_Pool *p) {
    return p ? p->is_elastic : false;
}

int Iron_pool_max_threads(const Iron_Pool *p) {
    return p ? p->max_threads : 0;
}

int Iron_pool_live_thread_count(const Iron_Pool *p) {
    if (!p) return 0;
    /* Cast away const so we can lock — the read is conceptually const. */
    Iron_Pool *mp = (Iron_Pool *)p;
    IRON_MUTEX_LOCK(mp->lock);
    int n = mp->thread_count;
    IRON_MUTEX_UNLOCK(mp->lock);
    return n;
}

int Iron_pool_idle_count(const Iron_Pool *p) {
    if (!p) return 0;
    Iron_Pool *mp = (Iron_Pool *)p;
    IRON_MUTEX_LOCK(mp->lock);
    int n = mp->idle_threads;
    IRON_MUTEX_UNLOCK(mp->lock);
    return n;
}

int Iron_pool_leaked_count(const Iron_Pool *p) {
    if (!p) return 0;
    Iron_Pool *mp = (Iron_Pool *)p;
    IRON_MUTEX_LOCK(mp->lock);
    int n = mp->leaked_count;
    IRON_MUTEX_UNLOCK(mp->lock);
    return n;
}

/* ── Elastic Iron_Pool impl (Phase 59 P01b) ──────────────────────────────── */

/* Spawn one elastic worker into the first NULL slot of pool->threads[].
 * Caller must hold pool->lock. Increments pool->thread_count on success. */
static void pool_spawn_elastic_worker_locked(Iron_Pool *pool) {
    int slot = -1;
    /* Empty-slot sentinel: (iron_thread_t)0 on all target platforms
     * (Win32 HANDLE=NULL, macOS pthread_t=NULL pointer, glibc pthread_t=0). */
    for (int i = 0; i < pool->thread_slots_cap; i++) {
        if (pool->threads[i].handle == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) return;  /* no free slot — elastic math guarantees one */

    /* Reserve the slot so a racing submit doesn't double-spawn into it. */
    pool->thread_count++;
    /* We're still holding the lock; IRON_THREAD_CREATE is cheap and safe
     * to call under the lock on all supported platforms. */
    int rc = IRON_THREAD_CREATE(pool->threads[slot], pool_worker_elastic, pool);
    if (rc != 0) iron_thread_start_failed("pool", pool->name, rc);
}

/* Elastic worker entry point — waits for work with a bounded idle timeout
 * and self-retires on IRON_TIMEDWAIT_EXPIRED with an empty queue. */
static void *pool_worker_elastic(void *arg) {
    Iron_Pool *pool = (Iron_Pool *)arg;
    iron_thread_set_name(pool->name);

    for (;;) {
        IRON_MUTEX_LOCK(pool->lock);

        /* Park on work_ready with the idle timeout until work arrives,
         * shutdown is set, or the deadline expires. */
        bool expired = false;
        while (pool->jobs.count == 0 && !pool->shutdown) {
            pool->idle_threads++;
            iron_sched_why("work", NULL);
            int rc = iron_cond_timedwait_ms(&pool->work_ready,
                                            &pool->lock,
                                            pool->idle_timeout_ms);
            pool_awake_locked(pool);
            if (rc == IRON_TIMEDWAIT_EXPIRED) {
                expired = true;
                break;
            }
            if (rc == IRON_TIMEDWAIT_ERROR) {
                /* Treat error like expired — retire the worker. */
                expired = true;
                break;
            }
            /* OK: spurious wake or a signal landed — loop to recheck. */
        }

        if (pool->shutdown && pool->jobs.count == 0) {
            /* Shutdown is set: leave our slot as-is. Destroy will snapshot
             * the live threads, join us, and zero the slot. We don't need
             * to clear it ourselves here. */
            pool->thread_count--;
            IRON_MUTEX_UNLOCK(pool->lock);
            return NULL;
        }

        if (expired && pool->jobs.count == 0) {
            /* Self-retire: NULL our slot and decrement thread_count so the
             * next submit can spawn a replacement without waiting. */
            iron_thread_t self = iron_thread_self();
            (void)self;   /* not comparable on Windows, see below */
            for (int i = 0; i < pool->thread_slots_cap; i++) {
#ifdef _WIN32
                /* Windows: the stored HANDLE is not comparable with the
                 * current thread's id, so the first live slot is taken;
                 * only one worker retires at a time (destroy, the other
                 * slot visitor, runs with shutdown set). */
                if (pool->threads[i].handle != 0) {
                    pool->threads[i].handle = 0;
                    break;
                }
#else
                if (iron_thread_equal(pool->threads[i], self)) {
                    /* Detach so the joinable state is not leaked: destroy
                     * never sees this slot again. */
                    iron_thread_detach(pool->threads[i]);
                    pool->threads[i].handle = 0;
                    break;
                }
#endif
            }
            pool->thread_count--;
            IRON_MUTEX_UNLOCK(pool->lock);
            return NULL;
        }

        /* Dequeue one item */
        Iron_WorkItem item = queue_take(&pool->jobs);
        Iron_PoolRunning run = { item.ticket, false, pool->running };
        pool->running = &run;

        IRON_MUTEX_UNLOCK(pool->lock);

        /* Execute the work item (a named task renames the thread) */
        pool_item_run(pool, &item);
        if (pool_item_counted(pool, item.fn)) task_end(pool_is_own(pool));
        iron_thread_set_name(pool->name);
        if (item.wait) {
            Iron_poolwait_worker_finish(item.wait, NULL, NULL);
        }

        /* Decrement pending and signal barrier and group waiters */
        IRON_MUTEX_LOCK(pool->lock);
        for (Iron_PoolRunning **r = &pool->running; *r; r = &(*r)->next) {
            if (*r == &run) {
                *r = run.next;
                break;
            }
        }
        if (run.leaked) {
            /* Counted out by Iron_pool_mark_leaked, the work and the worker
             * (#1852). The worker is free again and one of the pool's once
             * more. There is room for it: it kept its slot, and there are
             * max_threads slots. */
            pool->thread_count++;
            IRON_MUTEX_UNLOCK(pool->lock);
            continue;
        }
        pool->pending--;
        if (item.group) item.group->pending--;
        if (pool->pending == 0 || item.group) {
            IRON_COND_BROADCAST(pool->work_done);
        }
        IRON_MUTEX_UNLOCK(pool->lock);
    }
}

Iron_Pool *Iron_elastic_pool_create(const char *name,
                                    int max_threads,
                                    int idle_timeout_ms) {
    if (max_threads < 1) max_threads = 1;
    if (idle_timeout_ms < 1) idle_timeout_ms = 1;

    /* FIX-02: replace soft-NULL returns with iron_oom_abort (AUDIT-06 §22-24). */
    Iron_Pool *pool = (Iron_Pool *)malloc(sizeof(Iron_Pool));
    if (!pool) iron_oom_abort("iron_threads.c:Iron_elastic_pool_create pool");

    pool->name             = name;
    pool->thread_count     = 0;
    pool->pending          = 0;
    pool->shutdown         = false;
    pool->started          = true;
    pool->is_elastic       = true;
    pool->max_threads      = max_threads;
    pool->idle_threads     = 0;
    pool->waking           = 0;
    pool->idle_timeout_ms  = idle_timeout_ms;
    pool->thread_slots_cap = max_threads;
    pool->leaked_count     = 0;
    pool->running          = NULL;
    pool->last_ticket      = 0;
    pool->lent             = NULL;
    pool->lanes            = NULL;
    pool->listed           = NULL;
    atomic_init(&pool->nlisted, 0);
    atomic_init(&pool->enders, 0);

    queue_init(&pool->jobs, 256);

    IRON_MUTEX_INIT(pool->lock);
    IRON_COND_INIT(pool->work_ready);
    IRON_COND_INIT(pool->work_done);

    /* Pre-allocate the slots array, zeroed — each slot is "empty" until a
     * worker is spawned into it. */
    pool->threads = (iron_thread_t *)calloc(
        (size_t)pool->thread_slots_cap, sizeof(iron_thread_t));
    if (!pool->threads) iron_oom_abort("iron_threads.c:Iron_elastic_pool_create threads");

    return pool;
}

bool Iron_pool_mark_leaked(Iron_Pool *pool, uint64_t ticket) {
    if (!pool) return false;
    IRON_MUTEX_LOCK(pool->lock);
    Iron_PoolRunning *r = pool->running;
    while (r && r->ticket != ticket) r = r->next;
    /* (not found: the work waits in the queue, or its worker has finished
     * it and counted it out; no worker is stuck in it) */
    bool stuck = r && !r->leaked;
    if (stuck) {
        r->leaked = true;
        pool->leaked_count++;
        /* A barrier does not wait for the stuck work ... */
        pool->pending--;
        if (pool->pending == 0) IRON_COND_BROADCAST(pool->work_done);
        /* ... and another worker may take its place, now if work waits. */
        pool->thread_count--;
        if (pool->jobs.count > pool->idle_threads && !pool->shutdown)
            pool_spawn_elastic_worker_locked(pool);
    }
    IRON_MUTEX_UNLOCK(pool->lock);
    return stuck;
}

/* ── Iron_PoolWait impl (Phase 59 P01b) ──────────────────────────────────── */

Iron_PoolWait *Iron_poolwait_create(void) {
    /* FIX-02: replace soft-NULL return with iron_oom_abort. */
    Iron_PoolWait *w = (Iron_PoolWait *)calloc(1, sizeof(*w));
    if (!w) iron_oom_abort("iron_threads.c:Iron_poolwait_create");
    IRON_MUTEX_INIT(w->lock);
    IRON_COND_INIT(w->cond);
    w->completed         = false;
    w->abandoned         = false;
    w->result            = NULL;
    w->result_destructor = NULL;
    return w;
}

void Iron_poolwait_destroy(Iron_PoolWait *w) {
    if (!w) return;
    IRON_MUTEX_DESTROY(w->lock);
    IRON_COND_DESTROY(w->cond);
    free(w);
}

bool Iron_poolwait_completed(Iron_PoolWait *w) {
    if (!w) return true;
    IRON_MUTEX_LOCK(w->lock);
    bool c = w->completed;
    IRON_MUTEX_UNLOCK(w->lock);
    return c;
}

int Iron_poolwait_wait_ms(Iron_PoolWait *w, int timeout_ms) {
    if (!w) return 1;
    if (timeout_ms < 0) timeout_ms = 0;
    uint64_t start = Iron_monotonic_now_ms();
    int rc = 0;
    IRON_MUTEX_LOCK(w->lock);
    /* A condition variable may wake its waiter without a signal: the time
     * is up when the clock says so, not when the wait returns (#1852). */
    while (!w->completed) {
        uint64_t gone = Iron_monotonic_now_ms() - start;
        if (gone >= (uint64_t)timeout_ms) break;
        if (iron_cond_timedwait_ms(&w->cond, &w->lock, timeout_ms - (int)gone) ==
            IRON_TIMEDWAIT_ERROR) {
            rc = -1;
            break;
        }
    }
    if (w->completed) rc = 1;
    IRON_MUTEX_UNLOCK(w->lock);
    return rc;
}

void iron_poolwait_test_wake(Iron_PoolWait *w) {
    IRON_MUTEX_LOCK(w->lock);
    IRON_COND_BROADCAST(w->cond);
    IRON_MUTEX_UNLOCK(w->lock);
}

bool Iron_poolwait_set_abandoned(Iron_PoolWait *w) {
    if (!w) return false;
    IRON_MUTEX_LOCK(w->lock);
    /* A worker that has finished took the branch that hands the result to
     * the caller and will not look at the flag again: setting it now would
     * leave the result with nobody (#1852). */
    bool abandoned = !w->completed;
    if (abandoned) w->abandoned = true;
    IRON_MUTEX_UNLOCK(w->lock);
    return abandoned;
}

void Iron_poolwait_worker_finish(Iron_PoolWait *w,
                                 void *result,
                                 void (*dtor)(void*)) {
    if (!w) return;
    IRON_MUTEX_LOCK(w->lock);
    bool aban = w->abandoned;
    w->completed = true;
    if (aban) {
        /* Caller abandoned — worker owns the result and must destroy it.
         * The wait struct is still caller-owned in the abandoned-flag
         * variant, so we do NOT free w here. */
        IRON_MUTEX_UNLOCK(w->lock);
        if (result && dtor) dtor(result);
        return;
    }
    w->result            = result;
    w->result_destructor = dtor;
    IRON_COND_SIGNAL(w->cond);
    IRON_MUTEX_UNLOCK(w->lock);
}

/* ── TaskGroup: tasks that can be asked to stop (#3348) ──────────────────────
 *
 * A task started in a group has a token. Asking the task to stop sets the
 * token's flag, asks the groups the task opened in turn, and wakes the waits
 * of the task that can end early. The task ends when it returns: nothing
 * here stops it.
 *
 * One lock guards the groups, their lists and the order in which tasks
 * finish. The lock of a channel may be taken while it is held (to wake the
 * task that waits there), never the other way round. */
typedef struct CancelWaiter {
    iron_mutex_t        *lock;
    iron_cond_t         *cond;
    struct CancelWaiter *next;
} CancelWaiter;

struct IronTaskToken {
    _Atomic bool    cancelled;
    IronTaskGroup *group;           /* it was started in */
    IronTaskToken  *prev, *next;     /* the running tasks of the group */
    IronTaskGroup *opened;          /* the groups it opened that are open */
    CancelWaiter   *waiters;         /* its waits that end early */
    uint64_t        order;           /* its place among the finished, 0: it runs */
    bool            failed;          /* it finished with a Result.Err */
#ifdef IRON_TASKS_VIRTUAL
    _Atomic int     waits_fd;        /* 1 + the descriptor it waits for; 0: none */
#endif
};

struct IronTaskGroup {
    iron_cond_t     changed;         /* a task finished or is over */
    IronTaskToken  *tasks;           /* the ones that can be asked to stop */
    int64_t         running;         /* started and not over */
    uint64_t        finished;
    bool            cancelled;
    IronTaskToken  *opener;          /* the task that opened it, while it runs */
    IronTaskGroup *prev, *next;     /* the groups of the opener */
    int64_t         refs;            /* the object's and each running task's */
    void           *lent;            /* as in a pool: what its tasks tell who ends it */
};

static iron_mutex_t s_group_lock;
#ifndef IRON_TASKS_VIRTUAL
_Thread_local IronTaskGroup *iron_task_group_next;
#endif

static bool token_cancelled(IronTaskToken *t) {
    return atomic_load(&t->cancelled);
}

static void group_cancel_locked(IronTaskGroup *g);

/* A task that was asked already has nothing left to be told: what it opened
 * since started as asked. */
static void token_cancel_locked(IronTaskToken *t) {
    if (t->order != 0 || token_cancelled(t)) return;
    atomic_store(&t->cancelled, true);
    /* A waiter looks at the flag with its lock held before it waits. */
    for (CancelWaiter *w = t->waiters; w; w = w->next) {
        IRON_MUTEX_LOCK(*w->lock);
        IRON_COND_BROADCAST(*w->cond);
        IRON_MUTEX_UNLOCK(*w->lock);
    }
#ifdef IRON_TASKS_VIRTUAL
    int waits = atomic_load(&t->waits_fd);
    if (waits != 0) iron_task_fd_wake(waits - 1);
#endif
    for (IronTaskGroup *g = t->opened; g; g = g->next) group_cancel_locked(g);
}

static void group_cancel_locked(IronTaskGroup *g) {
    g->cancelled = true;
    for (IronTaskToken *t = g->tasks; t; t = t->next) token_cancel_locked(t);
}

/* `w` stays registered until waiter_remove, called with w->lock free. */
static void waiter_add(IronTaskToken *t, CancelWaiter *w, iron_mutex_t *lock, iron_cond_t *cond) {
    w->lock = lock;
    w->cond = cond;
    IRON_MUTEX_LOCK(s_group_lock);
    w->next = t->waiters;
    t->waiters = w;
    IRON_MUTEX_UNLOCK(s_group_lock);
}

static void waiter_remove(IronTaskToken *t, CancelWaiter *w) {
    IRON_MUTEX_LOCK(s_group_lock);
    CancelWaiter **p = &t->waiters;
    while (*p != w) p = &(*p)->next;
    *p = w->next;
    IRON_MUTEX_UNLOCK(s_group_lock);
}

uint8_t *IronTaskGroupOpen(void) {
    IronTaskGroup *g = (IronTaskGroup *)calloc(1, sizeof(*g));
    if (!g) iron_oom_abort("task group");
    IRON_COND_INIT(g->changed);
    g->refs = 1;
    IronTaskToken *t = current_token;
    if (t) {
        IRON_MUTEX_LOCK(s_group_lock);
        g->opener = t;
        g->cancelled = token_cancelled(t);
        g->next = t->opened;
        if (g->next) g->next->prev = g;
        t->opened = g;
        IRON_MUTEX_UNLOCK(s_group_lock);
    }
    return (uint8_t *)g;
}

static void group_unref_locked(IronTaskGroup *g, IronTaskGroup **dead) {
    if (--g->refs == 0) *dead = g;
}

static void group_free(IronTaskGroup *g) {
    if (!g) return;
    IRON_COND_DESTROY(g->changed);
    iron_lent_told_free(g->lent);
    free(g);
}

static void group_leave_opener_locked(IronTaskGroup *g) {
    if (!g->opener) return;
    if (g->prev) g->prev->next = g->next;
    else g->opener->opened = g->next;
    if (g->next) g->next->prev = g->prev;
    g->prev = g->next = NULL;
    g->opener = NULL;
}

/* The tasks of `g` that this thread is inside of: itself, the task that
 * opened its group, and so on. They cannot be waited for from here. */
static int64_t group_tasks_around_locked(const IronTaskGroup *g) {
    int64_t n = 0;
    for (const IronTaskToken *t = current_token; t; t = t->group->opener)
        if (t->group == g) n++;
    return n;
}

void IronTaskGroupClose(uint8_t *group) {
    IronTaskGroup *g = (IronTaskGroup *)group;
    if (!g) return;
    IronTaskGroup *dead = NULL;
    IRON_MUTEX_LOCK(s_group_lock);
    while (g->running > group_tasks_around_locked(g)) {
        iron_sched_why("the tasks of a TaskGroup", NULL);
        IRON_COND_WAIT(g->changed, s_group_lock);
    }
    void *lent = g->lent;
    g->lent = NULL;
    group_leave_opener_locked(g);
    group_unref_locked(g, &dead);
    IRON_MUTEX_UNLOCK(s_group_lock);
    group_free(dead);
    bool stop = iron_lent_learn(lent);
    iron_lent_told_free(lent);
    if (stop) iron_lent_learned_stop(IRON_LENT_BY_TASK);
}

void IronTaskGroupCancel(uint8_t *group) {
    if (!group) return;
    IRON_MUTEX_LOCK(s_group_lock);
    group_cancel_locked((IronTaskGroup *)group);
    IRON_MUTEX_UNLOCK(s_group_lock);
}

static IronTaskToken *token_start(IronTaskGroup *g) {
    IronTaskToken *t = (IronTaskToken *)calloc(1, sizeof(*t));
    if (!t) iron_oom_abort("task token");
    t->group = g;
    IRON_MUTEX_LOCK(s_group_lock);
    atomic_init(&t->cancelled, g->cancelled);
    t->next = g->tasks;
    if (t->next) t->next->prev = t;
    g->tasks = t;
    g->running++;
    g->refs++;
    IRON_MUTEX_UNLOCK(s_group_lock);
    return t;
}

/* The body has returned, before anybody can see the task as done. A group
 * the task opened and gave away goes on, and nobody asks it to stop now. */
static void token_finished(IronTaskToken *t, bool failed) {
    IronTaskGroup *g = t->group;
    IRON_MUTEX_LOCK(s_group_lock);
    while (t->opened) group_leave_opener_locked(t->opened);
    if (t->prev) t->prev->next = t->next;
    else g->tasks = t->next;
    if (t->next) t->next->prev = t->prev;
    t->prev = t->next = NULL;
    t->failed = failed;
    t->order = ++g->finished;
    IRON_COND_BROADCAST(g->changed);
    IRON_MUTEX_UNLOCK(s_group_lock);
}

/* Last: the task touches nothing of the program any more. `told` is what it
 * tells whoever ends the group, given up. */
static void group_task_over(IronTaskGroup *g, void *told) {
    IronTaskGroup *dead = NULL;
    IRON_MUTEX_LOCK(s_group_lock);
    if (told) iron_lent_told_add(&g->lent, told);
    g->running--;
    IRON_COND_BROADCAST(g->changed);
    group_unref_locked(g, &dead);
    IRON_MUTEX_UNLOCK(s_group_lock);
    group_free(dead);
}

bool iron_task_cancelled(void) {
    /* (a task may ask in a loop and do nothing else) */
#ifdef IRON_TASKS_VIRTUAL
    iron_task_point();
#endif
    iron_sched_point();
    return current_token && token_cancelled(current_token);
}

bool IronTaskCancelled(void) { return iron_task_cancelled(); }

#define IRON_CANCEL_SLICE_MS 10

int iron_task_wait_slice(int ms) {
    return current_token && ms > IRON_CANCEL_SLICE_MS ? IRON_CANCEL_SLICE_MS : ms;
}

#ifdef IRON_TASKS_VIRTUAL
typedef struct { IronTaskToken *token; bool (*over)(const void *); const void *what; } FdWait;

static bool fd_wait_over(const void *arg) {
    const FdWait *w = arg;
    return token_cancelled(w->token) || (w->over && w->over(w->what));
}

int iron_task_wait_fd(int fd, short events, int64_t timeout_ms, bool (*over)(const void *),
                      const void *what) {
    IronTaskToken *t = current_token;
    if (!t) return iron_task_fd_wait(fd, events, timeout_ms, over, what);
    FdWait w = { t, over, what };
    /* (said before the flag is read, as the flag is set before this is read) */
    atomic_store(&t->waits_fd, fd + 1);
    int how = iron_task_fd_wait(fd, events, timeout_ms, fd_wait_over, &w);
    atomic_store(&t->waits_fd, 0);
    return how;
}
#endif

bool iron_task_in_group(void) { return current_token != NULL; }

void iron_task_sleep_ms(int64_t ms) {
    IronTaskToken *t = current_token;
    iron_mutex_t lock;
    iron_cond_t cond;
    IRON_MUTEX_INIT(lock);
    IRON_COND_INIT(cond);
    CancelWaiter w;
    waiter_add(t, &w, &lock, &cond);
    uint64_t start = Iron_monotonic_now_ms();
    int64_t left = ms;
    IRON_MUTEX_LOCK(lock);
    while (left > 0 && !token_cancelled(t)) {
        iron_sched_why("the end of a sleep", NULL);
        int rc = iron_cond_timedwait_ms(&cond, &lock, left > INT_MAX ? INT_MAX : (int)left);
        if (rc == IRON_TIMEDWAIT_EXPIRED && left <= INT_MAX) break;
        /* (one more: both times are cut to whole milliseconds) */
        uint64_t gone = Iron_monotonic_now_ms() - start;
        left = gone >= (uint64_t)ms ? (gone > (uint64_t)ms ? 0 : 1) : ms - (int64_t)gone + 1;
    }
    IRON_MUTEX_UNLOCK(lock);
    waiter_remove(t, &w);
    IRON_COND_DESTROY(cond);
    IRON_MUTEX_DESTROY(lock);
}

/* ── Iron_Handle (spawn / await) ─────────────────────────────────────────── */

/* Iron_Handle.state. The task and the holder of its handle meet in this one
 * word, so that starting and ending a task needs no lock of its own. A
 * waiter that has to sleep does so on one of a few locks all tasks share. */
#define TASK_CLAIMED    1u   /* somebody runs it, or has */
#define TASK_BY_WAITER  2u   /* ... a waiting worker, so the pool's queue still has it */
#define TASK_FINISHING  4u   /* the task saw that it has a holder */
#define TASK_DONE       8u   /* nothing of the task touches the handle any more */
#define TASK_WAITED    16u   /* the holder sleeps */
#define TASK_ABANDONED 32u   /* it has no holder: it releases itself */
#define TASK_FREED     64u   /* released, while the queue still had it */
#define TASK_UNQUEUED 128u   /* the queue let go of it, while it was not released */

static uint32_t task_state(const Iron_Handle *h) {
    uint32_t state = atomic_load_explicit(&h->state, memory_order_acquire);
    IRON_HB_AFTER(&h->state);
    return state;
}

static uint32_t task_state_add(Iron_Handle *h, uint32_t bits) {
    IRON_HB_BEFORE(&h->state);
    uint32_t was = atomic_fetch_or_explicit(&h->state, bits, memory_order_acq_rel);
    IRON_HB_AFTER(&h->state);
    return was;
}

#define TASK_SLEEP_SLOTS 64
static struct TaskSleep {
    _Alignas(IRON_CACHELINE) iron_mutex_t lock;
    iron_cond_t cond;
} s_task_sleep[TASK_SLEEP_SLOTS];

static struct TaskSleep *task_sleep_slot(const Iron_Handle *h) {
    /* Which waiters share a slot would depend on the address, and a seed
     * would not repeat its run: under a schedule all share one. */
    if (iron_sched_on) return &s_task_sleep[0];
    uint64_t x = (uint64_t)(uintptr_t)h * 0x9e3779b97f4a7c15u;
    return &s_task_sleep[x >> 58];
}

static void task_wait_done(Iron_Handle *h) {
    iron_sched_point();
    if (task_state(h) & TASK_DONE) return;
    if (task_state_add(h, TASK_WAITED) & TASK_DONE) return;
    struct TaskSleep *slot = task_sleep_slot(h);
    IRON_MUTEX_LOCK(slot->lock);
    while (!(task_state(h) & TASK_DONE)) {
        iron_sched_why("a task it awaits", NULL);
        IRON_COND_WAIT(slot->cond, slot->lock);
    }
    IRON_MUTEX_UNLOCK(slot->lock);
}

/* A queued task is run by whoever claims it first: the worker that takes it
 * from the queue, or a worker that awaits it. */
static bool handle_claim(Iron_Handle *h) {
    return !(task_state_add(h, TASK_CLAIMED) & TASK_CLAIMED);
}

static bool handle_claimed_by_waiter(const Iron_Handle *h) {
    return (task_state(h) & TASK_BY_WAITER) != 0;
}

/* The queue lets go of the entry of a task that a waiter ran. */
static void handle_entry_gone(Iron_Handle *h) {
    if (task_state_add(h, TASK_UNQUEUED) & TASK_FREED) free(h);
}

/* The tasks whose bodies this thread is inside, the innermost first: a
 * pool's worker that waits for a queued task runs it on its own stack
 * (help_queued_handle). */
typedef struct RunningTask {
    const Iron_Handle  *handle;
    struct RunningTask *outer;
} RunningTask;
#ifdef IRON_TASKS_VIRTUAL
#define running_task (THREADS_TL->running)
#else
static _Thread_local RunningTask *running_task;
#endif

static bool runs_inside_task(const Iron_Handle *h) {
    for (const RunningTask *t = running_task; t; t = t->outer)
        if (t->handle == h) return true;
    return false;
}

/* Ends a task that has finished and whose result nobody will take. */
static void destroy_unread_task(Iron_Handle *h) {
    if (h->drop_result) h->drop_result(h->boxed_result ? h->result : &h->result);
    if (h->boxed_result) iron_mem_free_aligned(h->result);
    Iron_handle_destroy(h);
}

static void *handle_thread_fn(void *arg) {
    Iron_Handle *h = (Iron_Handle *)arg;
    Iron_Pool *pool = h->pool;
    bool own_pool = pool_is_own(pool);

    /* The task asks about the bytes the code that started it was lent, and
     * tells who waits for it what it wrote there (#3029). */
    IronLentTask lent_was = iron_lent_task_begin(h->lent, h->lent_stop);
    RunningTask self = {h, running_task};
    running_task = &self;
    IronTaskToken *token = (IronTaskToken *)h->token;
    IronTaskGroup *group = token ? token->group : NULL;
    IronTaskToken *outer_token = current_token;
    current_token = token;
    if (h->result_fn) h->result_fn(h->arg, h);
    else h->fn(h->arg);
    if (token) token_finished(token, h->failed);
    current_token = outer_token;
    running_task = self.outer;
    h->lent = iron_lent_task_end(lent_was, h->lent);
    if (own_pool) pool_lent_add(pool, iron_lent_told_again(h->lent));

    /* The task has ended once nothing of it can run any more (#1929):
     * before the code that waits for it is woken, or, when the task has
     * no handle any more, after its result was dropped (a `drop`
     * block may read a global). */
    iron_sched_point();
    if (task_state_add(h, TASK_FINISHING) & TASK_ABANDONED) {
        /* (the pool waits for the `drop` of the result as well) */
        lent_was = iron_lent_task_begin(h->lent, false);
        void *lent = iron_lent_told_again(h->lent);
        destroy_unread_task(h);
        lent = iron_lent_task_end(lent_was, lent);
        if (own_pool) pool_lent_add(pool, group ? iron_lent_told_again(lent) : lent);
        else if (!group) iron_lent_told_free(lent);
        task_end(own_pool);
        if (group) group_task_over(group, lent);
        return NULL;
    }
    task_end(own_pool);
    /* (once it is done, the holder may release the handle) */
    void *told = group ? iron_lent_told_again(h->lent) : NULL;
    struct TaskSleep *slot = task_sleep_slot(h);
    if (task_state_add(h, TASK_DONE) & TASK_WAITED) {
        /* (the holder may have released the handle by now) */
        IRON_MUTEX_LOCK(slot->lock);
        IRON_COND_BROADCAST(slot->cond);
        IRON_MUTEX_UNLOCK(slot->lock);
    }
    if (group) group_task_over(group, told);
    return NULL;
}

uint8_t *IronWorkerPoolOpen(const char *name, int64_t workers) {
    int64_t most = INT_MAX;
    if ((uint64_t)most > SIZE_MAX / sizeof(iron_thread_t)) most = (int64_t)(SIZE_MAX / sizeof(iron_thread_t));
    if (workers < 1 || workers > most) {
        /* (the pool is named: the call stands in the library's init, so the
         * line of the program is not known here) */
        char call[160];
        snprintf(call, sizeof(call), "Pool(\"%s\")", name);
        iron_panic_argument_range(call, "workers", workers, 1, most);
    }
    size_t bytes = strlen(name) + 1;
    char *owned_name = malloc(bytes);
    if (!owned_name) iron_oom_abort("worker pool name");
    memcpy(owned_name, name, bytes);
    return (uint8_t *)Iron_pool_create(owned_name, (int)workers);
}

void IronWorkerPoolClose(uint8_t *handle) {
    if (!handle) return;
    Iron_Pool *pool = (Iron_Pool *)handle;
    const char *name = pool->name;
    Iron_pool_barrier(pool);
    void *lent = pool->lent;                /* (every task is done) */
    Iron_pool_destroy(pool);
    free((void *)name);
    bool stop = iron_lent_learn(lent);
    iron_lent_told_free(lent);
    if (stop) iron_lent_learned_stop(IRON_LENT_BY_TASK);
}

static void run_pool_handle(void *work) {
    handle_thread_fn(work);
}

/* `name` is the task's name (`spawn("name")`), for the message when the
 * system refuses the thread of a bound spawn; a pool names itself. */
static Iron_Handle *handle_start(Iron_Pool *pool, void (*fn)(void *),
                                 void (*result_fn)(void *, Iron_Handle *),
                                 void *arg, bool pass_handle, const char *name) {
    iron_elem_pins_share();
    IronTaskGroup *group = iron_task_group_next;
    iron_task_group_next = NULL;
    Iron_Handle *h = calloc(1, sizeof(*h));
    if (!h) iron_oom_abort("iron_handle_start handle");
    if (group) h->token = token_start(group);
    h->pool = pool;
    h->fn = fn;
    h->result_fn = result_fn;
    h->arg = pass_handle ? h : arg;
    h->lent_stop = iron_lent_awaited_take();
    h->lent = iron_lent_tell();
    task_begin(pool_is_own(pool));
    if (pool) {
        Iron_pool_submit(pool, run_pool_handle, h);
    } else {
#ifdef IRON_TASKS_VIRTUAL
        iron_task_start(handle_thread_fn, h, name);
#else
        int rc = IRON_THREAD_CREATE(h->thread, handle_thread_fn, h);
        if (rc != 0) iron_thread_start_failed("task", name, rc);
#endif
    }
    return h;
}

Iron_Handle *iron_handle_start(Iron_Pool *pool, void (*fn)(void *),
                               void (*result_fn)(void *, Iron_Handle *),
                               void *arg, bool pass_handle) {
    return handle_start(pool, fn, result_fn, arg, pass_handle, NULL);
}

Iron_Handle *Iron_handle_create(void (*fn)(void *), void *arg, const char *name) {
    return handle_start(NULL, fn, NULL, arg, false, name);
}

Iron_Handle *Iron_handle_create_result(void (*fn)(void *, Iron_Handle *), void *arg,
                                       const char *name) {
    return handle_start(NULL, NULL, fn, arg, false, name);
}

/* If all workers are running parent tasks, the particular child being
 * awaited may still be queued. Execute just that child: unrelated tasks
 * can themselves block, and an external caller must respect the pool size.
 * Its entry stays in the queue, for the next worker or submit to drop. */
static void help_queued_handle(Iron_Handle *h) {
    iron_sched_point();
    if (task_state(h) & TASK_CLAIMED) return;
    if (task_state_add(h, TASK_CLAIMED) & TASK_CLAIMED) return;
    (void)task_state_add(h, TASK_BY_WAITER);
    iron_thread_name_t name;
    iron_thread_get_name(&name);
    run_pool_handle(h);
    iron_thread_set_name(name.text);
}

void Iron_handle_wait(Iron_Handle *handle) {
    if (!handle) return;
    if (handle->pool && handle->pool == current_worker_pool) help_queued_handle(handle);
    task_wait_done(handle);
#ifndef IRON_TASKS_VIRTUAL   /* a virtual thread is not joined: its end is enough */
    if (!handle->pool) IRON_THREAD_JOIN(handle->thread);
#endif
}

void Iron_handle_destroy(Iron_Handle *handle) {
    if (!handle) return;
    iron_lent_told_free(handle->lent);
    free(handle->token);
    handle->token = NULL;
    if ((task_state(handle) & TASK_BY_WAITER) &&
        !(task_state_add(handle, TASK_FREED) & TASK_UNQUEUED)) return;
    free(handle);
}

void *iron_future_await(Iron_Handle *handle) {
    if (!handle) return NULL;
    Iron_handle_wait(handle);       /* blocks until done, joins thread */
    void *result = handle->result;  /* capture before destroy */
    bool stop = iron_lent_learn(handle->lent);
    Iron_handle_destroy(handle);    /* free mutex/cond/handle */
    if (stop) iron_lent_learned_stop(IRON_LENT_BY_TASK);
    return result;
}

/* Moving or awaiting a Task claims the handle exactly once. Copies of a
 * containing object share the ticket's atomic claim via its rc field. */
struct Iron_IronTaskTicket {
    _Atomic(Iron_Handle *) handle;
};

void iron_handle_detach(Iron_Handle *h) {
#ifdef IRON_TASKS_VIRTUAL
    if (!(task_state_add(h, TASK_ABANDONED) & TASK_FINISHING)) return;
    task_wait_done(h);
#else
    bool pooled = h->pool != NULL;
    iron_thread_t thread = h->thread;
    if (!(task_state_add(h, TASK_ABANDONED) & TASK_FINISHING)) {
        /* (the task may have released the handle by now) */
        if (!pooled) iron_thread_detach(thread);
        return;
    }
    task_wait_done(h);
    if (!pooled) IRON_THREAD_JOIN(thread);
#endif
    destroy_unread_task(h);
}

/* The end of a handle's life waits for its task and drops the result
 * nobody took (#3296), whatever held the handle: a task never outlives it.
 * A ticket that was moved or awaited is empty and waits for nothing.
 *
 * One task cannot be waited for: the one that ends its own handle (it
 * empties the global or the shared object the handle was in). It is
 * detached and releases itself when it finishes. */
static void drop_ticket(void *value) {
    Iron_IronTaskTicket *ticket = value;
    Iron_Handle *h = atomic_load(&ticket->handle);
    if (!h) return;
    if (runs_inside_task(h)) {
        iron_handle_detach(h);
        return;
    }
    Iron_handle_wait(h);
    bool stop = iron_lent_learn(h->lent);   /* as an `await` does */
    destroy_unread_task(h);
    if (stop) iron_lent_learned_stop(IRON_LENT_BY_TASK);
}

Iron_IronTaskTicket *iron_task_ticket_create(Iron_Handle *handle) {
    Iron_IronTaskTicket *ticket = iron_rc_alloc(sizeof(*ticket), drop_ticket);
    if (!ticket) iron_oom_abort("task ticket");
    atomic_init(&ticket->handle, handle);
    return ticket;
}

static Iron_Handle *claim_ticket(Iron_IronTaskTicket *ticket) {
    Iron_Handle *h = ticket ? atomic_exchange(&ticket->handle, NULL) : NULL;
    if (!h) {
        fflush(stdout);  /* the program's earlier output comes first */
        fputs("iron: panic: task has already been moved or awaited\n", stderr);
        iron_borrow_audit_note(NULL, 0, "B2");
        fflush(stderr);
        abort();
    }
    return h;
}

Iron_IronTaskTicket *iron_task_ticket_move(Iron_IronTaskTicket *ticket) {
    return iron_task_ticket_create(claim_ticket(ticket));
}

void *iron_task_await(Iron_IronTaskTicket *ticket) {
    return iron_future_await(claim_ticket(ticket));
}

/* ── await_within, all and race of a TaskGroup (#3348) ──────────────────────
 *
 * The tasks are taken over from their handles while this thread waits for
 * them, so that no other one can await and free them meanwhile. They go back
 * finished, and the library reads each answer with an `await`. */
typedef struct {
    IronTaskGroup       *group;
    char                  call[16];  /* the method, for a message */
    int64_t               count, capacity;
    Iron_Handle         **handles;
    Iron_IronTaskTicket **tickets;
} TaskWatch;

uint8_t *IronTaskWatchOpen(uint8_t *group, int64_t count, const char *call) {
    TaskWatch *w = (TaskWatch *)calloc(1, sizeof(*w));
    if (!w) iron_oom_abort("task watch");
    w->group = (IronTaskGroup *)group;
    snprintf(w->call, sizeof(w->call), "%s", call);
    w->capacity = count;
    if (count > 0) {
        w->handles = (Iron_Handle **)calloc((size_t)count, sizeof(*w->handles));
        w->tickets = (Iron_IronTaskTicket **)calloc((size_t)count, sizeof(*w->tickets));
        if (!w->handles || !w->tickets) iron_oom_abort("task watch");
    }
    return (uint8_t *)w;
}

void IronTaskWatchAdd(uint8_t *watch, Iron_IronTaskTicket *ticket) {
    TaskWatch *w = (TaskWatch *)watch;
    Iron_Handle *h = claim_ticket(ticket);
    const IronTaskToken *t = (const IronTaskToken *)h->token;
    if (!t || t->group != w->group || w->count == w->capacity) {
        fflush(stdout);
        fprintf(stderr, "iron: panic: TaskGroup.%s was given a task that was not started in "
                        "that group\n", w->call);
        fflush(stderr);
        abort();
    }
    w->tickets[w->count] = ticket;
    w->handles[w->count++] = h;
}

static IronTaskToken *watch_token(const TaskWatch *w, int64_t i) {
    return (IronTaskToken *)w->handles[i]->token;
}

/* Every task that still runs, s_group_lock held. */
static void watch_cancel_locked(TaskWatch *w) {
    for (int64_t i = 0; i < w->count; i++) token_cancel_locked(watch_token(w, i));
}

static bool watch_running_locked(const TaskWatch *w) {
    for (int64_t i = 0; i < w->count; i++)
        if (watch_token(w, i)->order == 0) return true;
    return false;
}

static void watch_wait_locked(TaskWatch *w) {
    iron_sched_why("tasks of a TaskGroup in", w->call);
    IRON_COND_WAIT(w->group->changed, s_group_lock);
}

/* Unlocks, gives the tasks back to their handles and ends the watch. */
static void watch_end_locked(TaskWatch *w) {
    IRON_MUTEX_UNLOCK(s_group_lock);
    for (int64_t i = 0; i < w->count; i++)
        atomic_store(&w->tickets[i]->handle, w->handles[i]);
    free(w->handles);
    free(w->tickets);
    free(w);
}

void IronTaskWatchWithin(uint8_t *watch, int64_t ms) {
    TaskWatch *w = (TaskWatch *)watch;
    uint64_t start = Iron_monotonic_now_ms();
    IRON_MUTEX_LOCK(s_group_lock);
    while (watch_running_locked(w)) {
        uint64_t gone = Iron_monotonic_now_ms() - start;
        int64_t left = ms <= 0 || gone >= (uint64_t)ms ? 0 : ms - (int64_t)gone;
        if (left == 0) break;
        iron_sched_why("tasks of a TaskGroup in", w->call);
        iron_cond_timedwait_ms(&w->group->changed, &s_group_lock,
                               left > INT_MAX ? INT_MAX : (int)left);
    }
    watch_cancel_locked(w);
    while (watch_running_locked(w)) watch_wait_locked(w);
    watch_end_locked(w);
}

/* A Result.Err asks the others to stop. */
void IronTaskWatchAll(uint8_t *watch) {
    TaskWatch *w = (TaskWatch *)watch;
    IRON_MUTEX_LOCK(s_group_lock);
    bool asked = false;
    while (watch_running_locked(w)) {
        for (int64_t i = 0; !asked && i < w->count; i++)
            if (watch_token(w, i)->order != 0 && watch_token(w, i)->failed) {
                watch_cancel_locked(w);
                asked = true;
            }
        watch_wait_locked(w);
    }
    watch_end_locked(w);
}

/* The index of the task that finished first; -1 without tasks. */
int64_t IronTaskWatchRace(uint8_t *watch) {
    TaskWatch *w = (TaskWatch *)watch;
    int64_t first = -1;
    IRON_MUTEX_LOCK(s_group_lock);
    while (w->count > 0) {
        for (int64_t i = 0; i < w->count; i++) {
            uint64_t order = watch_token(w, i)->order;
            if (order != 0 && (first < 0 || order < watch_token(w, first)->order)) first = i;
        }
        if (first >= 0) break;
        watch_wait_locked(w);
    }
    watch_cancel_locked(w);
    while (watch_running_locked(w)) watch_wait_locked(w);
    watch_end_locked(w);
    return first;
}

Iron_Handle *iron_handle_create_self_ref(void (*fn)(void *), const char *name) {
    return handle_start(NULL, fn, NULL, NULL, true, name);
}

/* ── Iron_Channel ────────────────────────────────────────────────────────── */

/* The items lie in the ring itself, each in `item_size` bytes: a send copies
 * the value in and a receive copies it out, with no allocation per item
 * (#3542). A ring that would be large starts with fewer slots than the
 * capacity and grows to it as items queue up, so a channel with room for a
 * million items costs only what it has held. */
#define CHANNEL_FIRST_BYTES 65536u

struct Iron_Channel {
    unsigned char  *ring;
    size_t          item_size;
    int             capacity;
    int             slots;      /* allocated so far, at most `capacity` */
    int             head;       /* the slot of the oldest item */
    int             count;
    int             receivers;  /* waiting for an item */
    int             senders;    /* waiting for room */
    bool            closed;     /* no item goes in any more (#3611) */
    _Alignas(IRON_CACHELINE) iron_mutex_t lock;
    iron_cond_t     not_full;
    iron_cond_t     not_empty;
    iron_atomic_u64 refs;       /* the owner's and each spawned task's */
    /* Beside each of the `capacity` places (#3088), which are gone round as
     * items go in (`lent_tail`) and out (`lent_head`), however many slots
     * the ring has by now: with an item, what its sender
     * told (iron_lent_tell); in a free place, what the task that took the
     * item out told, for the one that sends into it next, which could not
     * have gone on before. NULL until somebody tells something. The second
     * holds only between two: with one more task at either end, whose place
     * became free is a matter of speed (two workers that report on one
     * channel do not wait for each other). `sender` and `receiver` are the
     * first ones (iron_lent_self), `more` says that there was another. */
    void          **lent;
    int             lent_head, lent_tail;
    uint64_t        sender, receiver;
    bool            more;
    /* What the task that closed the channel told, for every receiver that
     * goes on because no item comes any more. */
    void           *lent_closed;
};

uint64_t Iron_channel_shares(Iron_Channel *ch) {
    return IRON_ATOMIC_U64_LOAD_ACQUIRE(ch->refs);
}

/* A capacity below 1, or above what the ring's `int` indexes can count, is
 * a mistake of the program and a panic with the Iron line of the
 * `Channel[T](capacity)` and the capacity given (#1878). It used to become
 * 1 without a word, and a capacity above the C int range another number.
 * Generated code calls through the macro of the same name, which passes
 * IRON_SITE. */
static unsigned char *channel_ring(size_t slots, size_t item_size) {
    if (slots > SIZE_MAX / item_size) iron_oom_abort("iron_threads.c:channel ring");
    unsigned char *ring = (unsigned char *)iron_mem_alloc_aligned(slots * item_size, IRON_CACHELINE);
    if (!ring) iron_oom_abort("iron_threads.c:channel ring");
    return ring;
}

Iron_Channel *(Iron_channel_create_of)(int64_t capacity, size_t item_size,
                                       const char *site_file, int site_line) {
    if (capacity < 1 || capacity > INT_MAX) {
        iron_panic_channel_capacity(site_file, site_line, capacity);
    }
    if (item_size == 0) item_size = 1;   /* an object without fields */
    Iron_Channel *ch = (Iron_Channel *)iron_mem_alloc_aligned(sizeof(Iron_Channel), _Alignof(Iron_Channel));
    if (!ch) iron_oom_abort("iron_threads.c:Iron_channel_create channel");

    size_t first = CHANNEL_FIRST_BYTES / item_size;
    if (first < 1) first = 1;
    ch->item_size = item_size;
    ch->capacity  = (int)capacity;
    ch->slots     = (size_t)capacity < first ? (int)capacity : (int)first;
    ch->ring      = channel_ring((size_t)ch->slots, item_size);
    ch->head      = 0;
    ch->count     = 0;
    ch->receivers = 0;
    ch->senders   = 0;
    ch->closed    = false;
    ch->lent_closed = NULL;
    ch->lent      = NULL;
    ch->lent_head = 0;
    ch->lent_tail = 0;
    ch->sender    = 0;
    ch->receiver  = 0;
    ch->more      = false;
    IRON_ATOMIC_U64_INIT(ch->refs, 1);

    IRON_MUTEX_INIT(ch->lock);
    IRON_COND_INIT(ch->not_full);
    IRON_COND_INIT(ch->not_empty);
    return ch;
}

Iron_Channel *Iron_channel_create(int capacity) {
    return (Iron_channel_create_of)(capacity, sizeof(void *), NULL, 0);
}

/* The two answer whether the item went in or came out: false says that the
 * channel is closed, for the callers to stop the program or say so. A channel that is
 * not there (no Iron program reaches this; the generated destroy clears its
 * slot) stops the program rather than dropping the item or answering a
 * value made of zero bytes (#1878). */
static IRON_NORETURN void channel_gone(const char *what) {
    fflush(stdout);
    fprintf(stderr, "iron: panic: %s on a channel that was already released\n", what);
    fflush(stderr);
    abort();
}

/* The slot `i` places after the oldest item. */
static inline void *channel_slot(const Iron_Channel *ch, int i) {
    int at = i < ch->slots - ch->head ? ch->head + i : i - (ch->slots - ch->head);
    return ch->ring + (size_t)at * ch->item_size;
}

/* Called for the last share: nothing else reads the queue. */
void Iron_channel_lent_ends(Iron_Channel *ch, IronLentEnds *to, IronLentEndsFn ends) {
    for (int i = 0; i < ch->count; i++)
        iron_lent_ends_behind(to, channel_slot(ch, i), 1, 0, ends);
}

/* Every slot is taken and the capacity is not reached: twice the slots, the
 * items moved to the start in their order. */
static void channel_grow(Iron_Channel *ch) {
    int slots = ch->slots > ch->capacity / 2 ? ch->capacity : ch->slots * 2;
    unsigned char *ring = channel_ring((size_t)slots, ch->item_size);
    size_t before_wrap = (size_t)(ch->slots - ch->head) * ch->item_size;
    memcpy(ring, ch->ring + (size_t)ch->head * ch->item_size, before_wrap);
    memcpy(ring + before_wrap, ch->ring, (size_t)ch->head * ch->item_size);
    iron_mem_free_aligned(ch->ring);
    ch->ring  = ring;
    ch->slots = slots;
    ch->head  = 0;
}

/* This thread goes on from what stands beside the place `at` and leaves
 * there what it knows then. Called with the lock held; answers whether the
 * program stops, for the caller to do once it has let go of the lock. */
static bool channel_lent(Iron_Channel *ch, int at, bool sends) {
    bool stop = false;
    void *was = ch->lent ? ch->lent[at] : NULL;
    if (was && !(sends && ch->more)) stop = iron_lent_learn(was);
    void *told = sends || !ch->more ? iron_lent_tell() : NULL;
    if (told && !ch->lent) {
        ch->lent = (void **)calloc((size_t)ch->capacity, sizeof(void *));
        if (!ch->lent) iron_oom_abort("iron_threads.c:channel_lent");
    }
    if (ch->lent) ch->lent[at] = told;
    iron_lent_told_free(was);
    return stop;
}
/* (no bounds, no entry: nothing to say, as in most programs) */
#define CHANNEL_LENT(ch, at, sends) \
    (((ch)->lent || iron_lent_range_span != 0) && channel_lent((ch), (at), (sends)))

static void channel_party(Iron_Channel *ch, uint64_t *first) {
    uint64_t self = iron_lent_self();
    if (*first == self) return;
    if (*first == 0) *first = self;
    else ch->more = true;
}

/* The oldest item, moved out. The lock is held and there is one. Answers
 * as channel_lent does. */
static bool channel_pop(Iron_Channel *ch, void *out) {
    channel_party(ch, &ch->receiver);
    bool stop = CHANNEL_LENT(ch, ch->lent_head, false);
    if (++ch->lent_head == ch->capacity) ch->lent_head = 0;
    memcpy(out, channel_slot(ch, 0), ch->item_size);
    if (++ch->head == ch->slots) ch->head = 0;
    ch->count--;
    if (ch->senders > 0) IRON_COND_SIGNAL(ch->not_full);
    return stop;
}

/* `item`, moved in as the newest. The lock is held and there is room.
 * Answers as channel_lent does. */
static bool channel_push(Iron_Channel *ch, const void *item) {
    channel_party(ch, &ch->sender);
    bool stop = CHANNEL_LENT(ch, ch->lent_tail, true);
    if (++ch->lent_tail == ch->capacity) ch->lent_tail = 0;
    if (ch->count == ch->slots) channel_grow(ch);
    memcpy(channel_slot(ch, ch->count), item, ch->item_size);
    ch->count++;
    if (ch->receivers > 0) IRON_COND_SIGNAL(ch->not_empty);
    return stop;
}

/* The end of the items: the channel is closed and none is left. What was
 * done before the close is known from here on. The lock is held; answers as
 * channel_lent does. */
static bool channel_ended(const Iron_Channel *ch) {
    return ch->lent_closed && iron_lent_learn(ch->lent_closed);
}

bool Iron_channel_put(Iron_Channel *ch, const void *item) {
    if (!ch) channel_gone("send");
    IRON_MUTEX_LOCK(ch->lock);
    while (!ch->closed && ch->count == ch->capacity) {
        iron_sched_why("room in a full channel (send)", NULL);
        ch->senders++;
        IRON_COND_WAIT(ch->not_full, ch->lock);
        ch->senders--;
    }
    bool sent = !ch->closed;
    bool stop = sent && channel_push(ch, item);
    IRON_MUTEX_UNLOCK(ch->lock);
    if (stop) iron_lent_learned_stop(IRON_LENT_BY_MESSAGE);
    return sent;
}

/* `why` is the wait, for a schedule that hangs. */
static bool channel_take(Iron_Channel *ch, void *out, const char *why) {
    IRON_MUTEX_LOCK(ch->lock);
    while (ch->count == 0 && !ch->closed) {
        iron_sched_why(why, NULL);
        ch->receivers++;
        IRON_COND_WAIT(ch->not_empty, ch->lock);
        ch->receivers--;
    }
    bool got  = ch->count > 0;
    bool stop = got ? channel_pop(ch, out) : channel_ended(ch);
    IRON_MUTEX_UNLOCK(ch->lock);
    if (stop) iron_lent_learned_stop(IRON_LENT_BY_MESSAGE);
    return got;
}

bool Iron_channel_take(Iron_Channel *ch, void *out) {
    if (!ch) channel_gone("recv");
    return channel_take(ch, out, "an item in an empty channel (recv)");
}

bool Iron_channel_next(Iron_Channel *ch, void *out) {
    if (!ch) channel_gone("next");
    return channel_take(ch, out, "an item in an empty channel (next)");
}

/* An item or a close can win the race with the timer. Test the queue with
 * the lock held even on expiry. A wakeup with nothing to take (another
 * reader got there first) does not start the timeout over. */
bool Iron_channel_recv_timeout(Iron_Channel *ch, void *out, int64_t ms) {
    if (!ch) channel_gone("recv_timeout");
    uint64_t start = ms > 0 ? Iron_monotonic_now_ms() : 0;
    IRON_MUTEX_LOCK(ch->lock);
    while (ch->count == 0 && !ch->closed && ms > 0) {
        uint64_t gone = Iron_monotonic_now_ms() - start;
        if (gone >= (uint64_t)ms) break;
        int64_t left = ms - (int64_t)gone;
        iron_sched_why("an item in an empty channel (recv_timeout)", NULL);
        ch->receivers++;
        int rc = iron_cond_timedwait_ms(&ch->not_empty, &ch->lock,
                                        left > INT_MAX ? INT_MAX : (int)left);
        ch->receivers--;
        if (rc == IRON_TIMEDWAIT_EXPIRED && left <= INT_MAX) break;
        if (rc == IRON_TIMEDWAIT_ERROR) {
            IRON_MUTEX_UNLOCK(ch->lock);
            fflush(stdout);  /* the program's earlier output comes first */
            fprintf(stderr, "iron: panic: recv_timeout could not wait on the channel\n");
            fflush(stderr);
            abort();
        }
    }
    bool got = ch->count > 0;
    bool stop = got ? channel_pop(ch, out) : ch->closed && channel_ended(ch);
    IRON_MUTEX_UNLOCK(ch->lock);
    if (stop) iron_lent_learned_stop(IRON_LENT_BY_MESSAGE);
    return got;
}

/* Every one that waits looks again: a receiver finds the end once the items
 * are gone, and a sender that its item has no place to go to. */
void Iron_channel_close(Iron_Channel *ch) {
    if (!ch) channel_gone("close");
    IRON_MUTEX_LOCK(ch->lock);
    if (!ch->closed) {
        ch->closed = true;
        ch->lent_closed = iron_lent_range_span != 0 ? iron_lent_tell() : NULL;
        if (ch->receivers > 0) IRON_COND_BROADCAST(ch->not_empty);
        if (ch->senders > 0) IRON_COND_BROADCAST(ch->not_full);
    }
    IRON_MUTEX_UNLOCK(ch->lock);
}

/* The channel of pointers of C callers (Iron_channel_create). */
bool Iron_channel_send(Iron_Channel *ch, void *item) {
    return Iron_channel_put(ch, &item);
}

void *Iron_channel_recv(Iron_Channel *ch) {
    void *item = NULL;
    (void)Iron_channel_take(ch, &item);
    return item;
}

/* The waits of a task that may be asked to stop (#3348). Registering takes
 * the lock of the groups, which is never taken with a channel's held: it is
 * done the first time the task has to wait, and the channel looked at again. */
bool Iron_channel_recv_or_stop(Iron_Channel *ch, void *out) {
    IronTaskToken *t = current_token;
    if (!t) return Iron_channel_take(ch, out);
    if (!ch) channel_gone("recv_or_stop");
    CancelWaiter w;
    bool waits = false, asked, stop = false;
    IRON_MUTEX_LOCK(ch->lock);
    while (!(asked = token_cancelled(t)) && ch->count == 0 && !ch->closed) {
        if (!waits) {
            IRON_MUTEX_UNLOCK(ch->lock);
            waiter_add(t, &w, &ch->lock, &ch->not_empty);
            waits = true;
            IRON_MUTEX_LOCK(ch->lock);
            continue;
        }
        iron_sched_why("an item in an empty channel (recv_or_stop)", NULL);
        ch->receivers++;
        IRON_COND_WAIT(ch->not_empty, ch->lock);
        ch->receivers--;
    }
    bool got = !asked && ch->count > 0;
    if (got) stop = channel_pop(ch, out);
    else if (!asked) stop = channel_ended(ch);
    /* The signal of an item may have woken this task: pass it on to another
     * one that waits. */
    else if (ch->count > 0 && ch->receivers > 0) IRON_COND_SIGNAL(ch->not_empty);
    IRON_MUTEX_UNLOCK(ch->lock);
    if (waits) waiter_remove(t, &w);
    if (stop) iron_lent_learned_stop(IRON_LENT_BY_MESSAGE);
    return got;
}

bool Iron_channel_send_or_stop(Iron_Channel *ch, const void *item) {
    IronTaskToken *t = current_token;
    if (!t) return Iron_channel_put(ch, item);
    if (!ch) channel_gone("send_or_stop");
    CancelWaiter w;
    bool waits = false;
    IRON_MUTEX_LOCK(ch->lock);
    while (!ch->closed && ch->count == ch->capacity && !token_cancelled(t)) {
        if (!waits) {
            IRON_MUTEX_UNLOCK(ch->lock);
            waiter_add(t, &w, &ch->lock, &ch->not_full);
            waits = true;
            IRON_MUTEX_LOCK(ch->lock);
            continue;
        }
        iron_sched_why("room in a full channel (send_or_stop)", NULL);
        ch->senders++;
        IRON_COND_WAIT(ch->not_full, ch->lock);
        ch->senders--;
    }
    /* Room and a request to stop: nothing has to wait, so it is sent. */
    bool sent = !ch->closed && ch->count < ch->capacity;
    bool stop = sent && channel_push(ch, item);
    IRON_MUTEX_UNLOCK(ch->lock);
    if (waits) waiter_remove(t, &w);
    if (stop) iron_lent_learned_stop(IRON_LENT_BY_MESSAGE);
    return sent;
}

bool Iron_channel_try_recv(Iron_Channel *ch, void **out) {
    if (!ch || !out) return false;
    IRON_MUTEX_LOCK(ch->lock);
    bool found = ch->count > 0;
    bool stop  = found && channel_pop(ch, out);
    IRON_MUTEX_UNLOCK(ch->lock);
    if (stop) iron_lent_learned_stop(IRON_LENT_BY_MESSAGE);
    return found;
}

void Iron_channel_retain(Iron_Channel *ch) {
    if (ch) (void)IRON_ATOMIC_U64_FETCH_ADD_RELAXED(ch->refs, 1);
}

/* `elem_drop` is given the slot of each item that nobody received (the glue
 * of an element type that has something to release), NULL when there is
 * nothing to do for them. */
void Iron_channel_destroy_with(Iron_Channel *ch, void (*elem_drop)(void *)) {
    if (!ch || !iron_shared_release(&ch->refs)) return;
    if (elem_drop)
        for (int i = 0; i < ch->count; i++) elem_drop(channel_slot(ch, i));
    iron_mem_free_aligned(ch->ring);
    for (int i = 0; ch->lent && i < ch->capacity; i++) iron_lent_told_free(ch->lent[i]);
    free(ch->lent);
    iron_lent_told_free(ch->lent_closed);
    IRON_MUTEX_DESTROY(ch->lock);
    IRON_COND_DESTROY(ch->not_full);
    IRON_COND_DESTROY(ch->not_empty);
    iron_mem_free_aligned(ch);
}

void Iron_channel_destroy(Iron_Channel *ch) {
    Iron_channel_destroy_with(ch, NULL);
}

/* The queued function values that nothing but the queue has, or, for `env`,
 * the queue and the caller, and that have a reference to the channel. The
 * lock is held: a count that is read here cannot grow, since whoever could
 * take another share would have one already. */
static uint64_t channel_own_closures(Iron_Channel *ch, const void *env) {
    uint64_t own = 0;
    for (int i = 0; i < ch->count; i++) {
        const Iron_Closure *c = (const Iron_Closure *)channel_slot(ch, i);
        if (env && c->env == env ? iron_cell_count(c->env) == 2 : iron_closure_env_only_in(c, ch)) own++;
    }
    return own;
}

/* The queue is emptied into a block of its own. The lock is held. */
static Iron_Closure *channel_take_closures(Iron_Channel *ch, int *n) {
    *n = ch->count;
    Iron_Closure *out = (Iron_Closure *)malloc((size_t)*n * sizeof(Iron_Closure));
    if (!out) iron_oom_abort("iron_threads.c:channel_take_closures");
    for (int i = 0; i < *n; i++) memcpy(&out[i], channel_slot(ch, i), sizeof(Iron_Closure));
    ch->count = 0;
    return out;
}

static void channel_release_closures(Iron_Closure *dead, int n) {
    for (int i = 0; i < n; i++) iron_closure_release(dead[i]);
    free(dead);
}

bool Iron_channel_end_closures(Iron_Channel *ch, void *env) {
    if (!ch || !iron_mutex_try_lock(&ch->lock)) return false;
    Iron_Closure *dead = NULL;
    int n = 0;
    bool last = false;
    for (int i = 0; i < ch->count; i++)
        if (((const Iron_Closure *)channel_slot(ch, i))->env == env) last = iron_cell_count(env) == 2;
    if (last && IRON_ATOMIC_U64_LOAD_ACQUIRE(ch->refs) == channel_own_closures(ch, env))
        dead = channel_take_closures(ch, &n);
    IRON_MUTEX_UNLOCK(ch->lock);
    channel_release_closures(dead, n);
    return n > 0;
}

void Iron_channel_destroy_closures(Iron_Channel *ch, void (*elem_drop)(void *)) {
    if (!ch) return;
    IRON_MUTEX_LOCK(ch->lock);
    uint64_t own = channel_own_closures(ch, NULL);
    if (own == 0) {
        IRON_MUTEX_UNLOCK(ch->lock);
        Iron_channel_destroy_with(ch, elem_drop);
        return;
    }
    /* (Not the last reference: each of those has one.) */
    IRON_HB_BEFORE(&ch->refs);
    Iron_Closure *dead = NULL;
    int n = 0;
    if (IRON_ATOMIC_U64_FETCH_SUB_RELEASE(ch->refs, 1) == own + 1)
        dead = channel_take_closures(ch, &n);
    IRON_MUTEX_UNLOCK(ch->lock);
    channel_release_closures(dead, n);
}

/* ── Iron_Mutex ──────────────────────────────────────────────────────────── */

Iron_Mutex *Iron_mutex_create(void *initial_value, size_t size) {
    /* FIX-02: replace soft-NULL returns with iron_oom_abort. */
    Iron_Mutex *m = (Iron_Mutex *)iron_mem_alloc_aligned(sizeof(Iron_Mutex), _Alignof(Iron_Mutex));
    if (!m) iron_oom_abort("iron_threads.c:Iron_mutex_create mutex");

    m->value = malloc(size);
    if (!m->value) iron_oom_abort("iron_threads.c:Iron_mutex_create value");
    m->value_size = size;
    if (initial_value && size > 0) {
        memcpy(m->value, initial_value, size);
    }
    IRON_MUTEX_INIT(m->lock);
    IRON_ATOMIC_U64_INIT(m->refs, 1);
    m->holder = 0;
    m->ranked = false;
    m->rank = 0;
    return m;
}

void Iron_mutex_retain(Iron_Mutex *m) {
    if (m) (void)IRON_ATOMIC_U64_FETCH_ADD_RELAXED(m->refs, 1);
}

/* Drop one reference; true when it was the last (the caller frees). */
bool iron_shared_release(iron_atomic_u64 *refs) {
    IRON_HB_BEFORE(refs);
    if (IRON_ATOMIC_U64_FETCH_SUB_RELEASE(*refs, 1) != 1) return false;
    IRON_ATOMIC_FENCE_ACQUIRE();
    IRON_HB_AFTER(refs);
    (void)IRON_ATOMIC_U64_LOAD_ACQUIRE(*refs);   /* the fence, as TSan sees it */
    return true;
}

/* A `drop` block that runs at the end of the program uses a global lock
 * that has ended. */
void iron_lock_gone(const char *what) {
    fflush(stdout);
    fprintf(stderr, "iron: panic: %s that was already released\n", what);
    fflush(stderr);
    abort();
}

void *Iron_mutex_lock(Iron_Mutex *m) {
    if (!m) iron_lock_gone("lock() on a Mutex");
    /* Only the holder stores its own id, so finding ours means this thread
     * holds the lock: waiting would never end. */
    uint64_t self = iron_thread_os_id();
    if (__atomic_load_n(&m->holder, __ATOMIC_RELAXED) == self)
        iron_panic_lock_reentry("Mutex");
    IRON_MUTEX_LOCK(m->lock);
    __atomic_store_n(&m->holder, self, __ATOMIC_RELAXED);
    return m->value;
}

void Iron_mutex_unlock(Iron_Mutex *m) {
    if (!m) return;
    __atomic_store_n(&m->holder, 0, __ATOMIC_RELAXED);
    IRON_MUTEX_UNLOCK(m->lock);
}

/* Phase 37 rc-balance (M5): element-drop-aware mutex destroy. Runs the
 * wrapped value's destructor trampoline (threaded by the per-T glue) before
 * freeing the value storage — a droppable/rc element parked in a Mutex[T]
 * previously leaked its resource. elem_drop == NULL preserves the
 * historical free-only behavior for trivially-destructible T. */
void Iron_mutex_destroy_with(Iron_Mutex *m, void (*elem_drop)(void *)) {
    if (!m || !iron_shared_release(&m->refs)) return;
    if (m->value && elem_drop) elem_drop(m->value);
    free(m->value);
    IRON_MUTEX_DESTROY(m->lock);
    iron_mem_free_aligned(m);
}

void Iron_mutex_destroy(Iron_Mutex *m) {
    /* Back-compat shim: existing emit_helpers.c glue calls this arity. */
    Iron_mutex_destroy_with(m, NULL);
}

bool Iron_mutex_end_closure(Iron_Mutex *m, void *env) {
    /* (A guard has a reference of its own: with one reference this thread
     * is not inside the lock, which it may not try to take twice.) */
    if (!m || IRON_ATOMIC_U64_LOAD_ACQUIRE(m->refs) != 1 || !iron_mutex_try_lock(&m->lock)) return false;
    Iron_Closure dead;
    bool ends = iron_closure_take_last((Iron_Closure *)m->value, env, &m->refs, &dead);
    IRON_MUTEX_UNLOCK(m->lock);
    iron_closure_release(dead);
    return ends;
}

bool iron_rwlock_end_closure(iron_rwlock_t *lock, iron_atomic_u64 *refs, Iron_Closure *at, void *env) {
    if (IRON_ATOMIC_U64_LOAD_ACQUIRE(*refs) != 1 || !iron_rwlock_try_wrlock(lock)) return false;
    Iron_Closure dead;
    bool ends = iron_closure_take_last(at, env, refs, &dead);
    IRON_RWLOCK_WRUNLOCK(*lock);
    iron_closure_release(dead);
    return ends;
}

void Iron_mutex_destroy_closure(Iron_Mutex *m, void (*elem_drop)(void *)) {
    if (!m) return;
    /* A guard of this thread has the lock: the guard's own reference is let
     * go after it, and asks then. */
    if (__atomic_load_n(&m->holder, __ATOMIC_RELAXED) != iron_thread_os_id() &&
        iron_mutex_try_lock(&m->lock)) {
        Iron_Closure dead;
        bool done = iron_closure_left_alone((Iron_Closure *)m->value, m, &m->refs, &dead);
        IRON_MUTEX_UNLOCK(m->lock);
        if (done) {
            iron_closure_release(dead);
            return;
        }
    }
    Iron_mutex_destroy_with(m, elem_drop);
}

/* ── Lock order by rank (#3344) ────────────────────────────────────────────
 * The ranked locks this thread holds, in the order it took them. Only the
 * thread itself reads and writes its list, so the check adds no
 * synchronisation between threads: a data race a sanitizer would report is
 * still reported. The list is on the heap only past the first entries, and
 * goes back there when the thread holds none. */
#ifdef IRON_TASKS_VIRTUAL
typedef RankHeldTl IronRankHeld;
#else
typedef struct {
    const void *lock;
    int64_t     rank;
    const char *kind;
    const char *file;
    int         line;
    bool        shared;   /* a read lock of an RWLock */
} IronRankHeld;
#endif

#define IRON_RANKS_INLINE 8
#ifdef IRON_TASKS_VIRTUAL
_Static_assert(sizeof(((ThreadsTl *)0)->ranks_first) == IRON_RANKS_INLINE * sizeof(IronRankHeld), "same");
#define s_ranks_first (THREADS_TL->ranks_first)
#define s_ranks       (THREADS_TL->ranks)
#define s_ranks_count (THREADS_TL->ranks_count)
/* (a block starts as zeroes) */
#define s_ranks_cap   (*rank_cap())
static size_t *rank_cap(void) {
    size_t *cap = &THREADS_TL->ranks_cap;
    if (*cap == 0) *cap = IRON_RANKS_INLINE;
    return cap;
}
#else
static _Thread_local IronRankHeld  s_ranks_first[IRON_RANKS_INLINE];
static _Thread_local IronRankHeld *s_ranks = NULL;   /* NULL: s_ranks_first */
static _Thread_local size_t        s_ranks_count = 0;
static _Thread_local size_t        s_ranks_cap = IRON_RANKS_INLINE;
#endif

static void rank_taken(const void *lock, int64_t rank, const char *kind, bool shared,
                       const char *file, int line) {
    IronRankHeld *held = s_ranks ? s_ranks : s_ranks_first;
    const IronRankHeld *lowest = NULL;
    for (size_t i = 0; i < s_ranks_count; i++) {
        if (held[i].lock == lock) {
            /* Two read guards of one RWLock are allowed (manual 7.3). A
             * lock held for writing has a panic of its own for this, which
             * the acquire is about to raise. */
            if (!held[i].shared || shared) continue;
        }
        if (!lowest || held[i].rank < lowest->rank) lowest = &held[i];
    }
    if (lowest && rank >= lowest->rank)
        iron_panic_lock_order(kind, rank, file, line, lowest->kind, lowest->rank, lowest->file,
                              lowest->line);
    if (s_ranks_count == s_ranks_cap) {
        size_t cap = s_ranks_cap * 2;
        IronRankHeld *more = (IronRankHeld *)malloc(cap * sizeof(*more));
        if (!more) iron_oom_abort("iron_threads.c:rank_taken");
        memcpy(more, held, s_ranks_count * sizeof(*more));
        free(s_ranks);
        s_ranks = held = more;
        s_ranks_cap = cap;
    }
    held[s_ranks_count++] = (IronRankHeld){ lock, rank, kind, file, line, shared };
}

static void rank_released(const void *lock) {
    IronRankHeld *held = s_ranks ? s_ranks : s_ranks_first;
    for (size_t i = s_ranks_count; i > 0; i--) {
        if (held[i - 1].lock != lock) continue;
        memmove(&held[i - 1], &held[i], (s_ranks_count - i) * sizeof(*held));
        s_ranks_count--;
        break;
    }
    if (s_ranks_count == 0 && s_ranks) {
        free(s_ranks);
        s_ranks = NULL;
        s_ranks_cap = IRON_RANKS_INLINE;
    }
}

void Iron_mutex_set_rank(Iron_Mutex *m, int64_t rank) {
    if (!m) return;
    m->rank = rank;
    m->ranked = true;
}
void Iron_mutex_rank_taken(Iron_Mutex *m, const char *file, int line) {
    if (m && m->ranked) rank_taken(m, m->rank, "Mutex", false, file, line);
}
void Iron_mutex_rank_released(Iron_Mutex *m) {
    if (m && m->ranked) rank_released(m);
}

/* An RWLock keeps its rank in its own storage, past what the system's lock
 * uses, so that the lock has one layout in every build. */
typedef struct { int64_t rank; int64_t ranked; } IronRwRank;
#define IRON_RWRANK_AT (sizeof(((iron_rwlock_t *)0)->opaque) - 3 * sizeof(uint64_t))
static IronRwRank rwrank_of(const iron_rwlock_t *l) {
    IronRwRank r;
    memcpy(&r, l->opaque + IRON_RWRANK_AT, sizeof(r));
    return r;
}
void iron_rwlock_set_rank(iron_rwlock_t *l, int64_t rank) {
    IronRwRank r = { rank, 1 };
    memcpy(l->opaque + IRON_RWRANK_AT, &r, sizeof(r));
}
void iron_rwlock_rank_taken(iron_rwlock_t *l, bool shared, const char *file, int line) {
    IronRwRank r = rwrank_of(l);
    if (r.ranked) rank_taken(l, r.rank, shared ? "RWLock read" : "RWLock write", shared, file, line);
}
void iron_rwlock_rank_released(iron_rwlock_t *l) {
    if (rwrank_of(l).ranked) rank_released(l);
}

/* ── Lock / CondVar raw primitives ───────────────────────────────────────── */

void Iron_lock_init(Iron_Lock *l)    { IRON_MUTEX_INIT(*l); }
void Iron_lock_acquire(Iron_Lock *l) { IRON_MUTEX_LOCK(*l); }
void Iron_lock_release(Iron_Lock *l) { IRON_MUTEX_UNLOCK(*l); }

void Iron_condvar_init(Iron_CondVar *cv)                       { IRON_COND_INIT(*cv); }
void Iron_condvar_wait(Iron_CondVar *cv, Iron_Lock *l)         { IRON_COND_WAIT(*cv, *l); }
void Iron_condvar_signal(Iron_CondVar *cv)                     { IRON_COND_SIGNAL(*cv); }
void Iron_condvar_broadcast(Iron_CondVar *cv)                  { IRON_COND_BROADCAST(*cv); }

/* ── Global pool lifecycle (called from iron_runtime_init/shutdown) ───────── */

void iron_threads_init(void) {
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    int cpu_count = (int)si.dwNumberOfProcessors;
#else
    int cpu_count = (int)sysconf(_SC_NPROCESSORS_ONLN);
#endif
    int thread_count = (cpu_count > 1) ? (cpu_count - 1) : 1;
    /* The same schedule on a machine with another number of processors. */
    if (iron_sched_on) thread_count = 4;
    /* IRON_WORKERS sizes the pool that runs spawn statements and parallel
     * loops (#547): a program whose tasks block (sockets, databases) wants
     * more workers than cores, a container wants fewer than the host has. */
    const char *env_workers = getenv("IRON_WORKERS");
    if (env_workers && *env_workers) {
        char *end = NULL;
        long n = strtol(env_workers, &end, 10);
        if (end && *end == '\0' && n >= 1 && n <= 4096) thread_count = (int)n;
    }
#ifdef __EMSCRIPTEN__
    /* WEB-RUNTIME-03: Cap worker count on web builds. See
     * IRON_WEB_MAX_WORKERS define near top of this file for rationale. */
    if (thread_count > IRON_WEB_MAX_WORKERS) {
        thread_count = IRON_WEB_MAX_WORKERS;
    }
#endif
    static bool exit_lock_ready = false;
    if (!exit_lock_ready) {
        for (int i = 0; i < TASK_SLEEP_SLOTS; i++) {
            IRON_MUTEX_INIT(s_task_sleep[i].lock);
            IRON_COND_INIT(s_task_sleep[i].cond);
        }
        IRON_MUTEX_INIT(s_exit_lock);
        IRON_COND_INIT(s_exit_cond);
        IRON_MUTEX_INIT(s_group_lock);
        exit_lock_ready = true;
    }
    Iron_global_pool = Iron_pool_create("global", thread_count);
    /* Elastic I/O pool for blocking syscalls (DNS, TLS handshake, etc.).
     * Spawns on demand up to 64 workers; each worker self-retires after
     * 30 seconds of idle time. */
    Iron_io_pool = Iron_elastic_pool_create("io", 64, 30000);
}

/* At program end (manual 7.1) a thread that is still running is stopped
 * with the program: a fire-and-forget spawn blocked on a channel nobody
 * feeds (or merely still working) must not keep the process alive, and it
 * uses the runtime until the process ends. It may be a worker of the
 * global pool, and it may be a spawn on its own thread that hands work to
 * either pool: a parallel for goes to the global pool and a name lookup
 * to the io pool (#2049). So while a task is still running neither pool
 * is stopped, joined or freed, whether or not it has work at this moment:
 * both are left as they are to the process exit.
 *
 * With no task running nothing can reach the pools any more. A worker of
 * the global pool may still be between the end of its last item and its
 * return to the queue, and a job of the io pool (a lookup its caller gave
 * up on, bounded by the system's timeouts) may still be running: the
 * destructor joins the workers, so both finish first. */
void iron_threads_shutdown(void) {
#ifndef __EMSCRIPTEN__
    /* WEB-RUNTIME-02: Cannot join workers from the browser main thread.
     * Iron_pool_destroy calls pthread_join on every live worker, and
     * pthread_join under Emscripten maps to Atomics.wait, which is
     * forbidden on the main thread and hard-deadlocks under the default
     * ALLOW_BLOCKING_ON_MAIN_THREAD=0 setting. The browser reclaims
     * worker memory at page unload, so leaking here is acceptable on
     * web; the alternative is a guaranteed crash. */
    /* iron_runtime_shutdown has asked already; a caller that has not is
     * answered here without waiting for the jobs of the program's pools. */
    if (exit_task_state() != TASKS_NONE) return;
#ifdef IRON_TASKS_VIRTUAL
    iron_tasks_shutdown();
#endif
    if (Iron_io_pool) {
        Iron_pool_destroy(Iron_io_pool);
        Iron_io_pool = NULL;
    }
    if (Iron_global_pool) {
        Iron_pool_destroy(Iron_global_pool);
        Iron_global_pool = NULL;
    }
#endif
}

/* ── atomic.iron: AtomicInt / AtomicBool cells ─────────────────────────── */

/* Another task may run before the access: a loop that waits for one of these
 * to change must not run alone under a schedule. */
#ifdef IRON_TASKS_VIRTUAL
#define atomic_point() (iron_task_point(), iron_sched_point())
#else
#define atomic_point() iron_sched_point()
#endif

int64_t Iron_atomicnative_new(int64_t v) {
    int64_t *cell = (int64_t *)malloc(sizeof(int64_t));
    if (!cell) iron_oom_abort("iron_threads.c:Iron_atomicnative_new");
    __atomic_store_n(cell, v, __ATOMIC_SEQ_CST);
    return (int64_t)(intptr_t)cell;
}

void Iron_atomicnative_free(int64_t h) {
    free((void *)(intptr_t)h);
}

int64_t Iron_atomicnative_load(int64_t h) {
    atomic_point();
    if (!h) return 0;
    return __atomic_load_n((int64_t *)(intptr_t)h, __ATOMIC_SEQ_CST);
}

void Iron_atomicnative_store(int64_t h, int64_t v) {
    atomic_point();
    if (h) __atomic_store_n((int64_t *)(intptr_t)h, v, __ATOMIC_SEQ_CST);
}

int64_t Iron_atomicnative_add(int64_t h, int64_t d) {
    atomic_point();
    if (!h) return 0;
    return __atomic_add_fetch((int64_t *)(intptr_t)h, d, __ATOMIC_SEQ_CST);
}

int64_t Iron_atomicnative_swap(int64_t h, int64_t v) {
    atomic_point();
    if (!h) return 0;
    return __atomic_exchange_n((int64_t *)(intptr_t)h, v, __ATOMIC_SEQ_CST);
}

bool Iron_atomicnative_cas(int64_t h, int64_t expected, int64_t desired) {
    atomic_point();
    if (!h) return false;
    return __atomic_compare_exchange_n((int64_t *)(intptr_t)h, &expected, desired, false,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
