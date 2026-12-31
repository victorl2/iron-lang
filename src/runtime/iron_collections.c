/* iron_collections.c — Pre-instantiated collection implementations
 *
 * This file provides the function bodies for the most common monomorphized
 * collection types.  The Iron compiler's monomorphization pass (gen_types.c
 * ensure_monomorphized_type) emits struct typedefs + prototype stubs.  These
 * IRON_*_IMPL macro expansions provide the matching definitions.
 *
 * Naming follows gen_types.c mangle_generic() exactly:
 *   List[Int]        -> Iron_List_int64_t
 *   Map[String, Int] -> Iron_Map_Iron_String_int64_t
 *   Set[Int]         -> Iron_Set_int64_t
 *
 * For new element types the caller can expand the macros in any .c file that
 * includes iron_runtime.h — only one TU may do so per type to avoid ODR
 * violations.
 */

#include <stdlib.h>
#include <string.h>

#include "runtime/iron_runtime.h"
#include <stdatomic.h>   /* string / list refcounts are C11 atomics on every platform */

/* ── Equality helpers ────────────────────────────────────────────────────── */

/* ── List implementations ─────────────────────────────────────────────────── */

IRON_LIST_IMPL(int64_t,     int64_t)
IRON_LIST_IMPL(int8_t,      int8_t)
IRON_LIST_IMPL(int16_t,     int16_t)
IRON_LIST_IMPL(int32_t,     int32_t)
IRON_LIST_IMPL(uint16_t,    uint16_t)
IRON_LIST_IMPL(uint32_t,    uint32_t)
IRON_LIST_IMPL(uint64_t,    uint64_t)
IRON_LIST_IMPL(double,      double)
IRON_LIST_IMPL(bool,        bool)
/* A list of strings owns its elements' shares of their characters (#182):
 * a copy of the list retains each element, clear and free release them. */
IRON_LIST_IMPL_CORE(Iron_String, Iron_String)
Iron_List_Iron_String Iron_List_Iron_String_clone(const Iron_List_Iron_String *src) {
    Iron_List_Iron_String dst;
    dst.storage_align = iron_list_copy_alignment(src->storage_align);
    dst.count = src->count;
    dst.capacity = src->count;
    dst.items = NULL;
    if (src->count > 0) {
        dst.items = (Iron_String *)IRON_LIST_ALLOC(Iron_String, dst.storage_align, (size_t)src->count * sizeof(Iron_String));
        if (!dst.items) iron_oom_abort("Iron_List_Iron_String_clone");
        memcpy(dst.items, src->items, (size_t)src->count * sizeof(Iron_String));
        for (int64_t i = 0; i < dst.count; i++) iron_string_retain(&dst.items[i]);
    }
    return dst;
}
void Iron_List_Iron_String_clear(Iron_List_Iron_String *self) {
    /* A pinned list keeps its elements (#543, #734), as in every other
     * list: this one released them under a loop or a call that holds it. */
    IRON_LIST_PIN_CHECK(self->items);
    IRON_LIST_CANCEL_SPARE(self);
    for (int64_t i = 0; i < self->count; i++) iron_string_release(&self->items[i]);
    IRON_SLOT_LEFT(self->items, (size_t)self->count * sizeof(*self->items));
    self->count = 0;
}
void Iron_List_Iron_String_free(Iron_List_Iron_String *self) {
    for (int64_t i = 0; i < self->count; i++) iron_string_release(&self->items[i]);
    IRON_LIST_FREE(__typeof__(*self->items), self->storage_align, self->items);
    self->items = NULL; self->count = 0; self->capacity = 0;
}
/* Closure envs are counted (#190). `holds` answers whether the env owns a
 * share of a given capture cell (#246); NULL for envs without var captures. */
typedef struct {
    _Atomic uint64_t rc;
    void (*drop)(void *env);
    bool (*holds)(void *env, void *cell);
    void (*cycle_break)(void *env);
    /* A capture cell's generation, 0 until a pointer to the captured var is
     * taken (iron_cell_ptr_gen); ended when the cell is freed. */
    _Atomic uint64_t gen;
    /* What ends with the env (iron_lent_ends_closure, #3234); NULL when no
     * object declared `nocopy` can. (With it the value is 16-byte aligned.) */
    IronLentEndsFn ends;
} IronClosureEnvHdr;

void *iron_closure_env_alloc(size_t env_size, void (*drop)(void *env)) {
    IronClosureEnvHdr *h = (IronClosureEnvHdr *)malloc(sizeof(IronClosureEnvHdr) + env_size);
    if (!h) iron_oom_abort("iron_closure_env_alloc");
    atomic_init(&h->rc, 1);
    h->drop = drop;
    h->holds = NULL;
    h->cycle_break = NULL;
    h->ends = NULL;
    atomic_init(&h->gen, 0);
    return (void *)(h + 1);
}

void iron_closure_env_set_holds(void *env, bool (*holds)(void *env, void *cell),
                                void (*cycle_break)(void *env)) {
    if (!env) return;
    IronClosureEnvHdr *h = ((IronClosureEnvHdr *)env) - 1;
    h->holds = holds;
    h->cycle_break = cycle_break;
}

bool iron_closure_env_only_in(const Iron_Closure *c, void *handle) {
    if (!c->env) return false;
    const IronClosureEnvHdr *h = ((const IronClosureEnvHdr *)c->env) - 1;
    return h->holds && atomic_load_explicit(&h->rc, memory_order_acquire) == 1 &&
           h->holds(c->env, handle);
}

bool iron_closure_take_last(Iron_Closure *at, void *env, iron_atomic_u64 *refs, Iron_Closure *dead) {
    *dead = (Iron_Closure){0};
    if (!env || at->env != env || iron_cell_count(env) != 2 || IRON_ATOMIC_U64_LOAD_ACQUIRE(*refs) != 1)
        return false;
    *dead = *at;
    *at = (Iron_Closure){0};
    return true;
}

bool iron_closure_left_alone(Iron_Closure *c, void *handle, iron_atomic_u64 *refs, Iron_Closure *dead) {
    *dead = (Iron_Closure){0};
    if (!iron_closure_env_only_in(c, handle)) return false;
    /* (Not the last reference: the env has one.) */
    IRON_HB_BEFORE(refs);
    if (IRON_ATOMIC_U64_FETCH_SUB_RELEASE(*refs, 1) == 2) {
        *dead = *c;
        *c = (Iron_Closure){0};
    }
    return true;
}

uint64_t iron_cell_count(void *value) {
    if (!value) return 0;
    return atomic_load_explicit(&(((IronClosureEnvHdr *)value) - 1)->rc, memory_order_acquire);
}

void iron_closure_env_set_ends(void *env, IronLentEndsFn ends) {
    if (env) (((IronClosureEnvHdr *)env) - 1)->ends = ends;
}

void iron_lent_ends_closure(IronLentEnds *to, const Iron_Closure *c) {
    if (!c->env) return;
    IronClosureEnvHdr *h = ((IronClosureEnvHdr *)c->env) - 1;
    if (h->ends && iron_lent_ends_last(to, c->env, atomic_load_explicit(&h->rc, memory_order_acquire)))
        iron_lent_ends_behind(to, c->env, 1, 0, h->ends);
}

void iron_closure_env_free(void *env) {
    if (env) free(((IronClosureEnvHdr *)env) - 1);
}

/* Mutable capture cells (#210): the same header as a closure env. */
void *iron_cell_alloc(size_t size, void (*drop)(void *value)) {
    IronClosureEnvHdr *h = (IronClosureEnvHdr *)calloc(1, sizeof(IronClosureEnvHdr) + size);
    if (!h) iron_oom_abort("iron_cell_alloc");
    atomic_init(&h->rc, 1);
    h->drop = drop;
    h->holds = NULL;
    h->cycle_break = NULL;
    return (void *)(h + 1);
}

void iron_cell_release_closure(void *value) {
    if (!value) return;
    IronClosureEnvHdr *h = ((IronClosureEnvHdr *)value) - 1;
    Iron_Closure *c = (Iron_Closure *)value;
    /* Two shares: this frame's and one more. If that one is the env of
     * the closure in the cell, and the cell is the env's only holder, the
     * pair is unreachable once the frame lets go: no other thread or
     * value can get at the env except through this cell. */
    if (atomic_load_explicit(&h->rc, memory_order_acquire) == 2 && c->env) {
        IronClosureEnvHdr *eh = ((IronClosureEnvHdr *)c->env) - 1;
        if (atomic_load_explicit(&eh->rc, memory_order_acquire) == 1 &&
            eh->holds && eh->holds(c->env, value)) {
            Iron_Closure dead = *c;
            c->fn = NULL;
            c->env = NULL;
            iron_closure_release(dead);   /* env drop releases its cell share */
        }
    }
    iron_cell_release(value);
}

void iron_cell_retain(void *value) {
    if (!value) return;
    (void)IRON_ATOMIC_U64_FETCH_ADD_RELAXED((((IronClosureEnvHdr *)value) - 1)->rc, 1);
}

void iron_cell_release(void *value) {
    if (!value) return;
    IronClosureEnvHdr *h = ((IronClosureEnvHdr *)value) - 1;
    IRON_HB_BEFORE(&h->rc);
    uint64_t prev = IRON_ATOMIC_U64_FETCH_SUB_RELEASE(h->rc, 1);
    if (prev == 1) {
        IRON_ATOMIC_FENCE_ACQUIRE();
        IRON_HB_AFTER(&h->rc);
        /* A spawned task shares the cell (#458). The acquire load of the
         * count is what the fence does, in a form ThreadSanitizer models
         * (it does not see standalone fences and reported the free as a
         * race with the other thread's decrement). */
        (void)IRON_ATOMIC_U64_LOAD_ACQUIRE(h->rc);
        if (h->drop) h->drop(value);
        uint64_t g = atomic_load_explicit(&h->gen, memory_order_acquire);
        if (g) (void)iron_gen_end(g);
        free(h);
    }
}

/* The generation of a pointer to a `var` that lives in a capture cell: the
 * cell's own, created on first use and ended when the last share (the
 * declaring frame's or a closure's) lets go. Such a pointer is valid for as
 * long as the variable exists, also after the block that declared it. */
uint64_t iron_cell_ptr_gen(void *value) {
    if (!value) return 0;
    IronClosureEnvHdr *h = ((IronClosureEnvHdr *)value) - 1;
    uint64_t g = atomic_load_explicit(&h->gen, memory_order_acquire);
    if (g) return g;
    uint64_t fresh = iron_gen_new(false);
    uint64_t expect = 0;
    if (atomic_compare_exchange_strong_explicit(&h->gen, &expect, fresh,
                                                memory_order_acq_rel, memory_order_acquire))
        return fresh;
    (void)iron_gen_end(fresh);
    return expect;
}

void iron_closure_retain(Iron_Closure c) {
    if (!c.env) return;
    (void)IRON_ATOMIC_U64_FETCH_ADD_RELAXED((((IronClosureEnvHdr *)c.env) - 1)->rc, 1);
}

/* Gives up one share of an env that may be part of a cycle (#246) and returns
 * the count before. With two shares left, the other one may belong to a capture
 * cell that this env alone holds: the pair is then unreachable, and cycle_break
 * empties the cell, which releases the cell's share. It is asked while this
 * share is still held: the other share may as well be another thread's, and
 * once this one is given up that thread can free the env (#3870). The exchange
 * gives the share up only from the count that was looked at, so the release
 * that leaves one share has always asked first. */
static uint64_t closure_share_leave(IronClosureEnvHdr *h, void *env) {
    uint64_t n = IRON_ATOMIC_U64_LOAD_ACQUIRE(h->rc);
    for (;;) {
        if (n == 2) {
            h->cycle_break(env);
            n = IRON_ATOMIC_U64_LOAD_ACQUIRE(h->rc);
        }
        if (atomic_compare_exchange_strong_explicit(&h->rc, &n, n - 1,
                                                    memory_order_acq_rel, memory_order_acquire))
            return n;
    }
}

void iron_closure_release(Iron_Closure c) {
    if (!c.env) return;
    IronClosureEnvHdr *h = ((IronClosureEnvHdr *)c.env) - 1;
    IRON_HB_BEFORE(&h->rc);
    uint64_t prev = h->cycle_break ? closure_share_leave(h, c.env)
                                   : IRON_ATOMIC_U64_FETCH_SUB_RELEASE(h->rc, 1);
    /* Unless it was the last share, another thread may have freed the env by
     * now: nothing of it is read from here on. */
    if (prev != 1) return;
    IRON_ATOMIC_FENCE_ACQUIRE();
    IRON_HB_AFTER(&h->rc);
    if (h->drop) h->drop(c.env); else iron_closure_env_free(c.env);
}

void iron_closure_end(Iron_Closure *place) {
    Iron_Closure c = *place;
    if (!c.env) return;   /* it captured nothing: nothing of it ends, and it can still be called */
    place->env = NULL;
    place->fn = iron_closure_ended;
    IRON_ENDING_ENTER(place, "Iron_Closure");
    iron_closure_release(c);
    IRON_ENDING_LEAVE();
}

/* A list of closures owns a share of each element's env. */
IRON_LIST_IMPL_CORE(Iron_Closure, Iron_Closure)
Iron_List_Iron_Closure Iron_List_Iron_Closure_clone(const Iron_List_Iron_Closure *src) {
    Iron_List_Iron_Closure dst;
    dst.storage_align = iron_list_copy_alignment(src->storage_align);
    dst.count = src->count;
    dst.capacity = src->count;
    dst.items = NULL;
    if (src->count > 0) {
        dst.items = (Iron_Closure *)IRON_LIST_ALLOC(Iron_Closure, dst.storage_align, (size_t)src->count * sizeof(Iron_Closure));
        if (!dst.items) iron_oom_abort("Iron_List_Iron_Closure_clone");
        memcpy(dst.items, src->items, (size_t)src->count * sizeof(Iron_Closure));
        for (int64_t i = 0; i < dst.count; i++) iron_closure_retain(dst.items[i]);
    }
    return dst;
}
void Iron_List_Iron_Closure_clear(Iron_List_Iron_Closure *self) {
    IRON_LIST_PIN_CHECK(self->items);
    IRON_LIST_CANCEL_SPARE(self);
    /* Releasing a function value may run the drop block of what it
     * captured, which can reach this list: the storage leaves the list
     * for the walk (IRON_LIST_WALK_BEGIN, #2009). */
    IRON_LIST_WALK_BEGIN(self);
    for (int64_t i = 0; i < _walk.count; i++) iron_closure_release(_walk.items[i]);
    IRON_LIST_WALK_END(self);
    self->items = _walk.items; self->capacity = _walk.capacity;
    IRON_SLOT_LEFT(self->items, (size_t)_walk.count * sizeof(*self->items));
    self->count = 0;
}
void Iron_List_Iron_Closure_free(Iron_List_Iron_Closure *self) {
    IRON_LIST_WALK_BEGIN(self);
    for (int64_t i = 0; i < _walk.count; i++) iron_closure_release(_walk.items[i]);
    IRON_LIST_WALK_END(self);
    IRON_LIST_FREE(__typeof__(*_walk.items), _walk.storage_align, _walk.items);
}
/* Phase 68 (Plan 68-01): ABI-FLOAT32 + ABI-UINT8 implementations.
 * Suffix matches ironc emit_type_to_c output: Float32 → "float",
 * UInt8 → "uint8_t". */
IRON_LIST_IMPL(float,       float)
IRON_LIST_IMPL(uint8_t,     uint8_t)

/* ── Collection method implementations (map, filter, reduce, forEach, sum) ── */

IRON_LIST_COLL_IMPL(int64_t, int64_t, 0)
IRON_LIST_COLL_IMPL(int32_t, int32_t, 0)
IRON_LIST_COLL_IMPL(double,  double,  0.0)
/* Phase 68 (Plan 68-01): map/filter/reduce/forEach/sum for float +
 * uint8_t.  Audio consumers rarely call these on raw sample buffers, but
 * keeping the COLL_IMPL in parity with the primitive types avoids future
 * surprise if users do. */
IRON_LIST_COLL_IMPL(float,   float,   0.0f)
IRON_LIST_COLL_IMPL(uint8_t, uint8_t, 0)
IRON_LIST_COLL_IMPL(int8_t,   int8_t,   0)
IRON_LIST_COLL_IMPL(int16_t,  int16_t,  0)
IRON_LIST_COLL_IMPL(uint16_t, uint16_t, 0)
IRON_LIST_COLL_IMPL(uint32_t, uint32_t, 0)
IRON_LIST_COLL_IMPL(uint64_t, uint64_t, 0)

/* ── Map[K, V] / Set[T] ──────────────────────────────────────────────────────
 * The hash tables are instantiated per concrete key/value type by the
 * compiler (IRON_HMAP_DEFINE / IRON_HSET_DEFINE in iron_runtime.h); the
 * runtime only provides the string hash they share. */

uint64_t iron_string_hash(const Iron_String *s) {
    if (!s) return iron_hash_u64(0);
    return iron_hash_bytes(iron_string_cstr(s), iron_string_byte_len(s));
}
