/* iron_task_locals.h: the state of a task in a build whose tasks are virtual
 * threads (IRON_TASKS=virtual, #3655, docs/dev/virtual-threads.md).
 *
 * Such a task goes on on another OS thread after it has waited. What the
 * runtime keeps for each thread in other builds is kept for each task here:
 * one block for a task, and one for each OS thread, which `main`, the
 * workers of pools and the threads of foreign libraries use.
 *
 * None of it may be a thread-local variable of C: the compiler may keep the
 * address of one in a register over a call, and when that call waits, the
 * address is of the thread the task has left. iron_tl() is therefore
 * assembly the compiler neither moves nor remembers. A block is found as
 * the thread's own one plus a distance, which is 0 on a thread that runs no
 * task, so a thread nobody announced has a block too.
 *
 * Included by iron_runtime.h, before everything that uses it. A default
 * build does not see this file. */
#ifndef IRON_TASK_LOCALS_H
#define IRON_TASK_LOCALS_H

#include <stdatomic.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#if !defined(__linux__) || !(defined(__x86_64__) || defined(__aarch64__))
#error "IRON_TASKS=virtual: tasks as virtual threads are there on Linux only, for x86-64 and arm64 (#3655)"
#endif

struct IronVt;
struct IronInitCleanupEntry;
struct IronTaskGroup;
struct Iron_Arena_RT;

/* The parts that are private to one .c file, which gives them their type
 * and checks that they fit. */
typedef struct { _Alignas(16) unsigned char bytes[1024]; } IronTlHeapTrack;
typedef struct { _Alignas(16) unsigned char bytes[1024]; } IronTlArena;
typedef struct { _Alignas(16) unsigned char bytes[512]; }  IronTlThreads;
typedef struct { _Alignas(16) unsigned char bytes[64]; }   IronTlPanic;
typedef struct { _Alignas(16) unsigned char bytes[272]; }  IronTlGens;
typedef struct { _Alignas(16) unsigned char bytes[128]; }  IronTlAllocCount;
typedef struct { _Alignas(16) unsigned char bytes[32]; }   IronTlEnding;
typedef struct { _Alignas(16) unsigned char bytes[32]; }   IronTlEndingTodo;

typedef struct IronTaskLocals {
    struct IronVt *vt;              /* NULL: an OS thread */
    uint64_t    id;                 /* iron_thread_os_id */
    void      **slots;              /* iron_task_slot */
    uint32_t    nslots;
    uint32_t    foreign;            /* calls into C libraries on the stack */
    _Atomic uintptr_t *in_call;     /* of the carrier that runs the task: an IronBlockSite, + 1: iron_block_begin */

    uint32_t    opt_pin_count;
    bool        ending_on;
    bool        in_destructor;
    bool        lent_task_awaited;
    size_t      lent_left_count;
    const void *lent_walk_key;
    uintptr_t   lent_range_lo;
    uintptr_t   lent_range_span;
    const char *lent_written_by;
    const char *list_call_file;
    int         list_call_line;
    const char *assert_file;
    int         assert_line;
    uint32_t    lent_range_count;
    const char *current_dropping_type;
    struct IronInitCleanupEntry *init_cleanup_top;
    struct IronTaskGroup        *task_group_next;
    struct Iron_Arena_RT        *arena_top;

    IronTlAllocCount alloc_count;   /* `iron test --allocations` */
    IronTlEnding     ending;        /* objects that end with the globals */
    IronTlEndingTodo ending_todo;
    IronTlPanic     panic;
    IronTlThreads   threads;
    IronTlHeapTrack heap;
    _Alignas(16) unsigned char opt_pins_first[32 * 16];
    IronTlArena     arena;
    IronTlGens      gens;           /* of the OS thread's own block only */
    /* Last: most of it is never touched. */
    _Alignas(64) unsigned char stk[64 + 8 * 1024];
} IronTaskLocals;

extern _Thread_local IronTaskLocals iron_tl_own;
extern _Thread_local intptr_t       iron_tl_delta;

#if defined(__x86_64__)
#define IRON_TL_WORK(t, u) "=&r"(t)
#if defined(__PIC__) && !defined(__PIE__)
#define IRON_TL_ADDRESS                                  \
    "movq iron_tl_own@gottpoff(%%rip), %0\n\t"           \
    "addq %%fs:0, %0"
#define IRON_TL_DISTANCE                                 \
    "movq iron_tl_delta@gottpoff(%%rip), %1\n\t"         \
    "addq %%fs:(%1), %0"
#else
#define IRON_TL_ADDRESS                                  \
    "movq %%fs:0, %0\n\t"                                \
    "leaq iron_tl_own@tpoff(%0), %0"
#define IRON_TL_DISTANCE "addq %%fs:iron_tl_delta@tpoff, %0"
#endif
#elif defined(__PIC__) && !defined(__PIE__)
#define IRON_TL_WORK(t, u) "=&r"(t), "=&r"(u)
#define IRON_TL_ADDRESS                                  \
    "mrs %1, tpidr_el0\n\t"                              \
    "adrp %0, :gottprel:iron_tl_own\n\t"                 \
    "ldr %0, [%0, :gottprel_lo12:iron_tl_own]\n\t"       \
    "add %0, %0, %1"
#define IRON_TL_DISTANCE                                 \
    "adrp %2, :gottprel:iron_tl_delta\n\t"               \
    "ldr %2, [%2, :gottprel_lo12:iron_tl_delta]\n\t"     \
    "ldr %1, [%1, %2]\n\t"                               \
    "add %0, %0, %1"
#else
#define IRON_TL_WORK(t, u) "=&r"(t), "=&r"(u)
#define IRON_TL_ADDRESS                                  \
    "mrs %1, tpidr_el0\n\t"                              \
    "add %0, %1, #:tprel_hi12:iron_tl_own, lsl #12\n\t"   \
    "add %0, %0, :tprel_lo12_nc:iron_tl_own"
#define IRON_TL_DISTANCE                                 \
    "add %2, %1, #:tprel_hi12:iron_tl_delta, lsl #12\n\t" \
    "ldr %2, [%2, :tprel_lo12_nc:iron_tl_delta]\n\t"     \
    "add %0, %0, %2"
#endif

/* The block of whoever runs: a task or an OS thread. */
static inline __attribute__((always_inline)) IronTaskLocals *iron_tl(void) {
    IronTaskLocals *own;
    uintptr_t t __attribute__((unused)), u __attribute__((unused));
    __asm__ volatile(IRON_TL_ADDRESS "\n\t" IRON_TL_DISTANCE : "=&r"(own), IRON_TL_WORK(t, u) : : "cc");
    return own;
}

/* The block of the OS thread, also while it runs a task. */
static inline __attribute__((always_inline)) IronTaskLocals *iron_tl_os(void) {
    IronTaskLocals *own;
    uintptr_t t;
    __asm__ volatile(IRON_TL_ADDRESS : "=&r"(own), "=&r"(t) : : "cc");
    (void)t;
    return own;
}

/* State that is used rarely, or belongs to one module of the library: `size`
 * zeroed bytes for each task that asks, freed when it ends. */
typedef struct { _Atomic uint32_t index; } IronTaskSlot;
void *iron_task_slot_make(IronTaskSlot *slot, size_t size);
static inline void *iron_task_slot(IronTaskSlot *slot, size_t size) {
    const IronTaskLocals *l = iron_tl();
    uint32_t i = atomic_load_explicit(&slot->index, memory_order_acquire) - 1;    /* (0: none yet) */
    void *at = __builtin_expect(i < l->nslots, 1) ? l->slots[i] : NULL;
    return __builtin_expect(at != NULL, 1) ? at : iron_task_slot_make(slot, size);
}

/* A place in the program that calls C code. The monitor writes down that a
 * task was found asleep there while others had to wait; from then on the
 * place gives its carrier's work to another at once. Always a static object:
 * the monitor may write to it after the call has ended. */
typedef struct IronBlockSite { _Atomic int credit; } IronBlockSite;
void iron_block_begin(IronTaskLocals *l, IronBlockSite *site);
void iron_block_end(IronBlockSite *site);

/* A call into a C library: a wait in a callback under it keeps the OS thread,
 * which the library may hold a lock on. Around each such call in generated
 * code, and around the calls of the library that may block. */
static inline void iron_foreign_enter(IronBlockSite *site) {
    IronTaskLocals *l = iron_tl();
    if (l->foreign++ != 0 || !l->in_call) return;
    atomic_store_explicit(l->in_call, (uintptr_t)site, memory_order_relaxed);
    if (atomic_load_explicit(&site->credit, memory_order_relaxed) > 0) iron_block_begin(l, site);
}
static inline void iron_foreign_leave(void) {
    IronTaskLocals *l = iron_tl();
    if (--l->foreign != 0 || !l->in_call) return;
    uintptr_t at = atomic_load_explicit(l->in_call, memory_order_relaxed);
    atomic_store_explicit(l->in_call, 0, memory_order_relaxed);
    if (at & 1) iron_block_end((IronBlockSite *)(at - 1));
}
#define IRON_FOREIGN_ENTER()                                    \
    do {                                                        \
        static IronBlockSite iron_block_site;                   \
        iron_foreign_enter(&iron_block_site);                   \
    } while (0)

/* The rest of the function around it may sleep in the system, and waits for
 * nothing that another task does. Written without a semicolon, so that it is
 * nothing at all in other builds. */
static inline void iron_block_scope_end(const char *unused) { (void)unused; iron_foreign_leave(); }
#define IRON_MAY_BLOCK                                                              \
    __attribute__((cleanup(iron_block_scope_end), unused)) const char iron_block_scope = 0; \
    IRON_FOREIGN_ENTER();

/* The C library declares that the address of errno never changes, so the
 * compiler may keep it over a wait, after which the task can be on another OS
 * thread. This asks each time. */
#include <errno.h>
static inline int *iron_errno_at(void) {
    int *(*at)(void) = __errno_location;
    __asm__ volatile("" : "+r"(at));
    return at();
}
#undef errno
#define errno (*iron_errno_at())

#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define IRON_UNSEEN __attribute__((disable_sanitizer_instrumentation, noinline))
/* A thread-local that every task on an OS thread may use: they follow each
 * other there, which the thread sanitizer does not know. It takes atomic
 * accesses as they are. */
#define IRON_OS_LOCAL(type) _Thread_local _Atomic(type)
#undef errno
#define errno (*(_Atomic(int) *)iron_errno_at())
#endif
#endif
#ifndef IRON_UNSEEN
#define IRON_UNSEEN
#define IRON_OS_LOCAL(type) _Thread_local type
#endif

/* A task on a virtual thread (iron_tasks_impl.h). `name` may be NULL. */
void iron_task_start(void *(*fn)(void *), void *arg, const char *name);
/* False: the caller is an OS thread, which sleeps in the system. */
bool iron_task_sleep_ns(int64_t ns);
/* The task waits until `fd` can be read (POLLIN) or written (POLLOUT), and
 * others run meanwhile. `over(what)` is asked once it can be woken: true ends
 * the wait. Who makes that true calls iron_task_fd_wake after it. The caller
 * keeps `fd` open for the whole wait. */
enum {
    IRON_FD_SYSTEM,     /* no virtual task, or not such a descriptor: ask poll */
    IRON_FD_READY,      /* poll said so a moment ago */
    IRON_FD_LOOK,       /* it is probably ready: try, and wait again if not */
    IRON_FD_LATE,       /* the time is over */
    IRON_FD_OVER        /* `over`, or the task was asked to stop */
};
int iron_task_fd_wait(int fd, short events, int64_t timeout_ms, bool (*over)(const void *),
                      const void *what);
void iron_task_fd_wake(int fd);
/* The same, and a cancelled group ends the wait (iron_threads.c). */
int iron_task_wait_fd(int fd, short events, int64_t timeout_ms, bool (*over)(const void *),
                      const void *what);
/* epoll_wait for a set of the caller's: a task waits for the set itself. */
struct epoll_event;
int iron_task_epoll_wait(int set, struct epoll_event *events, int max, int timeout_ms);
/* Another task may run here when IRON_SCHEDULE is set. */
void iron_task_point(void);
/* Stops the carriers when no task runs any more. */
void iron_tasks_shutdown(void);

#endif /* IRON_TASK_LOCALS_H */
