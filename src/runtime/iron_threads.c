/* iron_threads.c — Threading primitives for the Iron runtime.
 *
 * Implements:
 *   Iron_Pool    — fixed-size thread pool with FIFO work queue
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
static _Thread_local IronTaskToken *current_token;

typedef struct {
    void          (*fn)(void *arg);
    void           *arg;
    Iron_PoolWait  *wait;  /* optional — Iron_pool_submit_wait binds this */
    Iron_PoolGroup *group; /* optional — Iron_pool_submit_group binds this */
    void           *lent;  /* a task without a handle: its starter's lent bytes (#3029) */
    IronTaskToken  *token; /* a turn of a parallel for: the task the loop is in (#3348) */
} Iron_WorkItem;

struct Iron_Pool {
    iron_thread_t   *threads;
    int              thread_count;
    Iron_WorkItem   *queue;      /* circular buffer */
    int              queue_head;
    int              queue_tail;
    int              queue_count;
    int              queue_capacity;
    iron_mutex_t     lock;
    iron_cond_t      work_ready;
    iron_cond_t      work_done;
    int              pending;
    bool             shutdown;
    bool             started;    /* fixed pool: workers spawned (on first submit) */
    const char      *name;

    /* ── Phase 59 P01b: elastic mode ─────────────────────────────────────
     * When is_elastic is true, workers are spawned on demand (0..max_threads)
     * and self-retire after idle_timeout_ms of no work. idle_threads counts
     * workers currently blocked in iron_cond_timedwait_ms (used to decide
     * whether a submit needs to spawn a new worker). thread_slots_cap is the
     * total capacity of the threads[] array; slots cleared to {0} when a
     * worker retires or leaks so replacements can reuse the slot.
     */
    bool             is_elastic;
    int              max_threads;
    int              idle_threads;
    int              idle_timeout_ms;
    int              thread_slots_cap;
    int              leaked_count;

    /* What the thread that opened the pool was lent then (#3029), or NULL:
     * a task of the pool that writes there says so here, for the thread
     * that ends the pool and waits for it. */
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
static _Atomic uint64_t s_tasks_pool_jobs;
static _Atomic bool s_exit_waiting;
static iron_mutex_t s_exit_lock;
static iron_cond_t  s_exit_cond;
static bool s_exit_with_tasks;

static void run_pool_handle(void *work);

static void exit_waiter_wake(void) {
    if (!atomic_load(&s_exit_waiting)) return;
    IRON_MUTEX_LOCK(s_exit_lock);
    IRON_COND_BROADCAST(s_exit_cond);
    IRON_MUTEX_UNLOCK(s_exit_lock);
}

/* `own_pool`: a job of one of the program's own pools. */
static inline void task_begin(bool own_pool) {
    if (own_pool) {
        atomic_fetch_add(&s_tasks_pool_jobs, 1);
    } else {
        atomic_fetch_add(&s_tasks_other, 1);
        exit_waiter_wake();
    }
}
static inline void task_end(bool own_pool) {
    if (own_pool) {
        atomic_fetch_sub(&s_tasks_pool_jobs, 1);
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
    if (atomic_load(&s_tasks_other) == 0 && atomic_load(&s_tasks_pool_jobs) != 0) {
        IRON_MUTEX_LOCK(s_exit_lock);
        atomic_store(&s_exit_waiting, true);
        while (atomic_load(&s_tasks_pool_jobs) != 0 && atomic_load(&s_tasks_other) == 0) {
            iron_sched_why("the jobs of a pool that is a global", NULL);
            IRON_COND_WAIT(s_exit_cond, s_exit_lock);
        }
        atomic_store(&s_exit_waiting, false);
        IRON_MUTEX_UNLOCK(s_exit_lock);
    }
    if (atomic_load(&s_tasks_other) == 0 && atomic_load(&s_tasks_pool_jobs) == 0) return false;
    s_exit_with_tasks = true;
    return true;
}

bool iron_runtime_exit_with_tasks(void) {
    return s_exit_with_tasks;
}

/* Expand the circular-buffer work queue to double its capacity.
 * Must be called with pool->lock held. */
static void pool_queue_grow(Iron_Pool *pool) {
    int new_cap = pool->queue_capacity * 2;
    /* FIX-02: replace silent-drop fallback with iron_oom_abort (AUDIT-06 §22). */
    Iron_WorkItem *new_q = (Iron_WorkItem *)malloc(
        (size_t)new_cap * sizeof(Iron_WorkItem));
    if (!new_q) iron_oom_abort("iron_threads.c:pool_queue_grow");

    /* Copy items from circular buffer to linear new buffer */
    for (int i = 0; i < pool->queue_count; i++) {
        new_q[i] = pool->queue[(pool->queue_head + i) % pool->queue_capacity];
    }
    free(pool->queue);
    pool->queue          = new_q;
    pool->queue_head     = 0;
    pool->queue_tail     = pool->queue_count;
    pool->queue_capacity = new_cap;
}

/* Remove an item out of FIFO order while its waiter owns the pool lock. */
static Iron_WorkItem pool_take_queued_locked(Iron_Pool *pool, int k) {
    Iron_WorkItem item = pool->queue[(pool->queue_head + k) % pool->queue_capacity];
    for (int j = k; j < pool->queue_count - 1; j++) {
        pool->queue[(pool->queue_head + j) % pool->queue_capacity] =
            pool->queue[(pool->queue_head + j + 1) % pool->queue_capacity];
    }
    pool->queue_tail = (pool->queue_tail + pool->queue_capacity - 1) % pool->queue_capacity;
    pool->queue_count--;
    return item;
}

/* Only a worker can help a nested await on its own named pool. An external
 * caller must not run queued tasks on its thread. */
static _Thread_local Iron_Pool *current_worker_pool;

/* Worker thread entry point (fixed-size pools) */
static void *pool_worker(void *arg) {
    Iron_Pool *pool = (Iron_Pool *)arg;
    current_worker_pool = pool;
    iron_thread_set_name(pool->name);

    for (;;) {
        IRON_MUTEX_LOCK(pool->lock);

        /* Wait until there is work or the pool is shutting down */
        while (pool->queue_count == 0 && !pool->shutdown) {
            iron_sched_why("work", NULL);
            IRON_COND_WAIT(pool->work_ready, pool->lock);
        }

        if (pool->shutdown && pool->queue_count == 0) {
            IRON_MUTEX_UNLOCK(pool->lock);
            return NULL;
        }

        /* Dequeue one item */
        Iron_WorkItem item = pool->queue[pool->queue_head];
        pool->queue_head = (pool->queue_head + 1) % pool->queue_capacity;
        pool->queue_count--;

        IRON_MUTEX_UNLOCK(pool->lock);

        /* Execute the work item (a named task renames the thread) */
        const void *lent_was = item.lent ? iron_lent_ranges_take(item.lent) : NULL;
        current_token = item.token;
        item.fn(item.arg);
        current_token = NULL;
        if (item.lent) {
            iron_lent_ranges_take(lent_was);
            iron_lent_ranges_pass(item.lent, pool->lent);
            iron_lent_ranges_free(item.lent);
        }
        if (pool_item_counted(pool, item.fn)) task_end(pool_is_own(pool));
        iron_thread_set_name(pool->name);
        if (item.wait) {
            /* Treat ordinary submit on fixed pool as "worker finished the
             * work item" from the wait's perspective. NULL result since
             * the fn signature doesn't produce one. */
            Iron_poolwait_worker_finish(item.wait, NULL, NULL);
        }

        /* Decrement pending and signal barrier and group waiters */
        IRON_MUTEX_LOCK(pool->lock);
        pool->pending--;
        if (item.group) item.group->pending--;
        if (pool->pending == 0 || item.group) {
            IRON_COND_BROADCAST(pool->work_done);
        }
        IRON_MUTEX_UNLOCK(pool->lock);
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
    pool->queue_capacity   = 256;
    pool->queue_head       = 0;
    pool->queue_tail       = 0;
    pool->queue_count      = 0;
    pool->pending          = 0;
    pool->shutdown         = false;
    pool->is_elastic       = false;
    pool->max_threads      = thread_count;
    pool->idle_threads     = 0;
    pool->idle_timeout_ms  = 0;
    pool->thread_slots_cap = thread_count;
    pool->leaked_count     = 0;
    pool->lent             = NULL;

    pool->queue = (Iron_WorkItem *)malloc(
        (size_t)pool->queue_capacity * sizeof(Iron_WorkItem));
    if (!pool->queue) iron_oom_abort("iron_threads.c:Iron_pool_create queue");

    IRON_MUTEX_INIT(pool->lock);
    IRON_COND_INIT(pool->work_ready);
    IRON_COND_INIT(pool->work_done);

    pool->threads = (iron_thread_t *)malloc(
        (size_t)thread_count * sizeof(iron_thread_t));
    if (!pool->threads) iron_oom_abort("iron_threads.c:Iron_pool_create threads");

    /* The workers start with the first submit (pool_start_locked), so a
     * program that never uses the pool stays single threaded: cheaper to
     * start, and LLDB on Windows crashes or hangs on `continue` in
     * multithreaded programs (#388). */
    pool->started = false;
    return pool;
}

/* Fixed pool: spawn the workers if they have not started. Caller holds
 * pool->lock; a new worker blocks on it until the caller releases it. */
static void pool_start_locked(Iron_Pool *pool) {
    if (pool->is_elastic || pool->started) return;
    for (int i = 0; i < pool->thread_count; i++) {
        /* A thread the system refuses stops the program with the system's
         * reason and the pool's name; it used to be reported as out of
         * memory (#1878). */
        int rc = IRON_THREAD_CREATE(pool->threads[i], pool_worker, pool);
        if (rc != 0) iron_thread_start_failed("pool", pool->name, rc);
    }
    pool->started = true;
}

void Iron_pool_submit(Iron_Pool *pool, void (*fn)(void *), void *arg) {
    iron_elem_pins_share();
    if (!pool || !fn) return;
    /* (a task with a handle carries its own; one nobody can wait for has
     * nobody to tell) */
    void *lent = pool->lent && fn != run_pool_handle ? iron_lent_ranges_share_task() : NULL;

    IRON_MUTEX_LOCK(pool->lock);

    if (pool->queue_count == pool->queue_capacity) {
        pool_queue_grow(pool);
    }

    pool->queue[pool->queue_tail].fn   = fn;
    pool->queue[pool->queue_tail].arg  = arg;
    pool->queue[pool->queue_tail].wait = NULL;
    pool->queue[pool->queue_tail].group = NULL;
    pool->queue[pool->queue_tail].lent = lent;
    pool->queue[pool->queue_tail].token = NULL;
    pool->queue_tail  = (pool->queue_tail + 1) % pool->queue_capacity;
    pool->queue_count++;
    pool->pending++;
    if (pool_item_counted(pool, fn)) task_begin(pool_is_own(pool));

    /* Elastic pools spawn a new worker on demand: if no worker is currently
     * parked in the timed wait AND we haven't hit max_threads, spawn now.
     * This ensures the submit never stalls on an empty pool. */
    if (pool->is_elastic
        && pool->idle_threads == 0
        && pool->thread_count < pool->max_threads) {
        pool_spawn_elastic_worker_locked(pool);
    }

    pool_start_locked(pool);
    IRON_COND_SIGNAL(pool->work_ready);
    IRON_MUTEX_UNLOCK(pool->lock);
}

void Iron_pool_submit_wait(Iron_Pool *pool,
                           void (*fn)(void *),
                           void *arg,
                           Iron_PoolWait *wait) {
    iron_elem_pins_share();
    if (!pool || !fn) return;

    IRON_MUTEX_LOCK(pool->lock);

    if (pool->queue_count == pool->queue_capacity) {
        pool_queue_grow(pool);
    }

    pool->queue[pool->queue_tail].fn   = fn;
    pool->queue[pool->queue_tail].arg  = arg;
    pool->queue[pool->queue_tail].wait = wait;
    pool->queue[pool->queue_tail].group = NULL;
    pool->queue[pool->queue_tail].lent = NULL;
    pool->queue[pool->queue_tail].token = NULL;
    pool->queue_tail  = (pool->queue_tail + 1) % pool->queue_capacity;
    pool->queue_count++;
    pool->pending++;
    if (pool_item_counted(pool, fn)) task_begin(pool_is_own(pool));

    if (pool->is_elastic
        && pool->idle_threads == 0
        && pool->thread_count < pool->max_threads) {
        pool_spawn_elastic_worker_locked(pool);
    }

    pool_start_locked(pool);
    IRON_COND_SIGNAL(pool->work_ready);
    IRON_MUTEX_UNLOCK(pool->lock);
}

void Iron_pool_submit_group(Iron_Pool *pool, void (*fn)(void *), void *arg,
                            Iron_PoolGroup *group) {
    iron_elem_pins_share();
    if (!pool || !fn) return;

    IRON_MUTEX_LOCK(pool->lock);

    if (pool->queue_count == pool->queue_capacity) {
        pool_queue_grow(pool);
    }

    pool->queue[pool->queue_tail].fn    = fn;
    pool->queue[pool->queue_tail].arg   = arg;
    pool->queue[pool->queue_tail].wait  = NULL;
    pool->queue[pool->queue_tail].group = group;
    pool->queue[pool->queue_tail].lent  = NULL;
    pool->queue[pool->queue_tail].token = current_token;
    pool->queue_tail  = (pool->queue_tail + 1) % pool->queue_capacity;
    pool->queue_count++;
    pool->pending++;
    if (pool_item_counted(pool, fn)) task_begin(pool_is_own(pool));
    group->pending++;

    if (pool->is_elastic
        && pool->idle_threads == 0
        && pool->thread_count < pool->max_threads) {
        pool_spawn_elastic_worker_locked(pool);
    }

    pool_start_locked(pool);
    IRON_COND_SIGNAL(pool->work_ready);
    IRON_MUTEX_UNLOCK(pool->lock);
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
        int k = -1;
        for (int j = 0; j < pool->queue_count; j++) {
            if (pool->queue[(pool->queue_head + j) % pool->queue_capacity].group == group) {
                k = j;
                break;
            }
        }
        if (k < 0) {
            /* every remaining item is running on a worker */
            iron_sched_why("the other turns of a parallel for", NULL);
            IRON_COND_WAIT(pool->work_done, pool->lock);
            continue;
        }
        Iron_WorkItem item = pool_take_queued_locked(pool, k);
        IRON_MUTEX_UNLOCK(pool->lock);

        item.fn(item.arg);
        if (pool_item_counted(pool, item.fn)) task_end(pool_is_own(pool));

        IRON_MUTEX_LOCK(pool->lock);
        pool->pending--;
        group->pending--;
        if (pool->pending == 0) {
            IRON_COND_BROADCAST(pool->work_done);
        }
    }
    IRON_MUTEX_UNLOCK(pool->lock);
}

void Iron_pool_barrier(Iron_Pool *pool) {
    if (!pool) return;
    IRON_MUTEX_LOCK(pool->lock);
    while (pool->pending > 0) {
        iron_sched_why("the jobs of the pool", pool->name);
        IRON_COND_WAIT(pool->work_done, pool->lock);
    }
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
    free(pool->queue);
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
        while (pool->queue_count == 0 && !pool->shutdown) {
            pool->idle_threads++;
            iron_sched_why("work", NULL);
            int rc = iron_cond_timedwait_ms(&pool->work_ready,
                                            &pool->lock,
                                            pool->idle_timeout_ms);
            pool->idle_threads--;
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

        if (pool->shutdown && pool->queue_count == 0) {
            /* Shutdown is set: leave our slot as-is. Destroy will snapshot
             * the live threads, join us, and zero the slot. We don't need
             * to clear it ourselves here. */
            pool->thread_count--;
            IRON_MUTEX_UNLOCK(pool->lock);
            return NULL;
        }

        if (expired && pool->queue_count == 0) {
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
        Iron_WorkItem item = pool->queue[pool->queue_head];
        pool->queue_head = (pool->queue_head + 1) % pool->queue_capacity;
        pool->queue_count--;

        IRON_MUTEX_UNLOCK(pool->lock);

        /* Execute the work item (a named task renames the thread) */
        current_token = item.token;
        item.fn(item.arg);
        current_token = NULL;
        if (pool_item_counted(pool, item.fn)) task_end(pool_is_own(pool));
        iron_thread_set_name(pool->name);
        if (item.wait) {
            Iron_poolwait_worker_finish(item.wait, NULL, NULL);
        }

        /* Decrement pending and signal barrier and group waiters */
        IRON_MUTEX_LOCK(pool->lock);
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
    pool->queue_capacity   = 256;
    pool->queue_head       = 0;
    pool->queue_tail       = 0;
    pool->queue_count      = 0;
    pool->pending          = 0;
    pool->shutdown         = false;
    pool->started          = true;
    pool->is_elastic       = true;
    pool->max_threads      = max_threads;
    pool->idle_threads     = 0;
    pool->idle_timeout_ms  = idle_timeout_ms;
    pool->thread_slots_cap = max_threads;
    pool->leaked_count     = 0;
    pool->lent             = NULL;

    pool->queue = (Iron_WorkItem *)malloc(
        (size_t)pool->queue_capacity * sizeof(Iron_WorkItem));
    if (!pool->queue) iron_oom_abort("iron_threads.c:Iron_elastic_pool_create queue");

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

void Iron_pool_mark_one_leaked(Iron_Pool *pool) {
    if (!pool) return;
    IRON_MUTEX_LOCK(pool->lock);
    pool->leaked_count++;
    if (pool->pending > 0) pool->pending--;
    /* Decrement thread_count so the next submit can spawn a replacement.
     * The leaked worker is still alive OS-wise but will retire through its
     * own idle path; we accept temporary slot occupancy. */
    if (pool->thread_count > 0) pool->thread_count--;
    /* If pending just hit zero, wake up barrier waiters so they don't
     * block forever on a leaked worker's ghost pending count. */
    if (pool->pending == 0) {
        IRON_COND_BROADCAST(pool->work_done);
    }
    IRON_MUTEX_UNLOCK(pool->lock);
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
    IRON_MUTEX_LOCK(w->lock);
    int rc = 1;
    if (!w->completed) {
        int wrc = iron_cond_timedwait_ms(&w->cond, &w->lock, timeout_ms);
        if (wrc == IRON_TIMEDWAIT_OK) {
            rc = w->completed ? 1 : 0;
        } else if (wrc == IRON_TIMEDWAIT_EXPIRED) {
            rc = w->completed ? 1 : 0;
        } else {
            rc = -1;
        }
    }
    IRON_MUTEX_UNLOCK(w->lock);
    return rc;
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
};

static iron_mutex_t s_group_lock;
_Thread_local IronTaskGroup *iron_task_group_next;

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
    group_leave_opener_locked(g);
    group_unref_locked(g, &dead);
    IRON_MUTEX_UNLOCK(s_group_lock);
    group_free(dead);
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

/* Last: the task touches nothing of the program any more. */
static void group_task_over(IronTaskGroup *g) {
    IronTaskGroup *dead = NULL;
    IRON_MUTEX_LOCK(s_group_lock);
    g->running--;
    IRON_COND_BROADCAST(g->changed);
    group_unref_locked(g, &dead);
    IRON_MUTEX_UNLOCK(s_group_lock);
    group_free(dead);
}

bool iron_task_cancelled(void) {
    /* (a task may ask in a loop and do nothing else) */
    iron_sched_point();
    return current_token && token_cancelled(current_token);
}

bool IronTaskCancelled(void) { return iron_task_cancelled(); }

#define IRON_CANCEL_SLICE_MS 10

int iron_task_wait_slice(int ms) {
    return current_token && ms > IRON_CANCEL_SLICE_MS ? IRON_CANCEL_SLICE_MS : ms;
}

bool iron_task_sleep_ms(int64_t ms) {
    IronTaskToken *t = current_token;
    if (!t) return false;
    if (ms <= 0) {
        iron_sched_point();
        return true;
    }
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
    return true;
}

/* ── Iron_Handle (spawn / await) ─────────────────────────────────────────── */

typedef struct {
    Iron_Handle *handle;
    void (*fn)(void *);
    void (*result_fn)(void *, Iron_Handle *);
    void *arg;
    bool own_pool;   /* runs on one of the program's own pools (#1929) */
    void *pool_lent; /* Iron_Pool.lent of that pool */
} HandleWrapper;

/* The tasks whose bodies this thread is inside, the innermost first: a
 * pool's worker that waits for a queued task runs it on its own stack
 * (help_queued_handle). */
typedef struct RunningTask {
    const Iron_Handle  *handle;
    struct RunningTask *outer;
} RunningTask;
static _Thread_local RunningTask *running_task;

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
    HandleWrapper *w = (HandleWrapper *)arg;
    Iron_Handle *h   = w->handle;
    void (*fn)(void *) = w->fn;
    void (*result_fn)(void *, Iron_Handle *) = w->result_fn;
    void *fn_arg = w->arg;
    bool own_pool = w->own_pool;
    void *pool_lent = w->pool_lent;
    free(w);

    /* The task asks about the bytes the code that started it was lent
     * (#3029). */
    IronLentTask lent_was = iron_lent_task_begin(h->lent);
    RunningTask self = {h, running_task};
    running_task = &self;
    IronTaskToken *token = (IronTaskToken *)h->token;
    IronTaskGroup *group = token ? token->group : NULL;
    IronTaskToken *outer_token = current_token;
    current_token = token;
    if (result_fn) result_fn(fn_arg, h);
    else fn(fn_arg);
    if (token) token_finished(token, h->failed);
    running_task = self.outer;
    current_token = outer_token;
    iron_lent_task_end(lent_was);
    if (pool_lent) iron_lent_ranges_pass(h->lent, pool_lent);

    /* The task has ended once nothing of it can run any more (#1929):
     * before the code that waits for it is woken, or, when the task has
     * no handle any more, after its result was dropped (a `drop`
     * block may read a global). */
    IRON_MUTEX_LOCK(h->lock);
    h->done = true;
    bool abandoned = h->abandoned;
    if (!abandoned) task_end(own_pool);
    IRON_COND_SIGNAL(h->cond);
    IRON_MUTEX_UNLOCK(h->lock);
    if (abandoned) {
        destroy_unread_task(h);
        task_end(own_pool);
    }
    if (group) group_task_over(group);
    return NULL;
}

uint8_t *IronWorkerPoolOpen(const char *name, int64_t workers) {
    if (workers < 1 || workers > INT_MAX ||
        (uint64_t)workers > SIZE_MAX / sizeof(iron_thread_t)) {
        fputs("panic: Pool worker count out of range\n", stderr);
        abort();
    }
    size_t bytes = strlen(name) + 1;
    char *owned_name = malloc(bytes);
    if (!owned_name) iron_oom_abort("worker pool name");
    memcpy(owned_name, name, bytes);
    Iron_Pool *pool = Iron_pool_create(owned_name, (int)workers);
    if (pool) pool->lent = iron_lent_ranges_share_task();
    return (uint8_t *)pool;
}

void IronWorkerPoolClose(uint8_t *handle) {
    if (!handle) return;
    Iron_Pool *pool = (Iron_Pool *)handle;
    const char *name = pool->name;
    void *lent = pool->lent;
    Iron_pool_barrier(pool);
    Iron_pool_destroy(pool);
    free((void *)name);
    iron_lent_ranges_unshare(lent);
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
    h->pooled = pool != NULL;
    IRON_MUTEX_INIT(h->lock);
    IRON_COND_INIT(h->cond);
    HandleWrapper *w = malloc(sizeof(*w));
    if (!w) iron_oom_abort("iron_handle_start wrapper");
    h->lent = iron_lent_ranges_share_task();
    *w = (HandleWrapper){h, fn, result_fn, pass_handle ? h : arg, pool_is_own(pool),
                         pool ? pool->lent : NULL};
    task_begin(pool_is_own(pool));
    if (pool) {
        Iron_pool_submit(pool, run_pool_handle, w);
    } else {
        int rc = IRON_THREAD_CREATE(h->thread, handle_thread_fn, w);
        if (rc != 0) iron_thread_start_failed("task", name, rc);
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
 * can themselves block, and an external caller must respect the pool size. */
static void help_queued_handle(Iron_Pool *pool, Iron_Handle *handle) {
    IRON_MUTEX_LOCK(pool->lock);
    for (int i = 0; i < pool->queue_count; i++) {
        Iron_WorkItem *queued = &pool->queue[(pool->queue_head + i) % pool->queue_capacity];
        if (queued->fn != run_pool_handle ||
            ((HandleWrapper *)queued->arg)->handle != handle) continue;

        Iron_WorkItem item = pool_take_queued_locked(pool, i);
        IRON_MUTEX_UNLOCK(pool->lock);
        item.fn(item.arg);
        IRON_MUTEX_LOCK(pool->lock);
        if (--pool->pending == 0) IRON_COND_BROADCAST(pool->work_done);
        break;
    }
    IRON_MUTEX_UNLOCK(pool->lock);
}

void Iron_handle_wait(Iron_Handle *handle) {
    if (!handle) return;
    if (handle->pooled && current_worker_pool) help_queued_handle(current_worker_pool, handle);

    IRON_MUTEX_LOCK(handle->lock);
    while (!handle->done) {
        iron_sched_why("a task it awaits", NULL);
        IRON_COND_WAIT(handle->cond, handle->lock);
    }
    IRON_MUTEX_UNLOCK(handle->lock);

    if (!handle->pooled) IRON_THREAD_JOIN(handle->thread);
}

void Iron_handle_destroy(Iron_Handle *handle) {
    if (!handle) return;
    IRON_MUTEX_DESTROY(handle->lock);
    IRON_COND_DESTROY(handle->cond);
    iron_lent_ranges_free(handle->lent);
    free(handle->token);
    free(handle);
}

void *iron_future_await(Iron_Handle *handle) {
    if (!handle) return NULL;
    Iron_handle_wait(handle);       /* blocks until done, joins thread */
    void *result = handle->result;  /* capture before destroy */
    iron_lent_ranges_joined(handle->lent);
    Iron_handle_destroy(handle);    /* free mutex/cond/handle */
    return result;
}

/* Moving or awaiting a Task claims the handle exactly once. Copies of a
 * containing object share the ticket's atomic claim via its rc field. */
struct Iron_IronTaskTicket {
    _Atomic(Iron_Handle *) handle;
};

void iron_handle_detach(Iron_Handle *h) {
    IRON_MUTEX_LOCK(h->lock);
    bool done = h->done;
    if (!done) {
        if (!h->pooled) iron_thread_detach(h->thread);
        h->abandoned = true;
    }
    IRON_MUTEX_UNLOCK(h->lock);
    if (done) {
        if (!h->pooled) IRON_THREAD_JOIN(h->thread);
        destroy_unread_task(h);
    }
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
    iron_lent_ranges_joined(h->lent);
    destroy_unread_task(h);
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
        fputs("panic: task has already been moved or awaited\n", stderr);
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

struct Iron_Channel {
    void          **ring;
    int             capacity;
    int             head;
    int             tail;
    int             count;
    _Alignas(IRON_CACHELINE) iron_mutex_t lock;
    iron_cond_t     not_full;
    iron_cond_t     not_empty;
    iron_atomic_u64 refs;       /* the owner's and each spawned task's */
};

/* A capacity below 1, or above what the ring's `int` indexes can count, is
 * a mistake of the program and a panic with the Iron line of the
 * `Channel[T](capacity)` and the capacity given (#1878). It used to become
 * 1 without a word, and a capacity above the C int range another number.
 * Generated code calls through the macro of the same name, which passes
 * IRON_SITE. */
Iron_Channel *(Iron_channel_create_i64)(int64_t capacity, const char *site_file,
                                        int site_line) {
    if (capacity < 1 || capacity > INT_MAX) {
        iron_panic_channel_capacity(site_file, site_line, capacity);
    }
    return Iron_channel_create((int)capacity);
}

Iron_Channel *Iron_channel_create(int capacity) {
    if (capacity < 1) iron_panic_channel_capacity(NULL, 0, capacity);
    Iron_Channel *ch = (Iron_Channel *)iron_mem_alloc_aligned(sizeof(Iron_Channel), _Alignof(Iron_Channel));
    if (!ch) iron_oom_abort("iron_threads.c:Iron_channel_create channel");

    ch->ring     = (void **)malloc((size_t)capacity * sizeof(void *));
    if (!ch->ring) iron_oom_abort("iron_threads.c:Iron_channel_create ring");
    ch->capacity = capacity;
    ch->head     = 0;
    ch->tail     = 0;
    ch->count    = 0;
    IRON_ATOMIC_U64_INIT(ch->refs, 1);

    IRON_MUTEX_INIT(ch->lock);
    IRON_COND_INIT(ch->not_full);
    IRON_COND_INIT(ch->not_empty);
    return ch;
}

/* send and recv have no failure to report: they wait. A channel that is
 * not there (no Iron program reaches this; the generated destroy clears its
 * slot) stops the program rather than dropping the item or answering a
 * value made of zero bytes (#1878). */
static IRON_NORETURN void channel_gone(const char *what) {
    fflush(stdout);
    fprintf(stderr, "iron: panic: %s on a channel that was already released\n", what);
    fflush(stderr);
    abort();
}

void Iron_channel_send(Iron_Channel *ch, void *item) {
    if (!ch) channel_gone("send");
    IRON_MUTEX_LOCK(ch->lock);
    while (ch->count == ch->capacity) {
        iron_sched_why("room in a full channel (send)", NULL);
        IRON_COND_WAIT(ch->not_full, ch->lock);
    }
    ch->ring[ch->tail] = item;
    ch->tail = (ch->tail + 1) % ch->capacity;
    ch->count++;
    IRON_COND_SIGNAL(ch->not_empty);
    IRON_MUTEX_UNLOCK(ch->lock);
}

void *Iron_channel_recv(Iron_Channel *ch) {
    if (!ch) channel_gone("recv");
    IRON_MUTEX_LOCK(ch->lock);
    while (ch->count == 0) {
        iron_sched_why("an item in an empty channel (recv)", NULL);
        IRON_COND_WAIT(ch->not_empty, ch->lock);
    }
    void *item   = ch->ring[ch->head];
    ch->head     = (ch->head + 1) % ch->capacity;
    ch->count--;
    IRON_COND_SIGNAL(ch->not_full);
    IRON_MUTEX_UNLOCK(ch->lock);
    return item;
}

/* The waits of a task that may be asked to stop (#3348). Registering takes
 * the lock of the groups, which is never taken with a channel's held: it is
 * done the first time the task has to wait, and the channel looked at again. */
void *Iron_channel_recv_or_stop(Iron_Channel *ch) {
    IronTaskToken *t = current_token;
    if (!t) return Iron_channel_recv(ch);
    if (!ch) channel_gone("recv_or_stop");
    CancelWaiter w;
    bool waits = false, stop;
    void *item = NULL;
    IRON_MUTEX_LOCK(ch->lock);
    while (!(stop = token_cancelled(t)) && ch->count == 0) {
        if (!waits) {
            IRON_MUTEX_UNLOCK(ch->lock);
            waiter_add(t, &w, &ch->lock, &ch->not_empty);
            waits = true;
            IRON_MUTEX_LOCK(ch->lock);
            continue;
        }
        iron_sched_why("an item in an empty channel (recv_or_stop)", NULL);
        IRON_COND_WAIT(ch->not_empty, ch->lock);
    }
    if (!stop) {
        item     = ch->ring[ch->head];
        ch->head = (ch->head + 1) % ch->capacity;
        ch->count--;
        IRON_COND_SIGNAL(ch->not_full);
    } else if (ch->count > 0) {
        /* The signal of an item may have woken this task: pass it on to
         * another one that waits. */
        IRON_COND_SIGNAL(ch->not_empty);
    }
    IRON_MUTEX_UNLOCK(ch->lock);
    if (waits) waiter_remove(t, &w);
    return item;
}

bool Iron_channel_send_or_stop(Iron_Channel *ch, void *item) {
    IronTaskToken *t = current_token;
    if (!t) {
        Iron_channel_send(ch, item);
        return true;
    }
    if (!ch) channel_gone("send_or_stop");
    CancelWaiter w;
    bool waits = false;
    IRON_MUTEX_LOCK(ch->lock);
    while (ch->count == ch->capacity && !token_cancelled(t)) {
        if (!waits) {
            IRON_MUTEX_UNLOCK(ch->lock);
            waiter_add(t, &w, &ch->lock, &ch->not_full);
            waits = true;
            IRON_MUTEX_LOCK(ch->lock);
            continue;
        }
        iron_sched_why("room in a full channel (send_or_stop)", NULL);
        IRON_COND_WAIT(ch->not_full, ch->lock);
    }
    /* Room and a request to stop: nothing has to wait, so it is sent. */
    bool sent = ch->count < ch->capacity;
    if (sent) {
        ch->ring[ch->tail] = item;
        ch->tail = (ch->tail + 1) % ch->capacity;
        ch->count++;
        IRON_COND_SIGNAL(ch->not_empty);
    }
    IRON_MUTEX_UNLOCK(ch->lock);
    if (waits) waiter_remove(t, &w);
    return sent;
}

bool Iron_channel_try_recv(Iron_Channel *ch, void **out) {
    if (!ch || !out) return false;
    IRON_MUTEX_LOCK(ch->lock);
    if (ch->count == 0) {
        IRON_MUTEX_UNLOCK(ch->lock);
        return false;
    }
    *out     = ch->ring[ch->head];
    ch->head = (ch->head + 1) % ch->capacity;
    ch->count--;
    IRON_COND_SIGNAL(ch->not_full);
    IRON_MUTEX_UNLOCK(ch->lock);
    return true;
}

/* There is no close: a channel ends when its last holder lets go of it
 * (Iron_channel_destroy_with). The runtime used to carry a close that
 * nothing called, after which send dropped its item and recv answered a
 * value made of zero bytes; a close added later must make recv a `T?` and
 * send report the closed channel in the same change (#1878). */

/* Phase 37 rc-balance (M5): element-drop-aware channel destroy.
 *
 * Drains undelivered items before freeing the ring. Every queued slot is a
 * malloc'd box from the generated Iron_Channel_<T>_send glue
 * (emit_helpers.c). The runtime is type-erased here, so the per-T glue
 * threads `elem_drop` — a pointer to the element type's destructor
 * trampoline (rc release / FileHandle close / user drop body) — which runs
 * on each still-queued box payload BEFORE the box memory is reclaimed.
 * elem_drop == NULL preserves the historical box-free-only behavior for
 * trivially-destructible T (closes the STDLIB-08 documented gap when the
 * glue passes a real trampoline). */
void Iron_channel_retain(Iron_Channel *ch) {
    if (ch) (void)IRON_ATOMIC_U64_FETCH_ADD_RELAXED(ch->refs, 1);
}

void Iron_channel_destroy_with(Iron_Channel *ch, void (*elem_drop)(void *)) {
    if (!ch || !iron_shared_release(&ch->refs)) return;
    for (int i = 0; i < ch->count; i++) {
        void *box = ch->ring[(ch->head + i) % ch->capacity];
        if (box && elem_drop) elem_drop(box);
        free(box);
    }
    free(ch->ring);
    IRON_MUTEX_DESTROY(ch->lock);
    IRON_COND_DESTROY(ch->not_full);
    IRON_COND_DESTROY(ch->not_empty);
    iron_mem_free_aligned(ch);
}

void Iron_channel_destroy(Iron_Channel *ch) {
    /* Back-compat shim: existing emit_helpers.c glue calls this arity.
     * Elements with a non-trivial drop leak on this path — the glue must
     * migrate to Iron_channel_destroy_with (see M5 report). */
    Iron_channel_destroy_with(ch, NULL);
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

void *Iron_mutex_lock(Iron_Mutex *m) {
    if (!m) return NULL;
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
    if (atomic_load(&s_tasks_other) != 0 || atomic_load(&s_tasks_pool_jobs) != 0) return;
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
    iron_sched_point();
    if (!h) return 0;
    return __atomic_load_n((int64_t *)(intptr_t)h, __ATOMIC_SEQ_CST);
}

void Iron_atomicnative_store(int64_t h, int64_t v) {
    iron_sched_point();
    if (h) __atomic_store_n((int64_t *)(intptr_t)h, v, __ATOMIC_SEQ_CST);
}

int64_t Iron_atomicnative_add(int64_t h, int64_t d) {
    iron_sched_point();
    if (!h) return 0;
    return __atomic_add_fetch((int64_t *)(intptr_t)h, d, __ATOMIC_SEQ_CST);
}

int64_t Iron_atomicnative_swap(int64_t h, int64_t v) {
    iron_sched_point();
    if (!h) return 0;
    return __atomic_exchange_n((int64_t *)(intptr_t)h, v, __ATOMIC_SEQ_CST);
}

bool Iron_atomicnative_cas(int64_t h, int64_t expected, int64_t desired) {
    iron_sched_point();
    if (!h) return false;
    return __atomic_compare_exchange_n((int64_t *)(intptr_t)h, &expected, desired, false,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
