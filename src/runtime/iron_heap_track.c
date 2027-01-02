/* iron_heap_track.c — Phase 19 generational pointer tracker implementation.
 *
 * Header-prepended allocation: each iron_heap_alloc returns a pointer to
 * user payload; the IronAllocHdr immediately precedes that pointer.
 * Recovery is O(1) pointer arithmetic (no global table, no lock contention).
 *
 * Atomicity: generation increments use memory_order_relaxed (monotonic
 * counter; no surrounding writes to publish). Deref-check loads use
 * memory_order_acquire (synchronizes with the freeing thread's relaxed-
 * fetch-add on the same atomic). Pattern: Linux kernel refcount.h.
 *
 * Lifecycle: iron_alloc_id_counter is initialized to 0 in iron_runtime_init
 * (src/runtime/iron_string.c). Phase 31 debug allocator extends this with
 * leak detection / poison-on-free / double-free poisoning.
 *
 * Layout lock: see docs/dev/POINTER-LAYOUT.md (Plan 19-03 closeout).
 * Single-TU implementation discipline: this is the ONLY TU defining the
 * iron_heap_alloc / iron_heap_free symbols.
 */

#include "runtime/iron_runtime.h"
#include "runtime/iron_heap_track.h"
#include "runtime/iron_payload_alloc.h"
#include "runtime/iron_spin.h"
#include "diagnostics/diagnostics.h"  /* iron_oom_abort */

#include <stdint.h>
#include <stdio.h>   /* fprintf, fflush */
#include <stdlib.h>  /* malloc, free, abort */
#include <string.h>  /* memset (DBG-01 poison) */
#include <stdbool.h>
/* The size of a block of the allocator (block_size). */
#if defined(__APPLE__)
#include <malloc/malloc.h>
#elif defined(_WIN32) || defined(__linux__) || defined(__EMSCRIPTEN__)
#include <malloc.h>
#endif

/* Process-global allocation-id counter; declaration in iron_runtime.h. */
iron_atomic_u64 iron_alloc_id_counter;

/* ── Generation table (iron_runtime.h, #539 #540 #413 #432) ───────────────
 *
 * Two levels: IRON_GEN_CHUNKS pointers to chunks of 2^16 entries, each chunk
 * allocated on first use and never freed, so a check reads only memory the
 * runtime owns for the life of the process. An entry holds the live gen of
 * its slot, or that gen with bit 63 set once it ended (bit 63 never appears
 * in a slot-form pointer gen, so a dead entry matches nothing).
 *
 * Free slots are cached per thread (up to IRON_GEN_TCACHE) and otherwise
 * kept on a global stack under a spin lock; fresh slots come from a
 * counter. A slot whose sequence number is exhausted is retired. */
_Atomic(iron_atomic_u64 *) iron_gen_chunks[IRON_GEN_CHUNKS];

#define IRON_GEN_TCACHE 64
#ifdef IRON_TASKS_VIRTUAL
/* What this file keeps for each task (iron_task_locals.h). */
struct GuardShelf;
typedef struct { uintptr_t at, from; size_t size; const void *slot; uint64_t handed; } LeftValue;
typedef struct {
    struct GuardShelf *shelf;
    LeftValue *left;
    size_t left_cap;
    uintptr_t gap_lo, gap_span;
    uint64_t guard_out;
    bool recv_hit_narrowed, opt_hit_element, opt_hit_moved, guard_hit_round;
    _Alignas(16) char epin_thread;      /* its address names the task */
} HeapTl;
#define HEAP_TL ((HeapTl *)(void *)&iron_tl()->heap)
#define t_shelf             (HEAP_TL->shelf)
#define s_opt_hit_element   (HEAP_TL->opt_hit_element)
#define s_opt_hit_moved     (HEAP_TL->opt_hit_moved)
#define s_recv_hit_narrowed (HEAP_TL->recv_hit_narrowed)
#define s_guard_hit_round   (HEAP_TL->guard_hit_round)
#define s_guard_out         (HEAP_TL->guard_out)
#define s_epin_thread       (HEAP_TL->epin_thread)
#define s_left              (HEAP_TL->left)
#define s_leftcap           (HEAP_TL->left_cap)
#define s_gap_lo            (HEAP_TL->gap_lo)
#define s_gap_span          (HEAP_TL->gap_span)
/* The free slots stay with the OS thread. */
typedef struct { uint32_t slot[IRON_GEN_TCACHE]; int n; } GenTl;
_Static_assert(sizeof(GenTl) <= sizeof(IronTlGens), "fits");
#define GEN_TL ((GenTl *)(void *)&iron_tl_os()->gens)
#define t_gen_free  (GEN_TL->slot)
#define t_gen_nfree (GEN_TL->n)
#endif
#ifndef IRON_TASKS_VIRTUAL
static _Thread_local uint32_t t_gen_free[IRON_GEN_TCACHE];
static _Thread_local int      t_gen_nfree;
#endif
static iron_spin_t            s_gen_lock = IRON_SPIN_INIT;
static uint32_t              *s_gen_free;        /* global free stack */
static size_t                 s_gen_nfree, s_gen_cap;
static _Atomic uint32_t       s_gen_fresh = 1;   /* slot 0 is reserved */

static void gen_lock(void)   { iron_spin_lock(&s_gen_lock); }
static void gen_unlock(void) { iron_spin_unlock(&s_gen_lock); }

static iron_atomic_u64 *gen_entry(uint32_t slot) {
    _Atomic(iron_atomic_u64 *) *cp = &iron_gen_chunks[slot >> IRON_GEN_CHUNK_BITS];
    iron_atomic_u64 *c = atomic_load_explicit(cp, memory_order_acquire);
    if (!c) {
        iron_atomic_u64 *nc = (iron_atomic_u64 *)calloc((size_t)1 << IRON_GEN_CHUNK_BITS,
                                                        sizeof(iron_atomic_u64));
        if (!nc) iron_oom_abort("generation table");
        iron_atomic_u64 *expect = NULL;
        if (atomic_compare_exchange_strong_explicit(cp, &expect, nc, memory_order_acq_rel,
                                                    memory_order_acquire)) {
            c = nc;
            /* Slot 0 never holds a live gen: a null pointer (gen 0) and a
             * zeroed entry must not match. */
            if ((slot >> IRON_GEN_CHUNK_BITS) == 0)
                atomic_store_explicit(&c[0], IRON_STACK_TAG, memory_order_relaxed);
        } else {
            free(nc);
            c = expect;
        }
    }
    return &c[slot & ((1u << IRON_GEN_CHUNK_BITS) - 1)];
}

#ifndef IRON_UNSEEN      /* iron_task_locals.h */
#define IRON_UNSEEN
#endif
/* (The slots an OS thread keeps pass from one task on it to the next, which
 * orders nothing: the thread sanitizer must not look.) */
IRON_UNSEEN static uint32_t gen_take_slot(void) {
    if (t_gen_nfree > 0) return t_gen_free[--t_gen_nfree];
    gen_lock();
    while (s_gen_nfree > 0 && t_gen_nfree < IRON_GEN_TCACHE / 2)
        t_gen_free[t_gen_nfree++] = s_gen_free[--s_gen_nfree];
    gen_unlock();
    if (t_gen_nfree > 0) return t_gen_free[--t_gen_nfree];
    uint32_t s = atomic_fetch_add_explicit(&s_gen_fresh, 1, memory_order_relaxed);
    if (s >= (1u << IRON_GEN_SLOT_BITS))
        iron_oom_abort("generation table: too many live allocations");
    return s;
}

IRON_UNSEEN static void gen_give_slot(uint32_t s) {
    if (t_gen_nfree == IRON_GEN_TCACHE) {
        gen_lock();
        if (s_gen_nfree + IRON_GEN_TCACHE / 2 > s_gen_cap) {
            size_t cap = s_gen_cap ? s_gen_cap * 2 : 1024;
            uint32_t *n = (uint32_t *)realloc(s_gen_free, cap * sizeof(uint32_t));
            if (!n) { gen_unlock(); iron_oom_abort("generation table"); }
            s_gen_free = n;
            s_gen_cap = cap;
        }
        while (t_gen_nfree > IRON_GEN_TCACHE / 2)
            s_gen_free[s_gen_nfree++] = t_gen_free[--t_gen_nfree];
        gen_unlock();
    }
    t_gen_free[t_gen_nfree++] = s;
}

uint64_t iron_gen_new(bool arena) {
    for (;;) {
        uint32_t s = gen_take_slot();
        iron_atomic_u64 *e = gen_entry(s);
        uint64_t old = atomic_load_explicit(e, memory_order_relaxed);
        uint64_t seq = (old & IRON_GEN_SEQ_MASK) + 1;
        if (seq > IRON_GEN_SEQ_MASK) continue;          /* exhausted: retire */
        uint64_t g = IRON_GEN_SLOT_TAG | (arena ? IRON_GEN_ARENA_BIT : 0) |
                     ((uint64_t)s << IRON_GEN_SLOT_SHIFT) | seq;
        atomic_store_explicit(e, g, memory_order_release);
        return g;
    }
}

/* The sources of the generations of interface descriptors, in chunks that
 * mirror the table's and are allocated when a slot of theirs first has one.
 * An entry names the generation it was written for, which never comes back
 * (I2 of POINTER-SAFETY.md), so one left by an earlier owner of the slot
 * answers nothing and none is cleared. */
typedef struct { iron_atomic_u64 gen, source; } GenSource;
static _Atomic(GenSource *) s_gen_sources[IRON_GEN_CHUNKS];

void iron_gen_set_source(uint64_t gen, uint64_t source) {
    uint32_t s = IRON_GEN_SLOT_OF(gen);
    _Atomic(GenSource *) *cp = &s_gen_sources[s >> IRON_GEN_CHUNK_BITS];
    GenSource *c = atomic_load_explicit(cp, memory_order_acquire);
    if (!c) {
        GenSource *nc = (GenSource *)calloc((size_t)1 << IRON_GEN_CHUNK_BITS, sizeof(GenSource));
        if (!nc) iron_oom_abort("generation table");
        if (atomic_compare_exchange_strong_explicit(cp, &c, nc, memory_order_acq_rel, memory_order_acquire))
            c = nc;
        else
            free(nc);
    }
    GenSource *e = &c[s & ((1u << IRON_GEN_CHUNK_BITS) - 1)];
    atomic_store_explicit(&e->source, source, memory_order_relaxed);
    atomic_store_explicit(&e->gen, gen, memory_order_release);
}

uint64_t iron_gen_source(uint64_t gen) {
    if (!(gen & IRON_GEN_SLOT_TAG) || (gen & IRON_STACK_TAG)) return gen;
    uint32_t s = IRON_GEN_SLOT_OF(gen);
    GenSource *c = atomic_load_explicit(&s_gen_sources[s >> IRON_GEN_CHUNK_BITS], memory_order_acquire);
    if (!c) return gen;
    GenSource *e = &c[s & ((1u << IRON_GEN_CHUNK_BITS) - 1)];
    if (atomic_load_explicit(&e->gen, memory_order_acquire) != gen) return gen;
    return atomic_load_explicit(&e->source, memory_order_relaxed);
}

/* Receiver pins (iron_runtime.h): few at a time, in an array under a
 * spin lock; iron_gen_pin_count is read without it on every end. */
_Atomic uint64_t iron_gen_pin_count;
static iron_spin_t s_gpin_lock = IRON_SPIN_INIT;
static uint64_t *s_gpins;
static size_t    s_ngpins, s_gpincap;

void iron_gen_pin(uint64_t gen) {
    if (!(gen & IRON_GEN_SLOT_TAG) || (gen & IRON_STACK_TAG)) return;
    iron_spin_lock(&s_gpin_lock);
    if (s_ngpins == s_gpincap) {
        size_t cap = s_gpincap ? s_gpincap * 2 : 16;
        uint64_t *n = (uint64_t *)realloc(s_gpins, cap * sizeof(uint64_t));
        if (!n) { iron_spin_unlock(&s_gpin_lock);
                  iron_oom_abort("receiver pins"); }
        s_gpins = n;
        s_gpincap = cap;
    }
    s_gpins[s_ngpins++] = gen;
    atomic_fetch_add_explicit(&iron_gen_pin_count, 1, memory_order_relaxed);
    iron_spin_unlock(&s_gpin_lock);
}

void iron_gen_unpin(uint64_t gen) {
    if (!(gen & IRON_GEN_SLOT_TAG) || (gen & IRON_STACK_TAG)) return;
    iron_spin_lock(&s_gpin_lock);
    for (size_t i = s_ngpins; i > 0; i--) {
        if (s_gpins[i - 1] != gen) continue;
        s_gpins[i - 1] = s_gpins[--s_ngpins];
        atomic_fetch_sub_explicit(&iron_gen_pin_count, 1, memory_order_relaxed);
        break;
    }
    iron_spin_unlock(&s_gpin_lock);
}

static bool gen_is_pinned(uint64_t gen) {
    bool p = false;
    iron_spin_lock(&s_gpin_lock);
    for (size_t i = 0; i < s_ngpins && !p; i++) p = s_gpins[i] == gen;
    iron_spin_unlock(&s_gpin_lock);
    return p;
}

bool iron_gen_end(uint64_t gen) {
    if (!(gen & IRON_GEN_SLOT_TAG) || (gen & IRON_STACK_TAG)) return false;
    if (atomic_load_explicit(&iron_gen_pin_count, memory_order_relaxed) && gen_is_pinned(gen) &&
        iron_gen_live(gen))
        iron_panic_receiver_pinned(gen);
    uint32_t s = IRON_GEN_SLOT_OF(gen);
    if (s == 0) return false;
    iron_atomic_u64 *c = atomic_load_explicit(&iron_gen_chunks[s >> IRON_GEN_CHUNK_BITS],
                                              memory_order_acquire);
    if (!c) return false;
    iron_atomic_u64 *e = &c[s & ((1u << IRON_GEN_CHUNK_BITS) - 1)];
    uint64_t expect = gen;
    if (!atomic_compare_exchange_strong_explicit(e, &expect, gen | IRON_STACK_TAG,
                                                 memory_order_release, memory_order_relaxed))
        return false;
    if ((gen & IRON_GEN_SEQ_MASK) < IRON_GEN_SEQ_MASK) gen_give_slot(s);
    /* The payload generations of the interface values this storage held
     * end with it (#2105). */
    if (atomic_load_explicit(&iron_payload_gen_count, memory_order_relaxed))
        iron_payload_owner_ended(gen);
    return true;
}

static void guard_shelf_thread_exit(void);
static void opt_pins_thread_exit(void);
void iron_gen_thread_exit(void) {
    guard_shelf_thread_exit();
    opt_pins_thread_exit();
#ifdef IRON_TASKS_VIRTUAL
    if (iron_tl()->vt) return;          /* a task ends, not the thread under it */
#endif
    if (t_gen_nfree == 0) return;
    gen_lock();
    if (s_gen_nfree + (size_t)t_gen_nfree > s_gen_cap) {
        size_t cap = s_gen_cap ? s_gen_cap * 2 : 1024;
        while (cap < s_gen_nfree + (size_t)t_gen_nfree) cap *= 2;
        uint32_t *n = (uint32_t *)realloc(s_gen_free, cap * sizeof(uint32_t));
        if (!n) { gen_unlock(); return; }   /* the slots are only lost */
        s_gen_free = n;
        s_gen_cap = cap;
    }
    while (t_gen_nfree > 0) s_gen_free[s_gen_nfree++] = t_gen_free[--t_gen_nfree];
    gen_unlock();
}

/* Generations used to come from one counter; heap blocks now take a table
 * slot. Kept for callers outside the runtime. */
uint64_t iron_heap_next_gen(void) {
    return iron_gen_new(false);
}

/* ── List element borrows (iron_runtime.h, #543) ─────────────────────────
 * The pinned buffers and their pin counts, in a small array under a spin
 * lock: pins are few at any moment (one per call in progress that borrows
 * an element). iron_list_pin_count is their total, read without the lock
 * by the fast path of IRON_LIST_PIN_CHECK. */
_Atomic uint64_t iron_list_pin_count;
static iron_spin_t s_pin_lock = IRON_SPIN_INIT;
/* kind 0 list, 1 receiver, 2 the row of a receiver, 3 an interface value
 * used as one of its implementors, 4 the start of a view, whose elements end
 * at `end` (NULL for the other kinds), 5 the same for a view of bytes, which
 * may be the text of a String */
#define PIN_IS_VIEW(kind) ((kind) == 4 || (kind) == 5)
/* `row`: the index + 1 of the element a call has where it is
 * (iron_list_row_pin, #2884, #3153), 0 for any other pin. Such a pin is an
 * entry of its own, and a pin of the list to who asks for one (kind 0). */
static struct {
    const void *buf;
    const void *end;
    uint64_t    count;
    int64_t     row;
    int64_t     id;     /* of the pin of a view, which is one entry each; 0 */
    int         kind;
} *s_pins;
static size_t s_npins, s_pincap;

/* pin_lock is for everything that may look at the guards of lent values
 * (s_guards): it first brings in those the threads keep on shelves of their
 * own (guard_shelf_add, #3558), so that whoever holds it sees every guard
 * there is. pin_lock_no_guards is for what only touches the other tables
 * under this lock; a function that takes it must not read s_guards. */
static void guard_shelves_gather(void);
static void pin_lock_no_guards(void) { iron_spin_lock(&s_pin_lock); }
static void pin_lock(void)   { pin_lock_no_guards(); guard_shelves_gather(); }
static void pin_unlock(void) { iron_spin_unlock(&s_pin_lock); }

static void addr_pin_entry(const void *buf, const void *end, int kind, int64_t row, int64_t *id) {
    static int64_t last_id;
    pin_lock();
    size_t i = 0;
    /* (Two views that start at one place end where each ends.) */
    if (id) i = s_npins;
    while (i < s_npins && !(s_pins[i].buf == buf && s_pins[i].kind == kind && s_pins[i].row == row)) i++;
    if (i == s_npins) {
        if (s_npins == s_pincap) {
            size_t cap = s_pincap ? s_pincap * 2 : 16;
            void *n = realloc(s_pins, cap * sizeof(*s_pins));
            if (!n) { pin_unlock(); iron_oom_abort("pins"); }
            s_pins = n;
            s_pincap = cap;
        }
        s_pins[s_npins].buf = buf;
        s_pins[s_npins].end = end;
        s_pins[s_npins].id = 0;
        if (id) *id = s_pins[s_npins].id = ++last_id;
        s_pins[s_npins].count = 0;
        s_pins[s_npins].row = row;
        s_pins[s_npins].kind = kind;
        s_npins++;
    }
    s_pins[i].count++;
    atomic_fetch_add_explicit(&iron_list_pin_count, 1, memory_order_relaxed);
    pin_unlock();
}

static void addr_pin(const void *buf, int kind) { addr_pin_entry(buf, NULL, kind, 0, NULL); }
static void addr_pin_to(const void *buf, const void *end, int kind, int64_t *id) {
    addr_pin_entry(buf, end, kind, 0, id);
}
static void addr_pin_row(const void *buf, int kind, int64_t row) { addr_pin_entry(buf, NULL, kind, row, NULL); }

static void addr_unpin_row(const void *buf, int kind, int64_t row) {
    pin_lock();
    for (size_t i = 0; i < s_npins; i++) {
        if (s_pins[i].buf != buf || s_pins[i].kind != kind || s_pins[i].row != row) continue;
        if (--s_pins[i].count == 0) s_pins[i] = s_pins[--s_npins];
        atomic_fetch_sub_explicit(&iron_list_pin_count, 1, memory_order_relaxed);
        break;
    }
    pin_unlock();
}

static void addr_unpin(const void *buf, int kind) { addr_unpin_row(buf, kind, 0); }

/* Whether the last pinned interface value a check of this thread found
 * was one a call uses as an implementor (kind 3), for the text of the
 * panic. */
#ifndef IRON_TASKS_VIRTUAL
static _Thread_local bool s_recv_hit_narrowed;
#endif
bool iron_recv_pinned_was_narrowed(void) { return s_recv_hit_narrowed; }

/* An interface value at `buf` that a method is running on (kind 1) or a
 * call is using as one of its implementors (kind 3). Under the pin lock. */
static bool recv_pin_at(size_t i) {
    if (s_pins[i].kind != 1 && s_pins[i].kind != 3) return false;
    s_recv_hit_narrowed = s_pins[i].kind == 3;
    return true;
}

static bool addr_is_pinned(const void *buf, int kind) {
    bool pinned = false;
    pin_lock();
    for (size_t i = 0; i < s_npins && !pinned; i++)
        pinned = s_pins[i].buf == buf && s_pins[i].kind == kind;
    pin_unlock();
    return pinned;
}

/* ── Optional places a call is using where they are (iron_runtime.h,
 * #2336) ───────────────────────────────────────────────────────────────
 * The flags of the optionals the calls of this thread have pinned, in the
 * order they were pinned (a call unpins what it pinned before it returns,
 * so the last pinned is the first unpinned). A thread has its own: the
 * check after a write reads every pinned flag, and a flag pinned by a
 * call of another thread is a byte that thread may be writing (a place
 * given another value). The first pins are kept in place; a deeper nest
 * of calls moves to the heap and gives the memory back when the nest is
 * that shallow again.
 *
 * Who frees a `Box` marks the pins in its cell, of whatever thread
 * (#4373). A pin that has to be found was taken before the free by the order
 * of the program, whatever gives that order (a channel, a lock, an atomic, a
 * C library), and the order of the program also makes its entry visible. So
 * nothing is told when a pin is taken: who frees looks at the entries of
 * every thread that ever pinned. It reads without a lock what may change
 * under it, from the last entry to the first, since an entry only ever moves
 * towards the first one and is written there before it is overwritten. What
 * it finds it marks under the lock of those entries, and the owner holds
 * that lock while it reads the flags: the memory is there until it is done.
 *
 * The entries of a thread are never freed and never move (those of a deep
 * nest do, under the lock), and go to the next thread when it ends, as the
 * shelves of guards do. */
typedef struct IronOptPinsOf {
    _Alignas(64) IronOptPins pins;
    iron_spin_t lock;
    IronOptPin *more;               /* changes under `lock` */
    uint32_t more_cap;
    struct IronOptPinsOf *next;      /* all of them; never changes once linked */
    struct IronOptPinsOf *next_free; /* under the pin lock */
} IronOptPinsOf;
#define OPT_PINS_FIRST 64           /* without the allocator */
static IronOptPinsOf s_first_opt_pins[OPT_PINS_FIRST];
static size_t s_nfirst_opt_pins;            /* under the pin lock */
static IronOptPinsOf *s_free_opt_pins;      /* under the pin lock */
_Atomic(IronOptPinsOf *) iron_opt_pin_all;
IronOptPins iron_opt_pins_none;
/* (`need` of an entry: iron_runtime.h.) */
#ifndef IRON_TASKS_VIRTUAL
_Thread_local IronOptPins *iron_opt_pins = &iron_opt_pins_none;
static _Thread_local bool s_opt_hit_element;
static _Thread_local bool s_opt_hit_moved;   /* with s_opt_hit_element */
#endif
static void opt_pins_set(IronOptPinsOf *t) {
#ifdef IRON_TASKS_VIRTUAL
    iron_tl()->opt_pins = t ? &t->pins : NULL;
#else
    iron_opt_pins = t ? &t->pins : &iron_opt_pins_none;
#endif
}

/* The entries of this thread, or NULL when it never pinned. */
static IronOptPinsOf *opt_pins_own(void) {
    IronOptPins *t = iron_opt_pins;
    return t->limit ? (IronOptPinsOf *)(void *)t : NULL;
}

static IronOptPinsOf *opt_pins_make(void) {
    pin_lock_no_guards();
    IronOptPinsOf *t = s_free_opt_pins;
    if (t) {
        s_free_opt_pins = t->next_free;
    } else {
        if (s_nfirst_opt_pins < OPT_PINS_FIRST) {
            t = &s_first_opt_pins[s_nfirst_opt_pins++];
        } else {
            t = iron_mem_alloc_aligned(sizeof *t, 64);
            if (!t) { pin_unlock(); iron_oom_abort("optional pins"); }
            memset(t, 0, sizeof *t);
        }
        t->pins.limit = IRON_OPT_PINS_INLINE;
        t->next = atomic_load_explicit(&iron_opt_pin_all, memory_order_relaxed);
        atomic_store_explicit(&iron_opt_pin_all, t, memory_order_release);
    }
    pin_unlock();
    opt_pins_set(t);
    return t;
}

/* The elements of bounded vectors pinned by a thread that has started work
 * on another one since (iron_elem_pins_share), under the pin lock. The
 * entry of the thread itself is marked by the low bit of its address,
 * which is the address of a length: 4 divides it. The mark also keeps the
 * inline iron_opt_unpin from taking the entry off without this table. */
_Atomic uint32_t iron_shared_elem_count;
static struct { uintptr_t at; uint32_t need, id; } *s_shared_elems;
static uint32_t s_shared_elem_cap;

/* In the address of an entry: the `Box` the place lies in was freed (#4368),
 * so nothing is read there any more; the function that was given the place
 * asks for itself whether it uses it again. The highest bit, which no address
 * of a process has: the flag of an optional may lie at any address. It also
 * sends the unpin out of line. */
#define PIN_GONE ((uintptr_t)1 << (sizeof(uintptr_t) * 8 - 1))

/* (The entries are read by their own thread, unless it says otherwise.) */
static uintptr_t opt_pin_word(const IronOptPin *p) { return atomic_load_explicit(&p->flag, memory_order_relaxed); }
static bool opt_pin_shared(const IronOptPin *p) { return p->need && (opt_pin_word(p) & 1); }
static uintptr_t opt_pin_addr(const IronOptPin *p) {
    return (opt_pin_word(p) & ~PIN_GONE) - (opt_pin_shared(p) ? 1 : 0);
}

static IronOptPin *opt_pin_slot(IronOptPinsOf *t, uint32_t i) {
    return i < IRON_OPT_PINS_INLINE ? &t->pins.first[i] : &t->more[i - IRON_OPT_PINS_INLINE];
}

/* With the lock of the entries: who frees the memory marks the pin first. */
static bool opt_pin_gone(const IronOptPin *p) {
    if (opt_pin_word(p) & PIN_GONE) return false;
    if (p->need) return *(const volatile uint32_t *)opt_pin_addr(p) < p->need;
    return !*(const volatile unsigned char *)opt_pin_addr(p);
}

void iron_opt_pin_slow(const void *flag, uint32_t need) {
    IronOptPinsOf *t = opt_pins_own();
    if (!t) t = opt_pins_make();
    uint32_t n = atomic_load_explicit(&t->pins.count, memory_order_relaxed);
    if (n >= IRON_OPT_PINS_INLINE && n - IRON_OPT_PINS_INLINE == t->more_cap) {
        uint32_t cap = t->more_cap ? t->more_cap * 2 : 64;
        iron_spin_lock(&t->lock);
        void *m = realloc(t->more, (size_t)cap * sizeof(*t->more));
        if (m) {
            t->more = m;
            t->more_cap = cap;
        }
        iron_spin_unlock(&t->lock);
        if (!m) iron_oom_abort("optional pins");
    }
    IronOptPin *p = opt_pin_slot(t, n);
    atomic_store_explicit(&p->flag, (uintptr_t)flag, memory_order_release);    /* (as in iron_bvec_pin) */
    p->need = need;
    atomic_store_explicit(&t->pins.count, n + 1, memory_order_release);
}

void iron_opt_pin(const void *flag) {
    if (!flag) return;
    /* The place holds no value already: an operand that ran after the
     * place was read left it null, and the call would start on the bytes
     * of no value. */
    if (!*(const volatile unsigned char *)flag) {
        s_opt_hit_element = false;
        iron_opt_pinned_panic();
    }
    iron_opt_pin_slow(flag, 0);
}

static void shared_elem_end(uint32_t id) {
    pin_lock_no_guards();
    uint32_t n = atomic_load_explicit(&iron_shared_elem_count, memory_order_relaxed);
    for (uint32_t i = 0; i < n; i++) {
        if (s_shared_elems[i].id != id) continue;
        s_shared_elems[i] = s_shared_elems[n - 1];
        atomic_store_explicit(&iron_shared_elem_count, n - 1, memory_order_relaxed);
        break;
    }
    pin_unlock();
}

/* The `Box` whose cell is at `cell` is about to be freed: the pins in it,
 * also those marked as shared, which is one byte further on in a word. */
static void opt_pins_gone(const void *cell, size_t size) {
    uintptr_t from = (uintptr_t)cell;
    bool marked = false;
    for (IronOptPinsOf *t = atomic_load_explicit(&iron_opt_pin_all, memory_order_acquire); t; t = t->next) {
        uint32_t n = atomic_load_explicit(&t->pins.count, memory_order_acquire);
        bool found = n > IRON_OPT_PINS_INLINE;
        for (uint32_t i = n; i > 0 && !found; i--)
            found = atomic_load_explicit(&t->pins.first[i - 1].flag, memory_order_acquire) - from < size;
        if (!found) continue;
        iron_spin_lock(&t->lock);
        n = atomic_load_explicit(&t->pins.count, memory_order_acquire);
        /* (A nest that grows now was not told of by the order of the program.) */
        if (n > IRON_OPT_PINS_INLINE + t->more_cap) n = IRON_OPT_PINS_INLINE + t->more_cap;
        for (uint32_t i = 0; i < n; i++) {
            IronOptPin *p = opt_pin_slot(t, i);
            uintptr_t at = atomic_load_explicit(&p->flag, memory_order_relaxed);
            /* The owner may pin another place in this entry meanwhile, which
             * must not get the mark, or share the entry, which then does. */
            marked |= at - from < size;
            while (at - from < size &&
                   !atomic_compare_exchange_weak_explicit(&p->flag, &at, at | PIN_GONE,
                                                          memory_order_relaxed, memory_order_relaxed)) {}
        }
        iron_spin_unlock(&t->lock);
    }
    /* (A pin in the table is one of those above, and the owner of one that was
     * marked may be entering it now, before it counts.) */
    if (!marked) return;
    pin_lock_no_guards();
    uint32_t n = atomic_load_explicit(&iron_shared_elem_count, memory_order_relaxed);
    for (uint32_t i = 0; i < n; i++)
        if (s_shared_elems[i].at - from < size) s_shared_elems[i].at |= PIN_GONE;
    pin_unlock();
}

/* Called before this thread hands work to another one: what starts the
 * work orders the entries before it. */
void iron_elem_pins_share_slow(void) {
    IronOptPinsOf *t = opt_pins_own();
    pin_lock_no_guards();
    for (uint32_t i = 0; i < iron_opt_pin_count; i++) {
        IronOptPin *p = opt_pin_slot(t, i);
        if (!p->need || opt_pin_shared(p)) continue;
        uint32_t n = atomic_load_explicit(&iron_shared_elem_count, memory_order_relaxed);
        if (n == s_shared_elem_cap) {
            uint32_t cap = n ? n * 2 : 16;
            void *m = realloc(s_shared_elems, (size_t)cap * sizeof(*s_shared_elems));
            if (!m) { pin_unlock(); iron_oom_abort("shared element pins"); }
            s_shared_elems = m;
            s_shared_elem_cap = cap;
        }
        static uint32_t last_id;
        p->id = ++last_id;
        /* (Who frees a `Box` at this moment marks the entry of the thread
         * first: the mark is copied here, or set here under the pin lock.) */
        s_shared_elems[n].at = atomic_fetch_add_explicit(&p->flag, 1, memory_order_relaxed);
        s_shared_elems[n].need = p->need;
        s_shared_elems[n].id = p->id;
        atomic_store_explicit(&iron_shared_elem_count, n + 1, memory_order_relaxed);
    }
    pin_unlock();
}

/* The index of the element of the vector (its length at `len`, its elements
 * at `data`) that is pinned at `at`, or has what is pinned in its bytes: a
 * place the element holds by value goes with it. -1 when there is none
 * (a pin that is marked PIN_GONE has an address no vector has). */
static int64_t pinned_elem_index(uintptr_t at, uint32_t need, const void *len, const char *data,
                                 size_t elem_size) {
    if (at == (uintptr_t)len && need) return (int64_t)need - 1;
    uintptr_t off = at - (uintptr_t)data;
    if (elem_size == 0 || off >= (uintptr_t)*(const uint32_t *)len * elem_size) return -1;
    return (int64_t)(off / elem_size);
}

/* The address `p` pins, with the mark of one that is gone. */
static uintptr_t opt_pin_at(const IronOptPin *p) { return opt_pin_addr(p) | (opt_pin_word(p) & PIN_GONE); }

/* Whether the element pinned at `at` is one of those that leave their
 * slots, or lies in one. */
static bool elem_shifted(uintptr_t at, uint32_t need, const void *len, const char *data, size_t elem_size,
                         int64_t index, int64_t gone) {
    int64_t i = pinned_elem_index(at, need, len, data, elem_size);
    if (i < 0 || i < index) return false;
    s_opt_hit_element = true;
    s_opt_hit_moved = i >= index + gone;
    return true;
}

bool iron_bvec_shift_hits(const void *len, const void *data, size_t elem_size, int64_t index, int64_t gone) {
    bool hit = false;
    IronOptPinsOf *t = opt_pins_own();
    for (uint32_t i = iron_opt_pin_count; i > 0 && !hit; i--)
        hit = elem_shifted(opt_pin_at(opt_pin_slot(t, i - 1)), opt_pin_slot(t, i - 1)->need, len, data, elem_size, index, gone);
    if (!hit && atomic_load_explicit(&iron_shared_elem_count, memory_order_relaxed)) {
        pin_lock();
        uint32_t n = atomic_load_explicit(&iron_shared_elem_count, memory_order_relaxed);
        for (uint32_t i = 0; i < n && !hit; i++)
            hit = elem_shifted(s_shared_elems[i].at, s_shared_elems[i].need, len, data, elem_size, index, gone);
        pin_unlock();
    }
    return hit;
}

/* Whether a reverse or a sort of the elements at `data`, of a bounded vector
 * or an array of fixed size whose length is kept at `len`, takes the element
 * pinned at `at` out of its slot. A reverse leaves the middle one of an odd
 * number where it is. */
static bool elem_reordered(uintptr_t at, uint32_t need, const void *len, const char *data, size_t elem_size,
                           bool reversed) {
    int64_t i = pinned_elem_index(at, need, len, data, elem_size);
    if (i < 0 || (reversed && i == (int64_t)*(const uint32_t *)len - 1 - i)) return false;
    s_opt_hit_element = s_opt_hit_moved = true;
    return true;
}

bool iron_elems_reordered_hit(const void *len, const void *data, size_t elem_size, bool reversed) {
    if (*(const uint32_t *)len < 2) return false;
    bool hit = false;
    IronOptPinsOf *t = opt_pins_own();
    for (uint32_t i = iron_opt_pin_count; i > 0 && !hit; i--)
        hit = elem_reordered(opt_pin_at(opt_pin_slot(t, i - 1)), opt_pin_slot(t, i - 1)->need, len, data, elem_size, reversed);
    if (!hit && atomic_load_explicit(&iron_shared_elem_count, memory_order_relaxed)) {
        pin_lock();
        uint32_t n = atomic_load_explicit(&iron_shared_elem_count, memory_order_relaxed);
        for (uint32_t i = 0; i < n && !hit; i++)
            hit = elem_reordered(s_shared_elems[i].at, s_shared_elems[i].need, len, data, elem_size, reversed);
        pin_unlock();
    }
    return hit;
}

/* The entry is not the last one, or the nest of calls is deeper than the
 * entries kept in place, or other threads were told of it. */
void iron_opt_unpin_slow(const void *flag) {
    IronOptPinsOf *t = opt_pins_own();
    if (!flag || !t) return;
    uint32_t n = iron_opt_pin_count;
    for (uint32_t i = n; i > 0; i--) {
        IronOptPin *p = opt_pin_slot(t, i - 1);
        if (opt_pin_addr(p) != (uintptr_t)flag) continue;
        if (opt_pin_shared(p)) shared_elem_end(p->id);
        /* Each entry is in its new place before the next one takes its old
         * one, and a mark set meanwhile comes along. */
        iron_spin_lock(&t->lock);
        for (uint32_t k = i; k < n; k++) {
            const IronOptPin *from = opt_pin_slot(t, k);
            p = opt_pin_slot(t, k - 1);
            atomic_store_explicit(&p->flag, opt_pin_word(from), memory_order_release);
            p->need = from->need;
            p->id = from->id;
        }
        atomic_store_explicit(&t->pins.count, --n, memory_order_release);
        iron_spin_unlock(&t->lock);
        break;
    }
    if (n <= IRON_OPT_PINS_INLINE && t->more) {
        iron_spin_lock(&t->lock);
        free(t->more);
        t->more = NULL;
        t->more_cap = 0;
        iron_spin_unlock(&t->lock);
    }
}

/* This thread ends: its entries go to the next one. */
static void opt_pins_thread_exit(void) {
    IronOptPinsOf *t = opt_pins_own();
    if (!t) return;
    iron_spin_lock(&t->lock);
    atomic_store_explicit(&t->pins.count, 0, memory_order_relaxed);
    free(t->more);
    t->more = NULL;
    t->more_cap = 0;
    iron_spin_unlock(&t->lock);
    opt_pins_set(NULL);
    pin_lock_no_guards();
    t->next_free = s_free_opt_pins;
    s_free_opt_pins = t;
    pin_unlock();
}

/* Is an optional this thread has pinned null now, or an element it has
 * pinned no longer in its vector? Asked after a write that may have
 * cleared the flag or lowered the length. */
bool iron_opt_pinned_null(void) {
    IronOptPinsOf *t = opt_pins_own();
    if (!t) return false;
    bool hit = false;
    /* The newest first: a call pins what its operand lies in from the
     * operand outwards, so of an element and the optional its vector is
     * in, both gone with one write, the optional is the one named. */
    iron_spin_lock(&t->lock);
    for (uint32_t i = iron_opt_pin_count; i > 0 && !hit; i--) {
        const IronOptPin *p = opt_pin_slot(t, i - 1);
        if (!opt_pin_gone(p)) continue;
        s_opt_hit_element = p->need != 0;
        s_opt_hit_moved = false;
        hit = true;
    }
    iron_spin_unlock(&t->lock);
    return hit;
}

/* Whether what the last check of this thread found gone was an element of
 * a bounded vector (for the text of the panic). */
bool iron_opt_pinned_was_element(void) {
    return s_opt_hit_element;
}

/* Whether that element is still in its vector, in another slot. */
bool iron_opt_pinned_was_moved(void) {
    return s_opt_hit_element && s_opt_hit_moved;
}

static IronRowRef *s_rows;
_Atomic unsigned iron_row_count;

void *iron_row_lend(IronRowRef *ref, void *place, const void *list, int64_t index) {
    pin_lock();
    if (!ref->place) {
        ref->next = s_rows;
        s_rows = ref;
        atomic_fetch_add_explicit(&iron_row_count, 1, memory_order_release);
    }
    ref->place = place;
    ref->list = list;
    ref->index = index;
    pin_unlock();
    return place;
}

void iron_row_end(IronRowRef *ref) {
    if (!ref->place) return;
    pin_lock();
    IronRowRef **link = &s_rows;
    while (*link && *link != ref) link = &(*link)->next;
    if (*link) {
        *link = ref->next;
        atomic_fetch_sub_explicit(&iron_row_count, 1, memory_order_release);
    }
    ref->place = NULL;
    pin_unlock();
}

bool iron_row_find_slow(const void *place, IronRowRef *out) {
    bool found = false;
    pin_lock();
    for (IronRowRef *r = s_rows; r; r = r->next) {
        if (r->place != place) continue;
        *out = *r;
        found = true;
        break;
    }
    pin_unlock();
    return found;
}

IronRowsOnly *iron_rows_only = NULL;

bool iron_columns_kept_slow(const char *type) {
    for (const IronRowsOnly *r = iron_rows_only; r; r = r->next)
        if (iron_cstr_cmp(r->type, type) == 0) return false;
    return true;
}

uint64_t iron_list_pin(const void *buf) {
    if (buf) addr_pin(buf, 0);
    return iron_gen_new(false);
}

void iron_list_unpin(const void *buf, uint64_t gen) {
    (void)iron_gen_end(gen);
    if (buf) addr_unpin(buf, 0);
}

uint64_t iron_list_row_pin(const void *buf, int64_t index) {
    if (buf) addr_pin_row(buf, 0, index + 1);
    return iron_gen_new(false);
}

void iron_list_row_unpin(const void *buf, uint64_t gen, int64_t index) {
    (void)iron_gen_end(gen);
    if (buf) addr_unpin_row(buf, 0, index + 1);
}

void iron_list_row_hold(const void *buf, int64_t index) { if (buf) addr_pin_row(buf, 0, index + 1); }
void iron_list_row_unhold(const void *buf, int64_t index) { if (buf) addr_unpin_row(buf, 0, index + 1); }

bool iron_list_row_moves(const void *buf, int64_t count, bool reversed) {
    bool moves = false;
    if (count < 2) return false;
    pin_lock();
    for (size_t i = 0; i < s_npins && !moves; i++) {
        if (s_pins[i].buf != buf || s_pins[i].kind != 0 || s_pins[i].row == 0) continue;
        int64_t at = s_pins[i].row - 1;
        moves = !reversed || at != count - 1 - at;
    }
    pin_unlock();
    return moves;
}

/* ── The pin of an element lent by value (#2310) ─────────────────────────
 * An interface value in a growable list that is lent by value to an
 * operation is held by the place it was read from (iron_match_hold), and
 * the operation reads a copy of the bytes, never the place. So the list
 * may grow, and elements other than the held one may be inserted and
 * removed, while the operation runs: the holds follow the values
 * (iron_list_grow_bytes, IRON_MATCH_SHIFTED). Everything else that would
 * move or release the element without a release at its place (clear, the
 * free of the list, pop or remove of the element itself, a sort) still
 * stops the program, since a hold left on an address its value has left
 * would park whatever is released there next.
 *
 * That is this pin: it stops what the pin of a list stops (it is counted
 * in iron_list_pin_count and answers iron_list_is_pinned), except in the
 * operations that take the holds along, which ask iron_list_is_pinned_hard.
 * It follows the buffer when the list grows (`buf`). The code that took it
 * lets it go by the address it pinned (`orig`): the list value it read
 * before the operation, which the generated C keeps in a variable of its
 * own (a list value is never written out again where it is used). The
 * newest entry of the thread with that address is the one. Two lists
 * pinned for one operation were alive together and have two addresses;
 * a pin taken under the operation, on a list that came to lie where
 * this one was, has ended; and a pin of an operation further out that
 * was taken at the same address is older. The address the buffer has now
 * says nothing: a list that grew may lie where another one was pinned. */
static struct { const void *buf; const void *orig; const void *owner; bool moving; } *s_epins;
static size_t s_nepins, s_epincap;
#ifndef IRON_TASKS_VIRTUAL
static _Thread_local char s_epin_thread;
#endif

void iron_list_grow_pin(const void *buf) {
    if (!buf) return;
    pin_lock();
    if (s_nepins == s_epincap) {
        size_t cap = s_epincap ? s_epincap * 2 : 16;
        void *n = realloc(s_epins, cap * sizeof(*s_epins));
        if (!n) { pin_unlock(); iron_oom_abort("pins"); }
        s_epins = n;
        s_epincap = cap;
    }
    s_epins[s_nepins].buf = buf;
    s_epins[s_nepins].orig = buf;
    s_epins[s_nepins].owner = &s_epin_thread;
    s_epins[s_nepins].moving = false;
    s_nepins++;
    atomic_fetch_add_explicit(&iron_list_pin_count, 1, memory_order_relaxed);
    pin_unlock();
}

void iron_list_grow_unpin(const void *addr) {
    if (!addr) return;
    pin_lock();
    for (size_t i = s_nepins; i-- > 0;) {
        if (s_epins[i].owner != &s_epin_thread || s_epins[i].orig != addr) continue;
        if (i + 1 < s_nepins)
            memmove(&s_epins[i], &s_epins[i + 1], (s_nepins - i - 1) * sizeof(*s_epins));
        s_nepins--;
        atomic_fetch_sub_explicit(&iron_list_pin_count, 1, memory_order_relaxed);
        break;
    }
    pin_unlock();
}

/* Under the pin lock. A buffer that is being moved by the growth of its
 * list (iron_list_grow_begin) does not count: its allocator may free it. */
static bool guards_lent_from(const void *home);
static bool grow_pinned_locked(const void *buf) {
    for (size_t i = 0; i < s_nepins; i++)
        if (s_epins[i].buf == buf && !s_epins[i].moving) return true;
    return buf && guards_lent_from(buf);
}

bool iron_list_is_grow_pinned(const void *buf) {
    pin_lock();
    bool pinned = grow_pinned_locked(buf);
    pin_unlock();
    return pinned;
}

bool iron_list_is_pinned_hard(const void *buf) {
    return addr_is_pinned(buf, 0) || iron_view_is_pinned(buf);
}

/* Asked before the list is cleared or freed, or its buffer moves without
 * its holds: where nothing stops that, the tracks of the elements in it
 * end (iron_lent_track_span). */
static void guards_home_ends(const void *home);
static void guards_home_moved(const void *from, const void *to);
bool iron_list_is_held(const void *buf) {
    return iron_list_is_pinned_hard(buf) || iron_list_is_grow_pinned(buf);
}
bool iron_list_is_pinned(const void *buf) {
    if (iron_list_is_held(buf)) return true;
    pin_lock();
    guards_home_ends(buf);
    pin_unlock();
    return false;
}

/* (A view of a builder is asked about where its buffer moves or is freed:
 * finish() gives the buffer to a String, where a view goes on reading it.) */
bool iron_builder_is_pinned(const void *buf) { return addr_is_pinned(buf, 0); }

/* ── The pin of a view (iron_runtime.h, #2963) ───────────────────────────── */
_Atomic uint64_t iron_view_pin_count;

void iron_view_pin(int64_t *slot, const void *ptr, int64_t len, size_t size) {
    if (!ptr || len <= 0) {
        *slot = 0;
        return;
    }
    addr_pin_to(ptr, (const char *)ptr + (size_t)len * size, size == 1 ? 5 : 4, slot);
    atomic_fetch_add_explicit(&iron_view_pin_count, 1, memory_order_relaxed);
}

void iron_view_unpin(int64_t *slot) {
    int64_t id = *slot;
    if (!id) return;
    *slot = 0;
    atomic_fetch_sub_explicit(&iron_view_pin_count, 1, memory_order_relaxed);
    pin_lock();
    for (size_t i = s_npins; i-- > 0;) {
        if (s_pins[i].id != id) continue;
        s_pins[i] = s_pins[--s_npins];
        atomic_fetch_sub_explicit(&iron_list_pin_count, 1, memory_order_relaxed);
        break;
    }
    pin_unlock();
}

void iron_view_repin(int64_t *slot, const void *ptr, int64_t len, size_t size) {
    int64_t before = *slot;
    iron_view_pin(slot, ptr, len, size);
    iron_view_unpin(&before);
}

bool iron_view_is_pinned(const void *buf) {
    return atomic_load_explicit(&iron_view_pin_count, memory_order_relaxed) && 
           (addr_is_pinned(buf, 4) || addr_is_pinned(buf, 5));
}

void iron_view_range_check(const void *from, size_t bytes) {
    bool pinned = false;
    pin_lock();
    for (size_t i = 0; i < s_npins && !pinned; i++)
        pinned = PIN_IS_VIEW(s_pins[i].kind) && (uintptr_t)s_pins[i].buf < (uintptr_t)from + bytes &&
                 (uintptr_t)s_pins[i].end > (uintptr_t)from;
    pin_unlock();
    if (pinned) iron_view_pinned_panic();
}

/* Whether the order `from` (iron_list_permuting) puts another element where
 * a call has one of the list pinned by `buf` (iron_list_row_pin). */
bool iron_list_row_leaves(const void *buf, size_t count, const size_t *from) {
    bool moves = false;
    pin_lock_no_guards();
    for (size_t i = 0; i < s_npins && !moves; i++) {
        if (s_pins[i].buf != buf || s_pins[i].kind != 0 || s_pins[i].row == 0) continue;
        size_t at = (size_t)(s_pins[i].row - 1);
        moves = at < count && from[at] != at;
    }
    pin_unlock();
    return moves;
}

/* A pinned view that starts in the `size` bytes at `place`. */
static void iron_view_range_starts(const void *place, size_t size) {
    bool pinned = false;
    pin_lock();
    for (size_t i = 0; i < s_npins && !pinned; i++)
        pinned = PIN_IS_VIEW(s_pins[i].kind) && (uintptr_t)s_pins[i].buf - (uintptr_t)place < size;
    pin_unlock();
    if (pinned) iron_view_pinned_panic();
}

/* The same of a view of bytes. */
void iron_view_text_check(const void *place, size_t size) {
    bool pinned = false;
    pin_lock();
    for (size_t i = 0; i < s_npins && !pinned; i++)
        pinned = s_pins[i].kind == 5 && (uintptr_t)s_pins[i].buf - (uintptr_t)place < size;
    pin_unlock();
    if (pinned) iron_view_pinned_panic();
}

/* IRON_VIEW_ROWS_CHECK: a pinned view that starts in the `size` bytes at
 * offset `at` of one of the `count` rows of `stride` bytes at `base`. */
static void view_rows_check(const void *base, int64_t count, size_t stride, size_t at,
                            size_t size, int how, const size_t *from) {
    if (count <= 0 || !stride) return;
    int64_t middle = (how & IRON_VIEW_ROWS_TURNED) && count % 2 ? count / 2 : -1;
    bool pinned = false;
    pin_lock();
    for (size_t i = 0; i < s_npins && !pinned; i++) {
        if (s_pins[i].kind != 5 && !(s_pins[i].kind == 4 && (how & IRON_VIEW_ROWS_ANY))) continue;
        uintptr_t off = (uintptr_t)s_pins[i].buf - (uintptr_t)base;
        if (off / stride >= (uintptr_t)count || (int64_t)(off / stride) == middle) continue;
        if (from && from[off / stride] == off / stride) continue;
        pinned = off % stride - at < size;
    }
    pin_unlock();
    if (pinned) iron_view_pinned_panic();
}
void iron_view_rows_check(const void *base, int64_t count, size_t stride, size_t at,
                          size_t size, int how) {
    view_rows_check(base, count, stride, at, size, how, NULL);
}
/* IRON_VIEW_ROWS_SORT_CHECK. */
void iron_view_rows_sort_check(const void *base, int64_t count, size_t stride, size_t at,
                               size_t size, int how, const size_t *from) {
    view_rows_check(base, count, stride, at, size, how, from);
}

void iron_view_left_check(const void *data, int64_t len, int64_t cap, size_t size) {
    uintptr_t from = (uintptr_t)data, end = from + (size_t)len * size, limit = from + (size_t)cap * size;
    bool pinned = false;
    pin_lock();
    for (size_t i = 0; i < s_npins && !pinned; i++)
        pinned = PIN_IS_VIEW(s_pins[i].kind) && (uintptr_t)s_pins[i].buf >= from &&
                 (uintptr_t)s_pins[i].buf < limit && (uintptr_t)s_pins[i].end > end;
    pin_unlock();
    if (pinned) iron_view_pinned_panic();
}

void iron_view_inside_check(const void *place, size_t size) {
    if (size > 1) iron_view_range_starts((const char *)place + 1, size - 1);
}

/* IRON_VIEW_SORT_CHECK. */
void iron_view_sort_check(const void *base, int64_t count, size_t stride,
                          int (*cmp)(const void *, const void *)) {
    const char *row = base;
    for (int64_t i = 1; i < count; i++, row += stride) {
        if (cmp(row, row + stride) <= 0) continue;
        iron_view_rows_check(base, count, stride, 0, stride, 0);
        return;
    }
}

/* The bytes of a block of the allocator from its start. Where the platform
 * does not say, only what starts with the block is found. */
static size_t block_size(const void *block) {
#if defined(_WIN32)
    return _msize((void *)(uintptr_t)block);
#elif defined(__APPLE__)
    return malloc_size(block);
#elif defined(__linux__) || defined(__EMSCRIPTEN__)
    return malloc_usable_size((void *)(uintptr_t)block);
#else
    (void)block;
    return 1;
#endif
}

void iron_view_free_check(const void *block) {
    if (block) iron_view_range_starts(block, block_size(block));
}
void iron_view_cell_check(const void *cell, size_t size) { iron_view_range_starts(cell, size); }

/* The buffer `p` of a list is about to be given to its allocator to grow.
 * True when it is pinned for an element lent by value and by nothing
 * else: the pin steps aside until iron_list_grow_end. A buffer with any
 * other pin is left as it is, and the allocator stops the program. */
bool iron_list_grow_begin(const void *p) {
    bool held = false;
    pin_lock();
    bool hard = false;
    for (size_t i = 0; i < s_npins && !hard; i++)
        hard = s_pins[i].buf == p && s_pins[i].kind == 0;
    for (size_t i = 0; !hard && i < s_nepins; i++) {
        if (s_epins[i].buf != p) continue;
        s_epins[i].moving = true;
        held = true;
    }
    pin_unlock();
    return held;
}

/* The buffer is at `q` now (`p` again when it did not move, NULL when the
 * allocation failed and it is still at `p`). */
void iron_list_grow_end(const void *p, const void *q) {
    pin_lock();
    for (size_t i = 0; i < s_nepins; i++) {
        if (s_epins[i].buf != p || !s_epins[i].moving) continue;
        s_epins[i].moving = false;
        if (q) s_epins[i].buf = q;
    }
    pin_unlock();
}

/* The growth of a list buffer while something in the program is pinned or
 * held (iron_list_grow_bytes, iron_list_grow_storage). `stored` is the
 * alignment the list carries (NULL when it carries none): a packed list
 * (IRON_LIST_PACKED) leaves the cell it was laid out in, as in
 * iron_list_aligned_grow.
 *
 * With nothing held, the pin of an element lent by value steps aside for
 * the allocator and follows the buffer; any other pin is left, and the
 * allocator stops the program.
 *
 * While anything is held the old block stays allocated until the pin and
 * the holds have moved to the new one, so no other thread can be given
 * its address in between and take a hold there that would be moved too.
 * Whatever holds a value in the `old_bytes` at `p`, or a place inside
 * one, follows the value to the new buffer, as it follows an element
 * that shifts (IRON_MATCH_SHIFTED): a later release of the value there
 * parks it for the operation that reads it. */
void *iron_list_grow_slow(void *p, size_t old_bytes, size_t bytes, size_t align, uint16_t *stored) {
    if (!atomic_load_explicit(&iron_match_hold_count, memory_order_relaxed)) {
        bool held = iron_list_grow_begin(p);
        void *q = align <= 16 ? iron_mem_realloc(p, bytes)
                : stored      ? iron_list_aligned_grow(p, old_bytes, bytes, align, stored)
                              : iron_mem_realloc_aligned(p, old_bytes, bytes, align);
        if (held) iron_list_grow_end(p, q);
        return q;
    }
    if (iron_list_is_pinned_hard(p)) iron_list_pinned_panic(p);
    bool packed = stored && align == IRON_LIST_PACKED;
    void *q = (align > 16 && !packed) ? iron_mem_alloc_aligned(bytes, align) : iron_mem_alloc(bytes);
    if (!q) return NULL;
    memcpy(q, p, old_bytes < bytes ? old_bytes : bytes);
    pin_lock();
    for (size_t i = 0; i < s_nepins; i++)
        if (s_epins[i].buf == p) s_epins[i].buf = q;
    guards_home_moved(p, q);
    pin_unlock();
    iron_match_shifted_slow(p, q, old_bytes);
    if (packed) {
        iron_weak_rc_release(((void **)p)[-1]);
        *stored = 0;
    } else if (align > 16) {
        iron_mem_free_aligned(p);
    } else {
        iron_mem_free(p);
    }
    return q;
}

/* The block of a list kept in columns is at `to` now. */
void iron_list_columns_grown(const void *from, const void *to) {
    if (!from || from == to) return;
    pin_lock();
    for (size_t i = 0; i < s_nepins; i++)
        if (s_epins[i].buf == from) s_epins[i].buf = to;
    guards_home_moved(from, to);
    pin_unlock();
}

/* IRON_LIST_HANDOUT_CHECK, when something is pinned. */
void iron_list_handout_slow(const void *buf, const void *place, size_t size, const char *op) {
    if (addr_is_pinned(buf, 0)) iron_list_pinned_panic(buf);
    IRON_VIEW_RANGE_CHECK(place, size);     /* (a view of other elements is left alone) */
    if (iron_list_is_grow_pinned(buf) && iron_match_held_in(place, size))
        iron_element_held_panic(op);
}
/* A for loop over a list pins its buffer while it runs (#734). */
void iron_list_iter_pin(const void *buf) { if (buf) addr_pin(buf, 0); }
void iron_list_iter_unpin(const void *buf) { if (buf) addr_unpin(buf, 0); }

/* The address a `*unchecked` pointer gave an operation (iron_runtime.h,
 * #4363), kept apart from the pins of list buffers (kind 6): an address in
 * a list is no reason to stop the list from growing within its capacity. */
#define PIN_CELL_USE 6
void iron_cell_use_pin(const void *addr) { if (addr) addr_pin(addr, PIN_CELL_USE); }
void iron_cell_use_unpin(const void *addr) { if (addr) addr_unpin(addr, PIN_CELL_USE); }
bool iron_cell_in_use(const void *cell, size_t size) {
    bool used = false;
    pin_lock();
    for (size_t i = 0; i < s_npins && !used; i++)
        used = s_pins[i].kind == PIN_CELL_USE &&
               ((uintptr_t)s_pins[i].buf - (uintptr_t)cell < size || s_pins[i].buf == cell);
    pin_unlock();
    return used;
}

/* The notes of functions whose receiver or `var` parameter may lie in a `Box`
 * that is freed while they run (iron_runtime.h, #4368). Rows of 64 bytes of
 * addresses share a list; a cell asks the lists of the rows it covers. */
#define CELL_WATCH_ROWS 1024u
_Atomic uint64_t iron_cell_watch_count;
static iron_spin_t s_watch_lock = IRON_SPIN_INIT;
static IronCellWatch *s_watched[CELL_WATCH_ROWS];
static size_t cell_watch_row(uintptr_t row) { return (size_t)((row ^ (row >> 10)) % CELL_WATCH_ROWS); }
void iron_cell_watch(IronCellWatch *w, const void *addr) {
    if (!addr || w->on) return;
    size_t at = cell_watch_row((uintptr_t)addr >> 6);
    iron_spin_lock(&s_watch_lock);
    w->addr = addr;
    w->prev = NULL;
    w->next = s_watched[at];
    if (w->next) w->next->prev = w;
    s_watched[at] = w;
    w->on = true;
    atomic_fetch_add_explicit(&iron_cell_watch_count, 1, memory_order_relaxed);
    iron_spin_unlock(&s_watch_lock);
}
void iron_cell_unwatch(IronCellWatch *w) {
    if (!w->on) return;
    iron_spin_lock(&s_watch_lock);
    if (w->prev) w->prev->next = w->next;
    else s_watched[cell_watch_row((uintptr_t)w->addr >> 6)] = w->next;
    if (w->next) w->next->prev = w->prev;
    w->on = false;
    atomic_fetch_sub_explicit(&iron_cell_watch_count, 1, memory_order_relaxed);
    iron_spin_unlock(&s_watch_lock);
}
void iron_cell_gone(const void *cell, size_t size) {
    opt_pins_gone(cell, size);
    if (!atomic_load_explicit(&iron_cell_watch_count, memory_order_relaxed)) return;
    uintptr_t from = (uintptr_t)cell, rows = ((from + (size ? size - 1 : 0)) >> 6) - (from >> 6) + 1;
    iron_spin_lock(&s_watch_lock);
    for (uintptr_t r = 0; r < rows && r < CELL_WATCH_ROWS; r++)
        for (IronCellWatch *w = s_watched[rows < CELL_WATCH_ROWS ? cell_watch_row((from >> 6) + r) : r]; w; w = w->next)
            if ((uintptr_t)w->addr - from < size || w->addr == cell)
                atomic_store_explicit(&w->gone, true, memory_order_relaxed);
    iron_spin_unlock(&s_watch_lock);
}
/* The loops that walk a map by entry (iron_runtime.h, #4081). They are few,
 * and only a table that grows or loses entries asks for its own. */
_Atomic uint64_t iron_table_walk_count;
static iron_spin_t s_walk_lock = IRON_SPIN_INIT;
static Iron_TableWalk *s_walks;
uint8_t *iron_table_walk(const uint8_t *st, int64_t cap, int64_t count) {
    if (!st || count <= 0) return NULL;
    Iron_TableWalk *w = (Iron_TableWalk *)iron_mem_alloc(sizeof *w + (size_t)count * sizeof(int64_t));
    if (!w) iron_oom_abort("iron_heap_track.c:iron_table_walk");
    w->st = st;
    w->count = w->at = 0;
    for (int64_t i = 0; i < cap && w->count < count; i++)
        if (st[i] == IRON_HSLOT_FULL) w->slots[w->count++] = i;
    w->prev = NULL;
    iron_spin_lock(&s_walk_lock);
    w->next = s_walks;
    if (s_walks) s_walks->prev = w;
    s_walks = w;
    iron_spin_unlock(&s_walk_lock);
    atomic_fetch_add_explicit(&iron_table_walk_count, 1, memory_order_relaxed);
    return (uint8_t *)w;
}
void iron_table_unwalk(const void *walk) {
    Iron_TableWalk *w = (Iron_TableWalk *)(uintptr_t)walk;
    if (!w) return;
    iron_spin_lock(&s_walk_lock);
    if (w->prev) w->prev->next = w->next;
    else s_walks = w->next;
    if (w->next) w->next->prev = w->prev;
    iron_spin_unlock(&s_walk_lock);
    atomic_fetch_sub_explicit(&iron_table_walk_count, 1, memory_order_relaxed);
    iron_mem_free(w);
}
/* The slot of the entry of the next turn in the table `st`, or -1. */
int64_t iron_table_walk_next(const void *walk, const uint8_t *st, int64_t cap) {
    Iron_TableWalk *w = (Iron_TableWalk *)(uintptr_t)walk;
    if (!w || w->at >= w->count) return -1;
    int64_t slot = w->slots[w->at++];
    return w->st == st && slot >= 0 && slot < cap && st[slot] == IRON_HSLOT_FULL ? slot : -1;
}
bool iron_table_is_walked(const uint8_t *st) {
    iron_spin_lock(&s_walk_lock);
    const Iron_TableWalk *w = s_walks;
    while (w && w->st != st) w = w->next;
    iron_spin_unlock(&s_walk_lock);
    return w != NULL;
}
/* The entry at slot i of the table `from` is at slots[i] of `to` now. */
void iron_table_walks_moved(const uint8_t *from, const uint8_t *to, const int64_t *slots) {
    iron_spin_lock(&s_walk_lock);
    for (Iron_TableWalk *w = s_walks; w; w = w->next) {
        if (w->st != from) continue;
        w->st = to;
        for (int64_t i = w->at; i < w->count; i++)
            if (w->slots[i] >= 0) w->slots[i] = slots[w->slots[i]];
    }
    iron_spin_unlock(&s_walk_lock);
}
void iron_table_walks_left(const uint8_t *st, int64_t slot) {
    iron_spin_lock(&s_walk_lock);
    for (Iron_TableWalk *w = s_walks; w; w = w->next)
        for (int64_t i = w->st == st ? w->at : w->count; i < w->count; i++)
            if (slot < 0 || w->slots[i] == slot) w->slots[i] = -1;
    iron_spin_unlock(&s_walk_lock);
}
/* The keeps of the views a round made of parts of its variable (#2505):
 * a list of what was retained and pinned, from the slot of the round. A
 * String or buffer that is among the last 32 kept is not kept again (a
 * view made over and over of the same text adds nothing); the search stops
 * there, so that a round which keeps many different texts while one view
 * stays alive pays the same for each. A retain and a pin both count, and
 * the end gives back each one. */
#define IRON_VIEW_KEEP_NEAR 32
typedef struct IronViewKeep {
    struct IronViewKeep *next;
    const void *buf;            /* a pinned buffer, or NULL for a String */
    Iron_String text;           /* the retained String, as it was read */
} IronViewKeep;
void iron_view_keep_string(int64_t *head, const void *string) {
    Iron_String text;
    if (!head || !string) return;
    memcpy(&text, string, sizeof text);
    int near = IRON_VIEW_KEEP_NEAR;
    for (IronViewKeep *k = (IronViewKeep *)(intptr_t)*head; k && near-- > 0; k = k->next)
        if (!k->buf && memcmp(&k->text, &text, sizeof text) == 0) return;
    IronViewKeep *k = (IronViewKeep *)iron_mem_alloc(sizeof *k);
    if (!k) iron_oom_abort("iron_heap_track.c:iron_view_keep_string");
    k->buf = NULL;
    k->text = text;
    iron_string_retain(&k->text);
    k->next = (IronViewKeep *)(intptr_t)*head;
    *head = (int64_t)(intptr_t)k;
}
void iron_view_keep_list(int64_t *head, const void *buf) {
    if (!head || !buf) return;
    int near = IRON_VIEW_KEEP_NEAR;
    for (IronViewKeep *k = (IronViewKeep *)(intptr_t)*head; k && near-- > 0; k = k->next)
        if (k->buf == buf) return;
    IronViewKeep *k = (IronViewKeep *)iron_mem_alloc(sizeof *k);
    if (!k) iron_oom_abort("iron_heap_track.c:iron_view_keep_list");
    k->buf = buf;
    memset(&k->text, 0, sizeof k->text);
    iron_list_iter_pin(buf);
    k->next = (IronViewKeep *)(intptr_t)*head;
    *head = (int64_t)(intptr_t)k;
}
void iron_view_keeps_end(int64_t *head) {
    if (!head) return;
    IronViewKeep *k = (IronViewKeep *)(intptr_t)*head;
    *head = 0;
    while (k) {
        IronViewKeep *next = k->next;
        if (k->buf) iron_list_iter_unpin(k->buf);
        else iron_string_release(&k->text);
        iron_mem_free(k);
        k = next;
    }
}
void iron_recv_pin(const void *addr) { if (addr) addr_pin(addr, 1); }
void iron_recv_unpin(const void *addr) { if (addr) addr_unpin(addr, 1); }
bool iron_recv_is_pinned(const void *addr) {
    bool pinned = false;
    pin_lock();
    for (size_t i = 0; i < s_npins && !pinned; i++)
        pinned = s_pins[i].buf == addr && recv_pin_at(i);
    pin_unlock();
    return pinned;
}
/* An interface value a call is using as one of its implementors (#2849,
 * iron_runtime.h). */
void iron_narrow_pin(const void *addr, bool still) {
    if (!addr) return;
    if (!still) {
        s_recv_hit_narrowed = true;
        iron_recv_pinned_panic();
    }
    addr_pin(addr, 3);
}
void iron_narrow_unpin(const void *addr) { if (addr) addr_unpin(addr, 3); }
/* An element of a list of interface values lent by position is pinned at
 * its slot in its implementor's array, which holds the object itself: the
 * slot is also the address of the first field of the object. So the pin of
 * a row is of its own kind (2), which only what moves or replaces a row
 * looks for: a write to a field of the receiver is not one (#2316). */
void iron_recv_pin_at(const void *addr, int row) { if (addr) addr_pin(addr, row ? 2 : 1); }
void iron_recv_unpin_at(const void *addr, int row) { if (addr) addr_unpin(addr, row ? 2 : 1); }
bool iron_recv_row_is_pinned(const void *slot) { return addr_is_pinned(slot, 2); }
/* The row at `slot`, of `size` bytes, is the receiver of a running method,
 * or an interface value kept inside it is. */
bool iron_recv_row_pinned(const void *slot, size_t size) {
    uintptr_t lo = (uintptr_t)slot;
    bool pinned = false;
    if (!slot || size == 0) return false;
    pin_lock();
    for (size_t i = 0; i < s_npins && !pinned; i++)
        pinned = (s_pins[i].kind == 2 && s_pins[i].buf == slot) ||
                 ((uintptr_t)s_pins[i].buf - lo < size && recv_pin_at(i));
    pin_unlock();
    return pinned;
}
bool iron_recv_pinned_in(const void *place, size_t size) {
    uintptr_t lo = (uintptr_t)place;
    bool pinned = false;
    if (!place || size == 0) return false;
    pin_lock();
    for (size_t i = 0; i < s_npins && !pinned; i++)
        pinned = (uintptr_t)s_pins[i].buf - lo < size && recv_pin_at(i);
    pin_unlock();
    return pinned;
}

/* An interface value pinned in an element that the order `from` moves
 * (iron_list_permuting). */
static bool recv_pinned_permuted(const void *base, size_t count, size_t size, const size_t *from) {
    bool pinned = false;
    pin_lock();
    for (size_t i = 0; i < s_npins && !pinned; i++) {
        uintptr_t off = (uintptr_t)s_pins[i].buf - (uintptr_t)base;
        if (off >= count * size || from[off / size] == off / size) continue;
        pinned = recv_pin_at(i);
    }
    pin_unlock();
    return pinned;
}
/* An interface value pinned in an element that a reverse of `count`
 * elements moves: all but the middle one of an odd number. */
bool iron_recv_pinned_reversed(const void *base, size_t count, size_t size) {
    size_t half = count / 2;
    if (!base || half == 0 || size == 0) return false;
    return iron_recv_pinned_in(base, half * size) ||
           iron_recv_pinned_in((const char *)base + (count - half) * size, half * size);
}

/* ── Match subjects held for an arm (iron_runtime.h, #1994) ──────────────
 * One entry for each arm that is running with a hold, in the order the
 * holds were taken, under the pin lock. An entry is armed while the value
 * the arm matched is still in its place. When that value is released at
 * the place it moves into a parked block that every armed entry of the
 * place shares (two arms can read one place at a time: a match in a
 * function the arm calls, an arm on another thread), and those entries are
 * disarmed: a later release at the same address is of a value no arm of
 * theirs reads. The block is handed back by the last of them to end. */
typedef struct IronMatchParked {
    uint64_t refs;
    void    *bytes;
} IronMatchParked;
_Atomic uint64_t iron_match_hold_count;
/* The entries below that have a parked value: while there are none, no
 * round reads a value that left its element (iron_lent_of_round). */
static _Atomic uint64_t s_parked_holds;
static struct {
    const void *place; const void *key; IronMatchParked *parked;
    /* A view of a type match arm (iron_match_hold_view), else NULL and 0. */
    void **view; const void *base; size_t size;
    /* Where the view keeps the generation of the pointers made from it
     * while it is at the subject (#2024); 0 there until one is made. */
    uint64_t *gen;
    /* The copy of the element a round of a `for` loop reads
     * (iron_round_hold, #2218) and its size, else NULL and 0. */
    void *rcopy; size_t rsize;
    /* The hold of a round of a `for` loop on a part of its element
     * (iron_match_hold_round, #2326): it lasts as long as the round.
     * `home` is the place the hold was taken at, inside the list: `place`
     * follows the value to the copy it is released from, and once the
     * value is parked the hold is known by `home` alone. `psize` is the
     * size of the value held there. */
    bool round; const void *home; size_t psize;
    /* Once the value is parked, where the value that took its place is:
     * `home` at first, and it follows that value when the list moves it
     * (#4266), as `place` and the guards follow the values the round
     * reads. 0 before, and when that value has left the list. */
    uintptr_t next;
    /* The hold of a round of a loop over a view (iron_match_hold_round_view,
     * #2759): nothing pins the bytes the view covers, so the address may
     * come to hold another value. Such a hold parks only a release of the
     * value the round read (`same(place, key)`), and stops nothing. */
    bool (*same)(const void *place, const void *key);
    /* For such a hold, the C type of the value and the walk of what the
     * round pins in one (#2774, round_shares_pin). */
    const char *type; IronPinsOf pins;
    /* The hold of a list stage over an array (iron_match_hold_stage,
     * #2670): a value handed out takes the hold off its place, which is
     * NULL from then on. */
    bool lets_go;
} *s_holds;
static size_t s_nholds, s_holdcap;

/* ── Parts of a held value that nothing keeps (iron_runtime.h, #2320) ────
 * One entry for each run of bytes an operation was given a copy of and in
 * which a part lies whose release runs code or gives a resource back. An
 * entry belongs to the hold with the same key and counts while that hold
 * is armed: once the value was parked, the bytes at the address are those
 * of another value. An entry whose key has no hold (the element of a list
 * with no order) counts until it is taken back. Under the pin lock. */
_Atomic uint64_t iron_lent_guard_count;
static struct {
    const void *key; uintptr_t at; size_t size; bool whole; bool round;
    /* The bytes an operation reads a copy of, for a change made to them
     * where they are (iron_lent_copy_guard, #2391). Such an entry does
     * not answer for a release. */
    bool copy;
    /* With `copy`: the bytes of the whole value the operation reads a copy
     * of (iron_lent_copy_guard_place, #2420). Such an entry answers only
     * for the order of the elements of an array inside it, or, with
     * `whole_size`, the size of an element, for the order of the array the
     * elements of a view lie in (iron_lent_copy_guard_view, #3688). */
    bool place;
    /* The slot of the round's keep, which the keys of the holds of that
     * round lie in (iron_lent_guard_round_held), else 0 and 0. */
    uintptr_t slot; size_t slot_size;
    /* The guard of a loop over an array of fixed size or a bounded vector
     * (iron_lent_guard_span, #2398) is one entry for `count` elements of
     * `size` bytes each, the first of which has the index `first` in the
     * copy the loop reads. 1 and 0 on every other entry. */
    size_t count; size_t first;
    /* The guard of a round whose value was not walked yet (#2659): the walk
     * over the objects with a `drop` block that are in one element now. The
     * first change that touches an element puts one entry for each of those
     * in its place (rounds_settle), before the bytes change. NULL on every
     * other entry. */
    IronLentLive live;
    /* An entry that came from such a walk. With `own` its bytes are an
     * object with a `drop` block: only a release of all of them runs that
     * block, and the objects inside it have entries of their own. */
    bool part, own;
    /* A cell a loop copied (`owner`): this entry names the cell for the
     * round that takes it over and guards nothing, the parts of the cell
     * have entries of their own. */
    bool hollow;
    /* The guard of a cell that a loop over such an array copied
     * (iron_lent_guard_cell, IRON_LENT_CELL_LOOP, #2891): the interface
     * value in the loop's copy that was pointed at the copy of the cell,
     * until the round of its element takes the guard over. 0 on every
     * other entry. */
    uintptr_t owner;
    /* The record of a part of an element of such a loop, taken under the
     * key of the hold of that part and handed to the round of the element
     * (iron_lent_guard_cells_next): that key. Once the hold has parked its
     * value the bytes are those of another one, and the record counts no
     * longer (#2517). NULL on every other entry. */
    const void *held;
    /* Where an element of a loop over such an array is now
     * (iron_lent_track_span, #3042). Such an entry guards and records
     * nothing: it follows the bytes while they move, and is cut where
     * the value in them is replaced, released or handed out. It stands
     * for the `size` bytes at `off` in the element; `home` is the block
     * they lie in (the buffer of a list, the object behind a handle, the
     * cell of a `Box`), 0 for a variable: the entry ends with the block.
     * An entry that is not a track has a `home` when it was moved to an
     * element by its track (iron_lent_guard_to_round): the operation it
     * belongs to reads a copy of what lies in that block, so the block
     * is not cleared or freed under it. Each entry with a `home` counts
     * in iron_list_pin_count, so that what ends a block asks. */
    bool track; size_t off; uintptr_t home;
    /* Of a track: the walk over the objects declared `nocopy` in one
     * element, the size of an element, and the loop the entry is of, a
     * number no other loop has (lent_handed_out, #3104). */
    IronLentParts parts; size_t whole_size; uint64_t loop;
    /* (With `copy`, `parts` is the walk over the objects in the value the
     * recorded bytes lie in, `off` bytes behind its start:
     * iron_lent_copy_guard_in, #4254.) */
    /* With `track`: the bytes are one member of a row of a list kept in
     * columns, whose other members lie elsewhere (iron_lent_track_row). */
    bool column;
    /* With `copy`: replacing the object ends the entry and does not stop
     * the program (iron_lent_copy_ends_replaced). */
    bool ends;
    /* A track whose element the variable of a loop is a copy of, once a
     * view was made of an array in that variable (#3105): the bytes at
     * `off` in the variable at `var` stand for the ones at `at`. 0 on
     * every other entry. `slot_size` is then the size of an implementor of
     * an interface the variable has a copy of (iron_lent_track_object). */
    uintptr_t var;
    /* With `copy`: the value the bytes belong to was handed out by value
     * (`pop()`, `remove(i)`, `take()`) and may be stored here again: what
     * is stored here next does not end the entry. The number of the
     * handing out, which ends the entry when its result is thrown away
     * (iron_lent_out_waits). 0 on every other entry. */
    uint64_t out;
    /* With `copy`: the value the bytes belong to has left them and waits in
     * this slot to be released (IRON_REPLACED, iron_lent_out_waits). The entry ends with the
     * release (iron_lent_left_end), unless a `drop` block that the release
     * runs hands something on. 0 on every other entry. */
    uintptr_t left;
} *s_guards;
static size_t s_nguards, s_guardcap;
static uint64_t s_guard_outs;       /* under the pin lock */
static uint64_t s_track_loops;      /* under the pin lock */
#ifndef IRON_TASKS_VIRTUAL
static _Thread_local uint64_t s_guard_out;      /* the last one of this thread */
#endif
static size_t s_nlive;                  /* the entries with a `live` */

/* The entries of s_guards and s_gone: while there are none, a key can only
 * be on the shelf of its own thread (guard_shelf_add). */
static _Atomic uint64_t s_guards_shared;

/* One more entry, a copy of `e`. Called with the pin lock held. */
static void guard_put(const __typeof__(*s_guards) *e) {
    __typeof__(*s_guards) entry = *e;       /* (`e` may lie in the table) */
    if (s_nguards == s_guardcap) {
        size_t cap = s_guardcap ? s_guardcap * 2 : 16;
        void *n = realloc(s_guards, cap * sizeof(*s_guards));
        if (!n) { pin_unlock(); iron_oom_abort("lent guards"); }
        s_guards = n;
        s_guardcap = cap;
    }
    s_guards[s_nguards++] = entry;
    if (entry.live) s_nlive++;
    atomic_fetch_add_explicit(&s_guards_shared, 1, memory_order_relaxed);
    if (entry.home) atomic_fetch_add_explicit(&iron_list_pin_count, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&iron_lent_guard_count, 1, memory_order_relaxed);
    /* The moves the holds follow are followed by the guards as well. */
    atomic_fetch_add_explicit(&iron_match_hold_count, 1, memory_order_relaxed);
}

/* ── The guards a thread keeps to itself (#3558) ─────────────────────────
 * A function that hands a lent object on takes a guard for that call and
 * gives it back after it (iron_lent_guard_object, iron_lent_unguard), and
 * between the two hardly anybody asks. In one table all threads met at its
 * lock twice for each such call. So a plain guard of an object goes on a
 * shelf of the thread that takes it, under a lock no other thread wants
 * until somebody asks. Who asks takes the pin lock, and pin_lock moves what
 * lies on every shelf into s_guards before anything is looked at: from
 * there on it is a guard like any other, and its end finds it there.
 *
 * iron_lent_guard_count and iron_match_hold_count, which say without a lock
 * whether there is anything to ask, count a shelf that holds something as
 * one. A guard that was taken before the question (by the order of the
 * program) is therefore never missed: its shelf was counted before.
 *
 * A shelf is never freed and never moves, so a thread that ends without
 * telling the runtime leaves one that can still be read. */
#define GUARD_SHELF_ROOM 32
#define GUARD_SHELVES_FIRST 64      /* without the allocator */
typedef struct GuardShelf {
    _Alignas(64) iron_spin_t lock;
    _Atomic uint32_t n;             /* written under `lock` */
    struct { const void *key; uintptr_t at; size_t size; } e[GUARD_SHELF_ROOM];
    struct GuardShelf *next;        /* all of them; never changes once linked */
    struct GuardShelf *next_free;   /* under the pin lock */
} GuardShelf;
static GuardShelf s_first_shelves[GUARD_SHELVES_FIRST];
static size_t s_nfirst_shelves;                 /* under the pin lock */
static GuardShelf *s_shelves, *s_free_shelves;  /* under the pin lock */
#ifndef IRON_TASKS_VIRTUAL
static _Thread_local GuardShelf *t_shelf;
#endif

static void shelf_counted(bool in) {
    if (in) {
        atomic_fetch_add_explicit(&iron_lent_guard_count, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&iron_match_hold_count, 1, memory_order_relaxed);
    } else {
        atomic_fetch_sub_explicit(&iron_lent_guard_count, 1, memory_order_relaxed);
        atomic_fetch_sub_explicit(&iron_match_hold_count, 1, memory_order_relaxed);
    }
}

/* What lies on `sh` goes into s_guards. Called with the pin lock held. The
 * entries are counted there before the shelf stops being counted. */
static void guard_shelf_empty(GuardShelf *sh) {
    if (atomic_load_explicit(&sh->n, memory_order_relaxed) == 0) return;
    iron_spin_lock(&sh->lock);
    uint32_t n = atomic_load_explicit(&sh->n, memory_order_relaxed);
    for (uint32_t i = 0; i < n; i++) {
        __typeof__(*s_guards) e;
        memset(&e, 0, sizeof e);
        e.key = sh->e[i].key;
        e.at = sh->e[i].at;
        e.size = sh->e[i].size;
        e.whole = true;
        e.count = 1;
        guard_put(&e);
    }
    if (n) {
        /* (release: the thread of the shelf that reads this 0 without the
         * lock then sees s_guards_shared with its entries, guard_shelf_end) */
        atomic_store_explicit(&sh->n, 0, memory_order_release);
        shelf_counted(false);
    }
    iron_spin_unlock(&sh->lock);
}

static void guard_shelves_gather(void) {
    for (GuardShelf *sh = s_shelves; sh; sh = sh->next) guard_shelf_empty(sh);
}

/* The shelf of this thread; NULL without memory for one (the guard then
 * goes into the table). */
static GuardShelf *guard_shelf(void) {
    if (t_shelf) return t_shelf;
    pin_lock_no_guards();
    GuardShelf *sh = s_free_shelves;
    if (sh) {
        s_free_shelves = sh->next_free;
    } else {
        if (s_nfirst_shelves < GUARD_SHELVES_FIRST) {
            sh = &s_first_shelves[s_nfirst_shelves++];
        } else {
            sh = iron_mem_alloc_aligned(sizeof *sh, 64);
            if (sh) memset(sh, 0, sizeof *sh);
        }
        if (sh) {
            sh->next = s_shelves;
            s_shelves = sh;
        }
    }
    pin_unlock();
    return t_shelf = sh;
}

/* False: the shelf is full, or there is none. */
static bool guard_shelf_add(const void *key, const void *addr, size_t size) {
    GuardShelf *sh = guard_shelf();
    if (!sh) return false;
    iron_spin_lock(&sh->lock);
    uint32_t n = atomic_load_explicit(&sh->n, memory_order_relaxed);
    if (n < GUARD_SHELF_ROOM) {
        sh->e[n].key = key;
        sh->e[n].at = (uintptr_t)addr;
        sh->e[n].size = size;
        if (n == 0) shelf_counted(true);
        atomic_store_explicit(&sh->n, n + 1, memory_order_relaxed);
    }
    iron_spin_unlock(&sh->lock);
    return n < GUARD_SHELF_ROOM;
}

/* The guards of `key` on the shelf of this thread end. */
static void guard_shelf_end(const void *key) {
    GuardShelf *sh = t_shelf;
    if (!sh || atomic_load_explicit(&sh->n, memory_order_acquire) == 0) return;
    iron_spin_lock(&sh->lock);
    uint32_t had = atomic_load_explicit(&sh->n, memory_order_relaxed), n = had;
    for (uint32_t i = n; i-- > 0;)
        if (sh->e[i].key == key) sh->e[i] = sh->e[--n];
    atomic_store_explicit(&sh->n, n, memory_order_relaxed);
    if (had && !n) shelf_counted(false);
    iron_spin_unlock(&sh->lock);
}

/* This thread ends: a guard it leaves behind goes on counting, as it did
 * in the table, and the shelf goes to the next thread. */
static void guard_shelf_thread_exit(void) {
    GuardShelf *sh = t_shelf;
    if (!sh) return;
    t_shelf = NULL;
    pin_lock_no_guards();
    guard_shelf_empty(sh);
    sh->next_free = s_free_shelves;
    s_free_shelves = sh;
    pin_unlock();
}

/* The entry at `g` goes; the last one takes its place. Called with the pin
 * lock held. */
static void guard_del(size_t g) {
    if (s_guards[g].live) s_nlive--;
    if (s_guards[g].home) atomic_fetch_sub_explicit(&iron_list_pin_count, 1, memory_order_relaxed);
    s_guards[g] = s_guards[--s_nguards];
    atomic_fetch_sub_explicit(&s_guards_shared, 1, memory_order_relaxed);
    atomic_fetch_sub_explicit(&iron_lent_guard_count, 1, memory_order_relaxed);
    atomic_fetch_sub_explicit(&iron_match_hold_count, 1, memory_order_relaxed);
}

/* The value in the `size` bytes at `lo` ends there: what is recorded of an
 * interface value that lies in them (iron_lent_copy_guard) ends, since the
 * operation goes on with the copy it was given and nobody can change that
 * value any more (#2577). The record of an object declared `nocopy` stays:
 * the assignment that replaces it asks for it (iron_lent_copy_replaced).
 * Called with the pin lock held. */
static bool guard_of_value_in(size_t g, uintptr_t lo, size_t size) {
    return s_guards[g].copy && !s_guards[g].whole && !s_guards[g].place &&
           s_guards[g].at >= lo && s_guards[g].at - lo < size &&
           s_guards[g].size <= size - (s_guards[g].at - lo);
}
static void guards_value_ends(uintptr_t lo, size_t size) {
    for (size_t g = s_nguards; g-- > 0;)
        if (!s_guards[g].out && !s_guards[g].left && guard_of_value_in(g, lo, size)) guard_del(g);
}

/* The tracks that share a byte with the `size` bytes at `lo` are split
 * where those bytes begin and end, so that each lies inside them or
 * outside. With `cut` the ones inside go: the value there was replaced,
 * released or handed out. Called with the pin lock held. */
static void tracks_split(uintptr_t lo, size_t size, bool cut) {
    if (size == 0) return;
    uintptr_t hi = lo + size;
    for (size_t g = 0; g < s_nguards;) {
        if (!s_guards[g].track) { g++; continue; }
        uintptr_t at = s_guards[g].at, end = at + s_guards[g].size * s_guards[g].count;
        if (at >= hi || end <= lo) { g++; continue; }
        if (at >= lo && end <= hi) {
            if (cut) guard_del(g);      /* (another entry is at `g` now) */
            else g++;
            continue;
        }
        __typeof__(*s_guards) rest = s_guards[g];
        if (rest.count > 1) {
            /* One element, and the ones behind it. */
            s_guards[g].count = 1;
            rest.count--;
            rest.first++;
            rest.at += rest.size;
        } else {
            uintptr_t to = at < lo ? lo : hi;       /* where the entry is split */
            s_guards[g].size = to - at;
            rest.off += to - at;
            rest.size -= to - at;
            rest.at = to;
        }
        guard_put(&rest);
        /* (`g` is looked at again, and the rest when its turn comes) */
    }
}

/* ── An element that was handed out by value (#3104) ─────────────────────
 * `pop()`, `remove(i)` and `take()` give the bytes of an element to a new
 * owner, which may store them anywhere: the track of the element ends, and
 * no store says where they lie next. But there is one of each object
 * declared `nocopy`, and whoever changes one where it is kept asks first
 * whether a call reads a copy of it (iron_lent_copy_holds). So the bytes of
 * each such object in the element are kept here as they were when they
 * left, and the question is answered by comparing: an object with the same
 * value is the one that left, wherever it is. The first change of it is
 * asked while it still has that value, and marks the entry (`changed`):
 * from then on an object is taken for it unless a `val` field of a plain
 * type tells them apart. An element the same loop still knows the place
 * of is another one.
 * An entry goes by the key of the loop and the index of the element, by
 * that of the round once the round has begun, and `lent` by that of a call
 * that was lent the variable: only those stop the program. */
static struct {
    const void *key;
    size_t first, off, size, align;
    IronLentSame same;
    const char *type;
    unsigned char *bytes;
    uint64_t loop;
    bool changed, lent;
    bool ends;                  /* releasing it ends the entry (iron_lent_copy_ends_replaced) */
    bool exact;                 /* only an object of the type `type` is meant (record_leaves) */
    uint64_t out;               /* with `exact`: as for an entry of s_guards */
    uintptr_t left;             /* the same */
    uintptr_t changed_at;       /* where it lay when it was changed */
    uintptr_t var;              /* as for a track */
} *s_gone;
static size_t s_ngone, s_gonecap;

/* One more entry, a copy of `e` with bytes of its own. Called with the pin
 * lock held. */
static void gone_put(const __typeof__(*s_gone) *e) {
    __typeof__(*s_gone) entry = *e;         /* (`e` may lie in the table) */
    if (s_ngone == s_gonecap) {
        size_t cap = s_gonecap ? s_gonecap * 2 : 8;
        void *n = realloc(s_gone, cap * sizeof(*s_gone));
        if (!n) { pin_unlock(); iron_oom_abort("lent objects"); }
        s_gone = n;
        s_gonecap = cap;
    }
    unsigned char *bytes = malloc(entry.size);
    if (!bytes) { pin_unlock(); iron_oom_abort("lent objects"); }
    memcpy(bytes, entry.bytes, entry.size);
    entry.bytes = bytes;
    s_gone[s_ngone++] = entry;
    atomic_fetch_add_explicit(&s_guards_shared, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&iron_lent_guard_count, 1, memory_order_relaxed);
}

static void gone_del(size_t i) {
    free(s_gone[i].bytes);
    s_gone[i] = s_gone[--s_ngone];
    atomic_fetch_sub_explicit(&s_guards_shared, 1, memory_order_relaxed);
    atomic_fetch_sub_explicit(&iron_lent_guard_count, 1, memory_order_relaxed);
}

/* One object declared `nocopy` in the element `lent_handed_out` looks at. */
typedef struct { size_t g; uintptr_t lo, hi; size_t first; } LentLeaving;
static void lent_object_leaves(void *leaving, size_t off, size_t size, size_t align, IronLentSame same,
                               const char *type) {
    const LentLeaving *l = leaving;
    const void *key = s_guards[l->g].key;
    if (size == 0) return;
    /* The object lies where the first part of it does that is not another
     * value by now (as in iron_lent_guard_to_round). */
    size_t best = (size_t)-1, best_off = 0;
    uintptr_t at = 0;
    for (size_t t = 0; t < s_nguards; t++) {
        if (!s_guards[t].track || s_guards[t].key != key || l->first < s_guards[t].first ||
            l->first - s_guards[t].first >= s_guards[t].count)
            continue;
        size_t a = s_guards[t].off, b = a + s_guards[t].size;
        if (a >= off + size || b <= off || (best != (size_t)-1 && a > best_off)) continue;
        best = t;
        best_off = a;
        at = s_guards[t].at + (l->first - s_guards[t].first) * s_guards[t].size + off - a;
    }
    /* (only a part of the object leaves: the object stays) */
    if (best == (size_t)-1 || at < l->lo || at > l->hi || size > l->hi - at) return;
    __typeof__(*s_gone) e;
    memset(&e, 0, sizeof e);
    e.key = key;
    e.first = l->first;
    e.off = off;
    e.size = size;
    e.align = align;
    e.same = same;
    e.type = type;
    e.bytes = (unsigned char *)at;
    e.loop = s_guards[best].loop;
    e.var = s_guards[best].var;
    gone_put(&e);
}

/* The `size` bytes at `lo` are about to be handed out by value: what the
 * tracks in them stand for is noted by its bytes. Called with the pin lock
 * held, before the tracks are cut. */
static void lent_handed_out(uintptr_t lo, size_t size) {
    uintptr_t hi = lo + size;
    tracks_split(lo, size, false);
    for (size_t g = 0; g < s_nguards; g++) {
        if (!s_guards[g].track || !s_guards[g].parts || s_guards[g].at < lo || s_guards[g].at >= hi) continue;
        for (size_t k = 0; k < s_guards[g].count; k++) {
            /* Each element once, by the first of its entries in there; the
             * walk is given the element with nothing where it has lost a
             * part. */
            size_t first = s_guards[g].first + k, whole = s_guards[g].whole_size;
            bool again = false;
            for (size_t t = 0; t < g && !again; t++)
                again = s_guards[t].track && s_guards[t].key == s_guards[g].key && s_guards[t].at >= lo &&
                        s_guards[t].at < hi && first >= s_guards[t].first &&
                        first - s_guards[t].first < s_guards[t].count;
            if (again) continue;
            unsigned char *el = calloc(1, whole);
            if (!el) { pin_unlock(); iron_oom_abort("lent objects"); }
            for (size_t t = g; t < s_nguards; t++)
                if (s_guards[t].track && s_guards[t].key == s_guards[g].key && s_guards[t].at >= lo &&
                    s_guards[t].at < hi && first >= s_guards[t].first &&
                    first - s_guards[t].first < s_guards[t].count &&
                    s_guards[t].off + s_guards[t].size <= whole)
                    memcpy(el + s_guards[t].off,
                           (const void *)(s_guards[t].at + (first - s_guards[t].first) * s_guards[t].size),
                           s_guards[t].size);
            LentLeaving l = { g, lo, hi, first };
            s_guards[g].parts(el, lent_object_leaves, &l);
            free(el);
        }
    }
}

static bool key_armed(const void *key);

static bool all_zero(const unsigned char *p, size_t size) {
    while (size && !*p) { p++; size--; }
    return size == 0;
}

/* The object of `size` bytes at `place` is about to be changed: is it one
 * that left its element and that a call reads a copy of? One that no call
 * reads yet is marked. With `ends` the object is about to be replaced by
 * another one instead (iron_lent_ends_object): nothing is marked, only an object
 * of the type named `ends` counts (by its name: a library and the program
 * may each have a comparison of their own for it), and with `unset` the place may hold
 * no object, only zeroes. Called with the pin lock held. */
static bool gone_changes(const void *place, size_t size, const char *type, const char *ends, bool unset) {
    for (int pass = 0; pass < (ends ? 1 : 2); pass++)
        for (size_t i = 0; i < s_ngone; i++) {
            if (s_gone[i].size != size || (uintptr_t)place % s_gone[i].align) continue;
            if (ends && strcmp(s_gone[i].type, ends) != 0) continue;
            if (type && s_gone[i].exact && strcmp(s_gone[i].type, type) != 0) continue;
            bool same = s_gone[i].same(s_gone[i].bytes, place, false) != 0;
            if (!same && unset && all_zero(place, size)) continue;
            if (!same && !(s_gone[i].changed && s_gone[i].same(s_gone[i].bytes, place, true))) continue;
            bool other = false;
            /* An element that left with this one, and was not changed. This
             * one may have been given the same value since: it is told by
             * the place it was changed at, and where the value owns nothing
             * by nothing. */
            for (size_t k = 0; k < s_ngone && !same && !other && (uintptr_t)place != s_gone[i].changed_at; k++)
                other = s_gone[k].loop == s_gone[i].loop && !s_gone[k].changed && s_gone[k].size == size &&
                        (s_gone[k].first != s_gone[i].first || s_gone[k].off != s_gone[i].off) &&
                        s_gone[k].same == s_gone[i].same &&
                        s_gone[k].same(s_gone[k].bytes, place, false) == IRON_LENT_SAME_OWNS;
            for (size_t g = 0; g < s_nguards && !other; g++)
                other = s_guards[g].track && s_guards[g].loop == s_gone[i].loop &&
                        (uintptr_t)place - s_guards[g].at < s_guards[g].size * s_guards[g].count;
            if (other) continue;
            /* (a call that was lent the loop's copy in the object's own type
             * goes on when it is replaced: its record ends, below) */
            if (pass == 0 && s_gone[i].lent && !(ends && s_gone[i].ends) && key_armed(s_gone[i].key)) return true;
            if (pass == 1 && same) {
                s_gone[i].changed = true;
                s_gone[i].changed_at = (uintptr_t)place;
            }
        }
    return false;
}

/* The `size` bytes at `lo` are about to be released, or replaced: does an
 * object lie in them that left its element and that a call reads a copy of?
 * One that no call reads ends. Only an object that owns memory is found
 * this way: the type of what lies there is not known, and the value of a
 * few numbers can be anything's. Called with the pin lock held. */
static bool gone_released(uintptr_t lo, size_t size) {
    bool hit = false;
    for (size_t i = 0; i < s_ngone;) {
        bool found = false;
        size_t step = s_gone[i].align, n = s_gone[i].size;
        for (uintptr_t at = (lo + step - 1) / step * step; !found && at - lo <= size && size - (at - lo) >= n; at += step)
            found = s_gone[i].same(s_gone[i].bytes, (const void *)at, false) == IRON_LENT_SAME_OWNS;
        bool stops = s_gone[i].lent && !s_gone[i].ends;
        if (found && stops) hit = hit || key_armed(s_gone[i].key);
        if (found && !stops) { gone_del(i); continue; }
        i++;
    }
    return hit;
}

/* What ends with a value that is about to be replaced: the blocks that are
 * still to be walked, the last one first, and the counted blocks some share
 * of which ends with the value (iron_lent_ends_last). */
typedef struct { const void *at; int64_t count; size_t stride; IronLentEndsFn ends; } LentEndsBlock;
typedef struct { const void *block; uint64_t ended; } LentEndsShares;
struct IronLentEnds {
    bool unset, hit;
    LentEndsBlock *blocks;
    size_t count, cap;
    LentEndsShares *seen;           /* a hash table */
    size_t nseen, seencap;
};

/* An object declared `nocopy` that ends with the value an assignment is
 * about to replace (`<T>_lent_ends`): unlike a release, it knows what
 * lies there, so an object that owns nothing is found, and so is one that
 * was changed since it left (#3233). One that owns memory and that no call
 * reads ends here, as in gone_released. */
void iron_lent_ends_object(IronLentEnds *to, const void *object, size_t size, IronLentSame same,
                           const char *type) {
    if (to->hit || size == 0) return;
    pin_lock();
    to->hit = gone_changes(object, size, NULL, type, to->unset);
    for (size_t i = s_ngone; !to->hit && i-- > 0;)
        if ((!s_gone[i].lent || s_gone[i].ends) && !s_gone[i].changed && s_gone[i].size == size &&
            strcmp(s_gone[i].type, type) == 0 && same(s_gone[i].bytes, object, false) == IRON_LENT_SAME_OWNS)
            gone_del(i);
    pin_unlock();
}

void iron_lent_ends_behind(IronLentEnds *to, const void *at, int64_t count, size_t stride,
                           IronLentEndsFn ends) {
    if (to->hit || !at || count <= 0) return;
    if (to->count == to->cap) {
        size_t cap = to->cap ? to->cap * 2 : 16;
        void *n = realloc(to->blocks, cap * sizeof(*to->blocks));
        if (!n) iron_oom_abort("lent objects");
        to->blocks = n;
        to->cap = cap;
    }
    to->blocks[to->count++] = (LentEndsBlock){ at, count, stride, ends };
}

/* Most blocks have one share, which needs no table. */
bool iron_lent_ends_last(IronLentEnds *to, const void *block, uint64_t shares) {
    if (to->hit || !block) return false;
    if (shares <= 1) return true;
    if ((to->nseen + 1) * 2 > to->seencap) {
        size_t cap = to->seencap ? to->seencap * 2 : 16;
        LentEndsShares *n = calloc(cap, sizeof(*n));
        if (!n) iron_oom_abort("lent objects");
        for (size_t i = 0; i < to->seencap; i++) {
            if (!to->seen[i].block) continue;
            size_t at = (size_t)iron_hash_u64((uintptr_t)to->seen[i].block) & (cap - 1);
            while (n[at].block) at = (at + 1) & (cap - 1);
            n[at] = to->seen[i];
        }
        free(to->seen);
        to->seen = n;
        to->seencap = cap;
    }
    size_t at = (size_t)iron_hash_u64((uintptr_t)block) & (to->seencap - 1);
    while (to->seen[at].block && to->seen[at].block != block) at = (at + 1) & (to->seencap - 1);
    if (!to->seen[at].block) {
        to->seen[at].block = block;
        to->nseen++;
    }
    return ++to->seen[at].ended == shares;
}

bool iron_lent_gone_replaced(const void *place, IronLentEndsFn ends, bool unset) {
    if (!place) return false;
    pin_lock();
    bool any = s_ngone != 0;
    pin_unlock();
    if (!any) return false;
    IronLentEnds to;
    memset(&to, 0, sizeof to);
    to.unset = unset;
    ends(place, &to);
    to.unset = false;               /* (what lies behind a variable was set) */
    while (to.count && !to.hit) {
        LentEndsBlock *b = &to.blocks[to.count - 1];
        const void *at = b->at;
        IronLentEndsFn fn = b->ends;
        b->at = (const char *)b->at + b->stride;
        if (--b->count == 0) to.count--;
        fn(at, &to);                /* (`b` may have moved) */
    }
    free(to.blocks);
    free(to.seen);
    return to.hit;
}

int iron_lent_same_string(const Iron_String *a, const Iron_String *b) {
    if ((a->heap.flags & 1) != (b->heap.flags & 1)) return 0;
    if (a->heap.flags & 1) return a->heap.data == b->heap.data ? IRON_LENT_SAME_OWNS : 0;
    return a->sso.len == b->sso.len && a->sso.len <= IRON_STRING_SSO_MAX &&
           memcmp(a->sso.data, b->sso.data, a->sso.len) == 0;
}

/* The `home` of a track in a block nothing names: a view is an address and
 * a length, and what it was made of is not known where it is read (#3105).
 * It ends with the block all the same: what gives a block back or empties
 * a list says which bytes those are (iron_lent_bytes_gone). */
#define VIEW_HOME ((uintptr_t)1)

/* The `size` bytes at `lo` hold nothing any more. Is one of them read by an
 * operation that was lent an element found through a view? If not, what
 * goes by them ends. Called with the pin lock held. */
static bool guards_bytes_gone(uintptr_t lo, size_t size, bool stops) {
    for (size_t g = s_nguards; g-- > 0;) {
        if (s_guards[g].home != VIEW_HOME || s_guards[g].track || s_guards[g].at - lo >= size) continue;
        if (stops) return true;
        guard_del(g);
    }
    guards_value_ends(lo, size);
    tracks_split(lo, size, true);
    return false;
}

/* The block at `home` ends or loses what is in it (a list that is cleared
 * or freed, the last handle of an object released): what goes by the
 * address of something in it ends. Called with the pin lock held. */
static void guards_home_ends(const void *home) {
    for (size_t g = s_nguards; home && g-- > 0;)
        if (s_guards[g].home == (uintptr_t)home) guard_del(g);
}

/* The block at `from` is at `to` now (a list that grew). Called with the
 * pin lock held. */
static void guards_home_moved(const void *from, const void *to) {
    for (size_t g = 0; g < s_nguards; g++)
        if (s_guards[g].home == (uintptr_t)from) s_guards[g].home = (uintptr_t)to;
}

/* Does an operation read a copy of something in the block at `home`, which
 * it was lent through the variable of a loop (iron_lent_guard_to_round)?
 * Called with the pin lock held. */
static bool guards_lent_from(const void *home) {
    for (size_t g = 0; g < s_nguards; g++)
        if (s_guards[g].home == (uintptr_t)home && !s_guards[g].track) return true;
    return false;
}

/* Is the guard at `g` in force? Called with the pin lock held. */
static bool key_armed(const void *key) {
    for (size_t i = s_nholds; i-- > 0;)
        if (s_holds[i].key == key) return !s_holds[i].parked;
    return true;
}
static bool guard_armed(size_t g) {
    return key_armed(s_guards[g].key) && (!s_guards[g].held || key_armed(s_guards[g].held));
}

/* Are the `size` bytes at `lo` a part of the bytes of a guard in force?
 * For the guard of a place (an interface value where it lies): they share
 * a byte with them without holding all of them. Bytes that hold the whole
 * of the value are a place it lies in, and what is released there goes by
 * the hold of the value (it is parked). For the guard of an object a list
 * keeps (`whole`): they share a byte with them. The object can be all of
 * its only field, and nothing releases it as a whole while its hold is
 * armed (an assignment of the element parks it, the pin of the list stops
 * the rest). The guard of a round (`round`, #2382) is on the element a
 * `for` variable is the bytes of, and counts only for a release that runs
 * a `drop` block (`drops`): the round keeps the locks and the objects
 * without one in the element by what they own. Called with the pin lock
 * held. */
#ifndef IRON_TASKS_VIRTUAL
static _Thread_local bool s_guard_hit_round;
#endif

/* Are the `size` bytes at `lo` no concern of the guard at `g`, because
 * its own round holds them by their place? Its holds are those whose keys
 * lie in the slot of its keep. Two cases. The round has parked the value
 * of a place the bytes lie in: what is there now is another value, which
 * the round did not read when it started. Or (`parks`) an enum or an
 * interface value is released at the very place of a hold that has parked
 * nothing yet: it is about to be parked for the round. Called with the pin
 * lock held. */
static bool guard_round_holds(size_t g, uintptr_t lo, size_t size, bool parks) {
    if (!s_guards[g].slot_size) return false;
    for (size_t i = 0; i < s_nholds; i++) {
        if (!s_holds[i].round || (uintptr_t)s_holds[i].key - s_guards[g].slot >= s_guards[g].slot_size)
            continue;
        if (s_holds[i].parked) {
            uintptr_t next = s_holds[i].next;
            if (next && lo >= next && lo - next < s_holds[i].psize &&
                size <= s_holds[i].psize - (lo - next))
                return true;
        } else if (parks && (uintptr_t)s_holds[i].place == lo) {
            return true;
        }
    }
    return false;
}
/* Values that left their place to be released elsewhere (IRON_REPLACED)
 * while a guard was in force: the `size` bytes at `at` lay at `from`. */
#ifndef IRON_TASKS_VIRTUAL
_Thread_local size_t iron_lent_left_count;
static _Thread_local struct { uintptr_t at, from; size_t size; const void *slot; uint64_t handed; } *s_left;
static _Thread_local size_t s_leftcap;
#endif

/* The value waiting at `lo`, or -1. */
static ptrdiff_t left_at(uintptr_t lo) {
    for (size_t i = iron_lent_left_count; i-- > 0;)
        if (lo >= s_left[i].at && lo - s_left[i].at < s_left[i].size) return (ptrdiff_t)i;
    return -1;
}

/* One object in recorded bytes that are handed out (iron_lent_copy_guard_in,
 * #4254): from here on the call reads a copy of an object that is known by
 * its value, and its first change stops the program. Replacing it does not:
 * the record of an interface value ends with the value. */
typedef struct { const void *key; uintptr_t value; } RecordLeaving;
static void record_leaves(void *leaving, size_t off, size_t size, size_t align, IronLentSame same,
                          const char *type) {
    const RecordLeaving *l = leaving;
    if (size == 0) return;
    __typeof__(*s_gone) e;
    memset(&e, 0, sizeof e);
    e.key = l->key;
    e.off = off;
    e.size = size;
    e.align = align;
    e.same = same;
    e.type = type;
    e.bytes = (unsigned char *)(l->value + off);
    e.loop = s_track_loops;
    e.lent = e.ends = e.exact = true;
    e.out = s_guard_out;
    gone_put(&e);
}

/* The value in the `size` bytes at `lo` is handed out by value instead. (Out
 * of one that waits to be released: iron_lent_left_end.) */
static void guards_value_out(uintptr_t lo, size_t size) {
    s_guard_out = ++s_guard_outs;
    for (size_t g = s_nguards; g-- > 0;) {
        if (!s_guards[g].parts || !guard_of_value_in(g, lo, size)) continue;
        RecordLeaving l = { s_guards[g].key, s_guards[g].at - s_guards[g].off };
        IronLentParts parts = s_guards[g].parts;
        s_track_loops++;
        guard_del(g);
        parts((const void *)l.value, record_leaves, &l);
    }
    for (size_t g = 0; g < s_nguards; g++)
        if (!s_guards[g].out && !s_guards[g].left && guard_of_value_in(g, lo, size))
            s_guards[g].out = s_guard_out;
}

/* Do the `size` bytes at `lo` share a byte with the guard at `g`, as
 * described above? For a value that waits, also where it lay: there the
 * guards on more than it are left (the others moved with it; one that lies
 * in the place now is on the value that took it). */
static bool guard_touches(size_t g, uintptr_t lo, size_t size) {
    uintptr_t at = s_guards[g].at;
    /* (the block of such an object runs only when all of it is released;
     * one that waits elsewhere took its entry along) */
    if (s_guards[g].own)
        return at >= lo && s_guards[g].size <= size && at - lo <= size - s_guards[g].size;
    size_t    len = s_guards[g].size * s_guards[g].count;
    if ((at - lo < size || lo - at < len) &&
        (s_guards[g].whole || at < lo || s_guards[g].size > size - (at - lo)))
        return true;
    ptrdiff_t i = left_at(lo);
    for (size_t n = iron_lent_left_count; i >= 0 && n-- > 0; i = left_at(lo)) {
        uintptr_t from = s_left[i].from;
        lo = from + (lo - s_left[i].at);
        if (at >= from && at - from < s_left[i].size && len <= s_left[i].size - (at - from)) continue;
        if ((at - lo < size || lo - at < len) &&
            (s_guards[g].whole || at < lo || s_guards[g].size > size - (at - lo)))
            return true;
    }
    return false;
}

/* Had the round of the guard at `g` parked the value of the place that the
 * value waiting at `lo` left (guard_round_holds, its first case)? */
static bool guard_round_parked_left(size_t g, uintptr_t lo, size_t size) {
    ptrdiff_t i = left_at(lo);
    for (size_t n = iron_lent_left_count; i >= 0 && n-- > 0; i = left_at(lo)) {
        lo = s_left[i].from + (lo - s_left[i].at);
        if (guard_round_holds(g, lo, size, false)) return true;
    }
    return false;
}

static void guards_single(uintptr_t lo, size_t size);
static void rounds_settle(uintptr_t lo, size_t size);
static bool guards_hit(uintptr_t lo, size_t size, bool drops, bool round_only, bool parks,
                       bool held_parts) {
    bool ends = false, hit = false;
    if (drops) rounds_settle(lo, size);
    /* The guards below that end go one element at a time: a guard of the
     * elements a loop has not finished reading (iron_lent_guard_span) that
     * shares a byte with the release becomes one entry for each. */
    if (held_parts) guards_single(lo, size);
    for (size_t g = 0; g < s_nguards; g++) {
        uintptr_t at = s_guards[g].at;
        if (s_guards[g].copy || s_guards[g].track || s_guards[g].hollow) continue;
        if (s_guards[g].round ? !drops : round_only) continue;
        /* An enum or an interface value is released (`parks`), which is
         * all of the object of this guard: its only field, and the block of
         * the object does not run. */
        if (parks && s_guards[g].own && at == lo && s_guards[g].size == size) continue;
        /* What is released is an enum or an interface value, which is
         * parked for every hold of its place (`parks`). Where the round of
         * this guard holds the place, the value waits for the end of that
         * round, or is no longer the one the round read (it was parked
         * before, and the place has another value): no `drop` block of
         * what the round reads runs under it, and its guard does not
         * count. The hold of another round does not speak for this one:
         * it may end first. */
        if (s_guards[g].round &&
            (guard_round_holds(g, lo, size, parks) || guard_round_parked_left(g, lo, size))) continue;
        /* What is released has its objects with a `drop` block only in
         * enums and interface values (`held_parts`), and the round of
         * this guard holds the places of all of those in its element
         * (it was made with the slot of such a keep): each is parked for
         * the round when its turn comes. A guard that lies in the bytes
         * released has nothing left to guard, and would follow them to
         * the copy they are released from: it ends here. */
        if (held_parts && s_guards[g].round && s_guards[g].slot_size) {
            if (at >= lo && at - lo < size && s_guards[g].size <= size - (at - lo)) ends = true;
            continue;
        }
        if (!guard_touches(g, lo, size)) continue;
        if (guard_armed(g)) {
            /* for the panic of the check that asked (this thread): where
             * an operation that was lent the value and a round both guard
             * the bytes, the operation, which is the one running, is named */
            if (!s_guards[g].round) { s_guard_hit_round = false; return true; }
            hit = true;
        }
    }
    if (hit) { s_guard_hit_round = true; return true; }
    /* Nothing stops the release: the guards that lie in it end. */
    for (size_t g = s_nguards; ends && g-- > 0;) {
        uintptr_t at = s_guards[g].at;
        if (!s_guards[g].round || !s_guards[g].slot_size || at < lo || at - lo >= size ||
            s_guards[g].size > size - (at - lo) || guard_round_holds(g, lo, size, parks))
            continue;
        guard_del(g);
    }
    return false;
}

bool iron_lent_guard_hit_round(void) { return s_guard_hit_round; }

/* One object with a `drop` block the walk `live` found in an element, or
 * the bytes that stand for one kept elsewhere. `to` is the entry to copy. */
static void guard_live_part(void *to, const void *at, size_t size, bool own) {
    if (size == 0) return;
    __typeof__(*s_guards) e = *(const __typeof__(*s_guards) *)to;
    e.at = (uintptr_t)at;
    e.size = size;
    e.count = 1;
    e.live = NULL;
    e.part = true;
    e.own = own;
    guard_put(&e);
}

/* The `size` bytes at `lo` are about to change, or to be asked about: a
 * guard of a loop over an array that was not walked yet is, for the
 * elements that share a byte with them. What is in an element at that
 * moment is what the loop's copy of it holds, since every release of an
 * object with a `drop` block and every move comes here first. Called with
 * the pin lock held. */
static void rounds_settle(uintptr_t lo, size_t size) {
    if (s_nlive == 0 || size == 0) return;
    for (size_t g = 0; g < s_nguards;) {
        __typeof__(*s_guards) e = s_guards[g];
        uintptr_t at = e.at;
        if (!e.live || (at - lo >= size && lo - at >= e.size * e.count)) { g++; continue; }
        size_t from = lo > at ? (lo - at) / e.size : 0;
        size_t to = (lo + size - at - 1) / e.size + 1;
        if (to > e.count) to = e.count;
        __typeof__(*s_guards) rest = e;
        rest.count = from;
        if (rest.count) guard_put(&rest);
        rest.count = e.count - to;
        rest.first = e.first + to;
        rest.at = at + to * e.size;
        if (rest.count) guard_put(&rest);
        for (size_t k = from; k < to; k++) {
            __typeof__(*s_guards) one = e;
            one.first = e.first + k;
            e.live((const void *)(at + k * e.size), guard_live_part, &one);
        }
        guard_del(g);                   /* (another entry is at `g` now) */
    }
}

void iron_lent_round_settle(const void *place, size_t size) {
    pin_lock();
    rounds_settle((uintptr_t)place, size);
    pin_unlock();
}

static void guard_add_kind(const void *key, const void *addr, size_t size, bool whole, bool copy,
                           bool place, bool round, const void *slot, size_t slot_size) {
    if (!addr || size == 0) return;
    __typeof__(*s_guards) e;
    memset(&e, 0, sizeof e);
    e.key = key;
    e.at = (uintptr_t)addr;
    e.size = size;
    e.whole = whole;
    e.copy = copy;
    e.place = place;
    e.round = round;
    e.slot = (uintptr_t)slot;
    e.slot_size = slot ? slot_size : 0;
    e.count = 1;
    pin_lock();
    guard_put(&e);
    pin_unlock();
}

static void guard_add(const void *key, const void *addr, size_t size, bool whole, bool copy,
                      bool round, const void *slot, size_t slot_size) {
    guard_add_kind(key, addr, size, whole, copy, false, round, slot, slot_size);
}

/* A guard of a round for `count` elements of `size` bytes at `at`, the
 * first of which has the index 0 (iron_lent_guard_span), with the slot of
 * the keep whose holds speak for it (`slot`, `slot_size`, else NULL and
 * 0). With a `live` it counts for the objects with a `drop` block that are
 * in the elements (rounds_settle), else for all of their bytes. */
static __typeof__(*s_guards) guard_of_round(const void *key, const void *at, size_t size, size_t count,
                                            const void *slot, size_t slot_size, IronLentLive live) {
    __typeof__(*s_guards) e;
    memset(&e, 0, sizeof e);
    e.key = key;
    e.at = (uintptr_t)at;
    e.size = size;
    e.whole = true;
    e.round = true;
    e.count = count;
    e.slot = (uintptr_t)slot;
    e.slot_size = slot ? slot_size : 0;
    e.live = live;
    return e;
}

/* The elements a loop over an array of fixed size or a bounded vector has
 * not finished reading (#2398): the `count` elements of `size` bytes at
 * `addr`, as one guard of a round each, under the one key `span`. */
void iron_lent_guard_span(const void *span, const void *addr, size_t size, size_t count) {
    iron_lent_guard_span_held(span, addr, size, count, NULL, 0);
}

/* The same for a loop that also holds the places of the interface values
 * and the enums in its elements (LOOP_COPY_HOLDS, keyed by the same parts
 * in the loop's copy, the `slot_size` bytes at `slot`): what such a hold
 * parks, or is about to park, is no concern of the guard, as for the
 * guard of a round that holds its element (iron_lent_guard_round_held). */
void iron_lent_guard_span_held(const void *span, const void *addr, size_t size, size_t count,
                               const void *slot, size_t slot_size) {
    iron_lent_guard_span_live(span, addr, size, count, slot, slot_size, NULL);
}

void iron_lent_guard_span_live(const void *span, const void *addr, size_t size, size_t count,
                               const void *slot, size_t slot_size, IronLentLive live) {
    if (!addr || size == 0 || count == 0) return;
    __typeof__(*s_guards) e = guard_of_round(span, addr, size, count, slot, slot_size, live);
    pin_lock();
    guard_put(&e);
    pin_unlock();
}

/* The round of a loop over a list or a view reads the element at `addr`:
 * only the objects with a `drop` block that are in it now are guarded
 * (#2659). The element is walked at once, since the list may give its
 * memory back under a loop over a view. */
void iron_lent_guard_round_live(const void *key, const void *addr, size_t size,
                                const void *slot, size_t slot_size, IronLentLive live) {
    if (!addr || size == 0) return;
    __typeof__(*s_guards) e = guard_of_round(key, addr, size, 1, slot, slot_size, NULL);
    pin_lock();
    live(addr, guard_live_part, &e);
    pin_unlock();
}

void iron_lent_guard_round_own(const void *key, const void *addr, size_t size,
                               const void *slot, size_t slot_size) {
    if (!addr || size == 0) return;
    __typeof__(*s_guards) e = guard_of_round(key, addr, size, 1, slot, slot_size, NULL);
    pin_lock();
    guard_live_part(&e, addr, size, true);
    pin_unlock();
}

/* The element with the index `index` leaves the guard `span`: the round
 * that reads it has started. With a `key` it is guarded under that key
 * from here on (the round's own guard, which ends when the round is done
 * with its variable); without one it is guarded no longer. */
void iron_lent_guard_span_next(const void *span, size_t index, const void *key) {
    pin_lock();
    for (size_t g = 0; g < s_nguards;) {
        if (s_guards[g].key != span || s_guards[g].track || index < s_guards[g].first ||
            index - s_guards[g].first >= s_guards[g].count) {
            g++;
            continue;
        }
        __typeof__(*s_guards) one = s_guards[g], after = one;
        size_t off = index - one.first;
        after.first = index + 1;
        after.count = one.count - off - 1;
        after.at += (off + 1) * one.size;
        one.at += off * one.size;
        one.first = 0;
        one.count = 1;
        one.key = key;
        if (off) s_guards[g].count = off;
        else guard_del(g);              /* (another entry is at `g` now) */
        if (after.count) guard_put(&after);
        if (key && one.live) one.live((const void *)one.at, guard_live_part, &one);
        else if (key) guard_put(&one);
        if (!one.part) break;           /* (the parts of an element are several) */
    }
    pin_unlock();
}

/* Before values in the `size` bytes at `lo` move: a guard of several
 * elements that shares a byte with them becomes one entry for each
 * element, which the moves then follow one by one. Called with the pin
 * lock held. */
static void guards_single(uintptr_t lo, size_t size) {
    for (size_t g = 0; g < s_nguards; g++) {
        if (s_guards[g].count < 2 || s_guards[g].track) continue;
        __typeof__(*s_guards) one = s_guards[g];
        if (one.at - lo >= size && lo - one.at >= one.size * one.count) continue;
        size_t count = one.count;
        s_guards[g].count = one.count = 1;
        for (size_t k = 1; k < count; k++) {
            one.at += one.size;
            one.first++;
            guard_put(&one);
        }
    }
}

void iron_lent_guard(const void *key, const void *addr, size_t size) {
    guard_add(key, addr, size, false, false, false, NULL, 0);
}

void iron_lent_guard_object(const void *key, const void *addr, size_t size) {
    if (!addr || size == 0 || guard_shelf_add(key, addr, size)) return;
    guard_add(key, addr, size, true, false, false, NULL, 0);
}

void iron_lent_guard_cell(const void *key, const void *addr, size_t size, int how,
                          const void *owner) {
    iron_lent_guard_cell_live(key, addr, size, how, owner, NULL);
}

void iron_lent_guard_cell_live(const void *key, const void *addr, size_t size, int how,
                               const void *owner, IronLentLive live) {
    if (how == IRON_LENT_CELL_NONE || !addr || size == 0) return;
    if (how == IRON_LENT_CELL_OPERATION || how == IRON_LENT_CELL_SUBJECT) {
        guard_add(key, addr, size, true, false, false, NULL, 0);
        return;
    }
    __typeof__(*s_guards) e = guard_of_round(key, addr, size, 1, NULL, 0, NULL);
    if (how == IRON_LENT_CELL_LOOP) e.owner = (uintptr_t)owner;
    pin_lock();
    if (live) live(addr, guard_live_part, &e);
    e.hollow = live != NULL;
    if (!e.hollow || e.owner) guard_put(&e);
    pin_unlock();
}

/* The round that reads an element of a loop over an array of fixed size
 * or a bounded vector has started (#2891, beside iron_lent_guard_span_next):
 * the guards of the cells the loop copied for the interface values in the
 * `size` bytes at `lo`, the element in the loop's copy, are handed to
 * `key`, the guard of the round, which ends when the round is done with
 * its variable; without a `key` they end here. A cell that was copied may
 * hold an interface value whose cell was copied in turn: the copy of the
 * cell is the key of its guard, and is gone through the same way. The
 * records the holds of the parts of that element wrote under their keys,
 * which lie in those bytes, go with them. Called with the pin lock held. */
static void guard_cells_next(uintptr_t lo, size_t size, const void *key, int depth) {
    for (size_t g = 0; g < s_nguards; g++) {
        bool owned = s_guards[g].owner && s_guards[g].owner - lo < size;
        /* What the hold of a part of the element recorded under its key,
         * which lies in the loop's copy: the bytes and the cells of an
         * object declared `nocopy` that is read where it is (#2391). */
        bool keyed = !owned && depth == 0 && (uintptr_t)s_guards[g].key - lo < size;
        if (!owned && !keyed) continue;
        uintptr_t copy = (uintptr_t)s_guards[g].key;
        size_t    copy_size = s_guards[g].size;
        if (key) {
            if (keyed && !s_guards[g].held) s_guards[g].held = s_guards[g].key;
            s_guards[g].key = key;
            s_guards[g].owner = 0;
        } else {
            guard_del(g);
        }
        if (owned && depth < 24) guard_cells_next(copy, copy_size, key, depth + 1);
        /* the table changed under the scan: from the start again (every
         * pass takes one owner out) */
        g = (size_t)-1;
    }
}

void iron_lent_guard_cells_next(const void *element, size_t size, const void *key) {
    if (!element || size == 0) return;
    pin_lock();
    guard_cells_next((uintptr_t)element, size, key, 0);
    pin_unlock();
}

/* The `count` elements of `size` bytes at `lo` are about to be read by a
 * loop. Where they lie in the variable of a loop that has said what it
 * stands for (iron_lent_track_var), they are where
 * the element of that loop is, or what is left of it: `key` follows them
 * there. False when they lie in no such variable. Called with the pin lock
 * held. */
static bool tracks_through_var(const void *key, uintptr_t lo, size_t size, size_t count,
                               IronLentParts parts, uint64_t loop) {
    bool in_variable = false;
    size_t n = s_nguards;
    for (size_t g = 0; g < n; g++) {
        if (!s_guards[g].track || !s_guards[g].var) continue;
        uintptr_t from = s_guards[g].var + s_guards[g].off, to = from + s_guards[g].size;
        if (from >= lo + size * count || to <= lo) continue;
        in_variable = true;
        for (size_t k = from > lo ? (from - lo) / size : 0; k < count && lo + k * size < to; k++) {
            uintptr_t el = lo + k * size;
            uintptr_t a = from > el ? from : el, b = to < el + size ? to : el + size;
            __typeof__(*s_guards) e = s_guards[g];
            e.key = key;
            e.at += a - from;
            e.off = a - el;
            e.size = b - a;
            e.count = 1;
            e.first = k;
            e.var = 0;
            e.parts = parts;
            e.whole_size = size;
            e.loop = loop;
            guard_put(&e);
        }
    }
    /* What left the element of that loop is no less gone here. */
    n = s_ngone;
    for (size_t i = 0; i < n; i++) {
        uintptr_t at = s_gone[i].var + s_gone[i].off;
        if (!s_gone[i].var || s_gone[i].lent || at < lo || at - lo >= size * count ||
            s_gone[i].size > size - (at - lo) % size)
            continue;
        in_variable = true;
        __typeof__(*s_gone) e = s_gone[i];
        e.key = key;
        e.first = (at - lo) / size;
        e.off = (at - lo) % size;
        e.loop = loop;
        e.var = 0;
        gone_put(&e);
    }
    return in_variable;
}

/* ── Where the elements of a loop over an array are (#3042) ──────────────
 * A loop over an array of fixed size or a bounded vector reads a copy of
 * the array, and the elements may change places in the array meanwhile,
 * be replaced, or leave it. A call that is lent the variable is guarded
 * and recorded on the element, not on the variable, and finds it by these
 * entries: one for the `count` elements of `size` bytes at `addr` under
 * the key of the loop (`span`), which each round takes its element out of
 * (iron_lent_track_next). `home` is the block the array lies in. */
void iron_lent_track_span(const void *span, const void *addr, size_t size, size_t count,
                          const void *home, IronLentParts parts) {
    if (!addr || size == 0 || count == 0) return;
    __typeof__(*s_guards) e;
    memset(&e, 0, sizeof e);
    e.key = span;
    e.at = (uintptr_t)addr;
    e.size = size;
    e.count = count;
    e.track = true;
    e.home = (uintptr_t)home;
    e.parts = parts;
    e.whole_size = size;
    pin_lock();
    e.loop = ++s_track_loops;
    /* (an array in the captured variable of a loop, #3107) */
    if (!tracks_through_var(span, e.at, size, count, parts, e.loop)) guard_put(&e);
    pin_unlock();
}

/* The same for one member, the `size` bytes at `off` of the element, of a
 * row of a list kept in columns, whose block is `home`: the note a round of
 * a loop over such a list takes under its own key (#3106). */
void iron_lent_track_row(const void *key, const void *addr, size_t size, size_t off, size_t whole,
                         const void *home, IronLentParts parts) {
    if (!addr || size == 0) return;
    __typeof__(*s_guards) e;
    memset(&e, 0, sizeof e);
    e.key = key;
    e.at = (uintptr_t)addr;
    e.size = size;
    e.count = 1;
    e.off = off;
    e.track = true;
    e.column = true;
    e.home = (uintptr_t)home;
    e.parts = parts;
    e.whole_size = whole;
    pin_lock();
    /* (the members of one row are of one loop) */
    for (size_t g = s_nguards; g-- > 0 && !e.loop;)
        if (s_guards[g].track && s_guards[g].key == key) e.loop = s_guards[g].loop;
    if (!e.loop) e.loop = ++s_track_loops;
    guard_put(&e);
    pin_unlock();
}

/* The same for an array that lies in the variable at `base` of a loop
 * around this one, whose round is `round`: `addr` is in that variable, and
 * its elements are where the element of the outer loop is. */
void iron_lent_track_part(const void *span, const void *addr, size_t size, size_t count,
                          const void *base, const void *round, IronLentParts parts) {
    if (!addr || !base || size == 0) return;
    size_t in = (size_t)((uintptr_t)addr - (uintptr_t)base);
    pin_lock();
    uint64_t loop = ++s_track_loops;
    size_t n = s_nguards;
    for (size_t g = 0; g < n; g++) {
        if (!s_guards[g].track || s_guards[g].key != round) continue;
        size_t lo = s_guards[g].off, hi = lo + s_guards[g].size;
        for (size_t k = 0; k < count; k++) {
            size_t from = in + k * size, to = from + size;
            size_t a = from > lo ? from : lo, b = to < hi ? to : hi;
            if (a >= b) continue;
            __typeof__(*s_guards) e = s_guards[g];
            e.key = span;
            e.at += a - lo;
            e.off = a - from;
            e.size = b - a;
            e.count = 1;
            e.first = k;
            e.parts = parts;
            e.whole_size = size;
            e.loop = loop;
            guard_put(&e);
        }
    }
    /* What left the element of the outer loop is no less gone here. */
    n = s_ngone;
    for (size_t i = 0; i < n; i++) {
        if (s_gone[i].key != round || s_gone[i].lent || s_gone[i].off < in ||
            s_gone[i].off - in >= size * count)
            continue;
        __typeof__(*s_gone) e = s_gone[i];
        e.key = span;
        e.first = (e.off - in) / size;
        e.off = (e.off - in) % size;
        e.loop = loop;
        gone_put(&e);
    }
    pin_unlock();
}

/* A round of a loop over a view has begun (#3105). The loop reads each
 * element where the view has it, `addr`, so the element is there now, and
 * `key` follows it from here. Where the view is of an array in the variable
 * of a loop around this one (iron_lent_track_var), the element is where
 * the element of that loop is, or what is left of it. */
void iron_lent_track_at(const void *key, const void *addr, size_t size, IronLentParts parts) {
    if (!addr || size == 0) return;
    uintptr_t lo = (uintptr_t)addr;
    pin_lock();
    uint64_t loop = ++s_track_loops;
    if (!tracks_through_var(key, lo, size, 1, parts, loop)) {
        __typeof__(*s_guards) e;
        memset(&e, 0, sizeof e);
        e.key = key;
        e.at = lo;
        e.size = size;
        e.count = 1;
        e.track = true;
        e.home = VIEW_HOME;
        e.parts = parts;
        e.whole_size = size;
        e.loop = loop;
        guard_put(&e);
    }
    pin_unlock();
}

/* A view is made of an array in the variable at `var` of the round `round`,
 * whose element the round follows. */
void iron_lent_track_var(const void *round, const void *var) {
    pin_lock();
    for (size_t g = 0; g < s_nguards; g++)
        if (s_guards[g].track && s_guards[g].key == round) s_guards[g].var = (uintptr_t)var;
    for (size_t i = 0; i < s_ngone; i++)
        if (s_gone[i].key == round && !s_gone[i].lent) s_gone[i].var = (uintptr_t)var;
    pin_unlock();
}

/* The implementor of `size` bytes in the variable of a loop over a list of
 * interface values, at `var`, is a copy of the one at `addr`, in the array of
 * its class (#3107). Its size is kept, whatever is left of it: the interface
 * value has room for a larger one. */
void iron_lent_track_object(const void *round, const void *var, const void *addr, size_t size) {
    if (!var || !addr || size == 0) return;
    __typeof__(*s_guards) e;
    memset(&e, 0, sizeof e);
    e.key = round;
    e.at = (uintptr_t)addr;
    e.size = size;
    e.count = 1;
    e.track = true;
    e.home = VIEW_HOME;
    e.var = (uintptr_t)var;
    e.slot_size = size;
    pin_lock();
    e.loop = ++s_track_loops;
    guard_put(&e);
    pin_unlock();
}

/* The `size` bytes at `from` are about to be given back, or the list in
 * them emptied (#3105, IRON_LENT_BYTES_GONE). */
void iron_lent_bytes_gone(const void *from, size_t size) {
    if (!from || size == 0) return;
    pin_lock();
    bool lent = guards_bytes_gone((uintptr_t)from, size, true);
    pin_unlock();
    if (lent) iron_list_lent_panic();
}

/* The same of a block that goes back to the allocator. */
void iron_lent_block_gone(const void *block) {
    if (block) iron_lent_bytes_gone(block, block_size(block));
}

/* IRON_LENT_OBJECT_GONE. */
void iron_lent_object_gone(const void *object, size_t size) {
    pin_lock();
    (void)guards_bytes_gone((uintptr_t)object, size, false);
    pin_unlock();
}

/* The round of the element that had the index `index` when the loop
 * started has begun: where that element is, or what is left of it, goes to
 * the key of the round, or is forgotten without one. */
void iron_lent_track_next(const void *span, size_t index, const void *key) {
    pin_lock();
    for (size_t g = 0; g < s_nguards;) {
        if (!s_guards[g].track || s_guards[g].key != span || index < s_guards[g].first ||
            index - s_guards[g].first >= s_guards[g].count) {
            g++;
            continue;
        }
        __typeof__(*s_guards) one = s_guards[g], after = one;
        size_t before = index - one.first;
        after.first = index + 1;
        after.count = one.count - before - 1;
        after.at += (before + 1) * one.size;
        one.at += before * one.size;
        one.first = index;
        one.count = 1;
        one.key = key;
        if (before) s_guards[g].count = before;
        else guard_del(g);              /* (another entry is at `g` now) */
        if (after.count) guard_put(&after);
        if (key) guard_put(&one);
    }
    for (size_t i = 0; i < s_ngone;) {
        if (s_gone[i].key != span || s_gone[i].first != index) { i++; continue; }
        if (key) s_gone[i++].key = key;
        else gone_del(i);               /* (another entry is at `i` now) */
    }
    pin_unlock();
}

/* The guards and records of `key` that were taken on the `size` bytes at
 * `var`, the variable of a loop over an array, go to the element the round
 * `round` reads, where it lies now. What lay in a part that was replaced
 * since the loop began is no longer there: a guard of the whole value goes
 * to the parts that are left, and an object or an implementor with a part
 * of its own that was replaced is still the same one where it is. In a row
 * kept in columns each member is recorded where its column has it.
 *
 * Without a `round` the same for an element read through a view (#3105):
 * where that lies in the variable of a loop the view was made of
 * (iron_lent_track_var), the element of that loop is meant. Anywhere else
 * it is where the view has it, and nothing is moved. */
void iron_lent_guard_to_round(const void *key, const void *var, size_t size, const void *round) {
    uintptr_t lo = (uintptr_t)var;
    pin_lock();
    size_t n = s_nguards;
    for (size_t g = 0; g < n; g++) {
        if (s_guards[g].track || s_guards[g].key != key || s_guards[g].at - lo >= size) continue;
        __typeof__(*s_guards) e = s_guards[g];
        uintptr_t from = e.at, to = from + e.size;
        bool one = e.copy && !e.place, found = round != NULL;
        size_t best = (size_t)-1;
        for (size_t t = 0; t < n; t++) {
            if (!s_guards[t].track || (round ? s_guards[t].key != round : !s_guards[t].var)) continue;
            uintptr_t a = (round ? lo : s_guards[t].var) + s_guards[t].off, b = a + s_guards[t].size;
            if (a >= to || b <= from) continue;
            /* (An implementor in a list is parked by the hold of the round
             * when it is replaced: only the record of what the call reads
             * goes to it, #3107.) */
            if (!round && s_guards[t].slot_size && !(e.copy && !e.place)) continue;
            found = true;
            if (one && !s_guards[t].column) {
                if (best == (size_t)-1 || s_guards[t].off < s_guards[best].off) best = t;
                continue;
            }
            __typeof__(*s_guards) part = e;
            uintptr_t x = from > a ? from : a, y = to < b ? to : b;
            part.at = s_guards[t].at + (x - a);
            part.size = y - x;
            part.home = s_guards[t].home;
            part.parts = NULL;      /* (a part of the value has no walk) */
            guard_put(&part);
        }
        if (best != (size_t)-1) {
            e.at = s_guards[best].at + from - (round ? lo : s_guards[best].var) - s_guards[best].off;
            /* (the interface value has room for a larger implementor) */
            size_t whole = round ? 0 : s_guards[best].slot_size, in = whole ? from - s_guards[best].var : 0;
            /* (and there is no interface value around the one in the list:
             * the walk is for one) */
            if (whole) e.parts = NULL;
            if (whole && e.size > whole - in) e.size = whole - in;
            e.home = s_guards[best].home;
            guard_put(&e);
        }
        /* An object that left the element by value is found by its bytes
         * (gone_changes). */
        size_t ngone = s_ngone;
        for (size_t i = 0; e.copy && e.whole && !e.place && i < ngone; i++) {
            if (s_gone[i].lent || (round ? s_gone[i].key != round : !s_gone[i].var)) continue;
            uintptr_t a = (round ? lo : s_gone[i].var) + s_gone[i].off;
            if (a < from || a + s_gone[i].size > to) continue;
            found = true;
            __typeof__(*s_gone) l = s_gone[i];
            l.key = key;
            l.var = 0;
            l.lent = true;
            l.ends = e.ends;
            gone_put(&l);
        }
        /* The entry on the variable goes at the end: it is emptied here,
         * so that the entries before `n` stay where they are. */
        if (found) s_guards[g].size = 0;
    }
    for (size_t g = s_nguards; g-- > 0;)
        if (s_guards[g].size == 0) guard_del(g);
    pin_unlock();
}

bool iron_lent_in_round(const void *place, size_t size) {
    uintptr_t lo = (uintptr_t)place;
    bool in = false;
    if (size == 0) return false;            /* (a view of nothing) */
    pin_lock();
    for (size_t g = 0; g < s_nguards && !in; g++) {
        /* (The variable of a loop over a list of interface values follows
         * what a method changes in the element, iron_round_hold: what is
         * read there where it lies is not as it was.) */
        if (!s_guards[g].track || !s_guards[g].var || s_guards[g].slot_size) continue;
        uintptr_t at = s_guards[g].var + s_guards[g].off;
        in = at < lo + size && lo < at + s_guards[g].size;
    }
    for (size_t i = 0; i < s_ngone && !in; i++) {
        if (s_gone[i].lent || !s_gone[i].var) continue;
        uintptr_t at = s_gone[i].var + s_gone[i].off;
        in = at < lo + size && lo < at + s_gone[i].size;
    }
    pin_unlock();
    return in;
}

/* The same for whatever `key` guards and records in the captured variable
 * of a loop, which is known by its address (#3107). */
void iron_lent_guard_to_element(const void *key) {
    iron_lent_guard_to_round(key, NULL, SIZE_MAX, NULL);
}

/* IRON_LENT_TRACK_LEFT. */
void iron_lent_track_left(const void *from, size_t size) {
    uintptr_t lo = (uintptr_t)from;
    if (!from || size == 0) return;
    pin_lock();
    lent_handed_out(lo, size);
    tracks_split(lo, size, true);
    pin_unlock();
}

/* The object at `home` has been released. */
void iron_lent_home_gone(const void *home) {
    /* (A guard on a shelf has no home.) */
    if (atomic_load_explicit(&s_guards_shared, memory_order_relaxed) == 0) return;
    pin_lock_no_guards();
    guards_home_ends(home);
    pin_unlock();
}

bool iron_lent_gone_changes(const void *object, size_t size) {
    pin_lock();
    bool hit = s_ngone && gone_changes(object, size, NULL, NULL, false);
    pin_unlock();
    return hit;
}

void iron_lent_copy_guard(const void *key, const void *addr, size_t size) {
    guard_add(key, addr, size, false, true, false, NULL, 0);
}

void iron_lent_copy_guard_in(const void *key, const void *addr, size_t size, const void *value,
                             IronLentParts parts) {
    if (!addr || size == 0) return;
    __typeof__(*s_guards) e;
    memset(&e, 0, sizeof e);
    e.key = key;
    e.at = (uintptr_t)addr;
    e.size = size;
    e.count = 1;
    e.copy = true;
    e.off = (uintptr_t)addr - (uintptr_t)value;
    e.parts = parts;
    pin_lock();
    guard_put(&e);
    pin_unlock();
}

void iron_lent_copy_guard_object(const void *key, const void *addr, size_t size) {
    guard_add(key, addr, size, true, true, false, NULL, 0);
}

void iron_lent_copy_guard_place(const void *key, const void *addr, size_t size) {
    guard_add_kind(key, addr, size, false, true, true, false, NULL, 0);
}

void iron_lent_copy_guard_view(const void *key, const void *addr, size_t element, size_t count) {
    if (!addr || element == 0 || count == 0) return;
    __typeof__(*s_guards) e;
    memset(&e, 0, sizeof e);
    e.key = key;
    e.at = (uintptr_t)addr;
    e.size = element * count;
    e.count = 1;
    e.copy = e.place = true;
    e.whole_size = element;
    pin_lock();
    guard_put(&e);
    pin_unlock();
}

/* The records of `key` are of an object declared `nocopy` that a call is
 * lent as the copy a loop has of it (#3106): the loop keeps what the copy
 * owns, so replacing the object where it is recorded stops nothing, and
 * the record ends there. */
void iron_lent_copy_ends_replaced(const void *key) {
    pin_lock();
    for (size_t g = 0; g < s_nguards; g++)
        if (s_guards[g].copy && s_guards[g].key == key) s_guards[g].ends = true;
    pin_unlock();
}

/* Do the `size` bytes at `place`, an array of fixed size or a bounded
 * vector whose elements are about to change places, lie in the bytes of a
 * value an operation reads a copy of (iron_lent_copy_guard_place, in
 * force)? An array that only holds such a value in one of its elements
 * does not: the element moves as a whole and its records follow it. */
bool iron_lent_copy_rearranged(const void *place, size_t size, size_t element) {
    if (!place || size == 0) return false;
    uintptr_t lo = (uintptr_t)place;
    bool hit = false;
    pin_lock();
    for (size_t g = 0; g < s_nguards && !hit; g++) {
        if (!s_guards[g].copy || !s_guards[g].place) continue;
        uintptr_t at = s_guards[g].at;
        if (s_guards[g].whole_size) {       /* (iron_lent_copy_guard_view) */
            if (s_guards[g].whole_size != element || at - lo >= size) continue;
        } else if (lo < at || lo - at >= s_guards[g].size || size > s_guards[g].size - (lo - at)) {
            continue;
        }
        hit = guard_armed(g);
    }
    pin_unlock();
    return hit;
}

/* Do the `size` bytes at `place` hold an object declared `nocopy` that an
 * operation reads a copy of (iron_lent_copy_guard_object, in force)? The
 * value in them is about to be replaced as a whole. */
bool iron_lent_copy_replaced(const void *place, size_t size) {
    if (!place || size == 0) return false;
    uintptr_t lo = (uintptr_t)place;
    bool hit = false;
    pin_lock();
    for (size_t g = 0; g < s_nguards && !hit; g++) {
        if (!s_guards[g].copy || !s_guards[g].whole || s_guards[g].ends) continue;
        uintptr_t at = s_guards[g].at;
        if (at < lo || at - lo >= size || s_guards[g].size > size - (at - lo)) continue;
        hit = guard_armed(g);
    }
    if (!hit) {                                 /* another value is there now */
        tracks_split(lo, size, true);
        for (size_t g = s_nguards; g-- > 0;) {
            uintptr_t at = s_guards[g].at;
            if (s_guards[g].ends && at >= lo && at - lo < size && s_guards[g].size <= size - (at - lo))
                guard_del(g);
        }
    }
    pin_unlock();
    return hit;
}

/* Do the `size` bytes at `place` lie inside bytes an operation reads a
 * copy of (a copy guard in force)? Bytes that only hold such a value, with
 * more around it, do not: an object the value is a field of is changed
 * without the value being changed. */
bool iron_lent_copy_holds(const void *place, size_t size) {
    return iron_lent_copy_holds_of(place, size, NULL);
}
bool iron_lent_copy_holds_of(const void *place, size_t size, const char *type) {
    if (!place || size == 0) return false;
    uintptr_t lo = (uintptr_t)place;
    bool hit = false;
    pin_lock();
    for (size_t g = 0; g < s_nguards && !hit; g++) {
        if (!s_guards[g].copy || s_guards[g].place) continue;
        uintptr_t at = s_guards[g].at;
        if (lo < at || lo - at >= s_guards[g].size || size > s_guards[g].size - (lo - at)) continue;
        hit = guard_armed(g);
    }
    if (!hit && s_ngone) hit = gone_changes(place, size, type, NULL, false);
    pin_unlock();
    return hit;
}

/* ── The bytes a call reads through a copy of their owner (iron_runtime.h,
 * #2876) ─────────────────────────────────────────────────────────────────
 * One entry for each run of bytes, under the key of the keep that
 * recorded it. The entries of a thread are its own. The bounds of all of
 * them are kept for the test written at each store: an address outside
 * them asks nothing more. */
#ifndef IRON_TASKS_VIRTUAL
_Thread_local const void *iron_lent_walk_key;
_Thread_local uint32_t  iron_lent_range_count;
_Thread_local uintptr_t iron_lent_range_lo;
_Thread_local uintptr_t iron_lent_range_span;
#endif
/* The entries of one keep, as other threads are told of them (#3029,
 * #3088): made when a task is started or a message is sent while they are
 * in force, and never changed. Who knows of the group holds a reference, so
 * its address names it. `ended` is set by the thread that recorded the
 * entries when the keep ends; from then on nobody has a use for it. */
typedef struct {
    atomic_uint refs;
    atomic_bool ended;
    const void *owner;                      /* the thread, by the address of a variable of its own */
    uint32_t base;                          /* and s_known.base there */
    uint32_t n;
    struct { uintptr_t lo, hi; } r[];       /* sorted, none meets the next */
} IronLentGroup;
typedef struct {
    const void *key;
    uintptr_t lo;
    size_t size;
    IronLentGroup *group;                   /* NULL until another thread is told */
} IronLentRange;
#define IRON_LENT_RANGES_INLINE 8
#ifdef IRON_TASKS_VIRTUAL
typedef struct {
    IronLentRange first[IRON_LENT_RANGES_INLINE];
    IronLentRange *more;
    uint32_t more_cap;
} RangesTl;
#define RANGES_TL ((RangesTl *)(void *)(iron_tl()->heap.bytes + sizeof(HeapTl)))
#define s_ranges_first    (RANGES_TL->first)
#define s_ranges_more     (RANGES_TL->more)
#define s_ranges_more_cap (RANGES_TL->more_cap)
#else
static _Thread_local IronLentRange s_ranges_first[IRON_LENT_RANGES_INLINE];
static _Thread_local IronLentRange *s_ranges_more;
static _Thread_local uint32_t s_ranges_more_cap;
#endif

static IronLentRange *lent_range_slot(uint32_t i) {
    return i < IRON_LENT_RANGES_INLINE ? &s_ranges_first[i] : &s_ranges_more[i - IRON_LENT_RANGES_INLINE];
}

/* What a thread knows of a group: that its keep started before what the
 * thread does now, and with `written` that a write into it was made in
 * between. `stop`: the thread runs a task its starter always waits for, or
 * a turn of a parallel `for`, and the entries are in force until it is
 * done, so a write stops the program where it is made. Otherwise the task
 * may outlive the call that lent the value, and the write is only noted. */
typedef struct {
    IronLentGroup *g;
    bool written, stop;
} IronLentFact;
/* All a thread knew at one moment, its own entries included, as a task that
 * is started, a message or whoever waits for a task is given it. Nobody
 * changes one; everything given away before the thread learns or lends
 * something new shares the same one. */
typedef struct {
    atomic_uint refs;
    uint32_t n;
    IronLentFact e[];
} IronLentSnap;
/* What the code that runs on this thread was given and has learned since.
 * The entries below `base` are of code that waits for the task this thread
 * runs meanwhile (iron_lent_task_begin): not the task's. */
#ifdef IRON_TASKS_VIRTUAL
typedef struct {
#else
static _Thread_local struct {
#endif
    IronLentFact *facts;
    uint32_t n, cap, base;
    bool news;                              /* something was noted since the start */
    uint64_t self;                          /* iron_lent_self, or 0 */
    IronLentSnap *snap;                     /* of what is known now, once one was made */
    IronLentSnap *seen;                     /* the last one learned from: it adds nothing */
#ifdef IRON_TASKS_VIRTUAL
} LentKnown;
_Static_assert(sizeof(HeapTl) + sizeof(RangesTl) + sizeof(LentKnown) <= sizeof(IronTlHeapTrack), "fits");
#define s_known (*(LentKnown *)(void *)(iron_tl()->heap.bytes + sizeof(HeapTl) + sizeof(RangesTl)))
#else
} s_known;
#endif
/* The bytes between two neighbours where the last write that met none of
 * them went: the next one is likely to go there too. An entry that ends
 * leaves them free; one that comes, and another task, clear this. */
#ifndef IRON_TASKS_VIRTUAL
static _Thread_local uintptr_t s_gap_lo, s_gap_span;
_Thread_local bool iron_lent_task_awaited;
_Thread_local const char *iron_lent_written_by;
#endif

uint64_t iron_lent_self(void) {
    static _Atomic uint64_t last;
    if (s_known.self == 0) s_known.self = atomic_fetch_add_explicit(&last, 1, memory_order_relaxed) + 1;
    return s_known.self;
}

static void lent_group_release(IronLentGroup *g) {
    if (atomic_fetch_sub_explicit(&g->refs, 1, memory_order_acq_rel) == 1) free(g);
}

static bool lent_group_ended(IronLentGroup *g) {
    return atomic_load_explicit(&g->ended, memory_order_relaxed);
}

/* Whether the entries of `g` are this thread's, and of the code that runs
 * on it now. */
static bool lent_group_own(const IronLentGroup *g) {
    return g->owner == &s_known && g->base == s_known.base;
}

static void lent_snap_release(IronLentSnap *snap) {
    if (!snap || atomic_fetch_sub_explicit(&snap->refs, 1, memory_order_acq_rel) != 1) return;
    for (uint32_t i = 0; i < snap->n; i++) lent_group_release(snap->e[i].g);
    free(snap);
}

/* What is known or in force changes: the next one told is given a new
 * snapshot. */
static void lent_snap_drop(void) {
    if (!s_known.snap) return;
    lent_snap_release(s_known.snap);
    s_known.snap = NULL;
}

static IronLentSnap *lent_snap_new(size_t n) {
    IronLentSnap *snap = malloc(sizeof(*snap) + n * sizeof(snap->e[0]));
    if (!snap) iron_oom_abort("iron_heap_track.c:lent_snap_new");
    atomic_init(&snap->refs, 1);
    snap->n = 0;
    return snap;
}

static void lent_snap_add(IronLentSnap *snap, IronLentFact f) {
    atomic_fetch_add_explicit(&f.g->refs, 1, memory_order_relaxed);
    snap->e[snap->n++] = f;
}

static void lent_range_bounds(void) {
    uintptr_t lo = UINTPTR_MAX, hi = 0;
    for (uint32_t i = s_known.base; i < iron_lent_range_count; i++) {
        const IronLentRange *r = lent_range_slot(i);
        if (r->lo < lo) lo = r->lo;
        if (r->lo + r->size > hi) hi = r->lo + r->size;
    }
    for (uint32_t i = 0; i < s_known.n; i++) {
        const IronLentGroup *g = s_known.facts[i].g;
        if (g->r[0].lo < lo) lo = g->r[0].lo;
        if (g->r[g->n - 1].hi > hi) hi = g->r[g->n - 1].hi;
    }
    iron_lent_range_lo = hi > lo ? lo : 0;
    iron_lent_range_span = hi > lo ? hi - lo : 0;
}

/* Forgets the groups whose keep has ended. */
static void lent_facts_prune(void) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < s_known.n; i++) {
        if (lent_group_ended(s_known.facts[i].g)) lent_group_release(s_known.facts[i].g);
        else s_known.facts[n++] = s_known.facts[i];
    }
    if (n == s_known.n) return;
    s_known.n = n;
    lent_snap_drop();
    lent_range_bounds();
}

static void lent_fact_add(IronLentFact f) {
    s_gap_span = 0;
    if (s_known.n == s_known.cap) lent_facts_prune();
    if (s_known.n == s_known.cap) {
        uint32_t cap = s_known.cap ? s_known.cap * 2 : 4;
        IronLentFact *more = realloc(s_known.facts, (size_t)cap * sizeof(*more));
        if (!more) iron_oom_abort("iron_heap_track.c:lent_fact_add");
        s_known.facts = more;
        s_known.cap = cap;
    }
    atomic_fetch_add_explicit(&f.g->refs, 1, memory_order_relaxed);
    s_known.facts[s_known.n++] = f;
}

void iron_lent_range_pin(const void *key, const void *addr, size_t size) {
    /* (a list with no element shows the operation nothing) */
    if (!key || !addr || size == 0) return;
    s_gap_span = 0;
    lent_snap_drop();
    uint32_t n = iron_lent_range_count;
    if (n >= IRON_LENT_RANGES_INLINE && n - IRON_LENT_RANGES_INLINE == s_ranges_more_cap) {
        uint32_t cap = s_ranges_more_cap ? s_ranges_more_cap * 2 : 16;
        void *more = realloc(s_ranges_more, (size_t)cap * sizeof(*s_ranges_more));
        if (!more) iron_oom_abort("iron_heap_track.c:iron_lent_range_pin");
        s_ranges_more = more;
        s_ranges_more_cap = cap;
    }
    IronLentRange *r = lent_range_slot(n);
    r->key = key;
    r->lo = (uintptr_t)addr;
    r->size = size;
    r->group = NULL;
    iron_lent_range_count = n + 1;
    /* (the bounds only widen here: one entry, not a pass over all) */
    uintptr_t lo = iron_lent_range_span ? iron_lent_range_lo : UINTPTR_MAX;
    uintptr_t hi = iron_lent_range_span ? iron_lent_range_lo + iron_lent_range_span : 0;
    if (r->lo < lo) lo = r->lo;
    if (r->lo + r->size > hi) hi = r->lo + r->size;
    iron_lent_range_lo = lo;
    iron_lent_range_span = hi - lo;
}

static void lent_range_over(IronLentRange *r) {
    if (!r->group) return;
    atomic_store_explicit(&r->group->ended, true, memory_order_relaxed);
    lent_group_release(r->group);
}

void iron_lent_ranges_end(const void *key) {
    uint32_t n = iron_lent_range_count;
    bool any = false;
    /* The entries of the keep that ends are the last ones recorded,
     * unless a keep inside it is still open: taken from the end first. */
    while (n > s_known.base && lent_range_slot(n - 1)->key == key) {
        lent_range_over(lent_range_slot(--n));
        any = true;
    }
    for (uint32_t i = n; i-- > s_known.base;) {
        IronLentRange *r = lent_range_slot(i);
        if (r->key != key) continue;
        lent_range_over(r);
        *r = *lent_range_slot(--n);
        any = true;
    }
    if (!any) return;
    lent_snap_drop();
    iron_lent_range_count = n;
    if (n <= IRON_LENT_RANGES_INLINE && s_ranges_more) {
        free(s_ranges_more);
        s_ranges_more = NULL;
        s_ranges_more_cap = 0;
    }
    lent_range_bounds();
}

/* Whether `at` lies in the group; if not, *from and *to are brought
 * nearer to `at`, to the ends of its neighbours. */
static bool lent_group_holds(const IronLentGroup *g, uintptr_t at, uintptr_t *from, uintptr_t *to) {
    uint32_t lo = 0, hi = g->n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (at < g->r[mid].lo) hi = mid;
        else if (at >= g->r[mid].hi) lo = mid + 1;
        else return true;
    }
    if (lo > 0 && g->r[lo - 1].hi > *from) *from = g->r[lo - 1].hi;
    if (lo < g->n && g->r[lo].lo < *to) *to = g->r[lo].lo;
    return false;
}

/* `f` was written, by this thread or before something it learned: does that
 * stop it here? */
static bool lent_fact_written(IronLentFact *f) {
    if (f->stop) return true;
    if (f->written) return false;
    f->written = true;
    s_known.news = true;
    lent_snap_drop();
    return false;
}

bool iron_lent_range_hit(const void *addr) {
    uintptr_t at = (uintptr_t)addr;
    if (at - s_gap_lo < s_gap_span) return false;
    uintptr_t from = 0, to = UINTPTR_MAX;
    for (uint32_t i = iron_lent_range_count; i-- > s_known.base;) {
        const IronLentRange *r = lent_range_slot(i);
        if (at - r->lo < r->size) return true;
        if (r->lo > at) { if (r->lo < to) to = r->lo; }
        else if (r->lo + r->size > from) from = r->lo + r->size;
    }
    bool stop = false, ended = false, hit = false;
    for (uint32_t i = 0; i < s_known.n; i++) {
        IronLentFact *f = &s_known.facts[i];
        if (lent_group_ended(f->g)) ended = true;
        else if (lent_group_holds(f->g, at, &from, &to)) {
            hit = true;
            if (lent_fact_written(f)) stop = true;
        }
    }
    if (!hit) {
        s_gap_lo = from;
        s_gap_span = to - from;
    }
    /* (the bounds are narrower then: the next write may not ask at all) */
    if (ended) lent_facts_prune();
    return stop;
}

static int lent_by_address(const void *a, const void *b) {
    uintptr_t x = ((const uintptr_t *)a)[0], y = ((const uintptr_t *)b)[0];
    return x < y ? -1 : x > y;
}

/* The group of the entries from `i` on that were recorded by one keep. */
static void lent_group_make(uint32_t i) {
    const void *key = lent_range_slot(i)->key;
    uint32_t end = i;
    while (end < iron_lent_range_count && lent_range_slot(end)->key == key && !lent_range_slot(end)->group) end++;
    IronLentGroup *g = malloc(sizeof(*g) + (size_t)(end - i) * sizeof(g->r[0]));
    if (!g) iron_oom_abort("iron_heap_track.c:lent_group_make");
    atomic_init(&g->refs, end - i);         /* one for each entry */
    atomic_init(&g->ended, false);
    g->owner = &s_known;
    g->base = s_known.base;
    g->n = 0;
    for (uint32_t k = i; k < end; k++) {
        IronLentRange *r = lent_range_slot(k);
        g->r[g->n].lo = r->lo;
        g->r[g->n++].hi = r->lo + r->size;
        r->group = g;
    }
    if (g->n > 1) {
        qsort(g->r, g->n, sizeof(g->r[0]), lent_by_address);
        uint32_t n = 0;
        for (uint32_t k = 1; k < g->n; k++) {
            if (g->r[k].lo > g->r[n].hi) g->r[++n] = g->r[k];
            else if (g->r[k].hi > g->r[n].hi) g->r[n].hi = g->r[k].hi;
        }
        g->n = n + 1;
    }
}

void *iron_lent_tell(void) {
    if (iron_lent_range_count == s_known.base && s_known.n == 0) return NULL;
    if (!s_known.snap) {
        lent_facts_prune();
        uint32_t own = 0;
        const IronLentGroup *last = NULL;
        for (uint32_t i = s_known.base; i < iron_lent_range_count; i++) {
            if (!lent_range_slot(i)->group) lent_group_make(i);
            if (lent_range_slot(i)->group != last) own++;
            last = lent_range_slot(i)->group;
        }
        if (own + s_known.n == 0) return NULL;
        IronLentSnap *snap = lent_snap_new((size_t)own + s_known.n);
        last = NULL;
        for (uint32_t i = s_known.base; i < iron_lent_range_count; i++) {
            IronLentGroup *g = lent_range_slot(i)->group;
            if (g != last) lent_snap_add(snap, (IronLentFact){ g, false, true });
            last = g;
        }
        for (uint32_t i = 0; i < s_known.n; i++) lent_snap_add(snap, s_known.facts[i]);
        s_known.snap = snap;
    }
    atomic_fetch_add_explicit(&s_known.snap->refs, 1, memory_order_relaxed);
    return s_known.snap;
}

void iron_lent_told_free(void *told) { lent_snap_release(told); }

void *iron_lent_told_again(void *told) {
    if (told) atomic_fetch_add_explicit(&((IronLentSnap *)told)->refs, 1, memory_order_relaxed);
    return told;
}

bool iron_lent_learn(const void *told) {
    const IronLentSnap *snap = told;
    if (!snap || snap == s_known.seen) return false;
    bool stop = false, more = false;
    uint32_t at = 0;                        /* (most often in the order they are known in) */
    for (uint32_t i = 0; i < snap->n; i++) {
        IronLentFact e = snap->e[i];
        if (lent_group_ended(e.g)) continue;
        if (lent_group_own(e.g)) {
            if (e.written) stop = true;
            continue;
        }
        uint32_t k = 0;
        while (k < s_known.n && s_known.facts[(at + k) % s_known.n].g != e.g) k++;
        if (k < s_known.n) {
            at = (at + k) % s_known.n;
            if (e.written && lent_fact_written(&s_known.facts[at])) stop = true;
            at++;
            continue;
        }
        e.stop = false;
        lent_fact_add(e);
        more = true;
    }
    if (more) {
        s_known.news = true;
        lent_snap_drop();
        lent_range_bounds();
    }
    lent_snap_release(s_known.seen);
    s_known.seen = (IronLentSnap *)snap;
    atomic_fetch_add_explicit(&s_known.seen->refs, 1, memory_order_relaxed);
    return stop;
}

void iron_lent_learned_stop(const char *how) {
    iron_lent_written_by = how;
    iron_lent_list_changed_panic();
}

void iron_lent_told_add(void **into, void *told) {
    IronLentSnap *a = *into, *b = told;
    if (!b || a == b) { lent_snap_release(b); return; }
    if (!a) { *into = b; return; }
    IronLentSnap *sum = lent_snap_new((size_t)a->n + b->n);
    for (uint32_t i = 0; i < a->n; i++)
        if (!lent_group_ended(a->e[i].g)) lent_snap_add(sum, a->e[i]);
    uint32_t had = sum->n;
    for (uint32_t i = 0; i < b->n; i++) {
        if (lent_group_ended(b->e[i].g)) continue;
        uint32_t k = 0;
        while (k < had && sum->e[k].g != b->e[i].g) k++;
        if (k == had) lent_snap_add(sum, b->e[i]);
        else if (b->e[i].written) sum->e[k].written = true;
    }
    lent_snap_release(a);
    lent_snap_release(b);
    *into = sum;
}

/* ── A task, and a turn of a parallel `for` ──────────────────────────────── */

bool iron_lent_awaited_take(void) {
    bool awaited = iron_lent_task_awaited;
    iron_lent_task_awaited = false;
    return awaited;
}

IronLentTask iron_lent_task_begin(const void *told, bool stop) {
    IronLentTask was = { s_known.facts, s_known.snap, s_known.seen, s_known.n, s_known.cap,
                         s_known.base, s_known.news, s_known.self };
    const IronLentSnap *snap = told;
    bool same = was.n == 0 && !snap && iron_lent_range_count == was.base;
    s_known.facts = NULL;
    s_known.snap = s_known.seen = NULL;
    s_known.n = s_known.cap = 0;
    s_known.base = iron_lent_range_count;
    s_gap_span = 0;
    s_known.news = false;
    s_known.self = 0;
    for (uint32_t i = 0; snap && i < snap->n; i++) {
        IronLentFact f = snap->e[i];
        f.stop = f.stop && stop;
        lent_fact_add(f);
    }
    if (!same) lent_range_bounds();
    return was;
}

void *iron_lent_task_end(IronLentTask was, void *given) {
    /* (what it was given is told on as it is: who waits for the task is not
     * always who started it) */
    void *told = given;
    if (s_known.news) {
        told = iron_lent_tell();
        lent_snap_release(given);
    }
    bool same = was.n == 0 && s_known.n == 0 && iron_lent_range_count == was.base;
    lent_snap_drop();
    lent_snap_release(s_known.seen);
    for (uint32_t i = 0; i < s_known.n; i++) lent_group_release(s_known.facts[i].g);
    free(s_known.facts);
    s_known.facts = was.facts;
    s_known.snap = was.snap;
    s_known.seen = was.seen;
    s_known.n = was.n;
    s_known.cap = was.cap;
    s_known.base = was.base;
    s_gap_span = 0;
    s_known.news = was.news;
    s_known.self = was.self;
    if (!same) lent_range_bounds();
    return told;
}

void iron_lent_thread_end(void) {
    if (s_known.base != 0) return;
    IronLentTask none = { NULL, NULL, NULL, 0, 0, 0, false, 0 };
    lent_snap_release(iron_lent_task_end(none, NULL));
}

/* What the turns of a loop are given, and what they noted. */
typedef struct IronLentNews { struct IronLentNews *next; void *told; } IronLentNews;
typedef struct { void *told; _Atomic(IronLentNews *) news; } IronLentLoop;

void *iron_lent_loop_start(void) {
    IronLentLoop *loop = malloc(sizeof(*loop));
    if (!loop) iron_oom_abort("iron_heap_track.c:iron_lent_loop_start");
    loop->told = iron_lent_tell();
    atomic_init(&loop->news, NULL);
    return loop;
}

IronLentTask iron_lent_turn_begin(const void *loop) {
    return iron_lent_task_begin(((const IronLentLoop *)loop)->told, true);
}

void iron_lent_turn_end(IronLentTask was, void *loop) {
    IronLentLoop *l = loop;
    /* (what the turn was given is the starter's own) */
    void *told = iron_lent_task_end(was, NULL);
    if (!told) return;
    IronLentNews *news = malloc(sizeof(*news));
    if (!news) iron_oom_abort("iron_heap_track.c:iron_lent_turn_end");
    news->told = told;
    news->next = atomic_load_explicit(&l->news, memory_order_relaxed);
    while (!atomic_compare_exchange_weak_explicit(&l->news, &news->next, news, memory_order_release,
                                                  memory_order_relaxed)) {}
}

void iron_lent_loop_done(void *loop) {
    IronLentLoop *l = loop;
    bool stop = false;
    for (IronLentNews *news = atomic_load_explicit(&l->news, memory_order_acquire), *next; news; news = next) {
        next = news->next;
        if (iron_lent_learn(news->told)) stop = true;
        lent_snap_release(news->told);
        free(news);
    }
    lent_snap_release(l->told);
    free(l);
    if (stop) iron_lent_learned_stop(IRON_LENT_BY_TASK);
}

void iron_lent_guard_round(const void *key, const void *addr, size_t size) {
    guard_add(key, addr, size, true, false, true, NULL, 0);
}

void iron_lent_guard_round_held(const void *key, const void *addr, size_t size,
                                const void *slot, size_t slot_size) {
    guard_add(key, addr, size, true, false, true, slot, slot_size);
}

/* The guards of `key` end with its hold. Called with the pin lock held. */
static void guards_end(const void *key) {
    for (size_t g = s_nguards; g-- > 0;) {
        if (s_guards[g].key != key) continue;
        guard_del(g);
    }
    for (size_t i = s_ngone; i-- > 0;)
        if (s_gone[i].key == key) gone_del(i);
}

void iron_lent_unguard(const void *key) {
    guard_shelf_end(key);
    /* (An entry of this key in the table was put there by this thread, or
     * taken off its shelf by another one: guard_shelf_end has seen that,
     * and with it the count.) */
    if (atomic_load_explicit(&s_guards_shared, memory_order_relaxed) == 0) return;
    pin_lock_no_guards();
    guards_end(key);
    pin_unlock();
}

bool iron_lent_guarded_in(const void *place, size_t size) {
    if (!place || size == 0) return false;
    pin_lock();
    bool hit = guards_hit((uintptr_t)place, size, true, false, false, false);
    if (!hit && s_ngone) hit = gone_released((uintptr_t)place, size);
    if (!hit) tracks_split((uintptr_t)place, size, true);
    pin_unlock();
    return hit;
}

bool iron_lent_guarded_part(const void *place, size_t size) {
    if (!place || size == 0) return false;
    pin_lock();
    bool hit = guards_hit((uintptr_t)place, size, false, false, false, false);
    if (!hit && s_ngone) hit = gone_released((uintptr_t)place, size);
    if (!hit) tracks_split((uintptr_t)place, size, true);
    pin_unlock();
    return hit;
}

/* The two above for a value that is handed out by value (`drops`: the
 * first): it goes on somewhere else. */
static void lent_left(const void *from, const void *to, size_t size, const void *slot);

bool iron_lent_guarded_out(const void *place, size_t size, bool drops) {
    if (!place || size == 0) return false;
    pin_lock();
    bool hit = guards_hit((uintptr_t)place, size, drops, false, false, false);
    if (!hit) {
        lent_handed_out((uintptr_t)place, size);
        tracks_split((uintptr_t)place, size, true);
        guards_value_out((uintptr_t)place, size);
    }
    pin_unlock();
    return hit;
}

void iron_lent_value_ends(const void *place, size_t size) {
    if (!place || size == 0) return;
    pin_lock();
    guards_value_ends((uintptr_t)place, size);
    pin_unlock();
}

void iron_lent_value_out(const void *place, size_t size) {
    pin_lock();
    if (!place || size == 0) s_guard_out = ++s_guard_outs;      /* (one that is not recorded) */
    else guards_value_out((uintptr_t)place, size);
    pin_unlock();
}

/* What waits like a value that was replaced, but lies nowhere: the slot of
 * the value handed out as number `n`. */
#define OUT_SLOT(n) ((const void *)(uintptr_t)((n) * 2 + 1))

void iron_lent_out_waits(void) {
    const void *slot = OUT_SLOT(s_guard_out);
    lent_left(NULL, NULL, 0, slot);
    pin_lock();
    for (size_t g = 0; g < s_nguards; g++)
        if (s_guards[g].out && s_guards[g].out == s_guard_out) {
            s_guards[g].out = 0;
            s_guards[g].left = (uintptr_t)slot;
        }
    for (size_t i = 0; i < s_ngone; i++)
        if (s_gone[i].out && s_gone[i].out == s_guard_out) s_gone[i].left = (uintptr_t)slot;
    pin_unlock();
}

void iron_lent_out_ends(void) {
    /* The innermost one: a `drop` block has statements of its own. */
    const void *slot = NULL;
    for (size_t i = 0; i < iron_lent_left_count; i++)
        if (s_left[i].size == 0 && (uintptr_t)s_left[i].slot > (uintptr_t)slot) slot = s_left[i].slot;
    if (slot) iron_lent_left_end(slot);
}

bool iron_lent_guarded_held(const void *place, size_t size) {
    if (!place || size == 0) return false;
    pin_lock();
    bool hit = guards_hit((uintptr_t)place, size, true, false, true, false);
    if (!hit && s_ngone) hit = gone_released((uintptr_t)place, size);
    if (!hit) tracks_split((uintptr_t)place, size, true);
    pin_unlock();
    return hit;
}

bool iron_lent_guarded_held_parts(const void *place, size_t size) {
    if (!place || size == 0) return false;
    pin_lock();
    bool hit = guards_hit((uintptr_t)place, size, true, false, false, true);
    if (!hit && s_ngone) hit = gone_released((uintptr_t)place, size);
    if (!hit) tracks_split((uintptr_t)place, size, true);
    pin_unlock();
    return hit;
}

bool iron_lent_guarded_round(const void *place, size_t size) {
    if (!place || size == 0) return false;
    pin_lock();
    bool hit = guards_hit((uintptr_t)place, size, true, true, true, false);
    pin_unlock();
    return hit;
}

/* The `size` bytes at `from` wait at `to`, in the slot `slot`, to be
 * released; the guards that lie in them were moved (iron_replaced_slow). */
static void lent_left(const void *from, const void *to, size_t size, const void *slot) {
    if (iron_lent_left_count == s_leftcap) {
        size_t cap = s_leftcap ? s_leftcap * 2 : 4;
        void *n = realloc(s_left, cap * sizeof(*s_left));
        if (!n) iron_oom_abort("values that left their place");
        s_left = n;
        s_leftcap = cap;
    }
    s_left[iron_lent_left_count].at = (uintptr_t)to;
    s_left[iron_lent_left_count].from = (uintptr_t)from;
    s_left[iron_lent_left_count].size = size;
    s_left[iron_lent_left_count].slot = slot;
    s_left[iron_lent_left_count].handed = s_guard_out;
    iron_lent_left_count++;
}

/* The value that waited in `slot` was released, or is parked. What is
 * recorded of an interface value in it ends, unless this thread has handed
 * anything out since: a `drop` block may have moved the parts of the value
 * about and taken one that is stored where it lay again, so the entries
 * stay then, whatever it was. */
void iron_lent_left_end(const void *slot) {
    for (size_t i = iron_lent_left_count; i-- > 0;) {
        if (s_left[i].slot != slot) continue;
        uintptr_t at = s_left[i].at;
        size_t    size = s_left[i].size;
        bool      handed = s_left[i].handed != s_guard_out;
        s_left[i] = s_left[--iron_lent_left_count];
        pin_lock();
        for (size_t g = s_nguards; g-- > 0;)
            if ((s_guards[g].at >= at && s_guards[g].at - at < size) ||
                (s_guards[g].left == (uintptr_t)slot && !handed))
                guard_del(g);
            else if (s_guards[g].left == (uintptr_t)slot) {
                s_guards[g].left = 0;
                s_guards[g].out = ++s_guard_outs;   /* it may come back */
            }
        for (size_t k = s_ngone; k-- > 0;) {
            if (s_gone[k].left != (uintptr_t)slot) continue;
            s_gone[k].left = 0;
            if (!handed) gone_del(k);
        }
        pin_unlock();
    }
    if (iron_lent_left_count == 0) {
        free(s_left);
        s_left = NULL;
        s_leftcap = 0;
    }
}

/* The `size` bytes at `from` now lie at `to` (an element that moved inside
 * its list): the guards on them follow. */
void iron_lent_guard_moved_slow(const void *from, const void *to, size_t size) {
    uintptr_t lo = (uintptr_t)from;
    pin_lock();
    guards_single(lo, size);
    tracks_split(lo, size, false);
    for (size_t g = 0; g < s_nguards; g++)
        if (s_guards[g].at - lo < size) s_guards[g].at += (uintptr_t)to - lo;
    pin_unlock();
}

static void match_hold_add(const void *place, const void *key, void **view,
                           const void *base, size_t size, uint64_t *gen,
                           void *rcopy, size_t rsize, bool round, size_t psize,
                           bool (*same)(const void *, const void *), bool lets_go,
                           const char *type, IronPinsOf pins) {
    pin_lock_no_guards();
    if (s_nholds == s_holdcap) {
        size_t cap = s_holdcap ? s_holdcap * 2 : 16;
        void *n = realloc(s_holds, cap * sizeof(*s_holds));
        if (!n) { pin_unlock(); iron_oom_abort("match holds"); }
        s_holds = n;
        s_holdcap = cap;
    }
    s_holds[s_nholds].place = place;
    s_holds[s_nholds].key = key;
    s_holds[s_nholds].parked = NULL;
    s_holds[s_nholds].view = view;
    s_holds[s_nholds].base = base;
    s_holds[s_nholds].size = size;
    s_holds[s_nholds].gen = gen;
    s_holds[s_nholds].rcopy = rcopy;
    s_holds[s_nholds].rsize = rsize;
    s_holds[s_nholds].round = round;
    s_holds[s_nholds].home = place;
    s_holds[s_nholds].next = 0;
    s_holds[s_nholds].psize = psize;
    s_holds[s_nholds].same = same;
    s_holds[s_nholds].type = type;
    s_holds[s_nholds].pins = pins;
    s_holds[s_nholds].lets_go = lets_go;
    s_nholds++;
    atomic_fetch_add_explicit(&iron_match_hold_count, 1, memory_order_relaxed);
    pin_unlock();
}

void iron_match_hold(const void *place, const void *key) {
    match_hold_add(place, key, NULL, NULL, 0, NULL, NULL, 0, false, 0, NULL, false, NULL, NULL);
}

void iron_match_hold_round(const void *place, const void *key, size_t size) {
    match_hold_add(place, key, NULL, NULL, 0, NULL, NULL, 0, true, size, NULL, false, NULL, NULL);
}

void iron_match_hold_stage(const void *place, const void *key, size_t size) {
    match_hold_add(place, key, NULL, NULL, 0, NULL, NULL, 0, true, size, NULL, true, NULL, NULL);
}

void iron_match_hold_round_view(const void *place, const void *key, size_t size,
                                bool (*same)(const void *place, const void *key),
                                const char *type, IronPinsOf pins) {
    if (!same) return;
    match_hold_add(place, key, NULL, NULL, 0, NULL, NULL, 0, true, size, same, false, type, pins);
}

void iron_round_hold(const void *place, const void *key, void *copy, size_t size) {
    match_hold_add(place, key, NULL, NULL, 0, NULL, copy, copy ? size : 0, false, 0, NULL, false, NULL, NULL);
}

/* A method that changes its receiver has ended on the element whose entry
 * in the order of its list is `place`; `element` is where the list keeps
 * it. The rounds that read a copy of the element and whose element is
 * still the one in the list (an armed hold) read what the method left. */
void iron_round_refresh_slow(const void *place, const void *element) {
    pin_lock();
    for (size_t i = 0; i < s_nholds; i++) {
        if (s_holds[i].place != place || s_holds[i].parked || !s_holds[i].rcopy) continue;
        if (s_holds[i].rcopy != element) memcpy(s_holds[i].rcopy, element, s_holds[i].rsize);
    }
    pin_unlock();
}

void iron_match_hold_view(const void *place, void **view, const void *base, size_t size,
                          uint64_t *gen) {
    match_hold_add(place, view, view, base, size, gen, NULL, 0, false, 0, NULL, false, NULL, NULL);
}

/* The generation of the pointers made from a view while it is at its
 * subject (#2024, iron_runtime.h), made for the first of them. The cell is
 * written under the lock the parking takes. */
uint64_t iron_match_view_gen_new(uint64_t *gen) {
    pin_lock();
    if (!*gen) *gen = iron_gen_new(false);
    uint64_t g = *gen;
    pin_unlock();
    return g;
}

void iron_match_view_gen_end(uint64_t *gen) {
    if (!*gen) return;
    pin_lock();
    uint64_t g = *gen;
    *gen = 0;
    pin_unlock();
    if (g) (void)iron_gen_end(g);
}

void *iron_match_unhold(const void *key) {
    IronMatchParked *last = NULL;
    guard_shelf_end(key);
    pin_lock_no_guards();
    /* The newest entry of the key: an arm of a function that is running
     * twice on one frame address cannot be, and the newest is the one a
     * loop or a recursion took last. */
    if (s_nguards || s_ngone) guards_end(key);
    for (size_t i = s_nholds; i-- > 0;) {
        if (s_holds[i].key != key) continue;
        IronMatchParked *p = s_holds[i].parked;
        if (p) atomic_fetch_sub_explicit(&s_parked_holds, 1, memory_order_relaxed);
        if (p && --p->refs == 0) last = p;
        if (i + 1 < s_nholds)
            memmove(&s_holds[i], &s_holds[i + 1], (s_nholds - i - 1) * sizeof(*s_holds));
        s_nholds--;
        atomic_fetch_sub_explicit(&iron_match_hold_count, 1, memory_order_relaxed);
        break;
    }
    pin_unlock();
    if (!last) return NULL;
    void *bytes = last->bytes;
    free(last);
    return bytes;
}

/* The guards and records of `key` on the `size` bytes at `lo` go; one that
 * reaches beyond them stays on what is left of it. Called with the pin
 * lock held. */
static void guards_cut(const void *key, uintptr_t lo, size_t size) {
    uintptr_t hi = lo + size;
    for (size_t g = 0; g < s_nguards;) {
        uintptr_t at = s_guards[g].at, end = at + s_guards[g].size;
        if (s_guards[g].track || s_guards[g].key != key || at >= hi || end <= lo) { g++; continue; }
        __typeof__(*s_guards) before = s_guards[g], after = before;
        guard_del(g);                   /* (another entry is at `g` now) */
        before.size = lo - at;
        after.at = hi;
        after.size = end - hi;
        /* (what is put here lies outside the bytes and is passed over) */
        if (at < lo) guard_put(&before);
        if (end > hi) guard_put(&after);
    }
}

/* An operation is given the variable of a `for` loop, or a part of it, and
 * has taken its hold or its guards, named `key`, on the element (#2517).
 * The holds of the round have their keys in the `size` bytes at `slot`.
 * What the round has parked left the element before the operation began:
 * the variable names the parked value, and the element holds another one,
 * which the operation does not read. So a hold of the operation on the
 * place of a value the round parked shares the parked value from the
 * start: its guards do not count (key_armed), and a later release at the
 * place waits for nothing. Without a hold the guards go from the bytes
 * the parked value lay in: from all of them where the round holds the
 * element as a whole (a hold that was told no size). */
void iron_lent_of_round(const void *key, const void *slot, size_t size) {
    if (atomic_load_explicit(&s_parked_holds, memory_order_relaxed) == 0) return;
    pin_lock();
    size_t own = s_nholds;
    for (size_t i = s_nholds; i-- > 0 && own == s_nholds;)
        if (s_holds[i].key == key) own = i;
    for (size_t i = 0; i < s_nholds; i++) {
        IronMatchParked *p = s_holds[i].parked;
        if (!p || i == own || (uintptr_t)s_holds[i].key - (uintptr_t)slot >= size) continue;
        if (own < s_nholds) {
            if (s_holds[own].parked || s_holds[own].place != s_holds[i].home) continue;
            s_holds[own].parked = p;
            p->refs++;
            atomic_fetch_add_explicit(&s_parked_holds, 1, memory_order_relaxed);
        } else if (s_holds[i].psize) {
            guards_cut(key, (uintptr_t)s_holds[i].home, s_holds[i].psize);
        } else if (s_holds[i].key == slot) {
            guards_end(key);
        }
    }
    pin_unlock();
}

/* Has the round whose holds have their keys in the `size` bytes at `slot`
 * parked the value it read at `place`? The element then holds another one. */
bool iron_lent_left_round(const void *place, const void *slot, size_t size) {
    if (atomic_load_explicit(&s_parked_holds, memory_order_relaxed) == 0) return false;
    bool left = false;
    pin_lock_no_guards();
    for (size_t i = 0; i < s_nholds && !left; i++)
        left = s_holds[i].parked && s_holds[i].home == place &&
               (uintptr_t)s_holds[i].key - (uintptr_t)slot < size;
    pin_unlock();
    return left;
}

void iron_match_parked_free(void *parked, size_t align) {
    if (!parked) return;
    if (align > 16) iron_mem_free_aligned(parked);
    else free(parked);
}

static void moved_to_be_released(const void *from, const void *to, size_t size, bool copies) {
    pin_lock();
    /* A guarded value that lies in the bytes that moved is released from
     * the copy with them, and its guard follows (#2320). */
    rounds_settle((uintptr_t)from, size);
    guards_single((uintptr_t)from, size);
    tracks_split((uintptr_t)from, size, true);      /* it is released there */
    const size_t n = s_nguards;
    for (size_t g = 0; g < n; g++) {
        uintptr_t at = s_guards[g].at, lo = (uintptr_t)from;
        /* (A record that knows its objects goes with the value: the `drop`
         * block may hand one on, #4254.) */
        if (s_guards[g].copy && ((!copies && !s_guards[g].parts) || s_guards[g].out)) continue;
        /* All of an object with a `drop` block that a round reads, or its
         * only field: its guard is on both. */
        if (s_guards[g].own && at == lo && s_guards[g].size == size) {
            __typeof__(*s_guards) e = s_guards[g];
            e.at = (uintptr_t)to;
            guard_put(&e);
            continue;
        }
        if (at >= lo && at - lo < size && s_guards[g].size <= size - (at - lo))
            s_guards[g].at = (uintptr_t)to + (at - lo);
    }
    for (size_t i = 0; i < s_nholds; i++) {
        uintptr_t at = (uintptr_t)s_holds[i].place;
        if (s_holds[i].parked || at < (uintptr_t)from || at - (uintptr_t)from >= size) continue;
        s_holds[i].place = (const void *)((uintptr_t)to + (at - (uintptr_t)from));
        /* The binding a view reads holds the place and lies in the value
         * that moved, or is it: what is parked is read out of the copy.
         * The view itself stays where it is until then (the bytes it
         * reads there are those of the copy until the store). The view of
         * a `for` variable reads the variable, which is a copy of the
         * element and no part of the value that moved (#2192): its
         * binding stays where it is. */
        if (s_holds[i].view && (uintptr_t)s_holds[i].base - (uintptr_t)from < size)
            s_holds[i].base = (const void *)((uintptr_t)s_holds[i].base +
                                             ((uintptr_t)to - (uintptr_t)from));
    }
    pin_unlock();
}

void iron_match_moved_slow(const void *from, const void *to, size_t size) {
    moved_to_be_released(from, to, size, true);
}

/* The same for a value that leaves its place before the place is assigned
 * (IRON_REPLACED). The guards against a change of an object declared
 * `nocopy` that an operation reads a copy of stay: the assignment asks
 * them, as it is that change. The record of an interface value stays until
 * the value has been released (iron_lent_left_end): a `drop` block may take
 * a part out of it and store that here again. */
void iron_replaced_slow(const void *from, const void *to, size_t size, const void *slot) {
    moved_to_be_released(from, to, size, false);
    if (atomic_load_explicit(&iron_lent_guard_count, memory_order_relaxed)) {
        lent_left(from, to, size, slot);
        pin_lock();
        for (size_t g = 0; g < s_nguards; g++)
            if (!s_guards[g].left && !s_guards[g].out && guard_of_value_in(g, (uintptr_t)from, size))
                s_guards[g].left = (uintptr_t)slot;
        pin_unlock();
    }
}

/* The `size` bytes at `from` were moved to `to` inside one buffer, which
 * stays where it is (IRON_MATCH_SHIFTED; the two ranges may overlap). The
 * values live on at the new address, unlike those of iron_match_moved_slow,
 * which are about to be released from a copy: so a view that reads one of
 * them where it was is moved as well. */
void iron_match_shifted_slow(const void *from, const void *to, size_t size) {
    uintptr_t lo = (uintptr_t)from;
    uintptr_t by = (uintptr_t)to - lo;
    if (!from || !to || size == 0 || by == 0) return;
    uint64_t  few[8];
    uint64_t *ended = few;
    size_t    nended = 0, endcap = sizeof(few) / sizeof(few[0]);
    pin_lock();
    guards_single(lo, size);
    tracks_split(lo, size, false);
    for (size_t g = 0; g < s_nguards; g++)
        if (s_guards[g].at - lo < size) s_guards[g].at += by;
    for (size_t i = 0; i < s_nholds; i++) {
        uintptr_t at = (uintptr_t)s_holds[i].place;
        /* A parked entry reads its own block and waits for no release. The
         * value that took its place moves with the others, or is gone when
         * one of them comes to lie where it was. */
        if (s_holds[i].parked) {
            uintptr_t next = s_holds[i].next;
            if (next - lo < size) s_holds[i].next = next + by;
            else if (next - (uintptr_t)to < size) s_holds[i].next = 0;
            continue;
        }
        if (at < lo || at - lo >= size) continue;
        s_holds[i].place = (const void *)(at + by);
        s_holds[i].home = s_holds[i].place;
        if (!s_holds[i].view) continue;
        /* A view whose binding is the value that moved, or lies in it (a
         * `var` parameter given the element): the binding is at the new
         * address, and so is what the arm reads. The view of a `for`
         * variable reads the variable, a copy of the element outside the
         * buffer, and stays (#2192). */
        uintptr_t b = (uintptr_t)s_holds[i].base;
        if (b < lo || b - lo >= size) continue;
        s_holds[i].base = (const void *)(b + by);
        uintptr_t v = (uintptr_t)*s_holds[i].view;
        if (v >= lo && v - lo < size) *s_holds[i].view = (void *)(v + by);
        /* A pointer made from the view refers to the old address, which
         * holds another value now: its generation ends, as when the value
         * is parked (#2024), after the lock is given back. */
        if (s_holds[i].gen && *s_holds[i].gen) {
            if (nended == endcap) {
                uint64_t *n = malloc(endcap * 2 * sizeof(uint64_t));
                if (!n) { pin_unlock(); iron_oom_abort("match hold"); }
                memcpy(n, ended, nended * sizeof(uint64_t));
                if (ended != few) free(ended);
                ended = n;
                endcap *= 2;
            }
            ended[nended++] = *s_holds[i].gen;
            *s_holds[i].gen = 0;
        }
    }
    pin_unlock();
    for (size_t i = 0; i < nended; i++) (void)iron_gen_end(ended[i]);
    if (ended != few) free(ended);
}

/* The values at `base` are about to change places where they are: the
 * value at index i goes to to[i], or to count - 1 - i where `to` is NULL (a
 * reverse, IRON_MATCH_REVERSED), and what holds it, or a place inside it,
 * goes with it. */
static void match_permuted(const void *base, size_t count, size_t size, const size_t *to) {
    uintptr_t lo = (uintptr_t)base;
    if (!base || count < 2 || size == 0) return;
    size_t    span = count * size;
    uint64_t  few[8];
    uint64_t *ended = few;
    size_t    nended = 0, endcap = sizeof(few) / sizeof(few[0]);
    pin_lock();
    rounds_settle(lo, span);
    guards_single(lo, span);
    for (size_t k = 0; k < count; k++) tracks_split(lo + k * size, size, false);
    for (size_t g = 0; g < s_nguards; g++) {
        uintptr_t at = s_guards[g].at;
        if (at - lo >= span) continue;
        size_t from = (at - lo) / size;
        s_guards[g].at = at + (uintptr_t)(((ptrdiff_t)(to ? to[from] : count - 1 - from) - (ptrdiff_t)from) *
                                          (ptrdiff_t)size);
    }
    for (size_t i = 0; i < s_nholds; i++) {
        uintptr_t at = (uintptr_t)s_holds[i].place;
        /* A parked entry reads its own block and waits for no release;
         * the value that took its place moves with the others. */
        bool parked = s_holds[i].parked != NULL;
        if (parked) at = s_holds[i].next;
        if (at < lo || at - lo >= span) continue;
        size_t    from = (at - lo) / size;
        ptrdiff_t by = ((ptrdiff_t)(to ? to[from] : count - 1 - from) - (ptrdiff_t)from) * (ptrdiff_t)size;
        if (by == 0) continue;
        if (parked) { s_holds[i].next = at + (uintptr_t)by; continue; }
        s_holds[i].place = (const void *)(at + (uintptr_t)by);
        s_holds[i].home = s_holds[i].place;
        if (!s_holds[i].view) continue;
        /* A view whose binding is the value that moves, or lies in it (a
         * `var` parameter given the element): the binding is at the new
         * address, and so is what the arm reads. The view of a `for`
         * variable reads the variable, a copy of the element outside the
         * list, and stays (#2192). */
        uintptr_t b = (uintptr_t)s_holds[i].base;
        if (b < lo || b - lo >= span) continue;
        s_holds[i].base = (const void *)(b + (uintptr_t)by);
        uintptr_t v = (uintptr_t)*s_holds[i].view;
        if (v >= lo && v - lo < span) *s_holds[i].view = (void *)(v + (uintptr_t)by);
        /* A pointer made from the view refers to the old address, which
         * takes another value: its generation ends, as when the value is
         * parked (#2024). */
        if (s_holds[i].gen && *s_holds[i].gen) {
            if (nended == endcap) {
                uint64_t *n = malloc(endcap * 2 * sizeof(uint64_t));
                if (!n) { pin_unlock(); iron_oom_abort("match hold"); }
                memcpy(n, ended, nended * sizeof(uint64_t));
                if (ended != few) free(ended);
                ended = n;
                endcap *= 2;
            }
            ended[nended++] = *s_holds[i].gen;
            *s_holds[i].gen = 0;
        }
    }
    pin_unlock();
    for (size_t i = 0; i < nended; i++) (void)iron_gen_end(ended[i]);
    if (ended != few) free(ended);
}
void iron_match_reversed_slow(const void *base, size_t count, size_t size) {
    match_permuted(base, count, size, NULL);
}

/* What a sort_by owes before it moves the `count` values of `size` bytes at
 * `base`: what a reverse owes (IRON_LIST_REVERSING), for the order in which
 * the value at from[i] goes to i. An element that keeps its place keeps the
 * pointers into it, and the call that is using it goes on. */
void iron_list_permuting(const void *base, size_t count, size_t size, const size_t *from) {
    if (!base || count < 2 || size == 0) return;
    if (atomic_load_explicit(&iron_list_pin_count, memory_order_relaxed) &&
        recv_pinned_permuted(base, count, size, from))
        iron_recv_pinned_panic();
    if (atomic_load_explicit(&iron_payload_gen_count, memory_order_relaxed))
        for (size_t i = 0, end; i < count; i = end + 1) {
            for (end = i; end < count && from[end] != end;) end++;
            if (end > i) iron_payload_replaced((const char *)base + i * size, (end - i) * size);
        }
    if (!atomic_load_explicit(&iron_match_hold_count, memory_order_relaxed)) return;
    size_t *to = iron_mem_alloc(count * sizeof(size_t));
    if (!to) iron_oom_abort("sort_by");
    for (size_t i = 0; i < count; i++) to[from[i]] = i;
    match_permuted(base, count, size, to);
    iron_mem_free(to);
}

/* IRON_LIST_REVERSING, when something is pinned, pointed into or held. */
void iron_list_reversing_slow(const void *base, size_t count, size_t size) {
    if (!base || count < 2 || size == 0) return;
    if (atomic_load_explicit(&iron_list_pin_count, memory_order_relaxed) &&
        iron_recv_pinned_reversed(base, count, size))
        iron_recv_pinned_panic();
    IRON_LIST_ROW_CHECK(base, count, true);
    iron_payload_reversed(base, count, size);
    if (atomic_load_explicit(&iron_match_hold_count, memory_order_relaxed))
        iron_match_reversed_slow(base, count, size);
}

/* Does an armed hold lie in the `size` bytes at `place` (IRON_TAKE_CHECK)?
 * They are about to be handed out: a hold that stops no such move ends. */
bool iron_match_held_in(const void *place, size_t size) {
    bool held = false;
    pin_lock();
    for (size_t i = 0; i < s_nholds && !held; i++) {
        uintptr_t at = (uintptr_t)s_holds[i].place;
        if (s_holds[i].lets_go) {
            if (!s_holds[i].parked && at >= (uintptr_t)place && at - (uintptr_t)place < size)
                s_holds[i].place = NULL;
            continue;
        }
        /* The hold of a round over a view stops nothing: what the round
         * reads is kept by its pins, wherever the value goes. */
        held = !s_holds[i].parked && !s_holds[i].same &&
               at >= (uintptr_t)place && at - (uintptr_t)place < size;
    }
    pin_unlock();
    return held;
}

/* Park the value released at `place` for the armed holds of the place.
 * `value`, when given, is the value as the arms are to read it (an element
 * of a list of interface values, which the list keeps in another form);
 * otherwise it is read at the place, or at the binding of a view. */
/* Does the value released at `place` as a `type` own something that the
 * round of the hold at `i` has pinned (#2774)? Its bytes are read only when
 * the hold is of the same type. */
static bool part_is(const void *part, const void *arg) { return part == arg; }
struct SharedWith { const void *key; IronPinsOf pins; };
static bool part_of(const void *part, const void *arg) {
    const struct SharedWith *w = arg;
    return w->pins(w->key, part_is, part);
}
static bool round_shares_pin(size_t i, const void *place, const char *type) {
    if (!type || !s_holds[i].type || !s_holds[i].pins || strcmp(type, s_holds[i].type) != 0)
        return false;
    struct SharedWith w = { s_holds[i].key, s_holds[i].pins };
    return w.pins(place, part_of, &w);
}

/* Does the armed hold at `i` wait for the `size` bytes released at `place`?
 * The hold of a round over a view only for the value the round read there:
 * the same size, and bytes that name what the round's copy of it names
 * (`same`, written for the type of the hold; `key` is that copy). Any
 * other value at that address is one the round does not read, of whatever
 * type the bytes under the view have come to hold.
 * A value that was changed where it is since the round started (a String
 * field assigned) no longer names all of that, and still owns what was not
 * changed (#2774). It is released as the type of the hold (`type`, which
 * the release glue gives: the bytes are then such a value and may be read
 * as one), and it waits when it would free something the round has pinned.
 * Nothing else has to: what the round counts stays with its count.
 * Called with the pin lock held. */
static bool hold_waits_for(size_t i, const void *place, const void *value, size_t size,
                           const char *type) {
    if (s_holds[i].place != place || s_holds[i].parked) return false;
    if (!s_holds[i].same) return true;
    return !value && size == s_holds[i].psize &&
           (s_holds[i].same(place, s_holds[i].key) || round_shares_pin(i, place, type));
}

static bool match_park(void *place, const void *value, size_t size, size_t align,
                       const char *type) {
    pin_lock();
    size_t first = s_nholds;
    const size_t released = size;
    for (size_t i = 0; i < s_nholds; i++) {
        if (hold_waits_for(i, place, value, released, type)) { first = i; break; }
    }
    if (first == s_nholds) { pin_unlock(); return false; }
    /* A view reads the whole of its binding, which the value released
     * here lies in (an optional): the binding is what is parked. Every
     * view of one place is a view of the same binding. */
    const void *from = value ? value : place;
    for (size_t i = first; !value && i < s_nholds; i++) {
        if (s_holds[i].place != place || s_holds[i].parked || !s_holds[i].view) continue;
        from = s_holds[i].base;
        size = s_holds[i].size;
        break;
    }
    /* The guard of a round that lies in the value parked here followed it
     * from the element (iron_match_moved_slow), and the round holds the
     * place (the check made before a value with a `drop` block is parked
     * says so, IRON_LENT_ROUND_CHECK): what the round reads waits in the
     * parked copy for the end of the round, where nothing else releases
     * it, and the guard ends here. It would otherwise stay on bytes the
     * value has left (#2382). */
    for (size_t g = s_nguards; g-- > 0;) {
        uintptr_t at = s_guards[g].at, lo = (uintptr_t)place;
        if (!s_guards[g].round || at < lo || at - lo >= size || s_guards[g].size > size - (at - lo) ||
            !guard_round_holds(g, lo, size, true))
            continue;
        guard_del(g);
    }
    IronMatchParked *p = malloc(sizeof(IronMatchParked));
    void *bytes = align > 16 ? iron_mem_alloc_aligned(size, align) : malloc(size);
    if (!p || !bytes) { pin_unlock(); iron_oom_abort("match hold"); }
    p->refs = 0;
    p->bytes = bytes;
    memcpy(bytes, from, size);
    /* A pointer made from a view while it was at the place refers to the
     * place, which now takes another value: its generation ends here
     * (#2024). The generations are ended after the lock is given back,
     * since ending one a running method has pinned panics. */
    uint64_t  few[8];
    uint64_t *ended = few;
    size_t    nended = 0, endcap = sizeof(few) / sizeof(few[0]);
    for (size_t i = first; i < s_nholds; i++) {
        if (!hold_waits_for(i, place, value, released, type)) continue;
        s_holds[i].parked = p;
        s_holds[i].next = (uintptr_t)s_holds[i].home;
        atomic_fetch_add_explicit(&s_parked_holds, 1, memory_order_relaxed);
        if (s_holds[i].view) *s_holds[i].view = bytes;
        if (s_holds[i].gen && *s_holds[i].gen) {
            if (nended == endcap) {
                uint64_t *n = malloc(endcap * 2 * sizeof(uint64_t));
                if (!n) { pin_unlock(); iron_oom_abort("match hold"); }
                memcpy(n, ended, nended * sizeof(uint64_t));
                if (ended != few) free(ended);
                ended = n;
                endcap *= 2;
            }
            ended[nended++] = *s_holds[i].gen;
            *s_holds[i].gen = 0;
        }
        p->refs++;
    }
    pin_unlock();
    for (size_t i = 0; i < nended; i++) (void)iron_gen_end(ended[i]);
    if (ended != few) free(ended);
    return true;
}

bool iron_match_park_slow(void *place, size_t size, size_t align, const char *type) {
    return match_park(place, NULL, size, align, type);
}

bool iron_match_park_value_slow(void *place, const void *value, size_t size, size_t align) {
    return match_park(place, value, size, align, NULL);
}

/* ── Stack scopes (iron_runtime.h, #471 #537 #538 #541) ──────────────────
 *
 * Each thread that enters a scope takes a number (1..4095) and registers
 * its thread-local scope block under it. At thread exit the number goes
 * back, together with the thread's last id, so the next thread to take the
 * number continues the id sequence: a pointer into a dead thread's scope
 * never matches a scope of the thread that reuses the number. A thread
 * that uses up the ids of its number takes another one; the old number
 * stays registered to the thread's block while the thread lives (scopes
 * opened under it may still be open) and is never given out again. Other
 * threads read a registered block only under the registry lock, which the
 * exit takes before the block disappears with its thread. */
#ifndef IRON_TASKS_VIRTUAL
_Thread_local IronStackTLS iron_stk = { .gen = IRON_STACK_GEN_INIT };
#endif
static iron_spin_t s_stack_lock = IRON_SPIN_INIT;
static struct {
    IronStackTLS *tls;        /* NULL when the number is free or retired */
    uint64_t      next_id;    /* the id sequence, kept across owners */
} s_stack_reg[IRON_STACK_THREADS];
static uint32_t s_stack_free[IRON_STACK_THREADS];
static uint32_t s_stack_nfree;
static uint32_t s_stack_next = 1;

static void stack_lock(void)   { iron_spin_lock(&s_stack_lock); }
static void stack_unlock(void) { iron_spin_unlock(&s_stack_lock); }

/* A number with ids left, registered to this thread. Under the lock. */
static uint32_t stack_take_number(void) {
    uint32_t n = 0;
    while (s_stack_nfree > 0 && !n) {
        n = s_stack_free[--s_stack_nfree];
        if (s_stack_reg[n].next_id >= IRON_STACK_ID_MASK) n = 0;   /* used up: retired */
    }
    if (!n && s_stack_next < IRON_STACK_THREADS) n = s_stack_next++;
    if (n) {
        s_stack_reg[n].tls = &iron_stk;
        iron_stk.next_id = s_stack_reg[n].next_id;
        iron_stk.tno = n;
    }
    return n;
}

void iron_stack_attach(void) {
    stack_lock();
    uint32_t n = stack_take_number();
    stack_unlock();
    if (!n) iron_oom_abort("stack scopes: more than 4095 threads take addresses of locals");
}

void iron_stack_renumber(void) {
    stack_lock();
    /* The old number keeps pointing at this block until the thread exits. */
    s_stack_reg[iron_stk.tno].next_id = IRON_STACK_ID_MASK;
    uint32_t n = stack_take_number();
    iron_stk.renumbered = true;
    stack_unlock();
    if (!n) iron_oom_abort("stack scopes: scope ids used up");
}

static iron_atomic_u64 *stack_deep_slot(IronStackTLS *t, uint32_t d, bool make) {
    if (d > IRON_STACK_DEPTH_MAX) {
        if (make) iron_oom_abort("stack scopes: nesting deeper than 1048575");
        return NULL;
    }
    iron_stack_chunk_ptr *more = atomic_load_explicit(&t->more, memory_order_acquire);
    if (!more) {
        if (!make) return NULL;
        more = (iron_stack_chunk_ptr *)calloc(IRON_STACK_CHUNKS, sizeof(*more));
        if (!more) iron_oom_abort("stack scopes");
        atomic_store_explicit(&t->more, more, memory_order_release);
    }
    uint32_t k = d / IRON_STACK_CHUNK;
    iron_atomic_u64 *c = atomic_load_explicit(&more[k], memory_order_acquire);
    if (!c) {
        if (!make) return NULL;
        c = (iron_atomic_u64 *)calloc(IRON_STACK_CHUNK, sizeof(iron_atomic_u64));
        if (!c) iron_oom_abort("stack scopes");
        atomic_store_explicit(&more[k], c, memory_order_release);
    }
    return &c[d % IRON_STACK_CHUNK];
}

/* The owner's own deep slots: the owner allocates chunks, other threads
 * only read them under the lock, and the chunks go away at thread exit
 * under the lock. */
void iron_stack_set_deep(uint32_t d, uint64_t key) {
    iron_atomic_u64 *slot = stack_deep_slot(&iron_stk, d, true);
    atomic_store_explicit(slot, key, memory_order_relaxed);
}

void iron_stack_thread_exit(void) {
    iron_gen_thread_exit();
    iron_lent_thread_end();
    IronStackTLS *t = &iron_stk;
    if (!t->tno) return;
    stack_lock();
    s_stack_reg[t->tno].tls = NULL;
    s_stack_reg[t->tno].next_id = t->next_id;
    s_stack_free[s_stack_nfree++] = t->tno;
    if (t->renumbered) {
        /* The numbers this thread used up still point at its block. */
        for (uint32_t n = 1; n < IRON_STACK_THREADS; n++)
            if (s_stack_reg[n].tls == t) s_stack_reg[n].tls = NULL;
    }
    iron_stack_chunk_ptr *more = atomic_load_explicit(&t->more, memory_order_relaxed);
    if (more) {
        for (uint32_t k = 0; k < IRON_STACK_CHUNKS; k++)
            free(atomic_load_explicit(&more[k], memory_order_relaxed));
        free(more);
        atomic_store_explicit(&t->more, NULL, memory_order_relaxed);
    }
    stack_unlock();
    t->tno = 0;
    t->renumbered = false;
    atomic_store_explicit(&t->depth, 0, memory_order_relaxed);
    atomic_store_explicit(&t->payload_depth, 0, memory_order_relaxed);
    t->gen = IRON_STACK_GEN_INIT;
}

/* Recorded key at depth d of t, 0 when that depth is not open. Under the
 * registry lock. */
static uint64_t stack_key_at(IronStackTLS *t, uint32_t d) {
    if (d < IRON_STACK_CHUNK) return atomic_load_explicit(&t->ids[d], memory_order_relaxed);
    iron_atomic_u64 *slot = stack_deep_slot(t, d, false);
    return slot ? atomic_load_explicit(slot, memory_order_relaxed) : 0;
}

/* A stack-form gen the fast path did not find open in this thread's first
 * 1024 depths: a scope that ended, one of another thread, or one 1024 or
 * more scopes deep. Look it up in its owner's block under the registry
 * lock. A thread that ended took its scopes with it: its pointers are
 * dangling. */
bool iron_stack_live_slow(uint64_t gen) {
    uint32_t n = IRON_STACK_THREAD(gen);
    if (n == 0 || n >= IRON_STACK_THREADS) return false;
    uint64_t key = gen & IRON_STACK_KEY_MASK;
    uint32_t d = IRON_STACK_DEPTH(gen);
    bool live = false;
    stack_lock();
    IronStackTLS *t = s_stack_reg[n].tls;
    if (t) {
        uint32_t cur = atomic_load_explicit(&t->depth, memory_order_relaxed);
        if (d < 0xFFFF) {
            live = d <= cur && stack_key_at(t, d) == key;
        } else if (cur >= 0xFFFF && !t->renumbered) {
            /* Saturated depth: keys increase with depth along the open
             * scopes of one thread number, so binary search 0xFFFF..cur. */
            uint32_t lo = 0xFFFF, hi = cur;
            while (lo <= hi) {
                uint32_t mid = lo + (hi - lo) / 2;
                uint64_t v = stack_key_at(t, mid);
                if (v == key) { live = true; break; }
                if (v == 0 || v > key) { if (mid == lo) break; hi = mid - 1; } else lo = mid + 1;
            }
        } else if (cur >= 0xFFFF) {
            /* The thread changed number while these scopes were open: the
             * keys are no longer ordered. */
            for (uint32_t k = 0xFFFF; k <= cur && !live; k++) live = stack_key_at(t, k) == key;
        }
    }
    stack_unlock();
    return live;
}

/* ── Payload generations of interface values (iron_runtime.h, #2105) ─────
 * One entry per (place, owner) with a live generation, in two chained hash
 * tables under one spin lock: by the 64-byte block the place is in, so that
 * a store of `size` bytes finds the places inside it, and by the owner, so
 * that the end of a generation or of a scope finds what it owns. A
 * generation is ended after the lock is given back: ending one ends what
 * it owns in turn, and ending one a running method has pinned panics. */
typedef struct IronPayloadGen {
    const void *place;
    uint64_t gen, owner;
    bool row;                       /* the place is a slot of a row (#2316) */
    const void *len;                /* the place is the slot of an element of a bounded
                                     * vector: the address of the vector's length (#2848);
                                     * or it is the value of an optional: that of its flag (#2995) */
    uint32_t need;                  /* the length with which the slot holds an element, 0 for a flag */
    struct IronPayloadGen *pnext;   /* same block of places */
    struct IronPayloadGen *onext;   /* same owner bucket */
} IronPayloadGen;
_Atomic uint64_t iron_payload_gen_count;
static iron_spin_t s_pl_lock = IRON_SPIN_INIT;
static IronPayloadGen **s_pl_places, **s_pl_owners;
static size_t s_pl_buckets, s_pl_count;

static void pl_lock(void)   { iron_spin_lock(&s_pl_lock); }
static void pl_unlock(void) { iron_spin_unlock(&s_pl_lock); }

#define IRON_PAYLOAD_BLOCK_SHIFT 6
static size_t pl_mix(uint64_t x) {
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33;
    return (size_t)x;
}
static size_t pl_place_bucket(const void *place) {
    return pl_mix((uint64_t)(uintptr_t)place >> IRON_PAYLOAD_BLOCK_SHIFT) & (s_pl_buckets - 1);
}
static size_t pl_owner_bucket(uint64_t owner) { return pl_mix(owner) & (s_pl_buckets - 1); }

/* Under the lock: room for one more entry. */
static void pl_reserve(void) {
    if (s_pl_count < s_pl_buckets) return;
    size_t old = s_pl_buckets, cap = old ? old * 2 : 64;
    IronPayloadGen **places = (IronPayloadGen **)calloc(cap, sizeof(*places));
    IronPayloadGen **owners = (IronPayloadGen **)calloc(cap, sizeof(*owners));
    if (!places || !owners) { pl_unlock(); iron_oom_abort("payload generations"); }
    IronPayloadGen **was = s_pl_places;
    free(s_pl_owners);
    s_pl_places = places;
    s_pl_owners = owners;
    s_pl_buckets = cap;
    for (size_t b = 0; b < old; b++) {
        for (IronPayloadGen *e = was[b], *next; e; e = next) {
            next = e->pnext;
            size_t pb = pl_place_bucket(e->place), ob = pl_owner_bucket(e->owner);
            e->pnext = s_pl_places[pb]; s_pl_places[pb] = e;
            e->onext = s_pl_owners[ob]; s_pl_owners[ob] = e;
        }
    }
    free(was);
}

/* Under the lock: take `e` out of the chain of its owner. */
static void pl_unlink_owner(IronPayloadGen *e) {
    IronPayloadGen **at = &s_pl_owners[pl_owner_bucket(e->owner)];
    while (*at && *at != e) at = &(*at)->onext;
    if (*at) *at = e->onext;
}

/* Under the lock: take `e` out of the chain of its place. */
static void pl_unlink_place(IronPayloadGen *e) {
    IronPayloadGen **at = &s_pl_places[pl_place_bucket(e->place)];
    while (*at && *at != e) at = &(*at)->pnext;
    if (*at) *at = e->pnext;
}

/* End the generations of a list of entries taken out of both tables
 * (linked by pnext), without the lock. */
static void pl_end_all(IronPayloadGen *ended) {
    for (IronPayloadGen *e = ended, *next; e; e = next) {
        next = e->pnext;
        uint64_t g = e->gen;
        free(e);
        (void)iron_gen_end(g);
    }
}

/* The deepest scope of the thread that owns `owner` that may own a payload
 * generation is at least the scope of `owner`. False when that thread is
 * gone. */
static bool pl_note_scope(uint64_t owner) {
    uint32_t n = IRON_STACK_THREAD(owner), d = IRON_STACK_DEPTH(owner);
    if (d == 0) return true;                       /* static storage never ends */
    if (n == 0 || n >= IRON_STACK_THREADS) return false;
    if (d >= 0xFFFF) d = UINT32_MAX;               /* the real depth is not in the gen */
    bool found = false;
    stack_lock();
    IronStackTLS *t = s_stack_reg[n].tls;
    if (t) {
        found = true;
        if (atomic_load_explicit(&t->payload_depth, memory_order_relaxed) < d)
            atomic_store_explicit(&t->payload_depth, d, memory_order_relaxed);
    }
    stack_unlock();
    return found;
}

uint64_t iron_payload_gen(const void *place, uint64_t owner) {
    return iron_payload_gen_at(place, owner, 0);
}

/* An element of a list of interface values lent by position is known by
 * its slot in its implementor's array (`row`), where the first field of
 * the object is too: its generation ends when the row is replaced or
 * moved (iron_payload_row_replaced), not when that field takes another
 * value (#2316). */
static uint64_t payload_gen(const void *place, uint64_t owner, int row, const void *len, uint32_t need);
uint64_t iron_payload_gen_at(const void *place, uint64_t owner, int row) {
    return payload_gen(place, owner, row, NULL, 0);
}

/* The generation of a pointer to the element in `slot` of the bounded
 * vector whose length is at `len`, or to a place inside that element
 * (#2848): the same one for every pointer made while the element stays. */
uint64_t iron_bvec_elem_gen(const void *len, const void *slot, int64_t index, uint64_t owner) {
    /* No element there (the check of the index stops the program where
     * the address is made): nothing to keep. */
    if (!len || index < 0 || (uint64_t)index >= (uint64_t)*(const uint32_t *)len) return owner;
    return payload_gen(slot, owner, 0, len, (uint32_t)index + 1);
}

/* The generation of a pointer into the value of the optional whose flag is
 * at `flag` (#2995): the same one for every pointer made while the place
 * holds a value. Kept as an entry whose length is the flag and that needs
 * none (`need` 0). */
uint64_t iron_opt_value_gen(const void *flag, uint64_t owner) {
    if (!flag || !*(const bool *)flag) return 0;
    return payload_gen(flag, owner, 0, flag, 0);
}

/* Whether two generations found at one address are both live, and so name
 * the same storage (iron_fatptr_equal, #4308). */
static bool gen_is_live(uint64_t gen) {
    return (gen & IRON_STACK_TAG) ? iron_stack_gen_live(gen) : iron_gen_live(gen);
}
bool iron_fatptr_gens_live(uint64_t a, uint64_t b) { return gen_is_live(a) && gen_is_live(b); }

/* Under the lock: whether the element or the value the entry stands for is
 * still in its slot. */
static bool pl_still_held(const IronPayloadGen *e) {
    return e->need ? *(const uint32_t *)e->len >= e->need : *(const bool *)e->len;
}

static uint64_t payload_gen(const void *place, uint64_t owner, int row, const void *len, uint32_t need) {
    if (!place) return owner;
    bool stack = (owner & IRON_STACK_TAG) != 0;
    if (stack ? !iron_stack_gen_live(owner) : !iron_gen_live(owner)) return owner;
    pl_lock();
    if (s_pl_buckets) {
        for (IronPayloadGen *e = s_pl_places[pl_place_bucket(place)]; e; e = e->pnext) {
            if (e->place == place && e->owner == owner && e->row == (row != 0) && e->len == len) {
                uint64_t g = e->gen;
                pl_unlock();
                return g;
            }
        }
    }
    if (stack && !pl_note_scope(owner)) { pl_unlock(); return owner; }
    pl_reserve();
    IronPayloadGen *e = (IronPayloadGen *)malloc(sizeof(*e));
    if (!e) { pl_unlock(); iron_oom_abort("payload generations"); }
    e->place = place;
    e->owner = owner;
    e->row = row != 0;
    e->len = len;
    e->need = need;
    e->gen = iron_gen_new(false);
    size_t pb = pl_place_bucket(place), ob = pl_owner_bucket(owner);
    e->pnext = s_pl_places[pb]; s_pl_places[pb] = e;
    e->onext = s_pl_owners[ob]; s_pl_owners[ob] = e;
    s_pl_count++;
    atomic_fetch_add_explicit(&iron_payload_gen_count, 1, memory_order_relaxed);
    uint64_t g = e->gen;
    pl_unlock();
    return g;
}

enum { PL_REPLACED, PL_ROW_REPLACED, PL_ELEMS_LEFT, PL_WRITTEN };
static void payload_replaced(const void *place, size_t size, int what);
void iron_payload_replaced_slow(const void *place, size_t size) { payload_replaced(place, size, PL_REPLACED); }
void iron_payload_row_replaced_slow(const void *slot, size_t size) { payload_replaced(slot, size, PL_ROW_REPLACED); }
void iron_bvec_elems_left_slow(const void *slot, size_t size) { payload_replaced(slot, size, PL_ELEMS_LEFT); }
void iron_place_written_slow(const void *place, size_t size) { payload_replaced(place, size, PL_WRITTEN); }

/* PL_REPLACED, PL_ROW_REPLACED: the generations of the places in the
 * `size` bytes at `place` end, and, when the bytes are a row that is
 * replaced or moved, the generation of the row itself. The generation of
 * an element of a bounded vector stays: the slot may hold an element as
 * before.
 * PL_ELEMS_LEFT: the bytes are slots of a bounded vector whose elements
 * leave them, out of the vector or for other slots. The generations of
 * those elements end, and those of the elements of the vectors kept in
 * them.
 * PL_WRITTEN: the bytes were written or moved. The generation of
 * an element of a bounded vector whose length lies in them ends when the
 * vector now there has no element in the slot, and that of the value of an
 * optional whose flag lies in them when the optional holds none. */
static void payload_replaced(const void *place, size_t size, int what) {
    bool row = what == PL_ROW_REPLACED;
    if (!place || size == 0) return;
    uintptr_t lo = (uintptr_t)place, hi = lo + (size - 1);
    IronPayloadGen *ended = NULL;
    pl_lock();
    if (s_pl_count) {
        uintptr_t first = lo >> IRON_PAYLOAD_BLOCK_SHIFT, last = hi >> IRON_PAYLOAD_BLOCK_SHIFT;
        bool every = last - first >= s_pl_buckets;      /* fewer buckets than blocks */
        size_t steps = every ? s_pl_buckets : (size_t)(last - first) + 1;
        for (size_t k = 0; k < steps; k++) {
            size_t b = every ? k : pl_mix((uint64_t)(first + k)) & (s_pl_buckets - 1);
            IronPayloadGen **at = &s_pl_places[b];
            while (*at) {
                IronPayloadGen *e = *at;
                uintptr_t a = (uintptr_t)e->place;
                bool stays;
                if (e->len)
                    stays = what == PL_ELEMS_LEFT ? false
                          : what == PL_WRITTEN
                            ? (uintptr_t)e->len < lo || (uintptr_t)e->len > hi ||
                              pl_still_held(e)
                            : true;
                else
                    stays = what == PL_ELEMS_LEFT || what == PL_WRITTEN ||
                            (e->row && !(row && a == lo));
                if (a < lo || a > hi || stays) { at = &e->pnext; continue; }
                *at = e->pnext;
                pl_unlink_owner(e);
                e->pnext = ended;
                ended = e;
                s_pl_count--;
                atomic_fetch_sub_explicit(&iron_payload_gen_count, 1, memory_order_relaxed);
            }
        }
    }
    pl_unlock();
    pl_end_all(ended);
}

void iron_payload_owner_ended(uint64_t owner) {
    IronPayloadGen *ended = NULL;
    pl_lock();
    if (s_pl_count) {
        IronPayloadGen **at = &s_pl_owners[pl_owner_bucket(owner)];
        while (*at) {
            IronPayloadGen *e = *at;
            if (e->owner != owner) { at = &e->onext; continue; }
            *at = e->onext;
            pl_unlink_place(e);
            e->pnext = ended;
            ended = e;
            s_pl_count--;
            atomic_fetch_sub_explicit(&iron_payload_gen_count, 1, memory_order_relaxed);
        }
    }
    pl_unlock();
    pl_end_all(ended);
}

/* The scope `scope_gen`, at depth `depth` of this thread, was left. Every
 * deeper scope was left before it, so no scope from this depth on owns a
 * payload generation any more. */
void iron_payload_scope_left(uint64_t scope_gen, uint32_t depth) {
    if (atomic_load_explicit(&iron_payload_gen_count, memory_order_relaxed))
        iron_payload_owner_ended(scope_gen);
    stack_lock();
    atomic_store_explicit(&iron_stk.payload_depth, depth - 1, memory_order_relaxed);
    stack_unlock();
}

/* The out-of-line rest of iron_check_ptr (iron_runtime.h). */
#undef iron_panic_stale_gen
#undef iron_panic_stale_stack_pointer
void iron_check_ptr_slow(uint64_t gen, const char *deref_file, int deref_line) {
    if (gen & IRON_STACK_TAG) {
        if (iron_stack_gen_live(gen)) return;
        iron_panic_stale_stack_pointer(deref_file, deref_line, gen);
    }
    if (iron_gen_live(gen)) return;
    iron_panic_stale_gen(deref_file, deref_line, gen);
}

/* iron_panic_stale_pointer body lives in src/runtime/iron_panic.c (Plan
 * 19-02). It is forward-declared in src/runtime/iron_runtime.h with
 * __attribute__((noreturn)); the canonical declaration is in
 * src/diagnostics/diagnostics.h next to iron_oom_abort. The link-time
 * resolve closes the call site in iron_heap_free below and the static-
 * inline iron_check_pointer_gen in iron_runtime.h. */

/* Compile-time lock on lock-free 64-bit atomics — fail fast on
 * misconfigured 32-bit ARM builds that would otherwise emit __atomic_*
 * library calls and require -latomic. */
#ifndef _WIN32
  _Static_assert(ATOMIC_LLONG_LOCK_FREE == 2,
                 "iron_runtime requires lock-free 64-bit atomics. "
                 "On 32-bit ARM, link with -latomic; see Pitfall 8 in "
                 ".planning/phases/19-generational-pointer-infrastructure/19-RESEARCH.md");
#endif

/* ── Phase 31 GA1 (Plan 31-01) — debug-allocator state (DBG-03 registry) ────
 *
 * Intrusive doubly-linked registry threaded through the 64B debug header.
 * O(1) link on alloc / unlink on free, serialized by a single mutex. The
 * atexit dump (iron_leak_dump) walks the list and reports still-live
 * allocations to STDERR with their alloc-site provenance.
 *
 * Scope note (Pitfall 3, intended false-negative): only iron_heap_alloc'd
 * blocks are registered. rc (iron_rc.c) and arena (iron_arena_rt.c)
 * allocate their own blocks WITHOUT routing through iron_heap_alloc, so they
 * are intentionally absent from this registry — documented, not a bug. The
 * dump header line states this. */
#ifdef IRON_DEBUG_ALLOCATOR
static IronAllocHdr *s_reg_head = NULL;
static iron_mutex_t  s_reg_lock;
static bool          s_reg_inited = false;

/* Idempotent registry-lock initializer. Called from iron_runtime_init under
 * IRON_DEBUG_ALLOCATOR (src/runtime/iron_string.c). Safe across repeated
 * init in a unit-test harness — the once-flag guards re-init. */
void iron_debug_alloc_init(void) {
    if (!s_reg_inited) {
        IRON_MUTEX_INIT(s_reg_lock);
        s_reg_inited = true;
    }
}

/* DBG-03: link hdr at the registry head (under lock). */
static void iron_debug_registry_link(IronAllocHdr *hdr) {
    if (!s_reg_inited) iron_debug_alloc_init();
    IRON_MUTEX_LOCK(s_reg_lock);
    hdr->reg_next = s_reg_head;
    hdr->reg_prev = NULL;
    if (s_reg_head) s_reg_head->reg_prev = hdr;
    s_reg_head = hdr;
    IRON_MUTEX_UNLOCK(s_reg_lock);
}

/* DBG-03: unlink hdr from the registry (under lock). */
static void iron_debug_registry_unlink(IronAllocHdr *hdr) {
    if (!s_reg_inited) return;
    IRON_MUTEX_LOCK(s_reg_lock);
    if (hdr->reg_prev) {
        hdr->reg_prev->reg_next = hdr->reg_next;
    } else if (s_reg_head == hdr) {
        s_reg_head = hdr->reg_next;
    }
    if (hdr->reg_next) hdr->reg_next->reg_prev = hdr->reg_prev;
    hdr->reg_next = NULL;
    hdr->reg_prev = NULL;
    IRON_MUTEX_UNLOCK(s_reg_lock);
}

/* ── Phase 31 DBG-01/04 — freed-block quarantine ───────────────────────────
 *
 * A debug free does not hand the block straight back to libc. Both guarantees
 * the debug allocator makes about a freed block need the block to still be ours
 * to read: DBG-01 says a use-after-free read hits 0xDD, and DBG-04 says a
 * double-free can still name the FIRST free-site out of the header. Neither
 * survives free() — the host allocator owns those bytes and writes its own
 * freelist bookkeeping into them. On macOS the payload reads back 0x00 and the
 * recorded free-site is gone, so both guarantees were false; on glibc they held
 * by luck of the size class, which is why only macOS noticed.
 *
 * Freed blocks go on a bounded FIFO instead — poisoned, unlinked from the
 * registry (so they are not leaks) and intact. Once the cap is reached the
 * oldest block is genuinely released, so retention is bounded and never grows.
 * A block that ages out loses both guarantees again, exactly as before: the
 * quarantine makes them true for recent frees, which is where use-after-free and
 * double-free bugs actually land. Debug builds only — the release path below is
 * untouched and still frees immediately. */
#define IRON_DBG_QUARANTINE_MAX 256

static IronAllocHdr *s_quarantine[IRON_DBG_QUARANTINE_MAX];
static int           s_quar_next  = 0;  /* next ring slot to fill */

/* Retain hdr, releasing the block it evicts. Shares s_reg_lock: both are
 * short, uncontended, and this keeps the debug allocator to one lock. */
static void iron_debug_quarantine_push(IronAllocHdr *hdr) {
    if (!s_reg_inited) iron_debug_alloc_init();
    IRON_MUTEX_LOCK(s_reg_lock);
    IronAllocHdr *evicted = s_quarantine[s_quar_next];  /* NULL until it wraps */
    s_quarantine[s_quar_next] = hdr;
    s_quar_next = (s_quar_next + 1) % IRON_DBG_QUARANTINE_MAX;
    IRON_MUTEX_UNLOCK(s_reg_lock);
    if (evicted) iron_payload_free(evicted, evicted->size);
}

/* Whether hdr is still held by the quarantine (so its header is ours). */
static bool iron_debug_quarantine_holds(const IronAllocHdr *hdr) {
    if (!s_reg_inited) return false;
    bool held = false;
    IRON_MUTEX_LOCK(s_reg_lock);
    for (int i = 0; i < IRON_DBG_QUARANTINE_MAX; i++)
        if (s_quarantine[i] == hdr) { held = true; break; }
    IRON_MUTEX_UNLOCK(s_reg_lock);
    return held;
}

/* Release everything still quarantined. Called from iron_runtime_shutdown so a
 * leak checker does not see the retained blocks as still-reachable garbage. */
void iron_debug_quarantine_drain(void) {
    if (!s_reg_inited) return;
    IRON_MUTEX_LOCK(s_reg_lock);
    for (int i = 0; i < IRON_DBG_QUARANTINE_MAX; i++) {
        IronAllocHdr *hdr = s_quarantine[i];
        if (hdr) iron_payload_free(hdr, hdr->size);
        s_quarantine[i] = NULL;
    }
    s_quar_next = 0;
    IRON_MUTEX_UNLOCK(s_reg_lock);
}

/* DBG-03: atexit leak dump. Walks the registry under lock and reports each
 * still-live allocation to STDERR (NOT stdout — Pitfall 7: stdout must be
 * byte-identical debug vs release; only stderr diagnostics differ). Names
 * the alloc-site file:line + size + alloc_id. If the registry is empty,
 * prints NOTHING (clean exit). Tolerates an uninitialized lock. */
void iron_leak_dump(void) {
    if (!s_reg_inited) return;
    /* Tasks were still running when main returned: the globals were kept
     * for them and they hold their own values, none of it a leak (#1929). */
    if (iron_runtime_exit_with_tasks()) return;
    IRON_MUTEX_LOCK(s_reg_lock);
    if (s_reg_head == NULL) {
        IRON_MUTEX_UNLOCK(s_reg_lock);
        return;  /* clean exit — no leaks */
    }
    /* Count first so the header line can report the total. */
    uint64_t count = 0;
    for (IronAllocHdr *h = s_reg_head; h; h = h->reg_next) count++;
    /* The program's own output comes first: stdout is still buffered
     * when atexit handlers run. */
    fflush(stdout);
    fprintf(stderr,
            "iron: %llu heap allocation(s) leaked at exit "
            "(heap allocations only; rc/arena not tracked)\n",
            (unsigned long long)count);
    for (IronAllocHdr *h = s_reg_head; h; h = h->reg_next) {
        const char *af = h->alloc_site_file ? h->alloc_site_file : "<unknown>";
        fprintf(stderr, "  leaked: %s:%u  (id=%u size=%llu)\n",
                af, (unsigned)h->alloc_site_line,
                (unsigned)h->alloc_id,
                (unsigned long long)(h->size & ~IRON_ALLOC_PADDED));
    }
    IRON_MUTEX_UNLOCK(s_reg_lock);
    fflush(stderr);
}
#endif /* IRON_DEBUG_ALLOCATOR */

/* A double free used to be caught by a ring of recently freed addresses
 * (#260) and otherwise by reading the freed block's header. The generation
 * table answers it without touching the block: iron_gen_end fails for a
 * generation that already ended. */

Iron_FatPtr iron_heap_alloc(const char *site_file, int site_line, size_t size) {
    return iron_heap_alloc_aligned(site_file, site_line, size, 16);
}

Iron_FatPtr iron_heap_alloc_aligned(const char *site_file, int site_line, size_t size, size_t align) {
    uint64_t encoded;
    IronAllocHdr *hdr = iron_payload_block(sizeof(*hdr), size, align, &encoded);
    IRON_ATOMIC_U64_INIT(hdr->gen, iron_gen_new(false));
    hdr->size = encoded;

#ifdef IRON_DEBUG_ALLOCATOR
    hdr->alloc_site_file = site_file;  /* string-literal pointer; no strdup */
    hdr->alloc_site_line = (uint32_t)site_line;
    hdr->alloc_id = (uint32_t)IRON_ATOMIC_U64_FETCH_ADD_RELAXED(iron_alloc_id_counter, 1);
    /* DBG-04: free-site starts NULL (no free yet). */
    hdr->free_site_file = NULL;
    hdr->free_site_line = 0;
    hdr->_pad = 0;
    /* DBG-03: link into the leak registry (O(1) head insert under lock). */
    iron_debug_registry_link(hdr);
#endif

    void *user = hdr + 1;

#ifndef IRON_DEBUG_ALLOCATOR
    /* Phase 31 DBG-07 (Plan 31-03): release-build opt-in leak check. The 16B
     * release header has no registry slots, so a side-table keyed by the user
     * pointer tracks live allocations when IRON_LEAK_CHECK=1. This call
     * early-returns at zero cost when the env flag is unset (the common case);
     * debug builds use the in-header registry instead (no double-tracking). */
    iron_leakcheck_register(user, site_file, site_line, (uint64_t)size);
#endif

    return (Iron_FatPtr){user, IRON_ATOMIC_U64_LOAD_ACQUIRE(hdr->gen)};
}

/* `free` of a cell whose generation is not live: it was freed before, or
 * its arena was reset. */
static _Noreturn void heap_free_stale(Iron_FatPtr fp, const char *free_file, int free_line) {
    if (fp.gen & IRON_GEN_ARENA_BIT) iron_panic_stale_gen(free_file, free_line, fp.gen);
#ifdef IRON_DEBUG_ALLOCATOR
    /* DBG-04: a second free. The header (and the first free-site it
     * holds) is only read while the block is still quarantined, i.e.
     * still ours; otherwise the first site is unknown. */
    IronAllocHdr *hdr = ((IronAllocHdr *)fp.addr) - 1;
    bool held = iron_debug_quarantine_holds(hdr);
    iron_panic_double_free(held ? hdr->free_site_file : NULL,
                           held ? (int)hdr->free_site_line : 0,
                           free_file, free_line, held ? hdr : NULL);
#else
    iron_panic_stale_pointer(free_file ? free_file : "<iron_heap_free>", free_line, NULL);
#endif
}

/* A cell of an arena is never given to free(): its generation is the one
 * of the arena's segment and its memory a part of the arena's block, which
 * `free` ended and gave back (#2980). */
static inline void heap_free_not_in_arena(Iron_FatPtr fp, const char *free_file, int free_line) {
    if (fp.gen & IRON_GEN_ARENA_BIT) {
        if (!iron_gen_live(fp.gen)) heap_free_stale(fp, free_file, free_line);
        iron_panic_free_in_arena(free_file, free_line);
    }
}

void iron_heap_free_check(Iron_FatPtr fp, const char *free_file, int free_line) {
    if (!fp.addr) return;
    heap_free_not_in_arena(fp, free_file, free_line);
    if (!iron_gen_live(fp.gen)) heap_free_stale(fp, free_file, free_line);
    if (atomic_load_explicit(&iron_gen_pin_count, memory_order_relaxed) && gen_is_pinned(fp.gen))
        iron_panic_receiver_pinned(fp.gen);
}

#ifdef IRON_DEBUG_ALLOCATOR

/* Phase 31 DBG-01/03/04: debug-gated free with explicit free-site.
 *
 * Codegen (src/lir/emit_c.c) emits iron_heap_free_dbg(fp, __FILE__, __LINE__)
 * under IRON_DEBUG_ALLOCATOR so a double-free can report the SECOND/current
 * free-site too. Layered on the Phase 19 gen-mismatch path:
 *   - gen mismatch  → header still holds the FIRST free-site → both-sites
 *                     double-free panic (DBG-04)
 *   - gen match     → record this free-site, unlink from the registry,
 *                     poison the payload 0xDD (DBG-01), bump gen, free. */
void iron_heap_free_dbg(Iron_FatPtr fp, const char *free_file, int free_line) {
    if (!fp.addr) return;
    heap_free_not_in_arena(fp, free_file, free_line);
    IronAllocHdr *hdr = ((IronAllocHdr *)fp.addr) - 1;

    if (!iron_gen_end(fp.gen)) heap_free_stale(fp, free_file, free_line);

    /* DBG-04: record THIS free-site so a later double free can name it. */
    hdr->free_site_file = free_file;
    hdr->free_site_line = (uint32_t)free_line;

    /* DBG-03: unlink from the registry before poisoning/freeing. */
    iron_debug_registry_unlink(hdr);

    /* DBG-01: poison the user payload so any UAF read hits 0xDD garbage. */
    IRON_LENT_HOME_GONE(fp.addr);
    IRON_LENT_OBJECT_GONE(fp.addr, hdr->size & ~IRON_ALLOC_PADDED);
    memset(fp.addr, 0xDD, (size_t)(hdr->size & ~IRON_ALLOC_PADDED));
    IRON_ATOMIC_U64_STORE_RELEASE(hdr->gen, 0);
    /* Retain rather than free: the poison above and the free-site recorded in
     * the header are only readable while the block is still ours. */
    iron_debug_quarantine_push(hdr);
}

/* Debug build: iron_heap_free forwards to the dbg path with no explicit
 * free-site (NULL/0). Codegen normally calls iron_heap_free_dbg directly so
 * this NULL-site fallback is only hit by hand-written runtime callers. */
void iron_heap_free(Iron_FatPtr fp) {
    iron_heap_free_dbg(fp, NULL, 0);
}

#else /* !IRON_DEBUG_ALLOCATOR: no registry, no poison; the free-site only
       * names the statement in the message of a stop */

void iron_heap_free_dbg(Iron_FatPtr fp, const char *free_file, int free_line) {
    if (!fp.addr) return;
    heap_free_not_in_arena(fp, free_file, free_line);
    IronAllocHdr *hdr = ((IronAllocHdr *)fp.addr) - 1;

    /* Double-free / stale-fp validation through the generation table: the
     * block itself is not read unless its generation is still live (#413). */
    if (!iron_gen_end(fp.gen)) heap_free_stale(fp, free_file, free_line);

    /* Phase 31 DBG-07 (Plan 31-03): release-build opt-in leak check — unlink
     * this allocation from the side-table (keyed by the user pointer fp.addr,
     * still valid until free(hdr) below). Early-returns at zero cost when
     * IRON_LEAK_CHECK is unset. No poison in release. */
    iron_leakcheck_unregister(fp.addr);
    IRON_LENT_HOME_GONE(fp.addr);
    IRON_LENT_OBJECT_GONE(fp.addr, hdr->size & ~IRON_ALLOC_PADDED);
    iron_payload_free(hdr, hdr->size);
}

/* iron_heap_free for the runtime's own callers, which have no free-site. */
void iron_heap_free(Iron_FatPtr fp) {
    iron_heap_free_dbg(fp, NULL, 0);
}

#endif /* IRON_DEBUG_ALLOCATOR */
