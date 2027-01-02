#ifndef IRON_RUNTIME_H
#define IRON_RUNTIME_H

/* The source site a runtime panic reports. Generated code redefines it to
 * the Iron file and line of each instruction (emit_instr); elsewhere it is
 * the C location. */
#ifndef IRON_SITE
#define IRON_SITE __FILE__, __LINE__
#endif

/* The runtime header is freestanding (#235): it includes only the headers
 * clang ships with the compiler and declares everything else itself, so
 * generated C compiles without any platform SDK. Memory, threads and
 * formatting come from the runtime library behind the iron_* functions
 * below; the runtime's own .c files include the real platform headers. */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdatomic.h>

#include "runtime/iron_errors.h"
#ifdef IRON_TASKS_VIRTUAL
#include "runtime/iron_task_locals.h"
#endif

/* ── Alignment ───────────────────────────────────────────────────────────────
 * `//iron:align=cacheline`: 128 on Apple arm64 (its cores prefetch 128-byte
 * line pairs), 64 everywhere else. */
#if defined(__APPLE__) && defined(__aarch64__)
#define IRON_CACHELINE 128
#else
#define IRON_CACHELINE 64
#endif

#if defined(__GNUC__) || defined(__clang__)
#define IRON_NORETURN __attribute__((noreturn))
#else
#define IRON_NORETURN
#endif

/* LLVM's tail recursion elimination makes wrong loops (clang 18 and 23, at
 * -O1 and above): it can write the next call's struct over an argument
 * passed in memory (byval) that the function still reads, or over the
 * caller's own variable, and it can run a function that only reads memory
 * before the call that writes it. A function that a call may lead back into
 * is marked to opt out, unless none of these can happen (self_calls.h).
 * IRON_NO_TRE_WASM is for one with a struct that only WebAssembly passes in
 * memory (emit_func_tre in emit_c.c). */
#if defined(__clang__)
#define IRON_NO_TRE __attribute__((disable_tail_calls))
#else
#define IRON_NO_TRE
#endif
#if defined(__wasm__)
#define IRON_NO_TRE_WASM IRON_NO_TRE
#else
#define IRON_NO_TRE_WASM
#endif

/* ── Debug traps: a panic stops the debugger on the Iron line (#388) ───────
 * `iron build --debug` defines IRON_DEBUG_TRAPS before including this
 * header. Every panic raised by a check of generated code (assert, an index
 * out of bounds, a division by zero, a missing map key, unwrap() of a null
 * Box, a stale pointer) then first asks iron_debug_panic_stop (iron_os.c)
 * whether a debugger is attached; when one is, the message is printed and a
 * breakpoint instruction runs before the usual panic. The checks and the
 * wrappers below are always_inline and nodebug, so that instruction lands in
 * the Iron function with the Iron line and its locals: gdb, LLDB and the
 * Visual Studio debugger all stop there. Continuing runs the normal panic
 * (message, abort). Without a debugger, or in any other build, nothing
 * changes. Clang only (the compiler of every Iron target). */
#if defined(IRON_DEBUG_TRAPS) && defined(__clang__)
#define IRON_DEBUG_TRAPS_ON 1
#if defined(_WIN32)
#define IRON_DEBUG_BREAK() __debugbreak()
#elif defined(__x86_64__) || defined(__i386__)
/* x86 reports the stop at the instruction after int3: a nop of the same
 * asm statement keeps it on the Iron line (the next instruction of the
 * inlined check may have no line, and LLDB showed line 0). */
#define IRON_DEBUG_BREAK() __asm__ volatile("int3\n\tnop")
#else
#define IRON_DEBUG_BREAK() __builtin_debugtrap()
#endif
#define IRON_CHECK_FN static inline __attribute__((always_inline, nodebug, unused))
#else
#define IRON_CHECK_FN static inline
#endif
/* Initialize even a fieldless synthetic receiver on the caller's line.
 * Keep it inline so stepping reaches the constructor on Windows. */
#if defined(__clang__)
#define IRON_DEBUG_ZERO_RECEIVER(v) __builtin_memset_inline(&(v), 0, sizeof(v))
#else
#define IRON_DEBUG_ZERO_RECEIVER(v) iron_mem_set(&(v), 0, sizeof(v))
#endif

/* True when a debugger is attached and the panic at site_file:site_line
 * (site_file NULL: no site) should stop there; the message, formatted from
 * fmt, is then printed and kept in iron_debug_panic_message. False for a
 * site with line 0 (a runtime body, not an Iron line). */
bool iron_debug_panic_stop(const char *site_file, int site_line, const char *fmt, ...);
/* The last message iron_debug_panic_stop kept, for debuggers and adapters. */
extern char iron_debug_panic_message[512];

/* ── Memory primitives (iron_os.c) ─────────────────────────────────────────
 * Every allocation and byte operation of the runtime header's inline
 * helpers and of generated code goes through these; the runtime library
 * forwards them to the platform's libc. */
void  *iron_mem_alloc(size_t size);
void  *iron_mem_calloc(size_t count, size_t size);
void  *iron_mem_realloc(void *ptr, size_t size);
void   iron_mem_free(void *ptr);
/* A cell: a small block whose size is known where it is made and where it
 * is freed (iron_cells_impl.h). The cell a payload of an enum's own type is
 * kept in is one. Aligned to 16 bytes at most; freed only by
 * iron_small_free, with the size it was made with, by any thread. */
void  *iron_small_alloc(size_t size);
void   iron_small_free(void *cell, size_t size);
/* The counters of `iron test --allocations` (#3270): nothing in any other
 * build. */
#include "runtime/iron_alloc_count.h"
/* The cells of enum variants without payload. A payload that is the enum
 * itself is kept in a cell of its own (`Node(Tree, Tree)`); the cell of a
 * variant such as `Tree.Empty` holds nothing but its tag, so every value
 * points at one constant cell for that tag instead of allocating. The table
 * is the program's, whatever library built the value: a cell in it is
 * recognised by its address, and is never written or freed. The tag is the
 * first member of an enum with payloads (`enum`, four bytes), but for the
 * enums the compiler gives no tag, whose empty value is all zero (#3480):
 * theirs is the cell of tag 0. */
#define IRON_UNIT_CELL_TAGS  32
#define IRON_UNIT_CELL_BYTES 64
typedef struct { _Alignas(16) uint32_t tag; uint8_t rest[IRON_UNIT_CELL_BYTES - 4]; } Iron_UnitCell;
extern const Iron_UnitCell iron_unit_cells[IRON_UNIT_CELL_TAGS];
#define IRON_UNIT_CELL_FITS(T, t) \
    (sizeof(T) <= IRON_UNIT_CELL_BYTES && _Alignof(T) <= 16 && sizeof(((T *)0)->tag) == 4 && \
     (unsigned)(t) < IRON_UNIT_CELL_TAGS)
#define IRON_ZERO_CELL_FITS(T) (sizeof(T) <= IRON_UNIT_CELL_BYTES && _Alignof(T) <= 16)
static inline void *iron_unit_cell(unsigned tag) { return (void *)(uintptr_t)&iron_unit_cells[tag]; }
static inline bool iron_is_unit_cell(const void *cell) {
    return (uintptr_t)cell - (uintptr_t)iron_unit_cells < sizeof(iron_unit_cells);
}

/* ── List element borrows (#543) ─────────────────────────────────────────
 * A call that receives a pointer into a growable list's element (`f(&xs[i])`,
 * an auto-addressed `f(xs[i])`, the receiver of `xs[i].m()`) pins the
 * list's buffer for its duration: growing the list past its capacity,
 * removing, inserting, popping or clearing elements, or freeing the list
 * while the buffer is pinned panics instead of leaving the pointer to freed
 * or moved memory. The pointer's generation (from iron_list_pin) ends when
 * the call returns, so a copy kept by the callee is stale afterwards. The
 * fast path of the check is one relaxed load of the pin count. */
/* A column-list row has no contiguous address. A call lends a descriptor
 * whose field projections resolve to the original columns. The generation
 * of any checked pointer to the descriptor still ends with the call. */
typedef struct IronRowRef {
    const void *place;
    const void *list;
    int64_t index;
    struct IronRowRef *next;
} IronRowRef;
void *iron_row_lend(IronRowRef *ref, void *place, const void *list, int64_t index);
void iron_row_end(IronRowRef *ref);
bool iron_row_find_slow(const void *place, IronRowRef *out);
extern _Atomic unsigned iron_row_count;
static inline bool iron_row_find(const void *place, IronRowRef *out) {
    return atomic_load_explicit(&iron_row_count, memory_order_acquire) &&
           iron_row_find_slow(place, out);
}
/* The lists in columns that a call to a C function was given in rows
 * (src/lir/emit_native_rows.c), the last one first. Each entry begins a
 * block of its own that also says where the list is; `end` puts the list
 * back, with what the function wrote to the rows. */
typedef struct IronRows {
    struct IronRows *next;
    void (*end)(struct IronRows *rows);
} IronRows;
static inline void iron_rows_end(IronRows *rows) {
    while (rows) {
        IronRows *next = rows->next;
        rows->end(rows);
        iron_mem_free(rows);
        rows = next;
    }
}

/* The element types whose lists stay in rows although they are declared
 * `layout: soa`, since C reaches one behind an address or through a function
 * value (emit_find_rows_only). A library and its program are two builds, and
 * each says here what it gives to C, before main and any initialization; a
 * list of a type they share asks when it is made. Not changed later. */
typedef struct IronRowsOnly {
    const char *type;
    struct IronRowsOnly *next;
} IronRowsOnly;
extern IronRowsOnly *iron_rows_only;
bool iron_columns_kept_slow(const char *type);
static inline bool iron_columns_kept(const char *type) {
    return !iron_rows_only || iron_columns_kept_slow(type);
}
#define IRON_ROWS_ONLY(T)                                                \
    __attribute__((constructor)) static void iron_rows_only_##T(void) {  \
        static IronRowsOnly entry = { #T, NULL };                        \
        entry.next = iron_rows_only;                                     \
        iron_rows_only = &entry;                                         \
    }

extern _Atomic uint64_t iron_list_pin_count;
/* A `for (k, v) in m` whose keys are copied by code of the program (a
 * `copy` block) cannot look a value up with the copied key, which may equal
 * another one or none (#4081). It walks the table by entry instead: a walk
 * holds the slot of every entry in the order of `keys()`. A table that
 * moves its entries takes the slots along, an entry that leaves the table
 * leaves the walk, and a walk whose table is no longer the one at hand has
 * no entry. `slots` of iron_table_walk is as long as `count`. */
typedef struct Iron_TableWalk {
    struct Iron_TableWalk *next, *prev;
    const uint8_t *st;      /* the slot states of the table: which one it is */
    int64_t        count;   /* the entries there were at the start */
    int64_t        at;      /* the next one */
    int64_t        slots[]; /* -1: the entry has left */
} Iron_TableWalk;
extern _Atomic uint64_t iron_table_walk_count;
uint8_t *iron_table_walk(const uint8_t *st, int64_t cap, int64_t count);
void     iron_table_unwalk(const void *walk);
int64_t  iron_table_walk_next(const void *walk, const uint8_t *st, int64_t cap);
bool     iron_table_is_walked(const uint8_t *st);
void     iron_table_walks_moved(const uint8_t *from, const uint8_t *to, const int64_t *slots);
void     iron_table_walks_left(const uint8_t *st, int64_t slot);
/* Is some loop walking a table, and is it this one? */
#define IRON_TABLE_WALKED(st) \
    ((st) && atomic_load_explicit(&iron_table_walk_count, memory_order_relaxed) && iron_table_is_walked(st))
/* The entry at `slot` leaves its table; every one of them for -1. */
#define IRON_TABLE_LEAVES(st, slot) \
    do { if (IRON_TABLE_WALKED(st)) iron_table_walks_left((st), (slot)); } while (0)
uint64_t iron_list_pin(const void *buf);
void     iron_list_unpin(const void *buf, uint64_t gen);
/* The same pin for an element that a call is given where it is, as a `var`
 * argument, a pointer argument or the receiver of a method that changes it.
 * A reverse() or a sort() of the list frees nothing and leaves the buffer
 * where it is, but it puts another element at the address, and the call
 * would go on with that one. So both stop under this pin
 * (IRON_LIST_ROW_CHECK), and under no other: a `for` loop over the list
 * goes on with the order as it is (#3153).
 *
 * An element of a list of interface values is given by its position
 * (IronIfaceRow): the list keeps its elements by implementor and an index
 * of their order, and the position names whatever the order has there
 * (#2884). `buf` is then the registry of the list's buffers, the same in a
 * library and in the program that links it, so either sees what the other
 * lends. A part of such an element is given by its address in the array of
 * its implementor, which a reverse leaves alone, and has the plain pin.
 *
 * `index` is that of the element: a reverse leaves the middle one of an
 * odd number where it is, and the call that has it goes on. */
uint64_t iron_list_row_pin(const void *buf, int64_t index);
void     iron_list_row_unpin(const void *buf, uint64_t gen, int64_t index);
void     iron_list_row_hold(const void *buf, int64_t index);    /* while the later operands of the call run */
void     iron_list_row_unhold(const void *buf, int64_t index);
/* Whether a reverse (else a sort) of the `count` elements puts another one
 * where a call has an element. */
bool     iron_list_row_moves(const void *buf, int64_t count, bool reversed);
bool     iron_list_row_leaves(const void *buf, size_t count, const size_t *from); /* (sort_by) */
void     iron_list_iter_pin(const void *buf);     /* a for loop over the list (#734) */
void     iron_list_iter_unpin(const void *buf);
void     iron_list_pinned_panic(const void *buf);
/* An operation was given the address `addr`, which a `*unchecked` pointer
 * holds, and its later operands are still running (#4363). The address may be
 * that of a `Box` cell or of any part of it: `unwrap()` and `Ptr.of` give
 * both, and nothing else says which. A `Box` that is freed asks whether such
 * an address lies in its cell of `size` bytes. */
void     iron_cell_use_pin(const void *addr);
void     iron_cell_use_unpin(const void *addr);
bool     iron_cell_in_use(const void *cell, size_t size);
/* What the address lies in, for the text of the stop: the cell of a `Box`,
 * the buffer of a list, a `shared` object, another block of the allocator, the
 * slots of a bounded vector. */
enum { IRON_OWNER_BOX = 1, IRON_OWNER_LIST = 2, IRON_OWNER_SHARED = 3, IRON_OWNER_BLOCK = 4,
       IRON_OWNER_VECTOR = 5 };
IRON_NORETURN void iron_cell_in_use_panic(int owner);
/* A function that was given the address `addr` (its receiver, a `var`
 * parameter) notes it here while it runs something that may free the `Box`
 * the address lies in (#4368, src/lir/cell_watch.c). The free goes on and
 * says so in the note, and the function stops where it uses the address
 * again: one that frees its own `Box` last uses nothing afterwards. A note
 * stays until the function returns. The notes lie in the frames of the
 * functions, by address in a small table, so a deep recursion adds little to
 * a free. */
typedef struct IronCellWatch {
    struct IronCellWatch *next, *prev;
    const void *addr;
    bool on;                /* in the table; only its own function reads or writes it */
    _Atomic uint8_t gone;   /* 0, or the IRON_OWNER_ that went: written by who frees, which may be another task */
} IronCellWatch;
extern _Atomic uint64_t iron_cell_watch_count;
/* Whether the program has made a `Box` or used `Ptr.of`, in any of the parts
 * it is linked from. Until then no note is taken: a library does not know
 * what its callers do, and asks for a note wherever one of them might need it. */
extern _Atomic bool iron_addresses_made;
#define IRON_ADDRESS_MADE() atomic_store_explicit(&iron_addresses_made, true, memory_order_relaxed)
void iron_cell_watch(IronCellWatch *w, const void *addr);
void iron_cell_unwatch(IronCellWatch *w);
static inline void iron_cell_watch_init(IronCellWatch *w) {
    w->on = false;
    atomic_init(&w->gone, 0);
}
#define IRON_CELL_WATCH(w, at)                                                      \
    do {                                                                            \
        if (!(w).on && atomic_load_explicit(&iron_addresses_made, memory_order_relaxed)) \
            iron_cell_watch(&(w), (at));                                           \
    } while (0)
#define IRON_CELL_UNWATCH(w)    do { if ((w).on) iron_cell_unwatch(&(w)); } while (0)
void iron_cell_gone(const void *cell, size_t size, int owner);
IRON_NORETURN void iron_cell_gone_panic(int owner);
/* The same two questions where the memory is not that of a `Box` (#4372):
 * `Ptr.of` gives an address in the buffer of a list or in a `shared` object
 * as well. The `size` bytes at `from` are about to be freed or moved
 * (iron_memory_leaves; iron_block_leaves for a whole block of the
 * allocator), or are the slots a list gives up (iron_slots_leave), with its
 * buffer or without it (`pop`, `remove`, `clear`). Who asks looks at the
 * numbers of pins and of notes first. */
void iron_memory_leaves(const void *from, size_t size, int owner);
void iron_block_leaves(const void *block);
void iron_slots_leave(const void *from, size_t size, int owner);
#define IRON_LIST_SLOTS_LEAVE(from, size) IRON_SLOTS_LEAVE(from, size, IRON_OWNER_LIST)
#define IRON_BVEC_SLOTS_LEAVE(from, size) IRON_SLOTS_LEAVE(from, size, IRON_OWNER_VECTOR)
#define IRON_SLOTS_LEAVE(from, size, owner)                                         \
    do {                                                                            \
        if (__builtin_expect((atomic_load_explicit(&iron_list_pin_count, memory_order_relaxed) | \
                              atomic_load_explicit(&iron_cell_watch_count, memory_order_relaxed)) != 0, 0)) \
            iron_slots_leave((const void *)(from), (size_t)(size), (owner));        \
    } while (0)
#define IRON_CELL_WATCHED(w)                                                        \
    do {                                                                            \
        int _gone = atomic_load_explicit(&(w).gone, memory_order_relaxed);          \
        if (__builtin_expect(_gone != 0, 0)) iron_cell_gone_panic(_gone);           \
    } while (0)
void     iron_list_lent_panic(void);              /* an element is lent by value (#2310) */
void     iron_sb_pinned_panic(void);              /* a builder in the element of a for loop (#2539) */
bool     iron_list_is_pinned(const void *buf);
bool     iron_list_is_held(const void *buf);
/* The keeps of the views a round of a `for` loop made of parts of its
 * variable (#2505). The variable of a loop over interface values is read
 * where its element lies once a method has changed the element (#2218,
 * #2473), so a view of a String or of a list in it points into what the
 * element owns at that moment, and the next change in place releases it.
 * Each such view keeps what it points into until the round ends: a String
 * is retained, the buffer of a list is pinned (a change that frees or
 * moves it stops the program, as under any pin). `head` is a slot of the
 * round, 0 while it keeps nothing. */
void     iron_view_keep_string(int64_t *head, const void *string);
void     iron_view_keep_list(int64_t *head, const void *buf);
void     iron_view_keeps_end(int64_t *head);
/* The pin of a view that is read after a call which may run a function
 * value (#2963, pin_views_over_calls in lir_optimize.c). A view is a
 * pointer and a length: which list, String or builder it reads is not
 * known where it is used, and it may start in the middle of the buffer (a
 * slice). So the pin is of the address the view starts at. While the call
 * runs, what releases or moves the block that address lies in stops the
 * program (IRON_VIEW_FREE_CHECK, asked where the runtime gives a block back
 * to the allocator), so does what a pinned list may not do when the view
 * starts where the list does, and so does what takes an element the view
 * reads out of its place or moves another there: a pop, a remove, an
 * insert, a clear (IRON_VIEW_RANGE_CHECK). An element that is assigned
 * where it is stops nothing: the view reads the new one. `slot` names
 * the pin until iron_view_unpin, 0 for a view that reads nothing; `size`
 * is the bytes of one element. */
extern _Atomic uint64_t iron_view_pin_count;
void     iron_view_pin(int64_t *slot, const void *ptr, int64_t len, size_t size);
void     iron_view_unpin(int64_t *slot);
/* The same for a slot that may hold the pin of an earlier view (#3004): that
 * one ends after the new one was taken, so that a view made of the earlier
 * one is under a pin throughout. */
void     iron_view_repin(int64_t *slot, const void *ptr, int64_t len, size_t size);
bool     iron_view_is_pinned(const void *buf);    /* a pinned view starts at `buf` */
void     iron_view_free_check(const void *block); /* `block`: what malloc returned */
/* The same of a cell of iron_small_alloc, whose size the C library does not
 * know. */
void     iron_view_cell_check(const void *cell, size_t size);
void     iron_view_range_check(const void *from, size_t bytes);
void     iron_view_pinned_panic(void);
/* A short text lies in the bytes of the String itself, so replacing the
 * String, or what holds it, frees nothing and a view of the text would read
 * the bytes of the next value (#3004): asked of the place that is written. */
void     iron_view_text_check(const void *place, size_t size);
#define IRON_VIEW_TEXT_CHECK(place, size)                                           \
    do {                                                                            \
        if (atomic_load_explicit(&iron_view_pin_count, memory_order_relaxed))       \
            iron_view_text_check((const void *)(place), (size_t)(size));            \
    } while (0)
/* The same of `count` rows of one type that change places or are written
 * where they are (`reverse()`, `sort()`, `insert()` of a bounded vector, an
 * assignment, #3081). `lv` is a place in the first row that holds the bytes
 * a view may read: a String, or a bounded vector whose elements own memory
 * (`how` has IRON_VIEW_ROWS_ANY: any view that starts there minds, and not
 * a view of bytes alone). With IRON_VIEW_ROWS_TURNED the rows are put in
 * the reverse order, which leaves the middle one of an odd number. Named by
 * type, so a view of bytes that are no text (`[UInt8; N]`) stops nothing. */
#define IRON_VIEW_ROWS_ANY    1
#define IRON_VIEW_ROWS_TURNED 2
void     iron_view_rows_check(const void *base, int64_t count, size_t stride, size_t at,
                              size_t size, int how);
void     iron_view_sort_check(const void *base, int64_t count, size_t stride,
                              int (*cmp)(const void *, const void *));
#define IRON_VIEW_ROWS_CHECK(base, count, lv, how)                                  \
    do {                                                                            \
        if (atomic_load_explicit(&iron_view_pin_count, memory_order_relaxed))       \
            iron_view_rows_check((const void *)(base), (int64_t)(count), sizeof(*(base)), \
                                 (size_t)((const char *)&(lv) - (const char *)(base)),    \
                                 sizeof(lv), (how));                                \
    } while (0)
/* The same before a `sort_by()`, which knows its order (#4113): the value at
 * from[i] goes to i, and a view of one that stays goes on. */
void     iron_view_rows_sort_check(const void *base, int64_t count, size_t stride, size_t at,
                                   size_t size, int how, const size_t *from);
#define IRON_VIEW_ROWS_SORT_CHECK(base, count, lv, how, from)                       \
    do {                                                                            \
        if (atomic_load_explicit(&iron_view_pin_count, memory_order_relaxed))       \
            iron_view_rows_sort_check((const void *)(base), (int64_t)(count), sizeof(*(base)), \
                                      (size_t)((const char *)&(lv) - (const char *)(base)), \
                                      sizeof(lv), (how), (from));                   \
    } while (0)
/* `sort()` of a list or a bounded vector of Strings: one that is in order
 * already leaves every row where it is. */
#define IRON_VIEW_SORT_CHECK(base, count, cmp)                                      \
    do {                                                                            \
        if (atomic_load_explicit(&iron_view_pin_count, memory_order_relaxed))       \
            iron_view_sort_check((const void *)(base), (int64_t)(count), sizeof(*(base)), (cmp)); \
    } while (0)
#define IRON_VIEW_RANGE_CHECK(from, bytes)                                          \
    do {                                                                            \
        if (atomic_load_explicit(&iron_view_pin_count, memory_order_relaxed))       \
            iron_view_range_check((const void *)(from), (size_t)(bytes));           \
    } while (0)
/* The `size` bytes at `from` move to `to`, one element away: the elements
 * that move, and the one whose place they take or leave. */
#define IRON_VIEW_SHIFT_CHECK(from, to, size)                                       \
    do {                                                                            \
        if (atomic_load_explicit(&iron_view_pin_count, memory_order_relaxed)) {     \
            const char *_sf = (const char *)(from), *_st = (const char *)(to);      \
            iron_view_range_check(_sf < _st ? _sf : _st,                            \
                                  (size_t)(size) + (size_t)(_sf < _st ? _st - _sf : _sf - _st)); \
        }                                                                           \
    } while (0)
/* `bv` is a bounded vector that was written: a pinned view of its elements
 * that reaches past the ones it has now, or of what lies in one of those,
 * stops the program (#3167). Asked of what is there after the write, so a
 * vector that is as long as the one before it stops nothing. */
void     iron_view_left_check(const void *data, int64_t len, int64_t cap, size_t size);
#define IRON_VIEW_LEFT_CHECK(bv)                                                    \
    iron_view_left_check((bv).data, (int64_t)(bv).len,                              \
                         (int64_t)(sizeof((bv).data) / sizeof((bv).data[0])), sizeof((bv).data[0]))
/* A value whose parts are not known by its type (an enum, an interface
 * value) was written at `place`: a pinned view that starts inside it. One
 * that starts where it does is of the elements around it. */
void     iron_view_inside_check(const void *place, size_t size);
#define IRON_VIEW_FREE_CHECK(block)                                                 \
    do {                                                                            \
        if (atomic_load_explicit(&iron_view_pin_count, memory_order_relaxed))       \
            iron_view_free_check(block);                                            \
    } while (0)
/* The pin of a list while one of its elements, or an interface value in
 * one, is lent by value to an operation (#2310, iron_heap_track.c): the
 * list may grow and other elements may be inserted and removed, and the
 * holds follow the values; everything else stops as under any pin. */
void     iron_list_grow_pin(const void *buf);
void     iron_list_grow_unpin(const void *addr);
bool     iron_list_is_grow_pinned(const void *buf);
bool     iron_list_is_pinned_hard(const void *buf);
bool     iron_builder_is_pinned(const void *buf);   /* by the round of a loop (#2539) */
bool     iron_list_grow_begin(const void *p);
void     iron_list_grow_end(const void *p, const void *q);
void     iron_list_handout_slow(const void *buf, const void *place, size_t size, const char *op);
/* Receiver pins of interface values (#650): a method dispatched on an
 * interface value other code can reach pins the value's storage for the
 * call; replacing or dropping a pinned value panics. */
void     iron_recv_pin(const void *addr);
void     iron_recv_unpin(const void *addr);
bool     iron_recv_is_pinned(const void *addr);
bool     iron_recv_pinned_in(const void *place, size_t size);
void     iron_recv_pinned_panic(void);
bool     iron_recv_pinned_was_narrowed(void);
/* The receiver pin of an element of a list of interface values lent by
 * position (`row`) is kept apart from the pins of places of interface
 * type: the element is pinned at its slot in its implementor's array,
 * where the first field of the object is too, and a write to that field
 * replaces nothing a method is running on (#2316). What moves a row or
 * puts another object in its slot checks IRON_RECV_ROW_CHECK. */
void     iron_recv_pin_at(const void *addr, int row);
void     iron_recv_unpin_at(const void *addr, int row);
bool     iron_recv_row_is_pinned(const void *slot);
bool     iron_recv_row_pinned(const void *slot, size_t size);
#define IRON_RECV_ROW_CHECK(p, n)                                                   \
    do {                                                                            \
        const void *_rc = (const void *)(p);                                        \
        if (atomic_load_explicit(&iron_list_pin_count, memory_order_relaxed) &&     \
            iron_recv_row_pinned(_rc, (n)))                                         \
            iron_recv_pinned_panic();                                               \
    } while (0)
#define IRON_RECV_PIN_CHECK(p)                                                      \
    do {                                                                            \
        const void *_rc = (const void *)(p);                                        \
        if (atomic_load_explicit(&iron_list_pin_count, memory_order_relaxed) &&     \
            iron_recv_is_pinned(_rc))                                               \
            iron_recv_pinned_panic();                                               \
    } while (0)
/* The same for a write of `n` bytes at `p` that may hold a pinned interface
 * value anywhere in them: an object, an optional, a fixed array or an enum
 * that keeps one, or a place of interface type written with a concrete
 * object (#2105). */
#define IRON_RECV_PIN_CHECK_IN(p, n)                                                \
    do {                                                                            \
        const void *_rc = (const void *)(p);                                        \
        if (atomic_load_explicit(&iron_list_pin_count, memory_order_relaxed) &&     \
            iron_recv_pinned_in(_rc, (n)))                                          \
            iron_recv_pinned_panic();                                               \
    } while (0)
/* The same for `count` elements of `size` bytes at `p` that are about to
 * be reversed: every element changes places but the middle one of an odd
 * number, which stays where it is with what a call is using in it. */
bool     iron_recv_pinned_reversed(const void *base, size_t count, size_t size);
#define IRON_RECV_PIN_CHECK_REVERSED(p, count, size)                                \
    do {                                                                            \
        if (atomic_load_explicit(&iron_list_pin_count, memory_order_relaxed) &&     \
            iron_recv_pinned_reversed((const void *)(p), (size_t)(count), (size)))  \
            iron_recv_pinned_panic();                                               \
    } while (0)
/* An interface value that a call is using as one of its implementors
 * where it is (#2849). A place of interface type keeps its implementor in
 * its own bytes, or behind a pointer it owns when the implementor is a
 * large one. Where an `is` test narrowed the place, a method that changes
 * its receiver, a `var` parameter and a pointer parameter are given an
 * address in the implementor. Code the call runs may reach the place under
 * another name and replace the value: the call would go on with the bytes
 * of another implementor read as its own type, or with a block that was
 * freed. So such a call pins the interface value for as long as it runs,
 * by its address, and what replaces or releases a pinned value stops the
 * program at the checks of a pinned receiver (IRON_RECV_PIN_CHECK and the
 * others above), as it does when the value itself is the receiver of a
 * running method: also when the value written is the same implementor,
 * which is in another block when it is a large one. `still` is whether the
 * place holds the implementor the test found when it is pinned: an operand
 * of the call that ran after the test may have replaced it. */
void     iron_narrow_pin(const void *addr, bool still);
void     iron_narrow_unpin(const void *addr);
/* The value of an optional place that a call is using where it is (#2336).
 * A method that changes its receiver, and a `var` parameter, are given the
 * address of the value: for a place of type `T?` that a null check
 * narrowed, the address of the value inside the optional. Code the call
 * runs may reach the place under another name and leave it null (an
 * assignment of `null` or of an optional that is null, of the object the
 * place is a field of, `take()`, a `reverse()` of the list it lies in),
 * and the call would go on with the bytes of no value. So such a call
 * pins the place for as long as it runs, by the address of the flag that
 * says whether the optional holds a value. A pinned flag is set when it is
 * pinned (the null check that narrowed the place holds up to the call),
 * so a pinned flag that is clear is a place left null under its call:
 * every write that may clear one looks at the pins afterwards and stops
 * the program (iron_opt_pinned_panic). A place that was given another
 * value goes on: the call sees the new value where it is, as it does for
 * a place that is not optional.
 *
 * The pins are those of the thread: the check reads the flags the calls
 * of its own thread pinned and no byte another thread may be writing. A
 * task that leaves null a place a call of another task is using does not
 * stop there; the task that pinned looks again when an `await` or a
 * `parallel` loop returns (the first point at which it can see what
 * another task wrote without a race). The thread rule rejects such a
 * write without a lock where it runs (E0380). */
#ifdef IRON_TASKS_VIRTUAL
#define iron_opt_pin_count (iron_tl()->opt_pin_count)
#else
extern _Thread_local uint32_t iron_opt_pin_count;
#endif
void     iron_opt_pin(const void *flag);
bool     iron_opt_pinned_null(void);
/* An element of a bounded vector that a call is using where it is (#2483):
 * the same pin, by the address of the vector's length and the index of
 * the element. The vector keeps its elements inline, so there is an
 * element at the address for as long as the index is below the length. A
 * shorter vector written over the vector, or over what it lies in, that
 * leaves the length at or below the index stops the program: the check
 * after such a write is IRON_OPT_PIN_CHECK, and iron_opt_unpin lets the
 * pin go by the address of the length. An operation that takes the element
 * out (`pop()`, `remove(i)`, `clear()`), or gives its slot to another one
 * (`remove(j)` and `insert(j, v)` at or before it), stops the program as
 * well (#3000): it asks before it moves anything (IRON_BVEC_SHIFT_CHECK).
 * So does a `reverse()` or a `sort()` that puts another element into the
 * slot (#3160, IRON_BVEC_REORDER_CHECK). An element that is assigned and a
 * vector at least as long assigned go on: the call sees the value now in
 * the slot.
 *
 * An entry is the address and `need`: 0 for the flag of an optional (one
 * byte, set while the place holds a value), index + 1 for the length of a
 * bounded vector (the element is there while the length is at least
 * `need`). The first IRON_OPT_PINS_INLINE entries of a thread are kept in
 * place and are written here, without a call: a call that pins is often
 * a short one. A deeper nest of calls goes out of line. */
typedef struct IronOptPin {
    const void *flag;
    uint32_t need;
    uint32_t id;    /* of a shared one (iron_elem_pins_share): its entry in the table */
} IronOptPin;
#define IRON_OPT_PINS_INLINE 32
#ifdef IRON_TASKS_VIRTUAL
#define iron_opt_pins_first ((IronOptPin *)(void *)iron_tl()->opt_pins_first)
_Static_assert(sizeof(IronOptPin) * IRON_OPT_PINS_INLINE <= sizeof(((IronTaskLocals *)0)->opt_pins_first), "pins fit");
#else
extern _Thread_local IronOptPin iron_opt_pins_first[IRON_OPT_PINS_INLINE];
#endif
void     iron_opt_pin_slow(const void *flag, uint32_t need);
void     iron_opt_unpin_slow(const void *flag);
bool     iron_opt_pinned_was_element(void);
bool     iron_opt_pinned_was_moved(void);
/* `index` is one the caller has checked against the length. */
static inline void iron_bvec_pin(const void *len, int64_t index) {
    uint32_t n = iron_opt_pin_count;
    if (n < IRON_OPT_PINS_INLINE) {
        iron_opt_pins_first[n].flag = len;
        iron_opt_pins_first[n].need = (uint32_t)index + 1;
        iron_opt_pin_count = n + 1;
    } else {
        iron_opt_pin_slow(len, (uint32_t)index + 1);
    }
}
/* The newest pin of `flag`: a call lets go what it pinned in the reverse
 * order, so of two elements of one vector the one pinned last goes first,
 * and the entry is nearly always the last one. */
static inline void iron_opt_unpin(const void *flag) {
    uint32_t n = iron_opt_pin_count;
    if (n - 1 < IRON_OPT_PINS_INLINE && iron_opt_pins_first[n - 1].flag == flag)
        iron_opt_pin_count = n - 1;
    else
        iron_opt_unpin_slow(flag);
}
/* The pins above are those of one thread, and a task that a call starts
 * and waits for may change the vector the call was given an element of.
 * A thread that starts work on another one while it has elements pinned
 * enters them in a table every thread reads (iron_elem_pins_share), until
 * the call lets them go. */
extern _Atomic uint32_t iron_shared_elem_count;
void     iron_elem_pins_share_slow(void);
static inline void iron_elem_pins_share(void) {
    if (iron_opt_pin_count) iron_elem_pins_share_slow();
}
/* The elements of a bounded vector from `index` on are about to leave
 * their slots: `gone` of them leave the vector, the others move. Whether
 * a call is using one of them, or a place inside one, where it is. */
bool     iron_bvec_shift_hits(const void *len, const void *data, size_t elem_size,
                              int64_t index, int64_t gone);
#define IRON_BVEC_SHIFT_CHECK(bv, index, gone)                                      \
    do {                                                                            \
        if ((iron_opt_pin_count ||                                                  \
             atomic_load_explicit(&iron_shared_elem_count, memory_order_relaxed)) && \
            iron_bvec_shift_hits(&(bv)->len, (bv)->data, sizeof((bv)->data[0]),     \
                                 (int64_t)(index), (int64_t)(gone)))                \
            iron_opt_pinned_panic();                                                \
    } while (0)
/* The reverse() and the sort() of an array of fixed size (#3153) and of a
 * bounded vector (#3160) of two elements or more. The elements of both are
 * pinned in the same way, and an operation that puts another element at the
 * address a call was given stops the program: `reversed` leaves the middle
 * one of an odd number where it is, a sort may move every one. */
bool     iron_elems_reordered_hit(const void *len, const void *data, size_t elem_size, bool reversed);
void     iron_elem_moved_panic(void);
#define IRON_ARRAY_REORDER_CHECK(bv, reversed)                                      \
    do {                                                                            \
        if ((iron_opt_pin_count ||                                                  \
             atomic_load_explicit(&iron_shared_elem_count, memory_order_relaxed)) && \
            iron_elems_reordered_hit(&(bv)->len, (bv)->data,                        \
                                     sizeof((bv)->data[0]), (reversed)))            \
            iron_elem_moved_panic();                                                \
    } while (0)
#define IRON_BVEC_REORDER_CHECK(bv, reversed)                                       \
    do {                                                                            \
        if ((iron_opt_pin_count ||                                                  \
             atomic_load_explicit(&iron_shared_elem_count, memory_order_relaxed)) && \
            iron_elems_reordered_hit(&(bv)->len, (bv)->data,                        \
                                     sizeof((bv)->data[0]), (reversed)))            \
            iron_opt_pinned_panic();                                                \
    } while (0)
void     iron_opt_pinned_panic(void);
/* The value of an optional that a call was given by value and reads where
 * the caller keeps it (#3068): a `T?` parameter whose value is never
 * copied (a `nocopy` object, a lock, a channel, a file) is the address of
 * the caller's place. The callee has tested it for null, and code it ran
 * since may have left the place null under another name; the read would
 * give the bytes of no value. So the read asks again, in a function that
 * may leave a place null. A call that sets the place to null and reads
 * the parameter no more goes on, and one given another value reads it. */
void     iron_lent_value_null_panic(void);
/* A place that is no optional, given where the parameter is the optional
 * of its type and borrows its argument (#3180): a `nocopy` object `M` for
 * a parameter `M?`. The parameter is the address of the caller's place, as
 * it is for an optional; the place has no flag beside its value, so the
 * address says it, with its highest bit, which no address of a process
 * has. The value lies at the start of an optional: behind either address
 * it is read the same way. `p` is the address as it was given:
 *   IRON_LENT_PLACE   the place; only its `value` is read through it
 *   IRON_LENT_FLAG    where to ask whether the place holds a value
 *   IRON_LENT_SIZE    the bytes the place has
 *   IRON_LENT_READ    the optional as a value */
#define IRON_LENT_PLAIN_BIT ((uintptr_t)1 << (sizeof(uintptr_t) * 8 - 1))
static const bool iron_lent_plain_flag __attribute__((unused)) = true;
static inline const void *iron_lent_plain(const void *place) {
    return (const void *)((uintptr_t)place | IRON_LENT_PLAIN_BIT);
}
#define IRON_LENT_IS_PLAIN(p) (((uintptr_t)(p) & IRON_LENT_PLAIN_BIT) != 0)
#define IRON_LENT_PLACE(p) ((__typeof__(p))((uintptr_t)(p) & ~IRON_LENT_PLAIN_BIT))
#define IRON_LENT_FLAG(p) (IRON_LENT_IS_PLAIN(p) ? &iron_lent_plain_flag : &(p)->has_value)
#define IRON_LENT_SIZE(p) (IRON_LENT_IS_PLAIN(p) ? sizeof((p)->value) : sizeof(*(p)))
#define IRON_LENT_READ(type, p) \
    (IRON_LENT_IS_PLAIN(p) ? (type){ .value = IRON_LENT_PLACE(p)->value, .has_value = true } : *(p))
#define IRON_LENT_VALUE_CHECK(place)                                                \
    do {                                                                            \
        const __typeof__(*(place)) *_lv = (place);                                  \
        if (__builtin_expect(!*IRON_LENT_FLAG(_lv), 0)) iron_lent_value_null_panic(); \
    } while (0)
#define IRON_OPT_PIN_CHECK()                                                        \
    do {                                                                            \
        if (iron_opt_pin_count && iron_opt_pinned_null())                           \
            iron_opt_pinned_panic();                                                \
    } while (0)
#define IRON_LIST_PIN_CHECK(p)                                                      \
    do {                                                                            \
        const void *_pc = (const void *)(p);                                        \
        if (_pc && atomic_load_explicit(&iron_list_pin_count, memory_order_relaxed) && \
            iron_list_is_pinned(_pc))                                               \
            iron_list_pinned_panic(_pc);                                            \
    } while (0)
/* The cell of a `Box` is about to be freed, before what it holds is dropped. */
#define IRON_CELL_USE_CHECK(cell, size)                                             \
    do {                                                                            \
        const void *_cu = (const void *)(cell);                                     \
        if (_cu && atomic_load_explicit(&iron_list_pin_count, memory_order_relaxed) && \
            iron_cell_in_use(_cu, (size)))                                          \
            iron_cell_in_use_panic(IRON_OWNER_BOX);                                 \
        if (_cu && (iron_opt_pin_count ||                                           \
                    atomic_load_explicit(&iron_shared_elem_count, memory_order_relaxed) || \
                    atomic_load_explicit(&iron_cell_watch_count, memory_order_relaxed))) \
            iron_cell_gone(_cu, (size), IRON_OWNER_BOX);                            \
    } while (0)
/* The same for an operation on a list kept in columns (`layout: soa`) that
 * gives its elements to C in rows and takes them back: what notes where an
 * element is goes on (#3042), where the check above ends it. */
#define IRON_LIST_COLUMNS_CHECK(p)                                                  \
    do {                                                                            \
        const void *_pc = (const void *)(p);                                        \
        if (_pc && atomic_load_explicit(&iron_list_pin_count, memory_order_relaxed) && \
            iron_list_is_held(_pc))                                                 \
            iron_list_pinned_panic(_pc);                                            \
    } while (0)
/* An operation that ends every element of a list, a map or a set (clear,
 * the free of the collection) runs the glue of each element, which may run
 * code of the program: a `drop` block, the drop of an interface value or
 * of what a function value captured (#2009). That code reaches the
 * collection under its own name. So the storage is taken out of the
 * collection first, and the glue runs on elements nothing else can reach:
 * the code sees an empty collection, never an element that has ended, and
 * whatever it does to the collection frees nothing the walk is reading.
 * A collection that holds something again when the walk is over was
 * changed by the glue of its own elements, which the checker rejects
 * where it runs (E0377): the program stops (iron_glue_changed_panic).
 *
 * IRON_LIST_WALK_BEGIN declares `_walk`, the list as it was, and leaves
 * the list empty; the walk reads `_walk.items[0 .. _walk.count)`. */
void     iron_glue_changed_panic(void);
#define IRON_LIST_WALK_BEGIN(self)                                                  \
    IRON_LIST_SLOTS_LEAVE((self)->items, (size_t)(self)->count * sizeof(*(self)->items)); \
    IRON_LIST_WALK_TAKE(self)
/* (A list kept in columns asks about its slots itself.) */
#define IRON_LIST_WALK_TAKE(self)                                                   \
    IRON_VIEW_RANGE_CHECK((self)->items, (size_t)(self)->count * sizeof(*(self)->items)); \
    IRON_LENT_BYTES_GONE((self)->items, (size_t)(self)->count * sizeof(*(self)->items)); \
    __typeof__(*(self)) _walk = *(self);                                            \
    (self)->items = NULL; (self)->count = 0; (self)->capacity = 0
#define IRON_LIST_WALK_END(self)                                                    \
    do { if ((self)->items) iron_glue_changed_panic(); } while (0)
/* ── Values that end where the program can still name them (#2805) ──────
 * At the end of the program the globals are released where they lie, and a
 * `drop` block that runs then may name the global, or a part of it. What
 * has ended is left as zero bytes (IRON_SLOT_LEFT), a function value as one
 * that can still be called or stops (iron_closure_end), and an array of
 * fixed size keeps its length (emit_value_left). The drop glue
 * notes each value it is ending (IRON_ENDING_ENTER / _LEAVE), so that an
 * assignment of such a value, which would release it a second time, stops
 * the program (IRON_ENDING_CHECK). Only the thread that releases the
 * globals keeps the notes; before that point each of these is one test. */
#ifdef IRON_TASKS_VIRTUAL
#define iron_ending_on (iron_tl()->ending_on)
#else
extern _Thread_local bool iron_ending_on;
#endif
void     iron_ending_begin(void);
size_t   iron_ending_enter(const void *place, size_t size, const char *type);
void     iron_ending_leave(size_t at);
void     iron_ending_part(const void *place, size_t size);
void     iron_ending_check(const void *place, size_t size, const char *type);
void     iron_ended_global(const void *place, size_t size);
void     iron_ending_kept_panic(void);
void     iron_closure_ended(void *env);
/* What a handle named that has ended (#2831). An object that ends while the
 * globals are being released keeps its memory, with empty contents, until
 * iron_runtime_shutdown, and a handle that lay in a global or in such an
 * object goes on naming it: a `drop` block that runs later reads an empty
 * object, or the object as it is when another handle still holds it. */
extern _Atomic bool iron_ending_any;       /* the globals are being released */
#define IRON_ENDING_ANY() atomic_load_explicit(&iron_ending_any, memory_order_relaxed)
typedef struct { uintptr_t at; size_t size; } IronEndingRange;
IronEndingRange iron_ending_range(IronEndingRange next);
void     iron_ending_global(const void *place, size_t size);
bool     iron_handle_left(const void *place, void *object, bool last);
void     iron_ending_object(void *object, void (*end)(void *), void (*left)(void *), bool runs_code);
void     iron_ending_object_coded(void *object);
void     iron_ended_handles_slow(const void *place, size_t size);
void     iron_ended_handles_reversed_slow(const void *data, size_t count, size_t size);
bool     iron_rc_in_ended(const void *place, size_t size);
/* The handle at `place` was released with the value around it, or with a
 * part of one of which another part is still to end (`last` false). */
#define IRON_HANDLE_LEFT(place, last)                                               \
    do {                                                                            \
        if (!__builtin_expect(IRON_ENDING_ANY(), 0) ||                              \
            !iron_handle_left((const void *)&(place), (void *)(place), (last)))     \
            (place) = NULL;                                                         \
    } while (0)
/* The `size` bytes at `place` are about to be assigned, which releases
 * what they own. The handles among them that
 * have ended own no share of their object, and get one for that. */
#define IRON_ENDED_HANDLES(place, size)                                             \
    do {                                                                            \
        if (__builtin_expect(IRON_ENDING_ANY(), 0))                                 \
            iron_ended_handles_slow((const void *)(place), (size));                 \
    } while (0)
#define IRON_ENDED_HANDLES_REVERSED(data, count, size)                              \
    do {                                                                            \
        if (__builtin_expect(IRON_ENDING_ANY(), 0))                                 \
            iron_ended_handles_reversed_slow((const void *)(data), (count), (size)); \
    } while (0)
#define IRON_ENDING_ENTER(place, type)                                              \
    size_t _ending = __builtin_expect(iron_ending_on, 0)                            \
        ? iron_ending_enter((const void *)(place), sizeof(*(place)), (type)) : 0
#define IRON_ENDING_LEAVE()                                                         \
    do { if (_ending) iron_ending_leave(_ending); } while (0)
/* A part of the value noted by IRON_ENDING_ENTER was released, and a later
 * part runs code: a list, a map or a handle has no note of its own (#3213). */
#define IRON_ENDING_PART(place)                                                     \
    do { if (_ending) iron_ending_part((const void *)&(place), sizeof(place)); } while (0)
#define IRON_ENDING_CHECK(place, size, type)                                        \
    do {                                                                            \
        if (__builtin_expect(iron_ending_on, 0))                                    \
            iron_ending_check((const void *)(place), (size), (type));               \
    } while (0)
/* A slot that a list or a bounded vector gives up (pop, the last slot after
 * a remove, every slot of a clear) is left holding bytes that own nothing
 * (#2772). A view does not follow its container: a `for` loop over a view
 * taken before the element left still reaches the slot, and the keep of
 * its round is taken from the bytes there (keep_for_round, #2759). The
 * bytes of the element that left name what its new owner has released
 * since. All zero is, for every type, a value with no count to retain, no
 * buffer to pin and no cell to hold. A slot that is filled again holds an
 * element again. */
#define IRON_SLOT_LEFT(place, bytes)                                                \
    do {                                                                            \
        size_t _left_n = (size_t)(bytes);                                           \
        IRON_VIEW_RANGE_CHECK(place, _left_n);                                      \
        if (_left_n) __builtin_memset((void *)(place), 0, _left_n);                 \
    } while (0)
/* The same check for an operation that takes the holds along (#2310): an
 * insert, which shifts the elements behind the index and may grow the
 * list. Only a pin that is not the pin of an element lent by value stops
 * it. */
#define IRON_LIST_GROW_CHECK(p)                                                     \
    do {                                                                            \
        const void *_pc = (const void *)(p);                                        \
        if (_pc && atomic_load_explicit(&iron_list_pin_count, memory_order_relaxed) && \
            iron_list_is_pinned_hard(_pc))                                          \
            iron_list_pinned_panic(_pc);                                            \
    } while (0)
/* For the reverse() and the sort() of a list of `count` elements: stopped
 * only while a call has an element of it where it is, and that element goes
 * elsewhere (iron_list_row_pin). */
#define IRON_LIST_ROW_CHECK(p, count, reversed)                                     \
    do {                                                                            \
        const void *_pc = (const void *)(p);                                        \
        if (_pc && atomic_load_explicit(&iron_list_pin_count, memory_order_relaxed) && \
            iron_list_row_moves(_pc, (int64_t)(count), (reversed)))                 \
            iron_list_pinned_panic(_pc);                                            \
    } while (0)
/* And for `pop()` and `remove(i)`, which hand the `size` bytes at `place`
 * to a new owner: under the pin of an element lent by value the element
 * may go unless it is the one that is lent, or holds it (the stop of
 * IRON_HANDOUT_CHECK; `op` is the name of the method). `buf` is what the
 * list is pinned by. */
#define IRON_LIST_HANDOUT_CHECK(buf, place, size, op)                               \
    do {                                                                            \
        const void *_pc = (const void *)(buf);                                      \
        if (_pc && atomic_load_explicit(&iron_list_pin_count, memory_order_relaxed)) \
            iron_list_handout_slow(_pc, (const void *)(place), (size), (op));       \
    } while (0)
/* The subject of a `match` whose arm reads a payload where the subject
 * keeps it (#1994). While such an arm runs, the place the subject was read
 * from is held: when the value in it is released there (the place is
 * assigned, or what it lies in is replaced or freed, by anything the arm
 * runs), the release is put off and the value is parked until every arm
 * that was reading it has ended. `key` names the arm (the address of its
 * copy of the subject). iron_match_unhold returns the parked value when
 * this arm was the last one reading it: the caller releases what it owns
 * and gives the block back with iron_match_parked_free. */
extern _Atomic uint64_t iron_match_hold_count;
extern _Atomic uint64_t iron_payload_gen_count;     /* described below, with the payload generations */
void   iron_match_hold(const void *place, const void *key);
/* The same hold taken by a round of a `for` loop on a part of its element
 * (#2326), `size` bytes: what is released at the place waits for the end
 * of the round, so the guard of the round does not count there, nor for
 * what is released there afterwards, which is another value (#2382). */
void   iron_match_hold_round(const void *place, const void *key, size_t size);
/* The same hold taken by a round of a loop over a view (#2759). A view
 * pins nothing, so the bytes it covers may move or be freed and the
 * address may come to hold a value of another type. This hold waits only
 * for a release, at `place`, of `size` bytes that name what the round's
 * copy of the part names: `same(place, key)`, a function written for the
 * type of the part, which compares what the value owns and reads nothing
 * behind the bytes. That is the value the round read, and it is parked
 * until the round ends. Anything else released there is not the round's.
 * The hold stops no `take()`, `pop()` or `remove()`: what the round reads
 * is kept by the pins of the round wherever the value goes.
 *
 * A value that was changed where it is since the round started no longer
 * names all of that (#2774). `type` is the C type of the part and `pins`
 * the walk of what a round pins in one: it asks `seen(part, arg)` of each
 * such part and answers true at the first that does. What is released as
 * the same type and owns something the round's copy names as well waits
 * like the value itself. */
typedef bool (*IronPartSeen)(const void *part, const void *arg);
typedef bool (*IronPinsOf)(const void *value, IronPartSeen seen, const void *arg);
void   iron_match_hold_round_view(const void *place, const void *key, size_t size,
                                  bool (*same)(const void *place, const void *key),
                                  const char *type, IronPinsOf pins);
/* The hold of a round for a list stage over an array of fixed size or a
 * bounded vector (#2670). The stage keeps what each element owns by its
 * pins and counts wherever the value goes, so this hold parks what is
 * released at the place and stops no `take()`, `pop()` or `remove()`: it
 * lets go of a value that is handed out, and of the place with it. */
void   iron_match_hold_stage(const void *place, const void *key, size_t size);
void  *iron_match_unhold(const void *key);
/* The same hold for a round of a `for` loop over a list of interface
 * values (#2218). `place` is the element's entry in the order of the list.
 * `copy`, when not NULL, is the round's copy of an implementor the list
 * keeps in a column (`size` bytes): the variable reads it there, so that
 * an assignment of another element, which may move the element in its
 * column or give its slot to another value, changes nothing the round
 * reads. The copy owns nothing. Two things keep what it names:
 *   - an assignment of the element parks the value it replaces until the
 *     round ends (as for any hold), and the copy goes on naming it;
 *   - a method that changes the element where it is ends with
 *     IRON_ROUND_REFRESH, which copies the element again, so the round
 *     reads what the method left, as it would reading the column.
 * A round that starts while such a method is running on its element reads
 * the column itself (no copy): the receiver pin of the method stops
 * whatever would move or replace the element.
 * For an implementor that lies in the interface value, `copy` is the
 * bytes of the loop variable itself (#2327): the variable is the copy,
 * and IRON_ROUND_REFRESH leaves it as the method left the element. */
void   iron_round_hold(const void *place, const void *key, void *copy, size_t size);
/* The operation `key`, which is given the variable of a `for` loop or a
 * part of it, has taken its hold or its guards on the element. The holds
 * of the round have their keys in the `size` bytes at `slot`: where one of
 * them has parked what the round reads, the element holds another value by
 * now, and nothing of the operation stays on it (#2517). */
void   iron_lent_of_round(const void *key, const void *slot, size_t size);
/* Asked before that, where the key takes the bytes of the value: is what
 * the round read at `place` parked? The key then takes what the operation
 * is given, and not the value that lies at `place` now. */
bool   iron_lent_left_round(const void *place, const void *slot, size_t size);
void   iron_round_refresh_slow(const void *place, const void *element);
#define IRON_ROUND_REFRESH(place, element)                                          \
    do {                                                                            \
        if (atomic_load_explicit(&iron_match_hold_count, memory_order_relaxed))     \
            iron_round_refresh_slow((const void *)(place), (const void *)(element)); \
    } while (0)
/* The same hold for an arm of a type match that reads its subject, a local
 * binding, through a view of its own (#2019). `*view` points at the
 * binding (`base`, `size` bytes; `place` is the interface value in it,
 * the address its release goes by). When the value is parked, the whole
 * of the binding is copied and `*view` is moved to the copy, so the arm
 * goes on reading the value it matched as the type it matched. The key of
 * the hold is `view`.
 *
 * `*gen` is the generation of the checked pointers made from the view
 * while it is at the subject (#2024): 0 until the first one is made
 * (iron_match_view_gen), ended and set back to 0 when the value is parked,
 * since such a pointer refers to the place, which then holds another value,
 * and ended by the arm when it ends (iron_match_view_gen_end). A pointer
 * made from the view after the value was parked refers to the parked
 * value and takes the generation of the arm's scope. */
void   iron_match_hold_view(const void *place, void **view, const void *base, size_t size,
                            uint64_t *gen);
void   iron_match_parked_free(void *parked, size_t align);
uint64_t iron_match_view_gen_new(uint64_t *gen);
static inline uint64_t iron_match_view_gen(uint64_t *gen) {
    return *gen ? *gen : iron_match_view_gen_new(gen);
}
void   iron_match_view_gen_end(uint64_t *gen);
bool   iron_match_park_slow(void *place, size_t size, size_t align, const char *type);
/* `type` names the C type of the value in the release glue of that type: a
 * round of a loop over a view reads the bytes as its own type only when
 * they are released as that type (#2774). */
static inline bool iron_match_park_as(void *place, size_t size, size_t align, const char *type) {
    return atomic_load_explicit(&iron_match_hold_count, memory_order_relaxed) &&
           iron_match_park_slow(place, size, align, type);
}
static inline bool iron_match_park(void *place, size_t size, size_t align) {
    return iron_match_park_as(place, size, align, NULL);
}
/* The same for a value that is not kept at `place` in the form the arms
 * read (an element of a list of interface values, kept in the array of its
 * implementor; `place` is its entry in the list's order, the address a
 * view of the element is held by): `value` is the element as an interface
 * value that owns it, and a copy of those bytes is what is parked. False
 * when no arm holds the place: the caller still owns `value`. */
bool   iron_match_park_value_slow(void *place, const void *value, size_t size, size_t align);
static inline bool iron_match_held_any(void) {
    return atomic_load_explicit(&iron_match_hold_count, memory_order_relaxed) != 0;
}
/* A value of `size` bytes at `from` was copied to `to` and will be
 * released there (the element an assignment replaces): the holds on it
 * and on places inside it follow. */
void   iron_match_moved_slow(const void *from, const void *to, size_t size);
#define IRON_MATCH_MOVED(from, to, size)                                             \
    do {                                                                            \
        if (atomic_load_explicit(&iron_match_hold_count, memory_order_relaxed))     \
            iron_match_moved_slow((const void *)(from), (const void *)(to), (size)); \
    } while (0)
/* The value in the place `from` leaves it for `to`, to be released there
 * once the place holds its next value: a `drop` block that the release
 * runs then finds that value under the name of the place (#2805). */
#define IRON_REPLACED(from, to, slot)                                               \
    do {                                                                            \
        if (atomic_load_explicit(&iron_match_hold_count, memory_order_relaxed))     \
            iron_replaced_slow((const void *)(from), (const void *)(to),            \
                               sizeof(*(to)), (const void *)(slot));                \
        *(to) = *(from);                                                            \
    } while (0)
/* The guards of a value an operation was lent (iron_lent_guard) answer for
 * its release where it lay. While the value waits in `slot`, or in the
 * bytes at `to` that `slot` owns, a check of an address in it is also a
 * check of the address it left: a guard on more than the value that moved
 * stays where it is. IRON_REPLACED_END is after the release: the guards
 * that moved with the value end with it, before the slot holds another. */
#ifdef IRON_TASKS_VIRTUAL
#define iron_lent_left_count (iron_tl()->lent_left_count)
#else
extern _Thread_local size_t iron_lent_left_count;
#endif
void   iron_replaced_slow(const void *from, const void *to, size_t size, const void *slot);
void   iron_lent_left_end(const void *slot);
#define IRON_REPLACED_END(slot)                                                     \
    do { if (iron_lent_left_count) iron_lent_left_end((const void *)(slot)); } while (0)
/* The `size` bytes at `from` were moved to `to` inside the buffer they are
 * kept in, which stays where it is (`remove` and `insert` on a bounded
 * vector shift the elements behind the index, #2045): the holds on those
 * values and on places inside them follow each value to its new address,
 * and a view that reads one of them there is moved with it. */
void   iron_match_shifted_slow(const void *from, const void *to, size_t size);
#define IRON_MATCH_SHIFTED(from, to, size)                                           \
    do {                                                                            \
        if (atomic_load_explicit(&iron_match_hold_count, memory_order_relaxed))     \
            iron_match_shifted_slow((const void *)(from), (const void *)(to), (size)); \
        IRON_VIEW_SHIFT_CHECK(from, to, size);                                      \
    } while (0)
/* The `count` values of `size` bytes each at `base` are about to be put
 * in the reverse order where they are (`reverse()` of a list, of an array
 * of fixed size, of a bounded vector, of one column of a list kept in
 * columns, of the order of a list of interface values; #2020). The buffer
 * stays where it is, so no pin of the list sees it: the holds on those
 * values and on places inside them follow each value to its new address,
 * and a view that reads one of them there is moved with it. */
void   iron_match_reversed_slow(const void *base, size_t count, size_t size);
#define IRON_MATCH_REVERSED(base, count, size)                                       \
    do {                                                                            \
        if (atomic_load_explicit(&iron_match_hold_count, memory_order_relaxed))     \
            iron_match_reversed_slow((const void *)(base), (count), (size));        \
    } while (0)
/* What a reverse in place of `count` (more than one) values owes before it
 * moves them: an interface value among them, or inside one, may not be the
 * receiver of a running method, which would go on with the bytes of
 * another value (the stop of IRON_RECV_PIN_CHECK_IN); nor may a call have
 * one of them, or a part of one, where it is (the stop of
 * IRON_LIST_ROW_CHECK, `base` being the buffer of the list; a list kept in
 * columns asks for itself); the pointers made
 * into the payloads of those values end, as they do when a value is
 * replaced; and the holds follow. Three relaxed loads and one branch when
 * nothing is pinned, pointed into or held; the rest is out of line. */
void   iron_list_reversing_slow(const void *base, size_t count, size_t size);
#define IRON_LIST_REVERSING(base, count, size)                                       \
    do {                                                                            \
        if ((count) > 1 &&                                                          \
            (atomic_load_explicit(&iron_list_pin_count, memory_order_relaxed) |     \
             atomic_load_explicit(&iron_payload_gen_count, memory_order_relaxed) |  \
             atomic_load_explicit(&iron_match_hold_count, memory_order_relaxed)))   \
            iron_list_reversing_slow((const void *)(base), (size_t)(count), (size)); \
    } while (0)
/* The same before a sort_by, for the order in which the value at from[i]
 * goes to i; the list asks for the elements lent by position itself. */
void   iron_list_permuting(const void *base, size_t count, size_t size, const size_t *from);
/* `place.take()` on an optional kept in a field, an element, a `var`
 * parameter or a global (#1473) moves the `size` bytes at `place` to a
 * new owner. A hold on the place, or on a place inside it, belongs to an
 * operation that is reading the value where it is and that the parking
 * above keeps alive only for a release at this address: the move stops
 * the program instead (iron_take_held_panic). */
void   iron_take_held_panic(void);
bool   iron_match_held_in(const void *place, size_t size);
#define IRON_TAKE_CHECK(place, size)                                                \
    do {                                                                            \
        if (atomic_load_explicit(&iron_match_hold_count, memory_order_relaxed) &&   \
            iron_match_held_in((const void *)(place), (size)))                      \
            iron_take_held_panic();                                                 \
    } while (0)
/* `remove(i)` and `pop()` on a bounded vector hand the element to a new
 * owner (#2045), which is the same move: a hold on the element, or on a
 * place inside it, stops the program (iron_element_held_panic; `op` is
 * the name of the method). The elements that only shift keep their holds
 * (IRON_MATCH_SHIFTED). */
void   iron_element_held_panic(const char *op);
#define IRON_HANDOUT_CHECK(place, size, op)                                         \
    do {                                                                            \
        if (atomic_load_explicit(&iron_match_hold_count, memory_order_relaxed) &&   \
            iron_match_held_in((const void *)(place), (size)))                      \
            iron_element_held_panic(op);                                            \
    } while (0)
/* A part of a held value that nothing keeps (#2320). An operation that is
 * lent a value reads a copy of its bytes (the key of its hold), and what
 * the value owns is retained or pinned from that copy (#2032). A part
 * whose release runs code or gives a resource back (an object with a
 * `drop` block, a lock, a channel) cannot be kept that way: there is one
 * of it, and its release cannot be put off without changing when a `drop`
 * block runs. So the bytes the copy was made from are guarded while the
 * hold is armed: releasing such a part there, or moving it out, stops the
 * program (iron_lent_guarded_panic; `take()`, `pop()` and `remove()` stop
 * with their own panic). The checks are written where a value of a type
 * that is or holds such a part is released or moved, and ask whether its
 * bytes are a part of guarded ones (iron_lent_guarded_in): bytes that hold
 * the whole of a guarded value are not, since replacing the whole value
 * parks it as before. The guard ends with the hold.
 * `key` is the key of the hold; iron_match_unhold ends its guards. */
extern _Atomic uint64_t iron_lent_guard_count;
/* Whether any bytes are guarded. In a program whose code guards none this
 * is 0 (emit_pin_questions in emit_c.c), and what asks it is gone. */
#define IRON_LENT_GUARDS() (atomic_load_explicit(&iron_lent_guard_count, memory_order_relaxed) != 0)
void   iron_lent_guard(const void *key, const void *addr, size_t size);
/* The same for an object a list of interface values keeps in the array of
 * its implementor, which an operation or a round of a `for` loop reads a
 * copy of: any byte of it counts, also when the part is all of it. */
void   iron_lent_guard_object(const void *key, const void *addr, size_t size);
/* The cell of a large implementor that an operation or a round reads a
 * copy of (`<Iface>_lent_take`, #2891), when the implementor is or holds
 * such a part. The copy is the bytes of the cell: it keeps a String, a
 * handle, a list by what it owns, a lock and a channel by a count, and
 * runs no `drop` block. The cell is guarded as the bytes of a small
 * variant are, by the copy (`key`) until `_lent_untake` frees it: with
 * `how` IRON_LENT_CELL_OPERATION as by the hold of an operation (every
 * release of such a part there counts, iron_lent_guard), with
 * IRON_LENT_CELL_ROUND as by the guard of a round (only a release that
 * runs a `drop` block, iron_lent_guard_round). Any byte of the cell
 * counts, as for an object a list keeps (iron_lent_guard_object): the
 * implementor can be all of its only field, and the cell is released
 * whole by the drop of its interface value, which is parked where a hold
 * is on its place (the drop then runs when the hold ends, after the copy
 * is freed) and otherwise would run the `drop` block under the copy. With
 * IRON_LENT_CELL_LOOP the cell was copied by a loop over an array of fixed
 * size or a bounded vector that guards its elements where the array lies
 * (iron_lent_guard_span, #2398), and is guarded as those are: like a
 * round, from the start of the loop until the round of its element has
 * read its variable for the last time. `owner` is the interface value in
 * the loop's copy that was pointed at the copy of the cell; at the start
 * of the round of an element, IRON_LENT_GUARD_CELLS_NEXT hands the guards
 * of the cells owned from the bytes of that element in the loop's copy
 * (and from the copies of those cells) to the key of the round, or ends
 * them where the round keeps no guard, as iron_lent_guard_span_next does
 * for the element itself. With IRON_LENT_CELL_NONE nothing is guarded: the
 * copy of a loop that does not guard its elements (#2136).
 * IRON_LENT_CELL_SUBJECT is for the cell of the value a type match is lent
 * (#2972): guarded as by the hold of an operation, and not recorded against
 * a change (`<Iface>_lent_cells` leaves iron_lent_copy_guard out), as the
 * bytes of a small variant are for such a hold. */
#define IRON_LENT_CELL_OPERATION 0
#define IRON_LENT_CELL_ROUND     1
#define IRON_LENT_CELL_NONE      2
#define IRON_LENT_CELL_LOOP      3
#define IRON_LENT_CELL_SUBJECT   4
void   iron_lent_guard_cell(const void *key, const void *addr, size_t size, int how,
                            const void *owner);
void   iron_lent_guard_cells_next(const void *element, size_t size, const void *key);
#define IRON_LENT_GUARD_CELLS_NEXT(element, size, key)                              \
    do {                                                                            \
        if (IRON_LENT_GUARDS())                                                     \
            iron_lent_guard_cells_next((const void *)(element), (size_t)(size),     \
                                       (const void *)(key));                        \
    } while (0)
/* An object declared `nocopy` that is changed where it is (#2391). An
 * operation that was lent an interface value reads a copy of its bytes.
 * When the value is or holds an object declared `nocopy`, the copy is a
 * second set of bytes of an object there is one of, and a method that changes
 * the object where the owner keeps it would leave the operation reading
 * it as it was (told that a connection is usable after it was closed). So
 * the bytes the copy was made from are recorded for as long as the hold
 * is armed (the implementor where the value keeps it inline; the element
 * of a list of interface values in the array of its implementor), and a
 * method that changes its receiver, of a type that is or holds such a
 * part, asks at its head whether its receiver lies inside recorded bytes:
 * the program stops (iron_lent_changed_panic). A value kept behind a
 * pointer is read where it is and is not recorded. The entry ends with
 * the guards of its key. */
void   iron_lent_copy_guard(const void *key, const void *addr, size_t size);
/* The same for the bytes of an object declared `nocopy`: an assignment
 * that replaces a value which holds such an object asks whether recorded
 * bytes of one lie in its target (IRON_LENT_REPLACE_CHECK, #2420). */
void   iron_lent_copy_guard_object(const void *key, const void *addr, size_t size);
void   iron_lent_copy_ends_replaced(const void *key);
bool   iron_lent_copy_replaced(const void *place, size_t size);
/* The record of an interface value (iron_lent_copy_guard) is no reason to
 * stop when the value is replaced: the operation goes on with the one it
 * was given. It ends there (#2577), so that the value that lies in those
 * bytes next may be changed. IRON_REPLACED_END ends it for an assignment,
 * unless something was handed out while the old value was released (a `drop`
 * block may take a part out of it and store that again), and
 * IRON_LENT_BYTES_GONE for a list that is emptied or freed.
 * IRON_LENT_VALUE_ENDS is for what stores or clears with none of them and
 * runs no code of the program to release the value.
 * A value that is handed out (`pop()`, `remove(i)`, `take()`) goes on
 * elsewhere (IRON_LENT_VALUE_OUT, and the handout checks below): the objects
 * in it are known by their value from there on (iron_lent_copy_guard_in,
 * #4254), and a record that does not know its objects stays where it is, as
 * the value may come back. Both end when the result is thrown away by the
 * statement: IRON_LENT_OUT_WAITS before it is released, which speaks for the
 * last value this thread was handed, and
 * IRON_LENT_OUT_ENDS after that, as IRON_REPLACED_END does. So every `pop()` and `remove(i)` of a
 * type whose values are recorded says which one that is, with a NULL place
 * for a value no record is of. */
void   iron_lent_value_ends(const void *place, size_t size);
void   iron_lent_value_out(const void *place, size_t size);
void   iron_lent_out_waits(void);
void   iron_lent_out_ends(void);
#define IRON_LENT_VALUE_ENDS(place, size)                                           \
    do {                                                                            \
        if (IRON_LENT_GUARDS())                                                     \
            iron_lent_value_ends((const void *)(place), (size_t)(size));            \
    } while (0)
#define IRON_LENT_VALUE_OUT(place, size)                                            \
    do {                                                                            \
        if (IRON_LENT_GUARDS())                                                     \
            iron_lent_value_out((const void *)(place), (size_t)(size));             \
    } while (0)
#define IRON_LENT_OUT_WAITS()                                                       \
    do {                                                                            \
        if (IRON_LENT_GUARDS()) iron_lent_out_waits();                              \
    } while (0)
#define IRON_LENT_OUT_ENDS()                                                        \
    do {                                                                            \
        if (iron_lent_left_count) iron_lent_out_ends();                             \
    } while (0)
#define IRON_LENT_REPLACE_CHECK(place, size)                                        \
    do {                                                                            \
        if (IRON_LENT_GUARDS() &&                                                   \
            iron_lent_copy_replaced((const void *)(place), (size)))                 \
            iron_lent_changed_panic();                                              \
    } while (0)
/* The bytes of the whole value an operation reads a copy of, when it
 * holds an object declared `nocopy`: a method of an array of fixed size
 * or of a bounded vector that lies in them and moves or removes its
 * elements (`reverse`, `sort`, `pop`, `remove`, `insert`, `take`) would
 * leave the operation reading the array as it was arranged
 * (IRON_LENT_REARRANGE_CHECK, #2420). */
void   iron_lent_copy_guard_place(const void *key, const void *addr, size_t size);
/* The same for an operation that is given a view of the `count` elements of
 * `element` bytes at `addr` (#3688): the bytes are those of elements alone,
 * or of some of them, and not of the array they lie in. The array whose
 * elements move holds them, and its elements have that size (`element` of
 * iron_lent_copy_rearranged). One around it moves them as a whole. */
void   iron_lent_copy_guard_view(const void *key, const void *addr, size_t element, size_t count);
bool   iron_lent_copy_rearranged(const void *place, size_t size, size_t element);
#define IRON_LENT_REARRANGE_CHECK(place, size, element)                             \
    do {                                                                            \
        if (IRON_LENT_GUARDS() &&                                                   \
            iron_lent_copy_rearranged((const void *)(place), (size), (element)))    \
            iron_lent_changed_panic();                                              \
    } while (0)
bool   iron_lent_copy_holds(const void *place, size_t size);
void   iron_lent_changed_panic(void);
/* The same with the C name of the type of what is at `place`: an object that
 * was handed out (iron_lent_copy_guard_in) is known by its type and value. */
bool   iron_lent_copy_holds_of(const void *place, size_t size, const char *type);
#define IRON_LENT_CHANGE_CHECK_OF(place, size, type)                                \
    do {                                                                            \
        if (IRON_LENT_GUARDS() &&                                                   \
            iron_lent_copy_holds_of((const void *)(place), (size), (type)))         \
            iron_lent_changed_panic();                                              \
    } while (0)
#define IRON_LENT_CHANGE_CHECK(place, size)                                         \
    do {                                                                            \
        if (IRON_LENT_GUARDS() &&                                                   \
            iron_lent_copy_holds((const void *)(place), (size)))                    \
            iron_lent_changed_panic();                                              \
    } while (0)
/* The same for a value that is or holds a list, a map, a set or a `Box`
 * (#2384). The bytes an operation is given a copy of do not copy those:
 * the operation reads the plain fields as they were at the call and what
 * the list holds as it is when it reads, two answers in one value once a
 * method has changed the value where it is kept. The bytes the copy was
 * made from are recorded as above (also the cell of a large implementor
 * that is copied for the operation), and a method that changes its
 * receiver, of an implementor of an interface or of an object one holds
 * by value that is or holds such a part, asks before each statement that
 * hands one to code the build does not write (a function of C, one of a
 * library: emit_fn_change_sites in emit_c.c), or at its head where that
 * statement cannot be told. A statement of Iron that writes there asks by
 * the address it writes to (IRON_LENT_WRITE_CHECK, #2876) and by nothing
 * else (#2878). */
IRON_NORETURN void iron_lent_list_changed_panic(void);
#define IRON_LENT_LIST_CHANGE_CHECK(place, size)                                    \
    do {                                                                            \
        if (IRON_LENT_GUARDS() &&                                                   \
            iron_lent_copy_holds((const void *)(place), (size)))                    \
            iron_lent_list_changed_panic();                                         \
    } while (0)
/* The same question asked once, at the head of a method, for the
 * statements of the method that may hand such a part on (#2384):
 * each of them tests the answer. Whatever is lent while a statement of
 * the method runs was lent when the method was entered, since a call that
 * was lent the value after that has returned before the method goes on;
 * and the value is not assigned whole while a method runs on it (the pin
 * of its receiver). */
#define IRON_LENT_HIT(place, size)                                                  \
    (IRON_LENT_GUARDS() &&                                                          \
     iron_lent_copy_holds((const void *)(place), (size)))
#define IRON_LENT_LIST_CHANGE_AT(hit)                                               \
    do {                                                                            \
        if (__builtin_expect((hit), 0)) iron_lent_list_changed_panic();             \
    } while (0)
/* The lists a call reads through a copy of the value that owns them
 * (#2876). A value that owns a list, a map, a set or a `Box` and is given
 * by value is read from a copy of its bytes: the plain fields as they
 * were at the call, the elements of the list where the owner keeps them.
 * The stop of #2384 is asked by the methods of the value, by where its
 * bytes lie; a write that reaches the elements another way (a plain
 * object whose fields are assigned by name, a list handed to a `var`
 * parameter before the call, a place narrowed by `is`, a value lent from
 * a copy of where it is kept, a pointer `unwrap()` gave) is not seen by
 * that key. So the bytes the call reads without a copy of its own are
 * recorded for as long as its keep lasts: the elements of each list of
 * the value and the cell of each `Box` (IRON_LENT_RANGE_PIN, written by
 * emit_lent_stmt beside each pin). The walk that pins is shared with the
 * round of a `for` loop and the arm of a type match, which record
 * nothing: the keep of an operation names its slot in iron_lent_walk_key
 * while it walks, the entries are recorded under that key, and the end of
 * the keep takes back every entry of its key (IRON_LENT_RANGES_END; a
 * keep that recorded nothing finds none). A statement that writes into
 * memory that may be such bytes asks first (IRON_LENT_WRITE_CHECK, the
 * address it writes to; emit_lent_write_checks in emit_c.c) and stops the
 * program as the method of #2384 does. A push that fits the capacity is
 * not asked: the call reads the count it was given.
 * The record is that of the thread: a keep ends on the thread it started
 * on and a check reads only what its own thread lent. What another thread
 * does to those bytes counts when the program orders it after the start of
 * the call and before something the call goes on from (#3029, #3088). So a
 * thread tells what is in force, and what it was told itself, to whoever
 * goes on from it: the task it starts, who receives the message it sends,
 * who sends into the place it made free in a full channel, the turns of a
 * parallel `for` (iron_lent_tell). Who was told of an entry and writes it
 * notes that, and tells it on the same ways: to who waits for the task, at
 * an `await`, the end of the loop or of the pool it ran on, and to who
 * receives its message. The thread whose entry it is stops there when it is
 * still in force (iron_lent_learn). A thread that was never told of an
 * entry wrote before the call, or beside it with nothing that orders the
 * two, and notes nothing. So a stop always names a write that was made
 * while the call ran, and an `await`, or a message of the only sender,
 * stops in every run or in none. Where several tasks send into one channel
 * the program itself leaves open whose message comes first, and with it at
 * which `recv` the stop is, or whether the call waits for it at all. A lock
 * and an atomic number tell nothing: who takes a lock does not wait for a
 * certain other holder, and whether a write was before or after it is a
 * matter of speed.
 * Where the block that starts a task always waits for it
 * (iron_lent_task_awaited, set just before the start by the generated
 * code), and in the turns of a parallel `for`, every entry of the starter
 * is in force for as long as the task runs, and the write stops the program
 * where it is made.
 * The check is one comparison of the address with the bounds of the
 * thread's entries, which no address meets while nothing is lent that
 * way; an address inside the bounds asks the entries. */
#ifdef IRON_TASKS_VIRTUAL
#define iron_lent_walk_key    (iron_tl()->lent_walk_key)
#define iron_lent_range_count (iron_tl()->lent_range_count)
#define iron_lent_range_lo    (iron_tl()->lent_range_lo)
#define iron_lent_range_span  (iron_tl()->lent_range_span)
#else
extern _Thread_local const void *iron_lent_walk_key;
extern _Thread_local uint32_t  iron_lent_range_count;
extern _Thread_local uintptr_t iron_lent_range_lo;
extern _Thread_local uintptr_t iron_lent_range_span;
#endif
void iron_lent_range_pin(const void *key, const void *addr, size_t size);
void iron_lent_ranges_end(const void *key);
bool iron_lent_range_hit(const void *addr);
#ifdef IRON_TASKS_VIRTUAL
#define iron_lent_task_awaited (iron_tl()->lent_task_awaited)
#define iron_lent_written_by   (iron_tl()->lent_written_by)
#else
extern _Thread_local bool iron_lent_task_awaited;
extern _Thread_local const char *iron_lent_written_by;  /* for the text of the stop, or NULL */
#endif
#define IRON_LENT_BY_TASK    "written by a task that was waited for here"
#define IRON_LENT_BY_MESSAGE "written by a task before the channel let this one go on here"
/* What this thread knows, for another one: NULL when that is nothing, and
 * otherwise given back with iron_lent_told_free. */
void *iron_lent_tell(void);
void iron_lent_told_free(void *told);
void *iron_lent_told_again(void *told);        /* the same, for a second holder */
/* This thread goes on from what `told` says: whether an entry of its own
 * that is in force was written. The caller then lets go of what it holds
 * and calls iron_lent_learned_stop. */
bool iron_lent_learn(const void *told);
IRON_NORETURN void iron_lent_learned_stop(const char *how);
/* `*into` says what it said and what `told`, which is given up, says. */
void iron_lent_told_add(void **into, void *told);
/* The body of a task runs between these two; `stop` as
 * iron_lent_awaited_take answered where it was started. The end is given
 * up `given`, what the task began with, and answers what the task tells. */
typedef struct {
    void *facts, *snap, *seen;
    uint32_t n, cap, base;
    bool news;
    uint64_t self;
} IronLentTask;
/* A number for the code that runs on this thread now: a task, a turn of a
 * parallel `for`, or what the thread runs beside them. */
uint64_t iron_lent_self(void);
bool iron_lent_awaited_take(void);
IronLentTask iron_lent_task_begin(const void *told, bool stop);
void *iron_lent_task_end(IronLentTask was, void *given);
/* A thread that ran code of the program ends, and lets go of what it was told. */
void iron_lent_thread_end(void);
/* A parallel `for`, each of its turns, and the end once all are done. */
void *iron_lent_loop_start(void);
IronLentTask iron_lent_turn_begin(const void *loop);
void iron_lent_turn_end(IronLentTask was, void *loop);
void iron_lent_loop_done(void *loop);
#define IRON_LENT_RANGE_PIN(addr, size)                                             \
    do {                                                                            \
        if (iron_lent_walk_key)                                                     \
            iron_lent_range_pin(iron_lent_walk_key, (const void *)(addr), (size_t)(size)); \
    } while (0)
#define IRON_LENT_RANGES_END(key)                                                   \
    do {                                                                            \
        if (iron_lent_range_count) iron_lent_ranges_end((const void *)(key));       \
    } while (0)
#define IRON_LENT_WRITE_CHECK(addr)                                                 \
    do {                                                                            \
        if (__builtin_expect((uintptr_t)(addr) - iron_lent_range_lo < iron_lent_range_span, 0) && \
            iron_lent_range_hit((const void *)(addr)))                              \
            iron_lent_list_changed_panic();                                         \
    } while (0)
/* The element at `index` of the block `items` (a negative or too large
 * index names no recorded byte, and the statement stops at its own
 * check). */
#define IRON_LENT_WRITE_CHECK_AT(items, index)                                      \
    IRON_LENT_WRITE_CHECK((uintptr_t)(items) + (uintptr_t)(index) * sizeof(*(items)))
/* The guard for the element the variable of a `for` loop is the bytes of,
 * while the round keeps it (#2382): an object with a `drop` block that
 * lies in the element is not released there under the round, which would
 * go on reading it after its `drop` block has run. The guard counts only
 * where a `drop` block would run (iron_lent_guarded_in). A lock, a channel
 * and a `nocopy` object without a `drop` block in the element are kept by
 * the round by what they own, and their release goes on: the checks made
 * where one of those is released ask iron_lent_guarded_part, which leaves
 * the guards of rounds out. `key` is a slot of the round; the guard ends
 * with IRON_LENT_UNGUARD. */
void   iron_lent_guard_round(const void *key, const void *addr, size_t size);
/* The same for a round that holds the places of the enums and interface
 * values in its element (iron_match_hold_round, #2326). `slot` is the slot
 * of its keep, `slot_size` bytes, in which the keys of those holds lie:
 * an enum or an interface value released at a place this round holds is
 * parked for the round, and its guard does not count there. The hold of
 * another round on the same place says nothing for this one. */
void   iron_lent_guard_round_held(const void *key, const void *addr, size_t size,
                                  const void *slot, size_t slot_size);
/* The same for a loop over an array of fixed size or a bounded vector
 * (#2398), which reads every element out of a copy of the array it took
 * when it started: an object with a `drop` block in an element the loop
 * has not finished reading is not released where the array lies. `span`
 * is a slot of the loop and names the guard of the `count` elements of
 * `size` bytes at `addr`. At the start of the round that reads the
 * element `index`, iron_lent_guard_span_next takes that element out of the
 * guard and, given a `key` (a slot of the round), guards it under that key
 * until the round is done with its variable. Both end with
 * IRON_LENT_UNGUARD. */
void   iron_lent_guard_span(const void *span, const void *addr, size_t size, size_t count);
/* The same where the loop also holds the places of the interface values
 * and enums in its elements, keyed by the same parts in its copy (the
 * `slot_size` bytes at `slot`): a release such a hold parks, or is about to
 * park, does not count, as for iron_lent_guard_round_held. The guard of a
 * round taken out of it keeps the slot. */
void   iron_lent_guard_span_held(const void *span, const void *addr, size_t size, size_t count,
                                 const void *slot, size_t slot_size);
void   iron_lent_guard_span_next(const void *span, size_t index, const void *key);
/* The same three for a value that may hold no object with a `drop` block,
 * or several (#2659): an optional that is null, an enum in a variant
 * without one, an interface value with another implementor. Replacing
 * what holds none runs no block under the round, and what is stored there
 * after the round has begun is no value it reads. So only the objects that
 * are in the value when the round begins are guarded, each where it lies:
 * `live`, written for the type (`<T>_round_live`), names them. `own`: the
 * bytes are such an object, and not the interface value it lies in a cell
 * of. A loop over an array is asked for its elements at the first change
 * that touches one. iron_lent_round_settle is that question for a change
 * no other check comes before: elements of a bounded vector that is, or
 * lies in, such an element are about to move, or a slot to be filled, or
 * an array to be released with all that is in it. */
typedef void (*IronLentLivePart)(void *to, const void *at, size_t size, bool own);
typedef void (*IronLentLive)(const void *value, IronLentLivePart part, void *to);
void   iron_lent_guard_round_live(const void *key, const void *addr, size_t size,
                                  const void *slot, size_t slot_size, IronLentLive live);
/* One member of an element that has a `drop` block itself and is kept in
 * columns: the member is released with the element, or assigned alone,
 * which runs no block of the element. */
void   iron_lent_guard_round_own(const void *key, const void *addr, size_t size,
                                 const void *slot, size_t slot_size);
void   iron_lent_guard_span_live(const void *span, const void *addr, size_t size, size_t count,
                                 const void *slot, size_t slot_size, IronLentLive live);
void   iron_lent_guard_cell_live(const void *key, const void *addr, size_t size, int how,
                                 const void *owner, IronLentLive live);
void   iron_lent_round_settle(const void *place, size_t size);
#define IRON_LENT_ROUND_SETTLE(place, size)                                         \
    do {                                                                            \
        if (IRON_LENT_GUARDS())                                                     \
            iron_lent_round_settle((const void *)(place), (size_t)(size));          \
    } while (0)
#define IRON_LENT_GUARD_SPAN_NEXT(span, index, key)                                 \
    do {                                                                            \
        if (IRON_LENT_GUARDS())                                                     \
            iron_lent_guard_span_next((const void *)(span), (size_t)(index),        \
                                      (const void *)(key));                         \
    } while (0)
/* Where the elements of such a loop are now (#3042). The variable of the
 * loop is read out of the copy, so its own bytes say nothing about what
 * happens to the element: a call that is lent the variable by value is
 * guarded, and an object declared `nocopy` in it is recorded, where the
 * array has the element at that moment. `iron_lent_track_span` notes the
 * `count` elements of `size` bytes at `addr` under `span`, a slot of the
 * loop; `home` is the block the array lies in (the buffer of a list, the
 * object behind a handle, the cell of a `Box`), NULL for a variable. The
 * note guards nothing and stops nothing: it follows an element that moves
 * (`reverse`, `insert`, `remove`, a list that grows), and what is replaced,
 * released or handed out is no longer in it. iron_lent_track_part is the
 * same for an array in the variable at `base` of an outer loop with the
 * round `round`. A round takes its element over with iron_lent_track_next,
 * and iron_lent_guard_to_round moves what `key` guards and records on the
 * variable (`size` bytes at `var`) to the element. Both keys end with
 * IRON_LENT_UNGUARD. */
/* An element may also leave its array by value (`pop`, `remove`, `take`) and
 * be stored again anywhere (#3104). The objects declared `nocopy` in it are
 * then known by their value: `parts`, written for the type of the elements,
 * walks those of the element at `el` and names each by its offset, its size
 * and alignment, the comparison of its type and the name of the type. IronLentSame is 0 for two
 * different objects, IRON_LENT_SAME_OWNS where they own the same memory, and
 * 1 where nothing tells them apart; `fixed` compares only the fields that
 * no change can have reached. */
#define IRON_LENT_SAME_OWNS 2
typedef int  (*IronLentSame)(const void *a, const void *b, bool fixed);
typedef void (*IronLentPart)(void *to, size_t off, size_t size, size_t align, IronLentSame same,
                             const char *type);
typedef void (*IronLentParts)(const void *el, IronLentPart part, void *to);
/* iron_lent_copy_guard with a walk over the objects in the recorded bytes
 * (#4254): `parts` is written for the type of the value at `value`, which the
 * `size` bytes at `addr` lie in, and names every object there whose methods
 * ask before they change it. A value that is handed out (`pop`, `remove`,
 * `take`) goes on at an address nobody knows. The record then goes by the
 * value of each of those objects, as for an element of a loop (#3104), and
 * the first change of one stops the program wherever it lies by then. */
void   iron_lent_copy_guard_in(const void *key, const void *addr, size_t size,
                               const void *value, IronLentParts parts);
/* (without `parts`, where no such object can lie there, it is iron_lent_copy_guard) */
/* An object kept in columns is about to be changed; `object` is a copy of
 * its bytes: iron_lent_copy_holds for an object that left its array. */
bool   iron_lent_gone_changes(const void *object, size_t size);
/* The value at `place`, of the type `ends` is written for, is about to be
 * replaced, and nothing of it is released yet: does an object end with it
 * that left its array by value and that a call reads a copy of (#3233)?
 * IRON_LENT_REPLACE_CHECK goes by the address and is asked when the store is
 * done. With `unset` the place is a variable, which holds zeroes before its
 * first value and after take().
 * `ends` (`<T>_lent_ends`) names what ends with a value of its type: each
 * object declared `nocopy` in its bytes (iron_lent_ends_object), and each
 * block it owns (#3234), the elements of a list or a map, the cell of a
 * `Box`, of a large implementor or of a payload, what a counted handle
 * holds. A block goes to iron_lent_ends_behind, which has it walked
 * afterwards and not in the walk that names it, so a long chain of values
 * takes no stack; `at` has to stay where it is until then. A counted block
 * ends only with its last share: iron_lent_ends_last counts the shares that
 * end with this value and is true for the last of the `shares` there are. */
typedef struct IronLentEnds IronLentEnds;
typedef void (*IronLentEndsFn)(const void *value, IronLentEnds *to);
void   iron_lent_ends_object(IronLentEnds *to, const void *object, size_t size, IronLentSame same,
                             const char *type);
void   iron_lent_ends_behind(IronLentEnds *to, const void *at, int64_t count, size_t stride,
                             IronLentEndsFn ends);
bool   iron_lent_ends_last(IronLentEnds *to, const void *block, uint64_t shares);
bool   iron_lent_gone_replaced(const void *place, IronLentEndsFn ends, bool unset);
#define IRON_LENT_ENDS_CHECK(place, ends, unset)                                    \
    do {                                                                            \
        if (atomic_load_explicit(&iron_lent_guard_count, memory_order_relaxed) &&   \
            iron_lent_gone_replaced((const void *)(place), (ends), (unset)))        \
            iron_lent_changed_panic();                                              \
    } while (0)
void   iron_lent_track_span(const void *span, const void *addr, size_t size, size_t count,
                            const void *home, IronLentParts parts);
/* `whole` is the size of the element the member is at `off` of. */
void   iron_lent_track_row(const void *key, const void *addr, size_t size, size_t off, size_t whole,
                           const void *home, IronLentParts parts);
void   iron_lent_track_part(const void *span, const void *addr, size_t size, size_t count,
                            const void *base, const void *round, IronLentParts parts);
void   iron_lent_track_next(const void *span, size_t index, const void *key);
void   iron_lent_guard_to_round(const void *key, const void *var, size_t size, const void *round);
#define IRON_LENT_GUARD_OF_VIEW(key, element, size)                                 \
    iron_lent_guard_to_round((const void *)(key), (const void *)(element), (size_t)(size), NULL)
/* The same where the operand is a variable a lambda or a task has captured,
 * or a part of one, of which only the address is known (#3107). What `key`
 * guards and records in the variable of a loop goes to the element when the
 * round has said what the variable stands for (iron_lent_track_var,
 * iron_lent_track_object); the rest stays. */
void   iron_lent_guard_to_element(const void *key);
/* Whether the `size` bytes at `place`, which a view reads, lie in the
 * variable of a round that has said what it stands for
 * (iron_lent_track_var): the loop's copy, which a change of the element
 * does not reach (#3688). */
bool   iron_lent_in_round(const void *place, size_t size);
#define IRON_LENT_IN_ROUND(place, size)                                             \
    (IRON_LENT_GUARDS() &&                                                          \
     iron_lent_in_round((const void *)(place), (size_t)(size)))
void   iron_lent_home_gone(const void *home);
/* The same for a loop over a view (#3105), which reads its elements where
 * they are: each round notes its own, at `addr`. The list or the object
 * the view was made of is not known, so the note ends by its bytes: when
 * the list they lie in is emptied (IRON_LENT_BYTES_GONE), or the block is
 * given back (iron_lent_block_gone). While a call reads a copy of what
 * lies there, both stop the program. iron_lent_track_var says that a view
 * is made of an array in the variable of a loop: the variable is a copy,
 * and the element is meant. (So a loop over a list whose variable has such
 * an array notes its elements too, a member at a time with
 * iron_lent_track_row where the list is kept in columns.) */
void   iron_lent_track_at(const void *key, const void *addr, size_t size, IronLentParts parts);
void   iron_lent_track_var(const void *round, const void *var);
/* The implementor of `size` bytes in the variable of a loop over interface
 * values, at `var`, is a copy of the one at `addr`, in the list (#3107). */
void   iron_lent_track_object(const void *round, const void *var, const void *addr, size_t size);
void   iron_lent_bytes_gone(const void *from, size_t size);
void   iron_lent_block_gone(const void *block);
void   iron_lent_object_gone(const void *object, size_t size);
#define IRON_LENT_BYTES_GONE(from, size)                                            \
    do {                                                                            \
        if (atomic_load_explicit(&iron_lent_guard_count, memory_order_relaxed))     \
            iron_lent_bytes_gone((const void *)(from), (size_t)(size));             \
    } while (0)
#define IRON_LENT_BLOCK_GONE(block)                                                 \
    do {                                                                            \
        if (atomic_load_explicit(&iron_lent_guard_count, memory_order_relaxed))     \
            iron_lent_block_gone(block);                                            \
    } while (0)
/* The object of `size` bytes at `object` was released (IRON_LENT_HOME_GONE):
 * the notes of rounds over a view of an array in it. Nothing stops. */
#define IRON_LENT_OBJECT_GONE(object, size)                                         \
    do {                                                                            \
        if (atomic_load_explicit(&iron_lent_guard_count, memory_order_relaxed))     \
            iron_lent_object_gone((const void *)(object), (size_t)(size));          \
    } while (0)
/* The `size` bytes at `from` in a column of a list leave it, and nothing
 * else is in force there: what notes where they are ends. */
void   iron_lent_track_left(const void *from, size_t size);
#define IRON_LENT_TRACK_LEFT(from, size)                                            \
    do {                                                                            \
        if (IRON_LENT_GUARDS())                                                     \
            iron_lent_track_left((const void *)(from), (size_t)(size));             \
    } while (0)
/* A list kept in columns grew (#2917). The `size` bytes at `from` in a
 * column of its old block are at `to` in the new one: whatever holds,
 * guards or notes a value in them goes along. Then the block itself: the
 * pin of an element lent by value follows it. */
void   iron_list_columns_grown(const void *from, const void *to);
#define IRON_LIST_COLUMN_GROWN(from, to, size)                                      \
    do {                                                                            \
        if (atomic_load_explicit(&iron_match_hold_count, memory_order_relaxed))     \
            iron_match_shifted_slow((const void *)(from), (const void *)(to), (size_t)(size)); \
    } while (0)
#define IRON_LIST_COLUMNS_GROWN(from, to)                                           \
    do {                                                                            \
        if (atomic_load_explicit(&iron_list_pin_count, memory_order_relaxed))       \
            iron_list_columns_grown((const void *)(from), (const void *)(to));      \
    } while (0)
#define IRON_LENT_HOME_GONE(home)                                                   \
    do {                                                                            \
        if (IRON_LENT_GUARDS())                                                     \
            iron_lent_home_gone((const void *)(home));                              \
    } while (0)
void   iron_lent_unguard(const void *key);
bool   iron_lent_guarded_in(const void *place, size_t size);
bool   iron_lent_guarded_part(const void *place, size_t size);
/* The same two questions (`drops`: the first) for a value that is about to be
 * handed to a new owner, which may store it again (#3104). */
bool   iron_lent_guarded_out(const void *place, size_t size, bool drops);
/* iron_lent_guarded_in for an enum or an interface value released at
 * `place`: such a value is parked for the holds of its place, and the
 * guard of a round that holds the place itself (iron_match_hold_round,
 * iron_lent_guard_round_held) does not count. */
bool   iron_lent_guarded_held(const void *place, size_t size);
/* iron_lent_guarded_in for a value released at `place` whose objects with
 * a `drop` block all lie in enums and interface values: a round that
 * holds the places of those in its element (iron_lent_guard_round_held)
 * parks each of them, and its guard does not count; one that lies in the
 * bytes released ends. */
bool   iron_lent_guarded_held_parts(const void *place, size_t size);
/* Do the `size` bytes at `place` share a byte with the element a round of
 * a `for` loop guards (iron_lent_guard_round)? The guards of rounds alone:
 * asked where an enum or an interface value with a `drop` block in it is
 * released, before the value is parked for a match arm or an operation
 * that holds its place (IRON_LENT_ROUND_CHECK). */
bool   iron_lent_guarded_round(const void *place, size_t size);
/* Whether the guard the last check of this thread found was that of a
 * round (for the text of the panic). */
bool   iron_lent_guard_hit_round(void);
void   iron_lent_guarded_panic(void);
void   iron_lent_guard_moved_slow(const void *from, const void *to, size_t size);
#define IRON_LENT_GUARD_CHECK(place, size)                                          \
    do {                                                                            \
        if (IRON_LENT_GUARDS() &&                                                   \
            iron_lent_guarded_in((const void *)(place), (size)))                    \
            iron_lent_guarded_panic();                                              \
    } while (0)
#define IRON_LENT_TAKE_CHECK(place, size)                                           \
    do {                                                                            \
        if (IRON_LENT_GUARDS() &&                                                   \
            iron_lent_guarded_out((const void *)(place), (size), true))             \
            iron_take_held_panic();                                                 \
    } while (0)
/* `pop()` and `remove(i)` of a list or a bounded vector hand the element
 * to a new owner, which drops it where no guard looks: an element that
 * is, or holds, a value an operation was lent with a guard on its bytes
 * may not go (#2320, #2390). Nor may the element a round of a `for` loop
 * guards: the pin of a loop over the list stops them first, a loop over a
 * view of it has no pin (#2382). */
#define IRON_LENT_HANDOUT_CHECK(place, size, op)                                    \
    do {                                                                            \
        if (IRON_LENT_GUARDS() &&                                                   \
            iron_lent_guarded_out((const void *)(place), (size), true))             \
            iron_element_held_panic(op);                                            \
    } while (0)
/* An enum or an interface value that holds an object with a `drop` block
 * is released at `place`. A match arm or an operation that holds the place
 * would park the value and run the block when it ends; inside the element
 * a round of a `for` loop guards, that is under the round, whose variable
 * goes on reading the object (#2382): the program stops here, before the
 * value is parked. Only the guards of rounds are asked: what a value lent
 * to an operation is parked for is as it was (#2023, #2320). A place the
 * round itself holds (iron_match_hold_round, #2326) is left out: the
 * value parked there waits for the end of the round. */
#define IRON_LENT_ROUND_CHECK(place, size)                                          \
    do {                                                                            \
        if (IRON_LENT_GUARDS() &&                                                   \
            iron_lent_guarded_round((const void *)(place), (size)))                 \
            iron_lent_guarded_panic();                                              \
    } while (0)
#define IRON_LENT_HELD_CHECK(place, size)                                           \
    do {                                                                            \
        if (IRON_LENT_GUARDS() &&                                                   \
            iron_lent_guarded_held((const void *)(place), (size)))                  \
            iron_lent_guarded_panic();                                              \
    } while (0)
#define IRON_LENT_HELD_PARTS_CHECK(place, size)                                     \
    do {                                                                            \
        if (IRON_LENT_GUARDS() &&                                                   \
            iron_lent_guarded_held_parts((const void *)(place), (size)))            \
            iron_lent_guarded_panic();                                              \
    } while (0)
#define IRON_LENT_PART_CHECK(place, size)                                           \
    do {                                                                            \
        if (IRON_LENT_GUARDS() &&                                                   \
            iron_lent_guarded_part((const void *)(place), (size)))                  \
            iron_lent_guarded_panic();                                              \
    } while (0)
#define IRON_LENT_PART_TAKE_CHECK(place, size)                                      \
    do {                                                                            \
        if (IRON_LENT_GUARDS() &&                                                   \
            iron_lent_guarded_out((const void *)(place), (size), false))            \
            iron_take_held_panic();                                                 \
    } while (0)
#define IRON_LENT_PART_HANDOUT_CHECK(place, size, op)                               \
    do {                                                                            \
        if (IRON_LENT_GUARDS() &&                                                   \
            iron_lent_guarded_out((const void *)(place), (size), false))            \
            iron_element_held_panic(op);                                            \
    } while (0)
#define IRON_LENT_UNGUARD(key)                                                      \
    do {                                                                            \
        if (IRON_LENT_GUARDS())                                                     \
            iron_lent_unguard((const void *)(key));                                 \
    } while (0)
#define IRON_LENT_GUARD_MOVED(from, to, size)                                       \
    do {                                                                            \
        if (IRON_LENT_GUARDS())                                                     \
            iron_lent_guard_moved_slow((const void *)(from), (const void *)(to), (size)); \
    } while (0)
/* Apply platform allocator defaults before the runtime starts threads. */
void   iron_allocator_init(void);
void  *iron_mem_copy(void *dst, const void *src, size_t n);
void  *iron_mem_move(void *dst, const void *src, size_t n);
void  *iron_mem_set(void *dst, int byte, size_t n);
int    iron_mem_cmp(const void *a, const void *b, size_t n);
/* CPU capabilities usable by this process, capped by IRON_CPU. */
unsigned iron_simd_cpu_features(void);
size_t iron_cstr_len(const char *s);
int    iron_cstr_cmp(const char *a, const char *b);
/* sort_by(): the order, NULL when nothing moves, then the move of the rows
 * or of each column (iron_os.c). `tracked` is what the list is pinned by. */
size_t *iron_sort_by_order(int64_t count, const void *tracked,
                           const void *keys, int64_t key_count, size_t width,
                           int (*compare)(const void *, const void *));
void   iron_sort_by_move(size_t *from, void *rows, int64_t count, size_t stride);
void   iron_sort(void *base, size_t count, size_t size,
                 int (*cmp)(const void *, const void *));
/* Allocation failure in a runtime container (iron_oom.c): reports `where`
 * and aborts. */
IRON_NORETURN void iron_oom_abort(const char *where);
/* Standard streams and process exit, for generated code (iron_os.c). */
void   iron_out_write(const char *bytes, size_t n);
void   iron_err_write(const char *bytes, size_t n);
void   iron_out_flush(void);
IRON_NORETURN void iron_abort(void);
/* printf-style formatting into a freshly allocated C string (iron_fmt.c);
 * the caller frees it with iron_mem_free. */
char  *iron_cstr_format(const char *fmt, ...);
/* Box.unwrap() on a null box. */
IRON_NORETURN void iron_panic_null_box(void);
/* A Mutex, or an RWLock held for writing, taken again by the thread that
 * holds it (it would wait for itself); `kind` names the lock. */
IRON_NORETURN void iron_panic_lock_reentry(const char *kind);
/* A system lock call that failed (`code` is its error number). */
IRON_NORETURN void iron_panic_lock_failed(const char *kind, const char *what, int code);
/* The system refused a new thread: `code` is what iron_thread_create
 * returned, `kind` is "task" or "pool" and `name` the name the program gave
 * it (may be NULL). The second writes the text the first prints. */
IRON_NORETURN void iron_thread_start_failed(const char *kind, const char *name, int code);
void iron_thread_start_message(char *buf, size_t cap, const char *kind,
                               const char *name, int code);
#ifdef IRON_DEBUG_TRAPS_ON
IRON_CHECK_FN IRON_NORETURN void iron_dbg_panic_null_box(void) {
    if (iron_debug_panic_stop(0, 0, "unwrap() on null Box")) IRON_DEBUG_BREAK();
    iron_panic_null_box();
}
#define iron_panic_null_box() iron_dbg_panic_null_box()
#endif
/* The last file error of this thread (iron_os.c): the kind for a system
 * error number, set and read. */
int64_t iron_io_error_kind(int sys_errno);
/* The same for a failure on `path`, with the kinds Windows reports under
 * another number made the ones POSIX reports, and `*sys_errno` made the
 * number that goes with the kind (see iron_os.c). */
int64_t iron_io_error_kind_at(const char *path, int *sys_errno, bool opened_as_file);
void    iron_io_error_set(int64_t code, int sys_errno, int64_t count);
int64_t iron_io_error_code(void);
/* FileHandle.open(path, mode): the descriptor, or -1. `mode` is the
 * position of the OpenMode variant (Read, Write, Append, ReadWrite). */
int    iron_filehandle_open(const char *path, size_t len, int mode);
/* Every open descriptor of a FileHandle is registered under a stamp the
 * handle carries; close does nothing unless `fd` is still registered
 * under `stamp`, so a second close through a copy of the handle cannot
 * close a descriptor number that has been handed out again. */
void    iron_filehandle_register(int fd);
int64_t iron_filehandle_stamp(int fd);
void    iron_filehandle_close(int fd, int64_t stamp);
/* The drop of a FileHandle: the close, and the runtime forgets the path
 * it kept for the errors of this handle. */
void    iron_filehandle_drop(int fd, int64_t stamp);

/* ── Atomics: C11 on every platform ──────────────────────────────────────── */
typedef atomic_int iron_atomic_int;
#define IRON_ATOMIC_INIT(v, val)          atomic_init(&(v), (val))
#define IRON_ATOMIC_LOAD(v)               atomic_load(&(v))
#define IRON_ATOMIC_FETCH_ADD(v, n)       atomic_fetch_add(&(v), (n))
#define IRON_ATOMIC_FETCH_SUB(v, n)       atomic_fetch_sub(&(v), (n))
#define IRON_ATOMIC_CAS_WEAK(v, exp, des) atomic_compare_exchange_weak(&(v), (exp), (des))

/* 64-bit counters with explicit ordering. Generation counters need
 * relaxed/acquire ordering; refcounts follow the Rust Arc discipline:
 * retain is a relaxed increment, release a release-decrement, and the
 * final drop fences for acquire before running the destructor. */
typedef _Atomic uint64_t iron_atomic_u64;
#define IRON_ATOMIC_U64_INIT(v, val) \
    atomic_init(&(v), (val))
/* Store on a LIVE atomic (post-init); atomic_init on an atomic other
 * threads use is C11 UB (arena reset/restore paths). RELEASE pairs with
 * the ACQUIRE loads in the gen-check / save paths. */
#define IRON_ATOMIC_U64_STORE_RELEASE(v, val) \
    atomic_store_explicit(&(v), (val), memory_order_release)
#define IRON_ATOMIC_U64_LOAD_ACQUIRE(v) \
    atomic_load_explicit(&(v), memory_order_acquire)
#define IRON_ATOMIC_U64_FETCH_ADD_RELAXED(v, n) \
    atomic_fetch_add_explicit(&(v), (n), memory_order_relaxed)
#define IRON_ATOMIC_U64_FETCH_SUB_RELEASE(v, n) \
    atomic_fetch_sub_explicit(&(v), (n), memory_order_release)
#define IRON_ATOMIC_U64_FETCH_SUB_RELAXED(v, n) \
    atomic_fetch_sub_explicit(&(v), (n), memory_order_relaxed)
#define IRON_ATOMIC_U64_CAS_WEAK_RELAXED(v, exp, des) \
    atomic_compare_exchange_weak_explicit(&(v), (exp), (des), \
                                          memory_order_relaxed, \
                                          memory_order_relaxed)
#define IRON_ATOMIC_FENCE_ACQUIRE() \
    atomic_thread_fence(memory_order_acquire)
/* ThreadSanitizer does not model atomic_thread_fence, so the release /
 * fence-acquire pairs above read as races on the freed object. Under TSan
 * the decrement is acq_rel instead: the same guarantee, in a form TSan
 * understands (the fence is then redundant). */
#if defined(__SANITIZE_THREAD__)
#define IRON_TSAN_BUILD 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define IRON_TSAN_BUILD 1
#endif
#endif
/* Happens-before annotations for helgrind and DRD, which do not model C11
 * atomics either: a build with IRON_VALGRIND_ANNOTATE (prog_fuzz.py's
 * --helgrind / --drd runs) marks the release / acquire pairs of the
 * refcounts and of one-time initialization; otherwise they are nothing. */
#ifdef IRON_VALGRIND_ANNOTATE
#include <valgrind/helgrind.h>
#define IRON_HB_BEFORE(p) ANNOTATE_HAPPENS_BEFORE(p)
#define IRON_HB_AFTER(p)  ANNOTATE_HAPPENS_AFTER(p)
#else
#define IRON_HB_BEFORE(p) ((void)0)
#define IRON_HB_AFTER(p)  ((void)0)
#endif
#ifdef IRON_TSAN_BUILD
#undef IRON_ATOMIC_U64_FETCH_SUB_RELEASE
#define IRON_ATOMIC_U64_FETCH_SUB_RELEASE(v, n) \
    atomic_fetch_sub_explicit(&(v), (n), memory_order_acq_rel)
#endif

/* ── Phase 19: Generational pointer infrastructure (heap-only this phase) ──
 * Phase 20 surfaces *T to Iron source; Phase 19 lands the runtime
 * substrate Phase 20 will codegen against.
 *
 * Public ABI commitment: Iron_FatPtr is exactly 16B (8B addr + 8B gen).
 * Documented in docs/dev/POINTER-LAYOUT.md (Plan 19-03). Future changes
 * require explicit version bump + migration plan.
 *
 * gen=0 reserved as null/freed sentinel; first valid generation is 1. */

typedef struct {
    void     *addr;   /* points to user payload; header at addr - sizeof(IronAllocHdr) */
    uint64_t  gen;    /* generation captured at pointer-creation time */
} Iron_FatPtr;

/* Keep the C type of the addressed place in Ptr.of. */
#define iron_ptr_of(place) (IRON_ADDRESS_MADE(), (place))

_Static_assert(sizeof(Iron_FatPtr) == 16,
               "Iron_FatPtr must be 16B — System V AMD64 / AAPCS ARM64 "
               "2-register pass-by-value lock; growing past 16B is a "
               "silent perf regression on every pointer pass. "
               "See docs/dev/POINTER-LAYOUT.md for the public ABI commitment.");

/* Equal pointers refer to the same storage. A place has more than one
 * generation: a pointer kept to an element of a fixed array or a bounded
 * vector carries the one of the element (iron_bvec_elem_gen), one lent to a
 * call that of the storage the array is in, and the value of a narrowed
 * optional or interface value is the same (iron_opt_value_gen,
 * iron_payload_gen). So two generations at one address are the same storage
 * when both are live (#4308). One that has ended is a pointer to what was
 * there before, and equals only its own copies (#707). */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((cold, noinline))
#endif
bool iron_fatptr_gens_live(uint64_t a, uint64_t b);
static inline bool iron_fatptr_equal(Iron_FatPtr a, Iron_FatPtr b) {
    return a.addr == b.addr && (a.gen == b.gen || iron_fatptr_gens_live(a.gen, b.gen));
}

/* IronAllocHdr is the header prepended to every iron_heap_alloc'd block.
 * Release build: 16B; Debug build (IRON_DEBUG_ALLOCATOR): 32B with site
 * capture. Both sizes yield 16B-aligned user pointer (sizeof is multiple
 * of 16) given malloc's max_align_t alignment guarantee.
 *
 * Phase 31 may extend the debug section with poison/double-free fields;
 * the release layout (16B) is locked by Plan 19-01 and changing it
 * requires the public ABI bump documented in POINTER-LAYOUT.md. */
typedef struct IronAllocHdr {
    iron_atomic_u64 gen;        /* atomic generation counter (relaxed inc, acquire load) */
    uint64_t        size;       /* payload bytes; high bit marks a padded heap or rc block */
#ifdef IRON_DEBUG_ALLOCATOR
    const char     *alloc_site_file;  /* string-literal __FILE__ pointer; no strdup */
    uint32_t        alloc_site_line;  /* __LINE__ */
    uint32_t        alloc_id;         /* unique id from iron_alloc_id_counter (Phase 31 leak detector reuses) */
    /* ── Phase 31 GA1 (Plan 31-01) — debug-allocator extension ──────────────
     * The debug header GROWS 32B → 64B (16-multiple preserved) to carry the
     * intrusive leak registry links + the free-site for double-free both-sites
     * reporting. Release layout (16B) is UNCHANGED. */
    struct IronAllocHdr *reg_next;    /* DBG-03: intrusive doubly-linked registry next */
    struct IronAllocHdr *reg_prev;    /* DBG-03: intrusive doubly-linked registry prev */
    const char          *free_site_file;  /* DBG-04: first free-site __FILE__; NULL until first free */
    uint32_t             free_site_line;  /* DBG-04: first free-site __LINE__ */
    uint32_t             _pad;            /* keep sizeof a 16-multiple (64B total) */
    /* Total debug-build size: 16B (gen+size) + 16B (Phase 19 site fields)
     * + 16B (reg_next/reg_prev) + 16B (free_site_file+line+pad) = 64B.
     * Phase 31 ABI bump documented in POINTER-LAYOUT.md. */
#endif
} IronAllocHdr;

#ifdef IRON_DEBUG_ALLOCATOR
  _Static_assert(sizeof(IronAllocHdr) == 64,
                 "IronAllocHdr (debug) must be 64B — Plan 31 layout re-lock "
                 "(Phase 31 ABI bump: registry links + free-site appended)");
#else
  _Static_assert(sizeof(IronAllocHdr) == 16,
                 "IronAllocHdr (release) must be 16B — Plan 19-01 layout lock");
#endif

/* ── Phase 26 POL-06 + Phase 27 GA1: rc/weak-rc policy refcount header ──────
 * Block layout: [Iron_RcHeader][IronAllocHdr][user payload].
 * User pointer points at payload start — Phase 19 ABI invariant preserved.
 * Recovery: iron_rc_header_of(user) walks back
 *   sizeof(IronAllocHdr) + sizeof(Iron_RcHeader).
 *
 * Field-layout lock (24B on 64-bit POSIX + Win32 — Phase 27 ABI re-lock):
 *   offset 0:  refcount    (8B atomic u64 — ABI-frozen Phase 26;
 *              relaxed-inc on retain, release-dec + acquire-fence
 *              on final drop)
 *   offset 8:  drop_fn     (8B function pointer — ABI-frozen Phase 26;
 *              <TypeName>_rc_drop trampoline synthesized in Plan 26-03;
 *              NULL for primitive payloads with no user destructor)
 *   offset 16: weak_count  (8B atomic u64 — Phase 27 GA1 lock; relaxed
 *              inc / RELEASE dec; starts at 1: the strong cohort owns a
 *              collective weak (Rust Arc scheme). Block free condition is
 *              the weak_count 1→0 edge — the final strong release runs
 *              drop_fn then releases the collective weak, so weak==0
 *              implies refcount==0. Single-counter free linearization;
 *              see iron_rc.c)
 *
 * Lock-document: docs/dev/RC-LAYOUT.md §1 + §7 + §8 (Phase 27 closeout).
 * Non-transitivity (POL-10): outer rc policy governs only its own
 * struct memory; internal field allocations carry their own policy.
 *
 * Phase 27 GA1: weak_count appended at offset 16; relaxed/relaxed for inc
 * and dec per CONTEXT.md GA1 (Iron does not surface get_mut so Mara Bos's
 * Acquire/Release pairing is not needed — see RC-LAYOUT.md §8 for rationale). */
typedef struct Iron_RcHeader {
    iron_atomic_u64  refcount;
    void           (*drop_fn)(void *self);
    iron_atomic_u64  weak_count;   /* Phase 27 GA1 — relaxed inc/dec; CONTEXT.md GA1 */
} Iron_RcHeader;

_Static_assert(sizeof(Iron_RcHeader) == 24,
               "Iron_RcHeader ABI re-lock — 24B on 64-bit POSIX/Win32 "
               "(Phase 27 weak_count append). "
               "See docs/dev/RC-LAYOUT.md §1 for the public commitment.");
_Static_assert(offsetof(Iron_RcHeader, refcount)   == 0,
               "refcount@0  ABI-frozen (Phase 26)");
_Static_assert(offsetof(Iron_RcHeader, drop_fn)    == 8,
               "drop_fn@8   ABI-frozen (Phase 26)");
_Static_assert(offsetof(Iron_RcHeader, weak_count) == 16,
               "weak_count@16 Phase 27 ABI lock");

/* Public API — definitions in src/runtime/iron_heap_track.c. */
Iron_FatPtr iron_heap_alloc(const char *site_file, int site_line, size_t size);
Iron_FatPtr iron_heap_alloc_aligned(const char *site_file, int site_line, size_t size, size_t align);
void        iron_heap_free(Iron_FatPtr fp);

/* ── Phase 31 GA1 (Plan 31-01) — debug-allocator surface ───────────────────
 * All of the following are debug-build-only behaviorally; the SYMBOLS are
 * declared/defined under IRON_DEBUG_ALLOCATOR so a release build never carries
 * the registry/poison/double-free machinery (release header is 16B and has no
 * registry slots — see the #else _Static_assert above).
 *
 *   iron_heap_free_dbg  — free with an explicit free-site. Codegen (emit_c.c)
 *                         ALWAYS emits this so the call site is stable across
 *                         build modes. In a debug build it records the free-
 *                         site, unlinks the registry, poisons, and reports the
 *                         SECOND/current free-site on a double-free. In a
 *                         release build the free-site only names the
 *                         statement in the message of a stop.
 *                         Declared UNCONDITIONALLY so generated C links in
 *                         both modes.
 *   iron_leak_dump      — atexit handler (registered in iron_runtime_init);
 *                         walks the registry and reports still-live allocations
 *                         to STDERR with their alloc-site provenance (DBG-03).
 *   iron_debug_alloc_init — idempotent registry-lock initializer (DBG-03).
 *   iron_debug_quarantine_drain — release the freed blocks the debug allocator
 *                         retains so a UAF read still hits the 0xDD poison and a
 *                         double-free can still name the first free-site
 *                         (DBG-01/04). Called from iron_runtime_shutdown.
 */
void iron_heap_free_dbg(Iron_FatPtr fp, const char *free_file, int free_line);
/* The checks of `free`, made before the drop of the value runs (#2978): the
 * cell is still live, it is a heap cell and not one of an arena (which gives
 * its cells back in bulk, manual 6.6), and no method is running on it.
 * iron_heap_free_dbg makes them again as it ends the generation. */
void iron_heap_free_check(Iron_FatPtr fp, const char *free_file, int free_line);
#ifdef IRON_DEBUG_ALLOCATOR
void iron_leak_dump(void);
void iron_debug_alloc_init(void);
void iron_debug_quarantine_drain(void);
#endif

/* Borrow audit (docs/dev/BORROW-CHECK.md, "Run-time checks as an oracle").
 * A build with the audit on (`--borrow-audit`, `IRON_BORROW_AUDIT=1`, every
 * test build, never `--release`) carries a table of its Iron functions with
 * the line range and stamp of each, and installs it before main runs. A
 * run-time check that stops the program then names the function it fired
 * in, with its stamp, and says when the check broke a rule in code that is
 * verified all the way down: a checker bug, or a gap the manual lists
 * (6.9.12). Without a table the panics print what they always printed.
 * iron_test_current is the test a test build is running (-1 otherwise). */
typedef struct {
    const char *file;
    uint32_t    first;      /* first and last line of the function */
    uint32_t    last;
    const char *name;
    uint8_t     stamp;      /* 0 verified, 1 vouched, 2 unverified, 3 foreign */
    uint8_t     full;       /* fully verified */
} IronBorrowAuditFn;
typedef struct {
    const IronBorrowAuditFn *fns;
    uint32_t                 count;
    /* main and every global initializer fully verified; in a test build,
     * every test as well */
    uint8_t                  main_full;
    const uint8_t           *test_full;  /* each test fully verified, in order */
    uint32_t                 test_count;
} IronBorrowAudit;
void iron_borrow_audit_install(const IronBorrowAudit *audit);
/* The lines a check adds to its panic; rule is "B1" to "B7". Nothing
 * without a table. */
void iron_borrow_audit_note(const char *site_file, int site_line, const char *rule);
extern int iron_test_current;

/* Phase 31 DBG-04: double-free panic — reports BOTH the first free-site (held
 * in the header) and the second/current free-site, plus the alloc-site. noreturn
 * (abort). Definition in src/runtime/iron_panic.c (Plan 31-01 Task 3). Mirrors
 * iron_panic_stale_pointer's no-malloc, stderr-only, dual text/JSON discipline.
 * Declared unconditionally (symbol harmless in release; only CALLED in debug). */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_double_free(const char *first_free_file,
                            int first_free_line,
                            const char *second_free_file,
                            int second_free_line,
                            const struct IronAllocHdr *hdr);

/* ── Phase 31 GA3 (Plan 31-03) — DBG-07 release opt-in leak check ───────────
 * The release 16B IronAllocHdr has no registry slots, so the release leak check
 * tracks live allocations in a SEPARATE side-table (src/runtime/iron_leakcheck.c)
 * keyed by the user pointer, armed only when IRON_LEAK_CHECK=1 (read once at
 * init). All four symbols are declared UNCONDITIONALLY and always linked: the
 * release alloc/free path calls _register/_unregister, which early-return at
 * zero cost when the env flag is unset (the common case). No poison in release.
 * In a debug build these are never CALLED (the in-header registry from Plan
 * 31-01 is the active mechanism), so the two trackers never double-count. */
void iron_leakcheck_init_from_env(void);
void iron_leakcheck_register(void *user_ptr, const char *site_file,
                             int site_line, uint64_t size);
void iron_leakcheck_unregister(void *user_ptr);
void iron_leakcheck_dump(void);

/* Forward declaration — definition lands in Plan 19-02 (src/runtime/iron_panic.c).
 * Declared here so the static-inline iron_check_pointer_gen below can call it
 * without needing diagnostics.h transitively included by every iron_runtime.h
 * consumer. Plan 19-02 also adds the canonical declaration in
 * src/diagnostics/diagnostics.h next to iron_oom_abort. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_stale_pointer(const char *deref_file,
                              int deref_line,
                              const IronAllocHdr *hdr);
#ifdef IRON_DEBUG_TRAPS_ON
IRON_CHECK_FN IRON_NORETURN void iron_dbg_panic_stale_pointer(const char *f, int l,
                                                             const IronAllocHdr *hdr) {
    if (iron_debug_panic_stop(f, l, "stale pointer dereference"))
        IRON_DEBUG_BREAK();
    iron_panic_stale_pointer(f, l, hdr);
}
#define iron_panic_stale_pointer(...) iron_dbg_panic_stale_pointer(__VA_ARGS__)
#endif

/* ── Phase 30 OPT-08 input: opt-in generation-check counter ──────────────────
 *
 * Behind IRON_GENCHECK_COUNT (OFF by default), three `_Atomic uint64_t`
 * counters increment (relaxed) inside the three static-inline deref guards
 * below — one per generation source (heap / stack / arena). They feed the
 * deferred OPT-08 published elision-rate report (Phase 36; docs/dev/
 * POINTER-CHECK-ELISION.md). The macro must NOT alter the hot path in normal
 * builds — when undefined, IRON_GENCHECK_COUNT_BUMP_* expand to nothing and the
 * accessor reports zeros, so production deref performance and the deterministic
 * phase-invariant test counts are unaffected.
 *
 * The counter storage + the always-declared accessors are defined out-of-line
 * in src/runtime/iron_gencheck_count.c (mirroring iron_rc.c's IRON_RC_COUNT
 * block). Relaxed ordering is correct for a pure observation counter (no
 * happens-before obligation), mirroring the iron_rc.c counter discipline. */
#ifdef IRON_GENCHECK_COUNT
extern iron_atomic_u64 iron_gencheck_heap_count;
extern iron_atomic_u64 iron_gencheck_stack_count;
extern iron_atomic_u64 iron_gencheck_arena_count;
#  define IRON_GENCHECK_COUNT_BUMP_HEAP() \
       (void)IRON_ATOMIC_U64_FETCH_ADD_RELAXED(iron_gencheck_heap_count, 1)
#  define IRON_GENCHECK_COUNT_BUMP_STACK() \
       (void)IRON_ATOMIC_U64_FETCH_ADD_RELAXED(iron_gencheck_stack_count, 1)
#  define IRON_GENCHECK_COUNT_BUMP_ARENA() \
       (void)IRON_ATOMIC_U64_FETCH_ADD_RELAXED(iron_gencheck_arena_count, 1)
#else
#  define IRON_GENCHECK_COUNT_BUMP_HEAP()  ((void)0)
#  define IRON_GENCHECK_COUNT_BUMP_STACK() ((void)0)
#  define IRON_GENCHECK_COUNT_BUMP_ARENA() ((void)0)
#endif

/* Always-declared (stable symbols). When IRON_GENCHECK_COUNT is undefined all
 * out-params receive 0 and reset is a no-op. NULL out-params are tolerated. */
void iron_gencheck_counts(uint64_t *heap, uint64_t *stack, uint64_t *arena);
void iron_gencheck_counts_reset(void);

/* ── Generations: what a checked pointer's `gen` says (#539, #540) ─────────
 *
 * Every checked pointer is an Iron_FatPtr {addr, gen}, and gen alone decides
 * whether a dereference is valid, wherever the pointer came from (a local
 * `&`, a field, a list element, a parameter, a call result). Two forms:
 *
 *   stack form (bit 63 set): the scope that owns the target, see the stack
 *       section below. Depth 0 is static storage (a global): never dangles.
 *   slot form (bit 63 clear, bit 62 set):
 *       bit 61      set for an arena segment, clear for a heap or rc block
 *       bits 31-60  the slot: an index into the generation table
 *       bits 0-30   the slot's sequence number
 *     The pointer is valid while the table entry for its slot still holds
 *     exactly its gen. A heap block and an rc object (once a pointer into it
 *     is taken) own a slot each; an arena owns one slot per segment (the
 *     allocations between two save points). Freeing the block, the last rc
 *     handle going away, and an arena reset, restore or end change the
 *     entry, so every pointer into the storage, interior ones included,
 *     goes stale at once.
 *
 * The table is never freed and its entries are never reused with an old
 * value: a slot whose sequence would wrap is retired. A check therefore
 * never reads memory that was given back to the allocator (#413), and a
 * generation never comes back to life (#432). gen 0 (a null ?*T) never
 * matches: slot 0 is reserved and holds a dead entry. */
#define IRON_GEN_SLOT_TAG    (1ULL << 62)
#define IRON_GEN_ARENA_BIT   (1ULL << 61)
#define IRON_GEN_SLOT_SHIFT  31
#define IRON_GEN_SLOT_BITS   30
#define IRON_GEN_SEQ_MASK    ((1ULL << 31) - 1)
#define IRON_GEN_SLOT_OF(g)  ((uint32_t)(((g) >> IRON_GEN_SLOT_SHIFT) & ((1u << IRON_GEN_SLOT_BITS) - 1)))
#define IRON_GEN_CHUNK_BITS  16
#define IRON_GEN_CHUNKS      (1u << (IRON_GEN_SLOT_BITS - IRON_GEN_CHUNK_BITS))
extern _Atomic(iron_atomic_u64 *) iron_gen_chunks[IRON_GEN_CHUNKS];
/* A fresh live generation (a new slot, or a recycled one with the next
 * sequence number). arena: the arena bit of the result. */
uint64_t iron_gen_new(bool arena);
/* The storage behind an interface descriptor made for one call (#2125): a
 * concrete object given to a `var` parameter of an interface type is lent by
 * a descriptor (IRON_IFACE_REF) whose generation `gen` ends with the call,
 * while the object lives on. iron_gen_source answers the generation of the
 * object, for a pointer made into it, and `gen` itself when no source was set
 * for it. */
void     iron_gen_set_source(uint64_t gen, uint64_t source);
uint64_t iron_gen_source(uint64_t gen);
/* End a generation: every pointer carrying it goes stale. Returns false
 * when gen was not live (already ended: a double free). */
bool     iron_gen_end(uint64_t gen);
/* Give a thread's cached free slots back (thread exit). */
void     iron_gen_thread_exit(void);
/* ── The payload of an interface value (#2105) ───────────────────────────
 *
 * A method called on a place of interface type runs on the payload of the
 * value the place holds, and a pointer it makes into `self` refers to that
 * payload. The place outlives the payload: when it takes another value the
 * same bytes are the payload of another implementor (or a box that was
 * freed), so such a pointer may not carry the place's own generation. It
 * carries a payload generation instead, kept here by the address of the
 * place and by the generation of the storage the place is in (`owner`):
 *
 *   iron_payload_gen       the generation for (place, owner), made on the
 *       first call and the same one until it ends. An owner that is no
 *       longer live is returned as it is: the pointer is as dead as its
 *       storage.
 *   iron_payload_replaced  the `size` bytes at `place` take another value:
 *       every payload generation of a place inside them ends.
 *   the owner ends         a slot generation in iron_gen_end, a scope in
 *       iron_stack_leave: the payload generations it owns end with it. A
 *       global never ends.
 *
 * So a payload generation is live exactly while the storage of its place
 * is and the place still holds the value the pointer was made into.
 * iron_payload_gen_count is the number of payload generations alive, read
 * without the lock on every store of an interface value and every end of
 * a generation; a thread's payload_depth bounds the depth of the scopes of
 * that thread that own one, so that leaving a deeper scope looks nothing
 * up. */
extern _Atomic uint64_t iron_payload_gen_count;
uint64_t iron_payload_gen(const void *place, uint64_t owner);
void     iron_payload_replaced_slow(const void *place, size_t size);
void     iron_payload_owner_ended(uint64_t owner);
void     iron_payload_scope_left(uint64_t scope_gen, uint32_t depth);
static inline void iron_payload_replaced(const void *place, size_t size) {
    if (atomic_load_explicit(&iron_payload_gen_count, memory_order_relaxed))
        iron_payload_replaced_slow(place, size);
}
/* `count` values of `size` bytes change places in a `reverse()`. The middle
 * one of an odd number stays where it is, and so do the pointers into it,
 * as the pin of a call does (IRON_RECV_PIN_CHECK_REVERSED). */
static inline void iron_payload_reversed(const void *base, size_t count, size_t size) {
    if (count < 2) return;
    size_t half = count / 2;
    iron_payload_replaced(base, half * size);
    iron_payload_replaced((const char *)base + (count - half) * size, half * size);
}
#define IRON_PAYLOAD_REPLACED(p) iron_payload_replaced((const void *)(p), sizeof(*(p)))
/* The same for an element of a list of interface values lent by position,
 * which is known by its slot in its implementor's array (`row`). The slot
 * is also the address of the first field of the object, so the generation
 * of a row is kept apart: it ends when the row is replaced or moved
 * (IRON_PAYLOAD_ROW_REPLACED, which also ends what IRON_PAYLOAD_REPLACED
 * ends in the row), and a write to that field leaves it (#2316). */
uint64_t iron_payload_gen_at(const void *place, uint64_t owner, int row);
void     iron_payload_row_replaced_slow(const void *slot, size_t size);
#define IRON_PAYLOAD_ROW_REPLACED(p)                                                \
    do {                                                                            \
        if (atomic_load_explicit(&iron_payload_gen_count, memory_order_relaxed))    \
            iron_payload_row_replaced_slow((const void *)(p), sizeof(*(p)));        \
    } while (0)

/* A pointer to an element of a bounded vector, or to a place inside one
 * (#2848). The vector keeps its elements inline, in storage that outlives
 * them: `pop()`, `remove(i)` and `clear()` release an element and leave
 * its slot with the bytes of no element, and a vector written over the
 * vector may be shorter. So the pointer does not carry the generation of
 * the vector's storage. It carries one kept in the same table by the
 * address of the slot and the generation of the storage (`owner`), with
 * the address of the vector's length and the index, which is live exactly
 * while the storage is and the element has kept its slot, the rule of the
 * pin of a call (iron_bvec_pin). It ends
 *   - where the element leaves its slot, out of the vector or for another
 *     slot (#3160): IRON_BVEC_ELEMS_LEFT on the slots `pop()`, `clear()`,
 *     `remove(i)`, `insert(i, v)` and `sort` take elements from, and
 *     IRON_BVEC_ELEMS_REVERSED for `reverse()`, which leaves the middle one
 *     of an odd number where it is. What lies in those slots, an element of
 *     an inner vector too, ends with them;
 *   - where the vector is written, alone or in a value that holds it, and
 *     the vector now there is too short for the slot: IRON_PLACE_WRITTEN
 *     after the write, on the bytes written;
 *   - with its owner, as a payload generation does.
 * An element assigned where it is, and a vector at least as long assigned,
 * leave the generation: the pointer reads the value now there, as one to a
 * variable does. An array of fixed size has the same layout, and the
 * pointers to its elements the same generation. */
uint64_t iron_bvec_elem_gen(const void *len, const void *slot, int64_t index, uint64_t owner);
void     iron_bvec_elems_left_slow(const void *slot, size_t size);
void     iron_place_written_slow(const void *place, size_t size);
/* A pointer into the value of an optional place that a null check narrowed
 * (`val p: *Holder = b.opt`, `val q: *El = b.opt.e`, #2995). The place
 * outlives the value: `b.opt = null` leaves the bytes of no value. So the
 * pointer carries a generation kept in the same table, by the address of
 * the flag that says whether the optional holds a value, which is live
 * exactly while the storage is and the place has held a value all along,
 * the rule of the pin of a call (iron_opt_pin). It ends after a write that
 * leaves the flag clear (IRON_PLACE_WRITTEN), with the slot of a bounded
 * vector the place lies in (IRON_BVEC_ELEMS_LEFT), and with its owner. A
 * place that is given another value leaves it: the pointer reads the value
 * now there, as for a place that is not optional. A place that holds no
 * value when the pointer is made gives 0, which no check accepts. */
uint64_t iron_opt_value_gen(const void *flag, uint64_t owner);
#define IRON_BVEC_ELEMS_LEFT(p, size)                                               \
    do {                                                                            \
        if (atomic_load_explicit(&iron_payload_gen_count, memory_order_relaxed))    \
            iron_bvec_elems_left_slow((const void *)(p), (size_t)(size));           \
    } while (0)
static inline void iron_bvec_elems_reversed(const void *base, size_t count, size_t size) {
    if (count < 2) return;
    size_t half = count / 2;
    IRON_BVEC_ELEMS_LEFT(base, half * size);
    IRON_BVEC_ELEMS_LEFT((const char *)base + (count - half) * size, half * size);
}
#define IRON_BVEC_ELEMS_REVERSED(base, count, size) \
    iron_bvec_elems_reversed((const void *)(base), (count), (size))
#define IRON_PLACE_WRITTEN(p, size)                                                  \
    do {                                                                            \
        if (atomic_load_explicit(&iron_payload_gen_count, memory_order_relaxed))    \
            iron_place_written_slow((const void *)(p), (size_t)(size));              \
    } while (0)

/* Receiver pins: a method running on a value reached through a heap or
 * arena handle or a pointer pins the value's generation; ending a pinned
 * generation (free, reset, restore, the last rc handle) panics, since the
 * method would go on reading and writing the storage. Stack generations
 * are ignored (a scope cannot end during a call it made). */
void     iron_gen_pin(uint64_t gen);
void     iron_gen_unpin(uint64_t gen);
extern _Atomic uint64_t iron_gen_pin_count;

IRON_CHECK_FN bool iron_gen_live(uint64_t gen) {
    uint32_t s = IRON_GEN_SLOT_OF(gen);
    iron_atomic_u64 *c = atomic_load_explicit(&iron_gen_chunks[s >> IRON_GEN_CHUNK_BITS],
                                              memory_order_relaxed);
    return c && atomic_load_explicit(&c[s & ((1u << IRON_GEN_CHUNK_BITS) - 1)],
                                     memory_order_relaxed) == gen;
}

#if defined(__GNUC__) || defined(__clang__)
#define IRON_LIKELY(x)   __builtin_expect(!!(x), 1)
#define IRON_COLD_FN     __attribute__((cold, noinline))
#else
#define IRON_LIKELY(x)   (x)
#define IRON_COLD_FN
#endif
/* The rest of a pointer check, out of line so the checked function keeps
 * no registers for it: a generation the inline test did not find live.
 * Returns when the pointer is valid after all (static storage, a scope of
 * another thread or 1024 or more deep), panics otherwise. */
IRON_COLD_FN void iron_check_ptr_slow(uint64_t gen, const char *deref_file, int deref_line);

/* Panic for a slot-form generation that is no longer live: "stale pointer
 * dereference", with "(arena)" for an arena segment. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_stale_gen(const char *deref_file, int deref_line, uint64_t gen);
/* `free` of a value allocated in an arena (#2980). */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_free_in_arena(const char *free_file, int free_line);
/* A pinned receiver's generation was about to end (iron_gen_pin). */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_receiver_pinned(uint64_t gen);
#ifdef IRON_DEBUG_TRAPS_ON
IRON_CHECK_FN IRON_NORETURN void iron_dbg_panic_stale_gen(const char *f, int l, uint64_t g) {
    if (iron_debug_panic_stop(f, l, (g & IRON_GEN_ARENA_BIT) ? "stale pointer dereference (arena)"
                                                             : "stale pointer dereference"))
        IRON_DEBUG_BREAK();
    iron_panic_stale_gen(f, l, g);
}
#define iron_panic_stale_gen(...) iron_dbg_panic_stale_gen(__VA_ARGS__)
#endif

/* The heap check: a pointer into a heap block (or an rc object). The gen is
 * looked up in the generation table, never in the block's header, so an
 * interior pointer (`&h.field`) is checked like any other and a freed block
 * is never read. */
IRON_CHECK_FN void iron_check_pointer_gen(Iron_FatPtr fp,
                                          const char *deref_file,
                                          int deref_line) {
    IRON_GENCHECK_COUNT_BUMP_HEAP();  /* Phase 30 OPT-08: no-op unless IRON_GENCHECK_COUNT */
    if (!IRON_LIKELY(iron_gen_live(fp.gen))) {
        iron_panic_stale_gen(deref_file, deref_line, fp.gen);
    }
}

/* Process-global allocation-id counter; bumped per alloc in debug builds.
 * Initialized in iron_runtime_init via IRON_ATOMIC_U64_INIT.
 * Definition lives in src/runtime/iron_heap_track.c. */
extern iron_atomic_u64 iron_alloc_id_counter;
/* Kept for the runtime ABI; generations now come from iron_gen_new. */
uint64_t iron_heap_next_gen(void);

/* ── Stack scopes (#471, #537, #538, #541) ───────────────────────────────
 *
 * A scope is a function body or a block whose locals have their address
 * taken. Entering one gives it a fresh id, recorded at its depth in the
 * thread's scope table; leaving it (on every path) pops it. A stack
 * pointer's gen names the scope that owns its target:
 *     bit 63      set (heap and arena generations never have it)
 *     bits 47-62  the scope's depth (saturated at 0xFFFF)
 *     bits 35-46  the thread's number (1-4095; 0 for static storage)
 *     bits 0-34   the scope's id
 * The pointer is live while its scope is: the table of its thread still
 * records the scope's key (thread number and id, bits 0-46) at its depth.
 * Ids grow monotonically per thread number and keep growing when a number
 * is reused by a later thread. A thread that uses up the 2^35 ids of its
 * number takes a fresh number and the old one is retired for good, so a
 * key is never given out twice in the life of the process: a pointer to a
 * scope that ended never matches a later scope. The tables are published
 * in a registry and never freed, so a pointer read on another thread is
 * checked against its owner's table (a spawned task reading a pointer to a
 * local of a frame that has returned panics). Depths up to
 * IRON_STACK_DEPTH_MAX are recorded; a scope deeper than 0xFFFF is found
 * by its key. */
#define IRON_STACK_TAG        (1ULL << 63)
#ifdef IRON_TASKS_VIRTUAL
/* (more tasks than threads: 20 bits of number, and 27 of id) */
#define IRON_STACK_ID_BITS    27
#define IRON_STACK_THREADS    (1u << 20)
#define IRON_STACK_ID_MASK    ((1ULL << IRON_STACK_ID_BITS) - 1)
#else
#define IRON_STACK_ID_MASK    ((1ULL << 35) - 1)
#endif
#define IRON_STACK_KEY_MASK   ((1ULL << 47) - 1)   /* thread number and id */
#ifdef IRON_TASKS_VIRTUAL
#define IRON_STACK_THREAD(g)  ((uint32_t)(((g) >> IRON_STACK_ID_BITS) & (IRON_STACK_THREADS - 1)))
#else
#define IRON_STACK_THREAD(g)  ((uint32_t)(((g) >> 35) & 0xFFF))
#endif
#define IRON_STACK_DEPTH(g)   ((uint32_t)(((g) >> 47) & 0xFFFF))
#define IRON_STACK_GEN_INIT   IRON_STACK_TAG
#define IRON_STACK_CHUNK      1024u
#define IRON_STACK_CHUNKS     1024u
#define IRON_STACK_DEPTH_MAX  (IRON_STACK_CHUNK * IRON_STACK_CHUNKS - 1)
#ifndef IRON_STACK_THREADS
#define IRON_STACK_THREADS    4096u
#endif
/* A thread's scope state, in one thread-local block so the hot paths
 * (entering and leaving a scope, checking a pointer of this thread) touch
 * no other memory. ids[d] is the key of the scope open at depth d (0 when
 * none); depths from 1024 live in heap chunks reached through `more`.
 * Other threads read this block only under the registry lock, which the
 * thread's exit takes to unregister it, so they never read a block that
 * went away with its thread. */
typedef _Atomic(iron_atomic_u64 *) iron_stack_chunk_ptr;
/* Tag bit reserved for an interface descriptor lending concrete storage. */
#define IRON_IFACE_REF (1u << 30)
#define IRON_IFACE_ROW (1u << 29)
typedef struct { void *list; int64_t index; } IronIfaceRow;
typedef struct IronStackTLS {
    uint64_t         gen;          /* the innermost scope's gen */
    const uint64_t  *var_gens;     /* generations lent by the immediate caller */
    uint64_t         self_gen;     /* receiver handoff (#542) */
    _Atomic uint32_t depth;        /* written by the owner only */
    _Atomic uint32_t payload_depth; /* deepest scope that may own a payload generation (#2105) */
    uint32_t         tno;          /* thread number, 0 until the first scope */
    uint64_t         next_id;      /* last id given out */
    bool             renumbered;   /* took a second thread number (ids used up) */
    _Atomic(iron_stack_chunk_ptr *) more;   /* chunk pointers for depths >= 1024 */
    iron_atomic_u64  ids[IRON_STACK_CHUNK];
} IronStackTLS;
#ifdef IRON_TASKS_VIRTUAL
#define iron_stk (*(IronStackTLS *)(void *)iron_tl()->stk)
_Static_assert(sizeof(IronStackTLS) <= sizeof(((IronTaskLocals *)0)->stk), "stack scopes fit");
#else
extern _Thread_local IronStackTLS iron_stk;
#endif
/* At the start of a function with `var` parameters: takes what its caller
 * handed over, so that no later call reads it. A program in which no call
 * hands any defines this away (emit_pin_questions in emit_c.c). */
IRON_CHECK_FN const uint64_t *iron_take_var_gens(void) {
    const uint64_t *gens = iron_stk.var_gens;
    iron_stk.var_gens = NULL;
    return gens;
}
#define IRON_TAKE_VAR_GENS() iron_take_var_gens()
#define iron_stack_gen (iron_stk.gen)
/* The receiver's generation, handed from a call to the pointer-receiver
 * method it calls (#542); 0 when none was handed over. */
#define iron_self_gen  (iron_stk.self_gen)
void iron_stack_attach(void);                          /* first scope of a thread */
void iron_stack_renumber(void);                        /* ids of this number used up */
void iron_stack_set_deep(uint32_t d, uint64_t key);    /* d >= 1024 */
bool iron_stack_live_slow(uint64_t gen);
void iron_stack_thread_exit(void);
/* Thread number of the calling thread (0 before its first scope). */
IRON_CHECK_FN uint32_t iron_stack_thread_no(void) {
    return iron_stk.tno;
}

/* Entry to a scope: returns the gen to restore on every exit
 * (iron_stack_leave). iron_stack_gen is the new scope's gen afterwards. */
IRON_CHECK_FN uint64_t iron_stack_enter(void) {
    IronStackTLS *t = &iron_stk;
    uint64_t saved = t->gen;
    if (!t->tno) iron_stack_attach();
    uint32_t d = atomic_load_explicit(&t->depth, memory_order_relaxed) + 1;
    if (t->next_id >= IRON_STACK_ID_MASK) iron_stack_renumber();
#ifdef IRON_TASKS_VIRTUAL
    uint64_t key = ((uint64_t)t->tno << IRON_STACK_ID_BITS) | ++t->next_id;
#else
    uint64_t key = ((uint64_t)t->tno << 35) | ++t->next_id;   /* an id is never 0 */
#endif
    if (d < IRON_STACK_CHUNK) atomic_store_explicit(&t->ids[d], key, memory_order_relaxed);
    else iron_stack_set_deep(d, key);
    atomic_store_explicit(&t->depth, d, memory_order_relaxed);
    t->gen = IRON_STACK_TAG | ((uint64_t)(d < 0xFFFF ? d : 0xFFFF) << 47) | key;
    return saved;
}

IRON_CHECK_FN void iron_stack_leave(uint64_t saved) {
    IronStackTLS *t = &iron_stk;
    uint32_t d = atomic_load_explicit(&t->depth, memory_order_relaxed);
    /* The id goes first: a scope is closed as soon as its slot is 0. */
    if (d < IRON_STACK_CHUNK) atomic_store_explicit(&t->ids[d], 0, memory_order_relaxed);
    else iron_stack_set_deep(d, 0);
    atomic_store_explicit(&t->depth, d - 1, memory_order_relaxed);
    uint64_t left = t->gen;
    t->gen = saved;
    /* The payload generations of the interface values this scope held end
     * with it (#2105). */
    if (!IRON_LIKELY(d > atomic_load_explicit(&t->payload_depth, memory_order_relaxed)))
        iron_payload_scope_left(left, d);
}

/* Whether the scope a stack-form gen names is still live. A gen without the
 * stack tag is not a stack pointer: true (iron_check_ptr routes those). The
 * fast path is a pointer of this thread into its first 1024 depths: the
 * slot of its depth still holds its key (which no other thread's scope and
 * no later scope ever has). */
/* The inline part of the stack check: static storage (the generation of a
 * global, and of a pointer that never leaves a function called outside any
 * scope), or a scope open in this thread's first 1024 depths. False for
 * everything else, slot-form gens included (iron_check_ptr_slow sorts
 * those out). */
IRON_CHECK_FN bool iron_stack_gen_open(uint64_t gen) {
    uint32_t d = IRON_STACK_DEPTH(gen);
    if (gen == IRON_STACK_GEN_INIT) return true;
    return (gen & IRON_STACK_TAG) && d - 1u < IRON_STACK_CHUNK - 1u &&
           atomic_load_explicit(&iron_stk.ids[d], memory_order_relaxed) ==
               (gen & IRON_STACK_KEY_MASK);
}

IRON_CHECK_FN bool iron_stack_gen_live(uint64_t gen) {
    if (!(gen & IRON_STACK_TAG)) return true;
    uint32_t d = IRON_STACK_DEPTH(gen);
    IronStackTLS *t = &iron_stk;
    if (d - 1u < IRON_STACK_CHUNK - 1u &&
        atomic_load_explicit(&t->ids[d], memory_order_relaxed) == (gen & IRON_STACK_KEY_MASK))
        return true;                               /* an open scope of this thread */
    if (d == 0) return true;                       /* static storage */
    return iron_stack_live_slow(gen);              /* ended, another thread, or very deep */
}

/* Phase 20 PTR-10: stack-pointer panic variant (NEW Plan 20-02b).
 * Same emission channels as iron_panic_stale_pointer (text + JSON);
 * different header text "dangling stack pointer to frame" and JSON
 * "panic":"stack_pointer". Forward-declared here so the static-inline
 * iron_check_stack_pointer_gen below can call it without pulling
 * diagnostics.h into every consumer; canonical re-declaration also lives in
 * src/diagnostics/diagnostics.h next to iron_panic_stale_pointer. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_stale_stack_pointer(const char *deref_file,
                                    int deref_line,
                                    uint64_t captured_frame_gen);
#ifdef IRON_DEBUG_TRAPS_ON
IRON_CHECK_FN IRON_NORETURN void iron_dbg_panic_stale_stack_pointer(const char *f, int l,
                                                                   uint64_t gen) {
    if (iron_debug_panic_stop(f, l, "dangling stack pointer to frame")) IRON_DEBUG_BREAK();
    iron_panic_stale_stack_pointer(f, l, gen);
}
#define iron_panic_stale_stack_pointer(...) iron_dbg_panic_stale_stack_pointer(__VA_ARGS__)
#endif

/* Interface `var` parameter boundary: the callee rebound a wrapped concrete
 * binding to another implementor, which its concrete storage cannot hold.
 * Forward-declared here for generated code; definition in
 * src/runtime/iron_panic.c, canonical declaration in iron_panic.h. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_iface_rebound(const char *site_file, int site_line,
                              const char *iface_name, const char *expected_impl);
#ifdef IRON_DEBUG_TRAPS_ON
IRON_CHECK_FN IRON_NORETURN void iron_dbg_panic_iface_rebound(const char *f, int l,
                                                             const char *iface_name,
                                                             const char *expected_impl) {
    if (iron_debug_panic_stop(f, l, "interface parameter rebound to a different implementor"))
        IRON_DEBUG_BREAK();
    iron_panic_iface_rebound(f, l, iface_name, expected_impl);
}
#define iron_panic_iface_rebound(...) iron_dbg_panic_iface_rebound(__VA_ARGS__)
#endif

/* Phase 23 VEC-03: bounded vector out-of-bounds panic.
 * Forward-declared here so generated user binaries can call it inline at
 * push and index sites without depending on diagnostics.h.  Definition in
 * src/runtime/iron_panic.c.  Canonical declaration also in iron_panic.h. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_bvec_oob(const char *deref_file,
                         int deref_line,
                         int64_t index,
                         int64_t bound);
#ifdef IRON_DEBUG_TRAPS_ON
IRON_CHECK_FN IRON_NORETURN void iron_dbg_panic_bvec_oob(const char *f, int l,
                                                        int64_t index, int64_t bound) {
    if (iron_debug_panic_stop(f, l, "bounded vector access out of bounds (index %lld, bound %lld)",
                              (long long)index, (long long)bound))
        IRON_DEBUG_BREAK();
    iron_panic_bvec_oob(f, l, index, bound);
}
#define iron_panic_bvec_oob(...) iron_dbg_panic_bvec_oob(__VA_ARGS__)
#endif

/* Integer division/modulo by zero (DIV-01). Definition in iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_div_by_zero(const char *site_file, int site_line);
#ifdef IRON_DEBUG_TRAPS_ON
IRON_CHECK_FN IRON_NORETURN void iron_dbg_panic_div_by_zero(const char *f, int l) {
    if (iron_debug_panic_stop(f, l, "integer division by zero")) IRON_DEBUG_BREAK();
    iron_panic_div_by_zero(f, l);
}
#define iron_panic_div_by_zero(...) iron_dbg_panic_div_by_zero(__VA_ARGS__)
#endif

/* A raylib resource used after it was freed (#3118): `type` is the Iron type
 * of the value and `call` the method. Definition in iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_unloaded_resource(const char *type, const char *call);

/* A raylib call that needs the window, with none open (#1786). Called by
 * the shims of src/stdlib/iron_raylib.c. Definition in iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_no_window(const char *call);

/* A format of Text.format_* that does not take the value (#1888). Called by
 * the shims of src/stdlib/iron_raylib.c. Definition in iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_text_format(const char *call, const char *takes, const char *format);

/* IO.read_range with a negative offset or a negative max_bytes (#1851):
 * `what` names the argument. Called by src/stdlib/iron_io.c. Definition
 * in iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_read_range(const char *what, int64_t value);
/* A read of a mapped file that the system could not answer (#3610): the
 * file is `shorter` than it was, or its device failed. `at` is the byte of
 * the file. Runs in the handler of SIGBUS and does only what may be done
 * there. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_mapped_file_read(const char *path, int64_t at, bool shorter);
/* MappedFile.bytes() after close(). */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_mapped_file_closed(const char *path);
/* A FileHandle operation given a negative count, offset or size (#2209),
 * and write_at on a handle opened with OpenMode.Append. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_filehandle_argument(const char *operation, const char *what, int64_t value);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_filehandle_append(void);
/* An argument of the compress module outside what the operation takes
 * (#2694): a level outside `low` to `high`, or, with high < low, a
 * negative count. Called by src/stdlib/iron_compress.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_compress_argument(const char *type, const char *operation, const char *what,
                                  int64_t value, int64_t low, int64_t high);
/* A wrong use of the generated input of a test (#3262): `what` says which.
 * Called by src/stdlib/iron_testing.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_test_input(const char *what);

/* A list of pixels shorter than the texture it updates, and a rectangle
 * that is not inside the texture (#1942). Called by the shims of
 * src/stdlib/iron_raylib.c. Definitions in iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_short_pixels(const char *call, bool pixels, int64_t need, int64_t have);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_rectangle_outside(const char *call, bool whole, int64_t x, int64_t y, int64_t width,
                                  int64_t height, int64_t in_width, int64_t in_height);
/* A rectangle with no pixel on its image, and an index, an offset or a
 * count outside its range (#1888). Called by src/stdlib/iron_raylib.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_rectangle_beside(const char *call, double x, double y, double width, double height,
                                 int64_t in_width, int64_t in_height);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_argument_range(const char *call, const char *what, int64_t value, int64_t low, int64_t high);

/* A shift by a negative count. Definition in iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_negative_shift(const char *site_file, int site_line, int64_t count);
#ifdef IRON_DEBUG_TRAPS_ON
IRON_CHECK_FN IRON_NORETURN void iron_dbg_panic_negative_shift(const char *f, int l,
                                                              int64_t count) {
    if (iron_debug_panic_stop(f, l, "shift by a negative count (%lld)", (long long)count))
        IRON_DEBUG_BREAK();
    iron_panic_negative_shift(f, l, count);
}
#define iron_panic_negative_shift(...) iron_dbg_panic_negative_shift(__VA_ARGS__)
#endif

/* The result of an integer `+`, `-`, `*`, `/` or negation does not fit in its
 * type, in a build with --check-overflow (#3613). `op` is the operator, 'n'
 * for a negation; `type` the Iron type. For `+` and `-`, `left` is the
 * wrapped result and not the left operand, which is computed from it: the
 * check then keeps no value alive that the program does not. Definition in
 * iron_panic.c; iron_int_overflow_text writes the message into buf. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn, cold))
#endif
void iron_panic_int_overflow(const char *site_file, int site_line, char op, const char *type,
                             uint64_t left, uint64_t right);
const char *iron_int_overflow_text(char *buf, size_t size, char op, const char *type,
                                   uint64_t left, uint64_t right);
#ifdef IRON_DEBUG_TRAPS_ON
IRON_CHECK_FN IRON_NORETURN void iron_dbg_panic_int_overflow(const char *f, int l, char op,
                                                            const char *type, uint64_t left,
                                                            uint64_t right) {
    char buf[128];
    if (iron_debug_panic_stop(f, l, "integer overflow (%s)",
                              iron_int_overflow_text(buf, sizeof(buf), op, type, left, right)))
        IRON_DEBUG_BREAK();
    iron_panic_int_overflow(f, l, op, type, left, right);
}
#define iron_panic_int_overflow(...) iron_dbg_panic_int_overflow(__VA_ARGS__)
#endif

/* fill(n, v) with a negative count. Definition in iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_fill_count(const char *site_file, int site_line, int64_t count);
#ifdef IRON_DEBUG_TRAPS_ON
IRON_CHECK_FN IRON_NORETURN void iron_dbg_panic_fill_count(const char *f, int l,
                                                          int64_t count) {
    if (iron_debug_panic_stop(f, l, "fill with a negative count (%lld)", (long long)count))
        IRON_DEBUG_BREAK();
    iron_panic_fill_count(f, l, count);
}
#define iron_panic_fill_count(...) iron_dbg_panic_fill_count(__VA_ARGS__)
#endif

/* A view made of a list that keeps its elements in columns (#2368).
 * Definition in iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_view_of_columns(const char *site_file, int site_line);
#ifdef IRON_DEBUG_TRAPS_ON
IRON_CHECK_FN IRON_NORETURN void iron_dbg_panic_view_of_columns(const char *f, int l) {
    if (iron_debug_panic_stop(f, l, "view of a list kept in columns"))
        IRON_DEBUG_BREAK();
    iron_panic_view_of_columns(f, l);
}
#define iron_panic_view_of_columns(...) iron_dbg_panic_view_of_columns(__VA_ARGS__)
#endif

/* s.repeat(n) with a negative count, and String.from_byte(b) with a value
 * outside 0..255. Definitions in iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_repeat_count(const char *site_file, int site_line, int64_t count);
/* f.to_fixed(decimals) with a negative number of decimals (#1820). */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_to_fixed_decimals(const char *site_file, int site_line, int64_t decimals);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_byte_value(const char *site_file, int site_line, int64_t value);

/* Math.random_int(min, max) with max below min, and Math.random_float(min,
 * max) with max below min or a bound that is not a finite number (#1875).
 * Definitions in iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_random_int_range(const char *site_file, int site_line, int64_t min, int64_t max);
/* Channel[T](capacity) with a capacity below 1 or above INT_MAX (#1878).
 * Definition in iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_channel_capacity(const char *site_file, int site_line, int64_t capacity);
/* `ch.send(v)` on a closed channel, and `ch.recv()` on one that is empty too
 * (#3611). Definition in iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_channel_closed(const char *site_file, int site_line, bool send);
/* A ranked lock taken while the thread holds one whose rank is not higher
 * (#3344). Definition in iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_lock_order(const char *kind, int64_t rank, const char *site_file, int site_line,
                           const char *held_kind, int64_t held_rank, const char *held_file,
                           int held_line);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_random_float_range(const char *site_file, int site_line, double min, double max);

/* OS.exit(code) with a status outside 0..255, and OS.trap_shutdown_signals()
 * when the system refuses a handler (#1876). Definitions in iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_exit_code(const char *site_file, int site_line, int64_t code);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_extern_string_zero(const char *site_file, int site_line,
                                   int64_t offset, int64_t length);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_trap_signal(const char *signal_name, long error_code, const char *error_text);
#ifndef _WIN32
void iron_os_trap_signal(int signo, const char *name);
#endif
/* The calling thread is the main thread: the one whose Time.sleep a signal
 * trapped by OS.trap_shutdown_signals() ends (#2224). Called by
 * iron_runtime_init. */
void iron_os_note_main_thread(void);

/* The count of a fill(n, v), checked once before anything is allocated: a
 * negative count panics, and a count whose elements cannot be addressed is
 * an allocation failure rather than a size that wraps to a small one. */
IRON_CHECK_FN int64_t iron_fill_count(int64_t n, size_t elem_size,
                                      const char *site_file, int site_line) {
    if (n < 0) iron_panic_fill_count(site_file, site_line, n);
    if (elem_size && (uint64_t)n > (uint64_t)PTRDIFF_MAX / elem_size) iron_oom_abort("fill");
    return n;
}

/* Storage for a fill(n, v) that stays in its function and is not on the
 * stack: more than IRON_FILL_STACK_MAX_COUNT elements, or a call inside a
 * loop. Each call site owns one buffer for the activation, which records
 * how many elements it has room for: iron_fill_heap returns `buf` when it
 * has room for `n` and a new buffer in its place otherwise (NULL is no
 * buffer yet), and iron_fill_heap_free, the cleanup of the variable that
 * holds it, frees it when the function returns. `n` comes from
 * iron_fill_count. The buffer is passed and returned by value, and the
 * allocation is out of line (iron_os.c), so that the C compiler can still
 * see that a call with a small constant count never has a buffer, and
 * inline the function as it did. */
#define IRON_FILL_STACK_MAX_COUNT 256
void *iron_fill_heap(void *buf, int64_t n, size_t elem_size);
void  iron_fill_heap_release(void *buf);
static inline void iron_fill_heap_free(void **buf) {
    if (__builtin_expect(*buf != NULL, 0)) iron_fill_heap_release(*buf);
}

/* The Iron source line of the list method call in progress. The emitter
 * sets it around xs.pop() / remove / insert / set / get, whose runtime
 * bodies have no source span of their own, so their panics can name the
 * caller's line instead of the runtime function. Line 0: no call recorded. */
#ifdef IRON_TASKS_VIRTUAL
#define iron_list_call_file (iron_tl()->list_call_file)
#define iron_list_call_line (iron_tl()->list_call_line)
#else
extern _Thread_local const char *iron_list_call_file;
extern _Thread_local int         iron_list_call_line;
#endif
static inline void iron_list_call_site(const char *file, int line) {
    iron_list_call_file = file;
    iron_list_call_line = line;
}
/* --debug: the bounds checks of those runtime bodies, repeated at the call
 * site (emit_debug_list_check), so a failing one traps in the Iron
 * function. They only trap: the runtime body then panics as usual. */
#ifdef IRON_DEBUG_TRAPS_ON
IRON_CHECK_FN void iron_dbg_list_check_pop(int64_t count, const char *f, int l) {
    if (count <= 0 && iron_debug_panic_stop(f, l, "pop from an empty list"))
        IRON_DEBUG_BREAK();
}
IRON_CHECK_FN void iron_dbg_list_check_index(int64_t count, int64_t index,
                                             const char *f, int l) {
    if ((uint64_t)index >= (uint64_t)count &&
        iron_debug_panic_stop(f, l, "index out of bounds (index %lld, bound %lld)",
                              (long long)index, (long long)count))
        IRON_DEBUG_BREAK();
}
IRON_CHECK_FN void iron_dbg_list_check_insert(int64_t count, int64_t index,
                                              const char *f, int l) {
    if ((uint64_t)index > (uint64_t)count &&
        iron_debug_panic_stop(f, l, "index out of bounds (index %lld, bound %lld)",
                              (long long)index, (long long)count + 1))
        IRON_DEBUG_BREAK();
}
#else
#define iron_dbg_list_check_pop(...) ((void)0)
#define iron_dbg_list_check_index(...) ((void)0)
#define iron_dbg_list_check_insert(...) ((void)0)
#endif

/* Generic index out of bounds (LIST-01). Definition in iron_panic.c. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_index_oob(const char *site_file, int site_line,
                          int64_t index, int64_t bound);
#ifdef IRON_DEBUG_TRAPS_ON
IRON_CHECK_FN IRON_NORETURN void iron_dbg_panic_index_oob(const char *f, int l,
                                                         int64_t index, int64_t bound) {
    if (iron_debug_panic_stop(f, l, "index out of bounds (index %lld, bound %lld)",
                              (long long)index, (long long)bound))
        IRON_DEBUG_BREAK();
    iron_panic_index_oob(f, l, index, bound);
}
#define iron_panic_index_oob(...) iron_dbg_panic_index_oob(__VA_ARGS__)
#endif

/* Checked integer division/modulo (DIV-01). The emitter routes every integer
 * `/` and `%` through these so b == 0 becomes an Iron panic instead of a
 * SIGFPE/UB, and INT64_MIN / -1 wraps (matching the -fwrapv Int semantics)
 * instead of trapping. Narrower signed/unsigned operands promote in and
 * truncate back on assignment, which under wrap semantics is exact. */
IRON_CHECK_FN int64_t iron_idiv64(int64_t a, int64_t b,
                                  const char *site_file, int site_line) {
    if (b == 0) iron_panic_div_by_zero(site_file, site_line);
    if (b == -1) return (int64_t)(0u - (uint64_t)a); /* INT64_MIN-safe negate */
    return a / b;
}
IRON_CHECK_FN int64_t iron_imod64(int64_t a, int64_t b,
                                  const char *site_file, int site_line) {
    if (b == 0) iron_panic_div_by_zero(site_file, site_line);
    if (b == -1) return 0; /* INT64_MIN % -1 traps in hardware; result is 0 */
    return a % b;
}
IRON_CHECK_FN uint64_t iron_udiv64(uint64_t a, uint64_t b,
                                   const char *site_file, int site_line) {
    if (b == 0) iron_panic_div_by_zero(site_file, site_line);
    return a / b;
}
IRON_CHECK_FN uint64_t iron_umod64(uint64_t a, uint64_t b,
                                   const char *site_file, int site_line) {
    if (b == 0) iron_panic_div_by_zero(site_file, site_line);
    return a % b;
}

/* The counter of a loop, which the Iron compiler proved is never negative:
 * the C compiler then drops the overflow checks that cannot fail. Written
 * only in a build with --check-overflow. */
#if defined(__clang__)
#define IRON_NEVER_NEGATIVE(x) __builtin_assume((x) >= 0)
#else
#define IRON_NEVER_NEGATIVE(x) do { if ((x) < 0) __builtin_unreachable(); } while (0)
#endif

/* Integer arithmetic of a build with --check-overflow (#3613): what the
 * operators written in the program are there, instead of the plain C ones.
 * `type` is the Iron type, for the message. A division overflows in one
 * case, the smallest value by -1. The builtins are those of GCC and clang,
 * which add_overflow (iron_intrinsics.h) needs as well; clang-cl has them. */
#define IRON_CHECKED_INT(S, T)                                                    \
    IRON_CHECK_FN T iron_ck_add_##S(T a, T b, const char *type,                   \
                                    const char *site_file, int site_line) {       \
        T r;                                                                      \
        if (__builtin_expect(__builtin_add_overflow(a, b, &r), 0))                \
            iron_panic_int_overflow(site_file, site_line, '+', type,              \
                                    (uint64_t)r, (uint64_t)b);                    \
        return r;                                                                 \
    }                                                                             \
    IRON_CHECK_FN T iron_ck_sub_##S(T a, T b, const char *type,                   \
                                    const char *site_file, int site_line) {       \
        T r;                                                                      \
        if (__builtin_expect(__builtin_sub_overflow(a, b, &r), 0))                \
            iron_panic_int_overflow(site_file, site_line, '-', type,              \
                                    (uint64_t)r, (uint64_t)b);                    \
        return r;                                                                 \
    }                                                                             \
    IRON_CHECK_FN T iron_ck_mul_##S(T a, T b, const char *type,                   \
                                    const char *site_file, int site_line) {       \
        T r;                                                                      \
        if (__builtin_expect(__builtin_mul_overflow(a, b, &r), 0))                \
            iron_panic_int_overflow(site_file, site_line, '*', type,              \
                                    (uint64_t)a, (uint64_t)b);                    \
        return r;                                                                 \
    }                                                                             \
    IRON_CHECK_FN T iron_ck_neg_##S(T a, const char *type,                        \
                                    const char *site_file, int site_line) {       \
        T r;                                                                      \
        if (__builtin_expect(__builtin_sub_overflow((T)0, a, &r), 0))             \
            iron_panic_int_overflow(site_file, site_line, 'n', type,              \
                                    (uint64_t)a, 0);                              \
        return r;                                                                 \
    }
#define IRON_CHECKED_INT_DIV(S, T, MIN)                                           \
    IRON_CHECK_FN T iron_ck_div_##S(T a, T b, const char *type,                   \
                                    const char *site_file, int site_line) {       \
        if (b == 0) iron_panic_div_by_zero(site_file, site_line);                 \
        if (__builtin_expect(b == -1 && a == (MIN), 0))                           \
            iron_panic_int_overflow(site_file, site_line, '/', type,              \
                                    (uint64_t)a, (uint64_t)b);                    \
        return (T)(a / b);                                                        \
    }
IRON_CHECKED_INT(i8,  int8_t)
IRON_CHECKED_INT(i16, int16_t)
IRON_CHECKED_INT(i32, int32_t)
IRON_CHECKED_INT(i64, int64_t)
IRON_CHECKED_INT(u8,  uint8_t)
IRON_CHECKED_INT(u16, uint16_t)
IRON_CHECKED_INT(u32, uint32_t)
IRON_CHECKED_INT(u64, uint64_t)
IRON_CHECKED_INT_DIV(i8,  int8_t,  INT8_MIN)
IRON_CHECKED_INT_DIV(i16, int16_t, INT16_MIN)
IRON_CHECKED_INT_DIV(i32, int32_t, INT32_MIN)
IRON_CHECKED_INT_DIV(i64, int64_t, INT64_MIN)
#undef IRON_CHECKED_INT
#undef IRON_CHECKED_INT_DIV

/* Float to integer conversions. In C a value outside the target's range
 * (or NaN) is undefined: Int(1.0 / 0.0) printed whatever the optimizer
 * left in a register. Iron saturates: NaN converts to 0, a value above the
 * largest (below the smallest) value of the type to that largest
 * (smallest) value, anything else truncates toward zero (manual 2.9). */
#define IRON_F2I_SAT(name, T, lo, hi, lo_d, hi_d)                         \
    IRON_CHECK_FN T name(double x) {                                      \
        if (x != x) return 0;                                             \
        if (x >= (hi_d)) return (hi);                                     \
        if (x <= (lo_d)) return (lo);                                     \
        return (T)x;                                                      \
    }
IRON_F2I_SAT(iron_f2i_i8,  int8_t,   INT8_MIN,  INT8_MAX,  -128.0, 127.0)
IRON_F2I_SAT(iron_f2i_i16, int16_t,  INT16_MIN, INT16_MAX, -32768.0, 32767.0)
IRON_F2I_SAT(iron_f2i_i32, int32_t,  INT32_MIN, INT32_MAX, -2147483648.0, 2147483647.0)
IRON_F2I_SAT(iron_f2i_i64, int64_t,  INT64_MIN, INT64_MAX,
             -9223372036854775808.0, 9223372036854775808.0)
IRON_F2I_SAT(iron_f2i_u8,  uint8_t,  0, UINT8_MAX,  0.0, 255.0)
IRON_F2I_SAT(iron_f2i_u16, uint16_t, 0, UINT16_MAX, 0.0, 65535.0)
IRON_F2I_SAT(iron_f2i_u32, uint32_t, 0, UINT32_MAX, 0.0, 4294967295.0)
IRON_F2I_SAT(iron_f2i_u64, uint64_t, 0, UINT64_MAX, 0.0, 18446744073709551616.0)
#undef IRON_F2I_SAT

/* Shifts. In C a count outside 0..width-1, or a left shift of a negative
 * value, is undefined (it gave garbage, e.g. 1 << 65). Iron defines them:
 * a count of the width or more gives 0 for <<, and for >> the sign fill
 * (0 or -1); a negative count panics. Left shifts work on the unsigned
 * bits, so -1 << 3 is -8. */
/* A UInt64 / UInt count above the largest Int is a count past the width,
 * not a negative one: clamp it before it reaches the int64_t parameter. */
IRON_CHECK_FN int64_t iron_shift_count_u64(uint64_t n) {
    return n > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)n;
}
IRON_CHECK_FN int64_t iron_shl_i64(int64_t a, int64_t n, const char *site_file, int site_line) {
    if (n < 0) iron_panic_negative_shift(site_file, site_line, n);
    if (n >= 64) return 0;
    return (int64_t)((uint64_t)a << n);
}
IRON_CHECK_FN int64_t iron_shr_i64(int64_t a, int64_t n, const char *site_file, int site_line) {
    if (n < 0) iron_panic_negative_shift(site_file, site_line, n);
    if (n >= 64) return a < 0 ? -1 : 0;
    return a >> n;
}
IRON_CHECK_FN int32_t iron_shl_i32(int32_t a, int64_t n, const char *site_file, int site_line) {
    if (n < 0) iron_panic_negative_shift(site_file, site_line, n);
    if (n >= 32) return 0;
    return (int32_t)((uint32_t)a << n);
}
IRON_CHECK_FN int32_t iron_shr_i32(int32_t a, int64_t n, const char *site_file, int site_line) {
    if (n < 0) iron_panic_negative_shift(site_file, site_line, n);
    if (n >= 32) return a < 0 ? -1 : 0;
    return a >> n;
}
IRON_CHECK_FN uint64_t iron_shl_u64(uint64_t a, int64_t n, const char *site_file, int site_line) {
    if (n < 0) iron_panic_negative_shift(site_file, site_line, n);
    return n >= 64 ? 0 : a << n;
}
IRON_CHECK_FN uint64_t iron_shr_u64(uint64_t a, int64_t n, const char *site_file, int site_line) {
    if (n < 0) iron_panic_negative_shift(site_file, site_line, n);
    return n >= 64 ? 0 : a >> n;
}

/* LIST-01: expression-form bounds check. Panics on i < 0 || i >= n (unsigned
 * compare covers both), otherwise returns i — so an inlined `arr[i]` in a
 * consumer expression becomes `arr[iron_bounds_idx(i, n, ...)]` without
 * needing a preceding statement. */
IRON_CHECK_FN int64_t iron_bounds_idx(int64_t i, int64_t n,
                                      const char *site_file, int site_line) {
    if ((uint64_t)i >= (uint64_t)n) iron_panic_index_oob(site_file, site_line, i, n);
    return i;
}

/* The check of a round in a loop that asked before it started whether all its
 * indices are in range (#3479): with `ok` there is nothing to check. */
IRON_CHECK_FN int64_t iron_bounds_idx_unless(bool ok, int64_t i, int64_t n,
                                             const char *site_file, int site_line) {
    if (!ok && (uint64_t)i >= (uint64_t)n) iron_panic_index_oob(site_file, site_line, i, n);
    return i;
}

/* 2026-07 UNCHK-IDX: per-site unchecked indexing (`xs.get_unchecked(i)` /
 * `xs.set_unchecked(i, v)`). The emitter wraps the index of an author-declared
 * unchecked access in IRON_UNCHECKED_IDX instead of iron_bounds_idx:
 *   - normal build: expands to the bare index — raw access, zero overhead,
 *     no guard for clang's loop vectorizer to trip over. Out-of-bounds here
 *     is undefined behavior, exactly like C.
 *   - --debug-build (-DIRON_DEBUG_ALLOCATOR): keeps the full LIST-01 guard,
 *     panicking through iron_panic_index_oob_unchecked whose headline names
 *     the site as declared-unchecked ("index out of bounds (unchecked site)").
 * Keeping the build-mode split in the C preprocessor means one generated TU
 * serves both modes and the LIR/optimizer never need to know the build mode.
 * The macro is expression-form (composes as an array subscript) and its
 * arguments are emitter-materialized values with no side effects. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_index_oob_unchecked(const char *site_file, int site_line,
                                    int64_t index, int64_t bound);
#ifdef IRON_DEBUG_TRAPS_ON
IRON_CHECK_FN IRON_NORETURN void iron_dbg_panic_index_oob_unchecked(const char *f, int l,
                                                                   int64_t index,
                                                                   int64_t bound) {
    if (iron_debug_panic_stop(f, l, "index out of bounds (unchecked site) (index %lld, bound %lld)",
                              (long long)index, (long long)bound))
        IRON_DEBUG_BREAK();
    iron_panic_index_oob_unchecked(f, l, index, bound);
}
#define iron_panic_index_oob_unchecked(...) iron_dbg_panic_index_oob_unchecked(__VA_ARGS__)
#endif
#ifdef IRON_DEBUG_ALLOCATOR
IRON_CHECK_FN int64_t iron_bounds_idx_unchecked(int64_t i, int64_t n,
                                                const char *site_file,
                                                int site_line) {
    if ((uint64_t)i >= (uint64_t)n)
        iron_panic_index_oob_unchecked(site_file, site_line, i, n);
    return i;
}
/* The site arrives as one argument (`IRON_SITE`, which expands to two). */
#define IRON_UNCHECKED_IDX(i, n, ...) \
    iron_bounds_idx_unchecked((i), (n), __VA_ARGS__)
#else
#define IRON_UNCHECKED_IDX(i, n, ...) (i)
#endif

/* Phase 24 DROP-04/05 (Plan 24-03): partial-init cleanup + panic-trap TLS state.
 * Definitions live in iron_panic.c; canonical typedef + struct body + externs
 * also in iron_panic.h. Duplicated here (with the same layout) so generated user
 * binaries include all needed types via the single iron_runtime.h preamble
 * without depending on iron_panic.h directly.
 * Guard against double-definition when iron_panic.h is also included (e.g.,
 * in iron_panic.c which includes both). */
#ifndef IRON_INIT_CLEANUP_ENTRY_DEFINED
#define IRON_INIT_CLEANUP_ENTRY_DEFINED
typedef struct IronInitCleanupEntry {
    void (*drop_fn)(void *);
    void *field_ptr;
    struct IronInitCleanupEntry *prev;
} IronInitCleanupEntry;
#endif /* IRON_INIT_CLEANUP_ENTRY_DEFINED */
#ifdef IRON_TASKS_VIRTUAL
#define iron_init_cleanup_top      (iron_tl()->init_cleanup_top)
#define iron_in_destructor         (iron_tl()->in_destructor)
#define iron_current_dropping_type (iron_tl()->current_dropping_type)
#else
extern _Thread_local IronInitCleanupEntry *iron_init_cleanup_top;
extern _Thread_local bool iron_in_destructor;
extern _Thread_local const char *iron_current_dropping_type;
#endif
void iron_init_cleanup_register(IronInitCleanupEntry *entry,
                                 void (*drop_fn)(void *), void *field_ptr);
void iron_init_cleanup_run_and_clear(void);

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_destructor_aborted(const char *type_name,
                                    const char *drop_site_file,
                                    int drop_site_line);

/* Phase 20 PTR-10: stack-pointer deref check (OQ-B Option C — separate
 * static-inline; preserves Phase 19 ABI lock). Iron's release codegen
 * inlines this trivially.
 *
 * Distinct from iron_check_pointer_gen because stack pointers carry the
 * TLS counter snapshot at &-site instead of an IronAllocHdr-sourced gen;
 * compares fp.gen directly against the current iron_stack_gen.
 *
 * Pitfall 7 isomorphism: matches iron_check_pointer_gen shape (load
 * generation source, compare, panic) so Phase 30's elision pass templates
 * over both. CONTEXT-locked: do not change to out-of-line without
 * coordinating with Phase 30. */
IRON_CHECK_FN void iron_check_stack_pointer_gen(Iron_FatPtr fp,
                                                const char *deref_file,
                                                int deref_line) {
    IRON_GENCHECK_COUNT_BUMP_STACK();  /* Phase 30 OPT-08: no-op unless IRON_GENCHECK_COUNT */
#ifndef IRON_DEBUG_TRAPS_ON
    if (IRON_LIKELY(iron_stack_gen_open(fp.gen))) return;
    iron_check_ptr_slow(fp.gen, deref_file, deref_line);
#else
    if (!iron_stack_gen_live(fp.gen)) {
        iron_panic_stale_stack_pointer(deref_file, deref_line, fp.gen);
    }
    /* A pointer the producer said was a stack pointer but whose gen is a
     * slot one (a parameter that received a heap pointer): check it as one. */
    if (!(fp.gen & IRON_STACK_TAG) && !iron_gen_live(fp.gen)) {
        iron_panic_stale_gen(deref_file, deref_line, fp.gen);
    }
#endif
}

/* ── Phase 28 GA1: arena-pointer deref check (3rd isomorphic sibling) ───────
 * Arena fat pointers carry a SNAPSHOT of the owning Arena's live generation
 * counter; their minimal prefix header (IronArenaAllocHdr — defined in
 * runtime/iron_arena_rt.h, 16B: arena_gen@0 + size@8) holds a back-reference
 * to that counter at offset 0. Deref recovers the header via
 * `((IronArenaAllocHdr*)addr)-1`, loads *hdr->arena_gen (the arena's CURRENT
 * generation), and panics on mismatch — i.e. when reset()/restore() bumped the
 * generation since the pointer was taken (O(1) mass-invalidation; GA1).
 *
 * Distinct from iron_check_pointer_gen (heap: gen lives INSIDE the per-alloc
 * header) and iron_check_stack_pointer_gen (stack: gen is a TLS counter): the
 * arena helper reads through a POINTER to the arena's shared counter. Per the
 * CONTEXT-locked note above (iron_runtime.h:285-290), Phase 19's substrate
 * stays UNTOUCHED — this is a separate isomorphic sibling so Phase 30's
 * elision pass templates over all three with the same shape.
 *
 * IronArenaAllocHdr and iron_panic_arena_stale are forward-declared here so
 * this static-inline can be defined WITHOUT iron_runtime.h pulling in
 * runtime/iron_arena_rt.h — mirroring how the heap/stack siblings forward-
 * declare their panic functions above. The header's arena_gen back-ref is the
 * first field (offset 0, ABI-locked in iron_arena_rt.h), so the recovered
 * pointer-to-counter is read directly without the full struct definition. The
 * full IronArenaAllocHdr definition + ABI _Static_asserts live in
 * runtime/iron_arena_rt.h, included by every consumer that allocates from an
 * arena. */
struct IronArenaAllocHdr;  /* full def + ABI lock in runtime/iron_arena_rt.h */

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_arena_stale(const char *deref_file,
                            int deref_line,
                            const struct IronArenaAllocHdr *hdr);
#ifdef IRON_DEBUG_TRAPS_ON
IRON_CHECK_FN IRON_NORETURN void iron_dbg_panic_arena_stale(const char *f, int l,
                                                           const struct IronArenaAllocHdr *hdr) {
    if (iron_debug_panic_stop(f, l, "stale pointer dereference (arena)")) IRON_DEBUG_BREAK();
    iron_panic_arena_stale(f, l, hdr);
}
#define iron_panic_arena_stale(...) iron_dbg_panic_arena_stale(__VA_ARGS__)
#endif

IRON_CHECK_FN void iron_check_arena_pointer_gen(Iron_FatPtr fp,
                                                const char *deref_file,
                                                int deref_line) {
    IRON_GENCHECK_COUNT_BUMP_ARENA();  /* Phase 30 OPT-08: no-op unless IRON_GENCHECK_COUNT */
    /* The pointer's gen is its arena segment's slot generation: a reset, a
     * restore to a save point taken before the segment, or the arena's end
     * changes the table entry (#432, #540). Nothing is read from the arena
     * itself, which may be gone. */
    if (!iron_gen_live(fp.gen)) {
        iron_panic_stale_gen(deref_file, deref_line, fp.gen);
    }
}

/* The check for a pointer whose producer does not say where it points (a
 * field, a list element, a parameter, a call result, a capture): the gen
 * itself says which check applies (#539). */
IRON_CHECK_FN void iron_check_ptr(Iron_FatPtr fp, const char *deref_file, int deref_line) {
    uint64_t g = fp.gen;
#ifndef IRON_DEBUG_TRAPS_ON
    if (g & IRON_STACK_TAG) {
        if (IRON_LIKELY(iron_stack_gen_open(g))) return;
    } else if (IRON_LIKELY(iron_gen_live(g))) {
        return;
    }
    iron_check_ptr_slow(g, deref_file, deref_line);
#else
    /* --debug: the panic stops the debugger on the Iron line. */
    if (g & IRON_STACK_TAG) {
        if (!iron_stack_gen_live(g)) iron_panic_stale_stack_pointer(deref_file, deref_line, g);
    } else if (!iron_gen_live(g)) {
        iron_panic_stale_gen(deref_file, deref_line, g);
    }
#endif
}

/* ── Threads, mutexes, condition variables, read-write locks (iron_os.c) ──
 * The handles are opaque storage large enough for the platform primitive
 * (pthread or Win32); iron_os.c checks the sizes with static assertions.
 * Every runtime thread (spawned tasks, the language server's workers) gets
 * the main thread's usual 8 MB stack: secondary threads otherwise get the
 * platform default (512 KB on macOS), where deep recursion overflowed. */
/* Sanitizer builds give a stack frame many times its release size (the
 * type checker's check_expr_impl is 2.5 KB in a release build and 66 KB
 * under ASan at -O0), so nesting a release build handles overflowed 8 MB
 * there (#590): their threads get 256 MB of (lazily committed) stack. */
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define IRON_SANITIZED_BUILD 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define IRON_SANITIZED_BUILD 1
#endif
#endif
#ifndef IRON_THREAD_STACK_SIZE
#ifdef IRON_SANITIZED_BUILD
#define IRON_THREAD_STACK_SIZE ((size_t)256 * 1024 * 1024)
#elif defined(IRON_UNOPTIMIZED_BUILD)
/* The toolchain's own runtime built without optimization (CMakeLists.txt
 * sets this for a Debug build and for one with no build type): the frames
 * of the analyzer's recursive walks are several times a release build's,
 * and the language server's 8 MB threads overflowed on the nesting a
 * release build handles. Same size as the compiler's own thread
 * (src/cli/main.c). */
#define IRON_THREAD_STACK_SIZE ((size_t)64 * 1024 * 1024)
#else
#define IRON_THREAD_STACK_SIZE ((size_t)8 * 1024 * 1024)
#endif
#endif
typedef struct { _Alignas(16) unsigned char opaque[64];  } iron_mutex_t;
typedef struct { _Alignas(16) unsigned char opaque[64];  } iron_cond_t;
typedef struct { _Alignas(16) unsigned char opaque[256]; } iron_rwlock_t;
typedef struct { uintptr_t handle; } iron_thread_t;

/* One-time initialization shared by every thread: a C11 atomic state
 * machine (0 untouched, 1 running, 2 done), so a zero initializer is
 * valid on every platform (Apple's PTHREAD_ONCE_INIT is not zero). */
typedef struct { atomic_int state; } iron_once_t;
#define IRON_ONCE_INIT { 0 }
void iron_once(iron_once_t *once, void (*fn)(void));

int  iron_thread_create(iron_thread_t *t, void *(*fn)(void *), void *arg);
/* Names the calling thread (a spawned task's `spawn("name")`), as the
 * debugger's threads view and crash reports show it. */
void iron_thread_set_name(const char *name);
/* The name this thread was given last ("" when none), at most as long as
 * the debuggers show. */
typedef struct { char text[64]; } iron_thread_name_t;
void iron_thread_get_name(iron_thread_name_t *out);
/* The OS id of the calling thread, as debuggers show it (Linux tid,
 * macOS thread id, Windows thread id). */
uint64_t iron_thread_os_id(void);
/* For a thread the runtime did not start that runs Iron code (a native
 * library calling an Iron callback on its own thread): when that thread
 * exits, its stack scope number and cached generation slots go back, as
 * they do for a runtime thread. Call it on the thread before the Iron
 * code; idempotent, and a thread-local test after the first call. Other
 * per-thread state (the thread id, lock holders, arenas) is made lazily
 * on any thread and needs nothing. Returns false if the OS could not
 * register cleanup. Do not enter Iron on failure. A later call can retry. */
bool iron_thread_adopt(void);

/* ── A foreign library loaded at run time, for C adapters (#1455) ──
 *
 * An adapter that loads a vendor's library by path binds its exports in
 * one call, brackets every call into it with enter and leave, and closes
 * it once no call is in flight:
 *
 *   static Iron_Library g_library;                  // static, never freed
 *   static SbSendFn g_send;                         // one variable per export
 *   static const Iron_LibraryExport g_exports[] = {
 *       IRON_LIBRARY_EXPORT("SbSend", g_send),
 *   };
 *   if (iron_library_open(&g_library, path, g_exports, 1) != IRON_LIBRARY_OK)
 *       report(iron_library_error(&g_library));
 *   if (iron_library_enter(&g_library)) { g_send(...); iron_library_leave(&g_library); }
 *   iron_library_close(&g_library);
 *
 * - An Iron_Library has static storage and is never freed; all zero is
 *   "never opened". The exports table outlives it (static const): close
 *   writes null into every slot through it.
 * - open loads the file and looks up every name. Only when all are found
 *   are the slots written, and then the library is open for calls before
 *   open returns, so a callback that fires during the library's own
 *   initialise call can make guarded calls. On any failure nothing stays
 *   loaded, every slot is null and enter answers false. Several missing
 *   names are all named in the error text, in table order.
 * - enter answers false before open, after close and from the moment a
 *   close has begun; the slots must not be called then. After true, call
 *   through the slots and then leave, on the same thread. enter nests,
 *   also from a callback inside a guarded call, and never blocks.
 * - close refuses new calls, waits until every call in flight has left,
 *   nulls the slots and unloads. A call that never returns therefore
 *   blocks close. Of several concurrent closes exactly one answers OK.
 *   A thread inside a guarded call (of any library) is refused with
 *   IRON_LIBRARY_IN_CALL instead of waiting for itself. After close the
 *   library can be opened again.
 * - Left to the adapter: call the library's own finalise function before
 *   close; never close from one of the library's callbacks (the unload
 *   would remove the code under the callback's frame); release what the
 *   callbacks use only after close answered OK or UNLOAD_FAILED.
 * - The loader exists on Windows (LoadLibraryW of the UTF-8 path, with its
 *   search order). Elsewhere open answers IRON_LIBRARY_UNSUPPORTED.
 * - iron_library_in_call answers whether the calling thread is inside a
 *   guarded call of any library: an adapter asks it before the library's
 *   finalise call, which cannot be undone when close then refuses.
 * - iron_library_error is the text of the last failed open or close; read
 *   it on the thread that got the failure. It is reliable when the
 *   adapter does not open or close one library on two threads at once,
 *   which it should not do anyway: its own state around the library (a
 *   registered handler) needs the same order. */
typedef struct { _Alignas(16) unsigned char opaque[512]; } Iron_Library;
typedef struct { const char *name; void *slot; } Iron_LibraryExport;
/* `variable` is the function pointer variable that receives the export; a
 * variable that is not pointer-sized does not compile. */
#define IRON_LIBRARY_EXPORT(name, variable)                                        \
    { (name), (void *)((char *)&(variable) + 0 * sizeof(struct {                   \
          _Static_assert(sizeof(variable) == sizeof(void *),                       \
                         "the slot of an export is a function pointer variable");  \
          char c; })) }
enum {
    IRON_LIBRARY_OK = 0,
    IRON_LIBRARY_NOT_LOADED,     /* the OS could not load the file */
    IRON_LIBRARY_NO_EXPORT,      /* one or more names are missing; nothing stays loaded */
    IRON_LIBRARY_ALREADY_OPEN,   /* open of a library that is open, opening or closing */
    IRON_LIBRARY_BAD_PATH,       /* the path is not valid UTF-8 */
    IRON_LIBRARY_UNSUPPORTED,    /* this platform has no loader */
    IRON_LIBRARY_NOT_OPEN,       /* close of a library that is not open (or lost to another close) */
    IRON_LIBRARY_IN_CALL,        /* close by a thread inside iron_library_enter */
    IRON_LIBRARY_UNLOAD_FAILED   /* the OS refused the unload; the library is closed all the same */
};
int  iron_library_open(Iron_Library *lib, const char *utf8_path,
                       const Iron_LibraryExport *exports, size_t count);
const char *iron_library_error(const Iron_Library *lib);
bool iron_library_enter(Iron_Library *lib);
bool iron_library_in_call(void);
void iron_library_leave(Iron_Library *lib);
int  iron_library_close(Iron_Library *lib);

int  iron_thread_join(iron_thread_t t);
int  iron_thread_detach(iron_thread_t t);
iron_thread_t iron_thread_self(void);
bool iron_thread_equal(iron_thread_t a, iron_thread_t b);
void iron_mutex_init(iron_mutex_t *m);
void iron_mutex_lock(iron_mutex_t *m);
void iron_mutex_unlock(iron_mutex_t *m);
void iron_mutex_destroy(iron_mutex_t *m);
void iron_cond_init(iron_cond_t *c);
void iron_cond_wait(iron_cond_t *c, iron_mutex_t *m);
void iron_cond_signal(iron_cond_t *c);
void iron_cond_broadcast(iron_cond_t *c);
void iron_cond_destroy(iron_cond_t *c);
void iron_rwlock_init(iron_rwlock_t *l);
void iron_rwlock_rdlock(iron_rwlock_t *l);
void iron_rwlock_wrlock(iron_rwlock_t *l);
void iron_rwlock_rdunlock(iron_rwlock_t *l);
void iron_rwlock_wrunlock(iron_rwlock_t *l);
void iron_rwlock_destroy(iron_rwlock_t *l);

#define IRON_THREAD_CREATE(t,fn,arg)   iron_thread_create(&(t),(fn),(arg))
#define IRON_THREAD_JOIN(t)            iron_thread_join((t))
#define IRON_MUTEX_INIT(m)             iron_mutex_init(&(m))
#define IRON_MUTEX_LOCK(m)             iron_mutex_lock(&(m))
#define IRON_MUTEX_UNLOCK(m)           iron_mutex_unlock(&(m))
#define IRON_MUTEX_DESTROY(m)          iron_mutex_destroy(&(m))
#define IRON_COND_INIT(c)              iron_cond_init(&(c))
#define IRON_COND_WAIT(c,m)            iron_cond_wait(&(c), &(m))
#define IRON_COND_SIGNAL(c)            iron_cond_signal(&(c))
#define IRON_COND_BROADCAST(c)         iron_cond_broadcast(&(c))
#define IRON_COND_DESTROY(c)           iron_cond_destroy(&(c))
#define IRON_RWLOCK_INIT(l)            iron_rwlock_init(&(l))
#define IRON_RWLOCK_RDLOCK(l)          iron_rwlock_rdlock(&(l))
#define IRON_RWLOCK_WRLOCK(l)          iron_rwlock_wrlock(&(l))
#define IRON_RWLOCK_RDUNLOCK(l)        iron_rwlock_rdunlock(&(l))
#define IRON_RWLOCK_WRUNLOCK(l)        iron_rwlock_wrunlock(&(l))
#define IRON_RWLOCK_DESTROY(l)         iron_rwlock_destroy(&(l))

/* ── Iron_String ────────────────────────────────────────────────────────────
 * String type with Small String Optimisation (SSO).
 * Strings <= IRON_STRING_SSO_MAX bytes are stored inline without heap
 * allocation. Longer strings are heap-allocated. The intern table
 * deduplicates identical string content for literal strings.
 */
#define IRON_STRING_SSO_MAX 23

/* Distinct tags preserve both union member types in Windows CodeView/PDB.
 * LLDB can otherwise resolve both unnamed structs to the heap layout. */
struct iron_string_heap_storage {
    char    *data;
    uint32_t byte_length;
    uint32_t codepoint_count;
    /* Byte 23 is shared with the terminator of a full SSO payload. */
    uint8_t  _padding[IRON_STRING_SSO_MAX - sizeof(char *) - 2 * sizeof(uint32_t)];
    uint8_t  flags; /* bit 0 = is_heap, bit 1 = is_interned, bits 2/3 = parser character properties, bit 4 = page-owned */
};

_Static_assert(sizeof(((struct iron_string_heap_storage *)0)->_padding) >= 1 + sizeof(uint32_t),
               "concat metadata and the bounded-page offset must fit on every pointer width");
_Static_assert(offsetof(struct iron_string_heap_storage, flags) == IRON_STRING_SSO_MAX,
               "heap flags must overlap the last SSO terminator on every pointer width");

struct iron_string_sso_storage {
    /* data[len] holds the terminator, including for a 23-byte string. */
    char    data[IRON_STRING_SSO_MAX + 1];
    uint8_t len;
};

typedef struct {
    union {
        struct iron_string_heap_storage heap;
        struct iron_string_sso_storage sso;
    };
} Iron_String;
/* IronLentSame for two strings (#3104). */
int    iron_lent_same_string(const Iron_String *a, const Iron_String *b);

/* Only the parser records these immutable character properties. PLAIN
 * additionally means that no byte needs a JSON escape. A fully occupied
 * SSO string uses this byte as its NUL and therefore stays unmarked. */
#define IRON_STRING_JSON_PLAIN 4u
#define IRON_STRING_JSON_UTF8 8u
#define IRON_STRING_PAGED 16u

/* Iron_String API */
Iron_String  iron_string_from_cstr(const char *cstr, size_t byte_len);
/* printf-style formatting of interpolation parts (iron_fmt.c). */
Iron_String  iron_string_format(const char *fmt, ...);
/* String interpolation: fmt holds only the conversions %lld, %llu, %s
 * (a C string) and %S (a const Iron_String *, copied whole: zero bytes
 * included). */
Iron_String  iron_string_interp(const char *fmt, ...);
Iron_String  iron_string_from_literal(const char *lit, size_t byte_len);
const char  *iron_string_cstr(const Iron_String *s);
/* The bytes of a `String` argument of an `extern func` (manual 5.8). C
 * reads them up to the first zero byte, so a string that holds one would
 * arrive as another, shorter text: that stops the program at the call
 * (#2448, #2489). Generated code calls it at each such argument. */
const char  *(iron_string_extern_arg)(const Iron_String *s, const char *site_file, int site_line);
#define iron_string_extern_arg(s) (iron_string_extern_arg)((s), IRON_SITE)
size_t       iron_string_byte_len(const Iron_String *s);
/* The number of characters. It is counted once and kept in the string's own
 * block, a word that only this function uses, so a caller sees no change and
 * clang may hoist the call out of a loop. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((pure))
#endif
size_t       iron_string_codepoint_count(const Iron_String *s);
/* 5^q for q from -342 to 308 (row q + 342), 128 bits, {high, low}: what a
 * decimal is read with (iron_pow5.h). */
extern const uint64_t iron_pow5_128[651][2];
bool         iron_string_equals(const Iron_String *a, const Iron_String *b);
/* Most comparisons end at the lengths, which are in the two values: only two
 * texts of one length that is not zero are read by a call. */
static inline size_t iron_string_byte_len_inline(const Iron_String *s) {
    return (s->heap.flags & 1u) ? (size_t)s->heap.byte_length : (size_t)s->sso.len;
}
static inline bool iron_string_equals_inline(const Iron_String *a, const Iron_String *b) {
    size_t n = iron_string_byte_len_inline(a);
    if (n != iron_string_byte_len_inline(b)) return false;
    return n == 0 || iron_string_equals(a, b);
}
#define iron_string_equals(a, b) iron_string_equals_inline((a), (b))
int          iron_string_compare(const Iron_String *a, const Iron_String *b);
Iron_String  iron_string_concat(const Iron_String *a, const Iron_String *b);
/* `s += t`: like concat, growing a uniquely owned buffer in place (#597). */
Iron_String  iron_string_concat_append(const Iron_String *a, const Iron_String *b);
Iron_String  iron_string_intern(Iron_String s);
/* Consumes one owned string value. Heap-backed interned literals remain owned
 * by the runtime and are ignored; non-interned heap storage is freed. Any
 * by-value aliases of a released string become invalid and must not be used. */
void         iron_string_release(Iron_String *s);
/* Registers one more owner of the string's characters (a copy of the value
 * that will be released on its own). No-op for inline and interned strings. */
void         iron_string_retain(const Iron_String *s);
/* Only a String with counted storage calls the two functions: one of up to
 * IRON_STRING_SSO_MAX bytes and an interned one have nothing to count, and
 * most Strings are short. */
static inline void iron_string_retain_inline(const Iron_String *s) {
    if (s && (s->heap.flags & 3u) == 1u) iron_string_retain(s);
}
static inline void iron_string_release_inline(Iron_String *s) {
    if (!s) return;
    if ((s->heap.flags & 3u) == 1u) iron_string_release(s);
    else __builtin_memset(s, 0, sizeof(*s));
}
#ifndef IRON_STRING_COUNT_FUNCTIONS
#define iron_string_retain(s)  iron_string_retain_inline(s)
#define iron_string_release(s) iron_string_release_inline(s)
#endif
/* In-place construction for producers of binary data (iron_string.c):
 * alloc gives `byte_len` writable bytes through *bytes, seal keeps the
 * first `byte_len` once they are written. *s must not move in between. */
void         iron_string_alloc_bytes(Iron_String *s, size_t byte_len, char **bytes);
void         iron_string_seal_bytes(Iron_String *s, size_t byte_len);

/* UTF-16 for foreign boundaries: for C adapters, not reachable from Iron
 * code (iron_string.c). Invalid input is an error result; nothing is ever
 * replaced by U+FFFD. */

/* As a count of units or bytes: the text ends at its first zero. No other
 * negative count is accepted, so a wrong count from a library is an error
 * and not an unbounded read. */
#define IRON_NUL_TERMINATED INT64_MIN

/* UTF-16 to an owned Iron string. `count` units are converted, zero units
 * included (each becomes a zero byte), and no unit after them is read; with
 * IRON_NUL_TERMINATED the units before the first zero are. False for an
 * unpaired surrogate (a high one as the last counted unit is unpaired), a
 * negative count, a null pointer with a nonzero count, or a result of 4 GiB
 * or more. *out is always a valid string afterwards, the empty one on
 * failure: release it with iron_string_release either way. */
bool         iron_string_from_utf16(Iron_String *out, const uint16_t *units, int64_t count);

/* UTF-8 to UTF-16 in the caller's buffer. `bytes` bytes of `utf8` are
 * converted, or those before the first zero with IRON_NUL_TERMINATED. With
 * `terminate` a zero unit is written after the text and counted, and a
 * zero byte inside the text is an error (the receiver would stop there);
 * without it a zero byte becomes a zero unit. Returns the units the result
 * needs, or -1 for text that is not well-formed UTF-8 (or a negative count,
 * or a null pointer with a nonzero count). The buffer is written only when
 * `capacity` is at least the result, and then with exactly that many units;
 * otherwise nothing is written. So (NULL, 0) asks for the size, and a
 * result greater than `capacity` means "not converted": test
 * `n < 0 || n > capacity`, never `n <= 0`. */
int64_t      iron_utf16_from_utf8(const char *utf8, int64_t bytes, bool terminate,
                                  uint16_t *out, int64_t capacity);

/* ── Phase 26 POL-06: rc policy runtime API ──────────────────────────────────
 *
 * Replaces the pre-v4 control-block-plus-value shape entirely.
 * The legacy v1.x design (separate control block + value pointer) is gone
 * because it predated the Phase 19 atomic-ordering convention and had zero
 * codegen call sites (verified via `grep iron_rc_retain\|iron_rc_release
 * src/lir/ src/hir/ src/cli/` → zero hits).
 *
 * Allocation: iron_rc_alloc(size, drop_fn) returns the user pointer; the
 * Iron_RcHeader is the prefix of the block, recoverable in O(1) via
 * iron_rc_header_of(user_ptr).
 *
 * Atomic discipline (mirrors Phase 19 macros + new FETCH_SUB_RELEASE /
 * FENCE_ACQUIRE pair above): retain = relaxed-inc; release = release-dec;
 * on prev == 1, acquire-fence then drop_fn(user_ptr) then iron_mem_free(block).
 *
 * Underflow detection: assert prev > 0 in debug builds; silent wrap in
 * release. Overflow detection: saturate at UINT64_MAX-1 (iron_oom_abort
 * deterministically — UINT64_MAX retains is physically unreachable).
 *
 * Phase 27 will add weak rc + upgrade; Iron_RcHeader will grow a
 * weak_count field but the refcount@0 + drop_fn@8 layout is ABI-frozen. */
void *iron_rc_alloc_with_list(size_t size, size_t list_bytes, unsigned lists, void (*drop)(void *), void **items);
typedef struct IronRcPage IronRcPage;
void *iron_rc_page_alloc_with_list(IronRcPage **cursor, size_t size, size_t list_bytes,
                                  unsigned lists, void (*drop)(void *), void **items);
void iron_rc_page_seal(IronRcPage **cursor);
/* Retire consecutive sole owners on one page. The caller has independently
 * checked the supplied strong references and their addresses. finish returns
 * how many payloads, in descending address order, it finished in place. It
 * must not publish any of the cells or revisit one it reports as finished. */
typedef size_t (*IronRcFinishLeaves)(void *last, size_t stride, size_t count);
size_t iron_rc_release_leaf_run(void *last, size_t count, size_t stride, unsigned inline_lists,
                                void (*drop)(void *), IronRcFinishLeaves finish);
typedef enum { IRON_PAGE_FILLING, IRON_PAGE_SPARSE, IRON_PAGE_DENSE } IronPageOccupancy;
void iron_rc_page_open_batch(IronRcPage **cursor);
IronPageOccupancy iron_rc_page_occupancy(IronRcPage *page);
void *iron_page_alloc(IronRcPage **cursor, size_t size, void **owner);
void iron_page_release(void *owner);
void iron_page_retain(void *owner);
void iron_string_alloc_paged(Iron_String *s, size_t len, char **dst, IronRcPage **cursor);
void iron_rc_finish_inline_lists(void *cell, unsigned lists);
void          *iron_rc_alloc(size_t size, void (*drop_fn)(void *));
void          *iron_rc_alloc_aligned(size_t size, size_t align, void (*drop_fn)(void *));
void           iron_rc_retain(void *user_ptr);
void           iron_rc_release(void *user_ptr);
Iron_RcHeader *iron_rc_header_of(void *user_ptr);
/* Generation of a checked pointer into an rc object (`&r.field`, #540). */
uint64_t       iron_rc_ptr_gen(void *user_ptr);

/* ── Phase 27 weak rc API ────────────────────────────────────────────────────
 *
 * `weak rc T` is a non-owning reference (POL-08). Block layout is unchanged
 * — weak handles point at the same user pointer the strong rc carried, just
 * tagged by the static type IRON_TYPE_WEAK_RC at the compiler level.
 *
 * Lifecycle (CONTEXT.md GA1):
 *   strong → 0   : drop_fn fires (Phase 26); block freed ONLY when
 *                  weak_count == 0 (acquire-load). Else block retained.
 *   weak   → 0   : block freed ONLY when refcount == 0 (acquire-load).
 *                  Else strong's eventual final-drop frees.
 *
 * Atomic discipline (CONTEXT.md GA1 + GA2):
 *   weak_count inc/dec : memory_order_relaxed (Iron does not surface
 *                        get_mut so Mara Bos's Acquire/Release is N/A;
 *                        see RC-LAYOUT.md §8 for the rationale).
 *   upgrade()          : Rust Arc canonical — acquire-load on refcount +
 *                        relaxed/relaxed CAS loop; returns NULL on
 *                        observed refcount==0 (covers mid-destructor race).
 *
 * See docs/dev/RC-LAYOUT.md §8 for the full state machine, upgrade race
 * diagram, and Mara-vs-Iron memory-ordering divergence rationale. */
void  iron_weak_rc_retain(void *user_ptr);
void  iron_weak_rc_release(void *user_ptr);
void *iron_rc_downgrade(void *strong_user_ptr);   /* rc T -> weak rc T */
void *iron_rc_upgrade(void *weak_user_ptr);       /* weak rc T -> T? (NULL on dead) */

/* ── Phase 29 OPT-08 input: opt-in rc-op counter ─────────────────────────────
 *
 * `iron_rc_retain` / `iron_rc_release` carry a pair of `_Atomic uint64_t`
 * counters guarded by the IRON_RC_COUNT compile-time macro. The macro is OFF
 * by default — normal builds add ZERO instructions to the hot path and the
 * deterministic phase-invariant test counts are unaffected.
 *
 * Defining IRON_RC_COUNT (e.g. an instrumented OPT-08 benchmark build) turns
 * the counters ON. They feed the deferred OPT-08 measurement that informs the
 * deferred OQ-07 `arc`-policy decision (see docs/dev/RC-ELISION.md).
 *
 * The accessor + reset are ALWAYS declared (stable symbol regardless of the
 * macro). When IRON_RC_COUNT is undefined they report zeros and reset is a
 * no-op, so callers compile and link identically in both configurations. */
void iron_rc_op_counts(uint64_t *retains, uint64_t *releases);
void iron_rc_op_counts_reset(void);

/* ── Iron_Error ──────────────────────────────────────────────────────────────
 * Lightweight error type (no heap allocation).
 */
typedef struct {
    int         code;
    const char *message;
} Iron_Error;

static inline Iron_Error iron_error_none(void)              { return (Iron_Error){0, NULL}; }
static inline Iron_Error iron_error_new(int c, const char *m) { return (Iron_Error){c, m}; }
static inline bool       iron_error_is_ok(Iron_Error e)     { return e.code == 0; }

/* ── Iron_Deadline — monotonic-clock budget helper (INFRA-09) ────────────────
 * Single-budget timeout accounting: a deadline is an absolute monotonic
 * timestamp (milliseconds). Operations subtract Iron_monotonic_now_ms() from
 * it to get the remaining budget. The sentinel value 0 means "already
 * expired / poll-once" so callers can short-circuit without a clock read.
 *
 * All accessors are static-inline so they inline into hot I/O paths with
 * zero function-call overhead.
 */
typedef struct {
    uint64_t deadline_mono_ms;  /* 0 sentinel => "poll-once / already expired" */
} Iron_Deadline;

uint64_t Iron_monotonic_now_ms(void);

static inline Iron_Deadline Iron_deadline_from_timeout_ms(int64_t timeout_ms) {
    if (timeout_ms <= 0) {
        Iron_Deadline d;
        d.deadline_mono_ms = 0;
        return d;
    }
    Iron_Deadline d;
    d.deadline_mono_ms = Iron_monotonic_now_ms() + (uint64_t)timeout_ms;
    return d;
}

static inline int Iron_deadline_remaining_ms(Iron_Deadline d) {
    if (d.deadline_mono_ms == 0) return 0;
    uint64_t now = Iron_monotonic_now_ms();
    if (now >= d.deadline_mono_ms) return 0;
    uint64_t rem = d.deadline_mono_ms - now;
    return (rem > (uint64_t)0x7FFFFFFF) ? 0x7FFFFFFF : (int)rem;
}

static inline bool Iron_deadline_expired(Iron_Deadline d) {
    if (d.deadline_mono_ms == 0) return true;
    return Iron_monotonic_now_ms() >= d.deadline_mono_ms;
}

/* ── Timed condvar wait ──────────────────────────────────────────────────────
 * Cross-platform bounded wait on an iron_cond_t. POSIX uses
 * pthread_cond_timedwait with CLOCK_REALTIME (documented caveat: may jump
 * during NTP slew — acceptable for Phase 59 foundation; TLS phase can
 * upgrade via pthread_condattr_setclock to CLOCK_MONOTONIC).
 * Windows uses SleepConditionVariableCS which is already monotonic.
 */
#define IRON_TIMEDWAIT_OK        0
#define IRON_TIMEDWAIT_EXPIRED   1
#define IRON_TIMEDWAIT_ERROR    -1
int iron_cond_timedwait_ms(iron_cond_t *cv, iron_mutex_t *lock, int timeout_ms);

/* ── Network init hooks (Phase 59 P01c) ──────────────────────────────────────
 * Iron_net_wsa_startup_once wraps WSAStartup(MAKEWORD(2,2)) with a refcounted
 * mutex so repeated iron_runtime_init calls (unit-test harness pattern) don't
 * re-enter WSAStartup. On POSIX these are no-ops and always return 0.
 *
 * iron_net_install_sigpipe_ignore installs SIG_IGN for SIGPIPE on POSIX so
 * writes to closed sockets/pipes return -1 / errno==EPIPE instead of killing
 * the process. Windows is a no-op (no SIGPIPE).
 *
 * Both hooks are called from iron_runtime_init; iron_runtime_shutdown calls
 * Iron_net_wsa_cleanup_once which decrements the refcount and only invokes
 * WSACleanup when the refcount hits zero.
 */
int  Iron_net_wsa_startup_once(void);
void Iron_net_wsa_cleanup_once(void);
void iron_net_install_sigpipe_ignore(void);

/* ── Built-in function declarations ──────────────────────────────────────────
 * These are called by code generated by the Iron compiler.
 */
void    Iron_print(Iron_String s);
void    Iron_println(Iron_String s);
int64_t Iron_len(Iron_String s);
/* Here, so that a call of one is a comparison in the code that makes it. */
static inline int64_t Iron_min(int64_t a, int64_t b) { return a < b ? a : b; }
static inline int64_t Iron_max(int64_t a, int64_t b) { return a > b ? a : b; }
static inline int64_t Iron_clamp(int64_t val, int64_t lo, int64_t hi) { return val < lo ? lo : val > hi ? hi : val; }
static inline int64_t Iron_abs(int64_t val) { return val < 0 ? -val : val; }
/* An assertion in the library names the program's call into it (#2459).
 * A callback can call the library again. Keep the previous site in the
 * calling frame and the current one on the task, even across a yield. */
typedef struct { const char *file; int line; } Iron_AssertSite;
#ifdef IRON_TASKS_VIRTUAL
#define iron_assert_file (iron_tl()->assert_file)
#define iron_assert_line (iron_tl()->assert_line)
#else
extern _Thread_local const char *iron_assert_file;
extern _Thread_local int iron_assert_line;
#endif
static inline Iron_AssertSite iron_assert_site(const char *file, int line) {
    Iron_AssertSite old = { iron_assert_file, iron_assert_line };
    iron_assert_file = file;
    iron_assert_line = line;
    return old;
}
void    Iron_assert(bool cond, Iron_String msg);
/* `assert(cond, "text")`: a test where the call stands. The String is made
 * only for the message of a program that stops. */
#define iron_assert_text(cond, text, len)                                       \
    do {                                                                        \
        if (!IRON_LIKELY(cond)) {                                               \
            iron_assert_site(IRON_SITE);                                         \
            iron_assert_text_failed((text), (len));                              \
        }                                                                       \
    } while (0)
#define iron_library_assert_text(cond, text, len)                                       \
    do {                                                                        \
        if (!IRON_LIKELY(cond)) iron_assert_text_failed((text), (len));         \
    } while (0)
#ifdef IRON_DEBUG_TRAPS_ON
#define iron_assert_text_failed(text, len) Iron_assert(false, iron_string_from_literal((text), (len)))
#else
IRON_COLD_FN _Noreturn void iron_assert_text_failed(const char *text, size_t len);
#endif
#ifdef IRON_DEBUG_TRAPS_ON
IRON_CHECK_FN void iron_dbg_assert(bool cond, Iron_String msg) {
    if (!cond && iron_debug_panic_stop(iron_assert_file, iron_assert_line, "assertion failed: %s", iron_string_cstr(&msg)))
        IRON_DEBUG_BREAK();
    Iron_assert(cond, msg);
}
#define Iron_assert(...) iron_dbg_assert(__VA_ARGS__)
#endif
Iron_String Iron_read_file(Iron_String path);
/* read_file without the panic: 0 and the contents in *out, or 1 (cannot
 * open) / 2 (read error) and nothing allocated. */
int iron_read_file_try(Iron_String path, Iron_String *out);
#ifdef IRON_DEBUG_TRAPS_ON
/* --debug: a read_file that would panic traps in the Iron function first;
 * continuing runs Iron_read_file, which panics as usual. */
IRON_CHECK_FN Iron_String iron_dbg_read_file(const char *f, int l, Iron_String path) {
    Iron_String s;
    int err = iron_read_file_try(path, &s);
    if (err == 0) return s;
    if (iron_debug_panic_stop(f, l, err == 1 ? "read_file: cannot open '%s'"
                                             : "read_file: error reading '%s'",
                              iron_string_cstr(&path)))
        IRON_DEBUG_BREAK();
    return (Iron_read_file)(path);
}
#define Iron_read_file(...) iron_dbg_read_file(IRON_SITE, __VA_ARGS__)
#endif

/* ── Phase 78 FMT — Int/Int32/Float → String conversion ─────────────────
 * Defined in src/runtime/iron_fmt.c. Consumed by the Iron-side stubs in
 * src/stdlib/int.iron and src/stdlib/float.iron (landed in Plan 78-02).
 *
 * Iron_int_to_string   — signed 64-bit decimal (INT64_MIN safe).
 * Iron_int32_to_string — signed 32-bit decimal (INT32_MIN safe).
 * Iron_float_to_string — shortest round-trip digits (iron_fmt_float);
 *                        NaN, the infinities and negative zero are
 *                        "NaN", "inf", "-inf" and "-0".
 * Iron_float_to_fixed  — a fixed number of decimals, correctly rounded
 *                        (exact arithmetic, the same text on every
 *                        platform); a negative count is a panic that
 *                        names the Iron line, so the site comes last.
 */
Iron_String Iron_int_to_string(int64_t n);
Iron_String Iron_int32_to_string(int32_t n);
Iron_String Iron_float_to_string(double f);
/* A text can be "NaN" or "inf" (String.to_float reads them, #1820), and
 * every comparison with NaN is false, so a range check alone lets NaN
 * through: these are the tests a program makes first. */
bool Iron_float_is_nan(double f);
bool Iron_float_is_finite(double f);
Iron_String (Iron_float_to_fixed)(double f, int64_t decimals,
                                  const char *site_file, int site_line);
#define Iron_float_to_fixed(...) (Iron_float_to_fixed)(__VA_ARGS__, IRON_SITE)
/* Shortest round-trip float formatting shared by to_string and string
 * interpolation; is_f32 picks the shortest form that round-trips as a
 * Float32.  out must hold IRON_FMT_FLOAT_BUF bytes; returns out. */
#define IRON_FMT_FLOAT_BUF 40
const char *iron_fmt_float(double v, bool is_f32, char *out);
/* Finite, nonzero magnitude. The mantissa excludes the leading bit. */
uint64_t iron_ryu_digits(uint64_t mantissa, int exponent, bool is_f32, bool nearest, int *decimal);
/* Decimal form of an integer for interpolation of nullable integers (the
 * plain ones go through the format string). out must hold
 * IRON_FMT_INT_BUF bytes; returns out. */
#define IRON_FMT_INT_BUF 24
const char *iron_fmt_int(int64_t v, char *out);
const char *iron_fmt_uint(uint64_t v, char *out);

static inline int64_t Iron_range(int64_t n) { return n; }

/* The same checks written where the arithmetic is, for a program built with
 * --check-overflow (its C defines IRON_CHECK_OVERFLOW). The C compiler
 * follows ranges through a function before it inlines the helpers above,
 * which every caller shares, and so could prove nothing about a check inside
 * one. A --debug build calls them: a debugger does not enter those. */
#if defined(IRON_CHECK_OVERFLOW) && !defined(IRON_DEBUG_TRAPS_ON)
#define Iron_range(n) ((int64_t)(n))
#define IRON_CK_OP(T, builtin, op, left, a, b, type, ...)                          \
    __extension__({                                                               \
        T _ck_a = (a), _ck_b = (b), _ck_r;                                        \
        if (__builtin_expect(builtin(_ck_a, _ck_b, &_ck_r), 0))                   \
            iron_panic_int_overflow(__VA_ARGS__, op, type, (uint64_t)(left), (uint64_t)_ck_b); \
        _ck_r;                                                                    \
    })
#define IRON_CK_NEG(T, a, type, ...)                                              \
    __extension__({                                                               \
        T _ck_a = (a), _ck_r;                                                     \
        if (__builtin_expect(__builtin_sub_overflow((T)0, _ck_a, &_ck_r), 0))     \
            iron_panic_int_overflow(__VA_ARGS__, 'n', type, (uint64_t)_ck_a, 0);  \
        _ck_r;                                                                    \
    })
#define iron_ck_add_i8(a, b, ...) IRON_CK_OP(int8_t, __builtin_add_overflow, '+', _ck_r, a, b, __VA_ARGS__)
#define iron_ck_sub_i8(a, b, ...) IRON_CK_OP(int8_t, __builtin_sub_overflow, '-', _ck_r, a, b, __VA_ARGS__)
#define iron_ck_mul_i8(a, b, ...) IRON_CK_OP(int8_t, __builtin_mul_overflow, '*', _ck_a, a, b, __VA_ARGS__)
#define iron_ck_neg_i8(a, ...) IRON_CK_NEG(int8_t, a, __VA_ARGS__)
#define iron_ck_add_i16(a, b, ...) IRON_CK_OP(int16_t, __builtin_add_overflow, '+', _ck_r, a, b, __VA_ARGS__)
#define iron_ck_sub_i16(a, b, ...) IRON_CK_OP(int16_t, __builtin_sub_overflow, '-', _ck_r, a, b, __VA_ARGS__)
#define iron_ck_mul_i16(a, b, ...) IRON_CK_OP(int16_t, __builtin_mul_overflow, '*', _ck_a, a, b, __VA_ARGS__)
#define iron_ck_neg_i16(a, ...) IRON_CK_NEG(int16_t, a, __VA_ARGS__)
#define iron_ck_add_i32(a, b, ...) IRON_CK_OP(int32_t, __builtin_add_overflow, '+', _ck_r, a, b, __VA_ARGS__)
#define iron_ck_sub_i32(a, b, ...) IRON_CK_OP(int32_t, __builtin_sub_overflow, '-', _ck_r, a, b, __VA_ARGS__)
#define iron_ck_mul_i32(a, b, ...) IRON_CK_OP(int32_t, __builtin_mul_overflow, '*', _ck_a, a, b, __VA_ARGS__)
#define iron_ck_neg_i32(a, ...) IRON_CK_NEG(int32_t, a, __VA_ARGS__)
#define iron_ck_add_i64(a, b, ...) IRON_CK_OP(int64_t, __builtin_add_overflow, '+', _ck_r, a, b, __VA_ARGS__)
#define iron_ck_sub_i64(a, b, ...) IRON_CK_OP(int64_t, __builtin_sub_overflow, '-', _ck_r, a, b, __VA_ARGS__)
#define iron_ck_mul_i64(a, b, ...) IRON_CK_OP(int64_t, __builtin_mul_overflow, '*', _ck_a, a, b, __VA_ARGS__)
#define iron_ck_neg_i64(a, ...) IRON_CK_NEG(int64_t, a, __VA_ARGS__)
#define iron_ck_add_u8(a, b, ...) IRON_CK_OP(uint8_t, __builtin_add_overflow, '+', _ck_r, a, b, __VA_ARGS__)
#define iron_ck_sub_u8(a, b, ...) IRON_CK_OP(uint8_t, __builtin_sub_overflow, '-', _ck_r, a, b, __VA_ARGS__)
#define iron_ck_mul_u8(a, b, ...) IRON_CK_OP(uint8_t, __builtin_mul_overflow, '*', _ck_a, a, b, __VA_ARGS__)
#define iron_ck_neg_u8(a, ...) IRON_CK_NEG(uint8_t, a, __VA_ARGS__)
#define iron_ck_add_u16(a, b, ...) IRON_CK_OP(uint16_t, __builtin_add_overflow, '+', _ck_r, a, b, __VA_ARGS__)
#define iron_ck_sub_u16(a, b, ...) IRON_CK_OP(uint16_t, __builtin_sub_overflow, '-', _ck_r, a, b, __VA_ARGS__)
#define iron_ck_mul_u16(a, b, ...) IRON_CK_OP(uint16_t, __builtin_mul_overflow, '*', _ck_a, a, b, __VA_ARGS__)
#define iron_ck_neg_u16(a, ...) IRON_CK_NEG(uint16_t, a, __VA_ARGS__)
#define iron_ck_add_u32(a, b, ...) IRON_CK_OP(uint32_t, __builtin_add_overflow, '+', _ck_r, a, b, __VA_ARGS__)
#define iron_ck_sub_u32(a, b, ...) IRON_CK_OP(uint32_t, __builtin_sub_overflow, '-', _ck_r, a, b, __VA_ARGS__)
#define iron_ck_mul_u32(a, b, ...) IRON_CK_OP(uint32_t, __builtin_mul_overflow, '*', _ck_a, a, b, __VA_ARGS__)
#define iron_ck_neg_u32(a, ...) IRON_CK_NEG(uint32_t, a, __VA_ARGS__)
#define iron_ck_add_u64(a, b, ...) IRON_CK_OP(uint64_t, __builtin_add_overflow, '+', _ck_r, a, b, __VA_ARGS__)
#define iron_ck_sub_u64(a, b, ...) IRON_CK_OP(uint64_t, __builtin_sub_overflow, '-', _ck_r, a, b, __VA_ARGS__)
#define iron_ck_mul_u64(a, b, ...) IRON_CK_OP(uint64_t, __builtin_mul_overflow, '*', _ck_a, a, b, __VA_ARGS__)
#define iron_ck_neg_u64(a, ...) IRON_CK_NEG(uint64_t, a, __VA_ARGS__)
#endif

/* ── Iron_Pool (fixed-size thread pool) ──────────────────────────────────────
 * Iron_Pool manages a set of worker threads and a FIFO work queue.
 * Iron_pool_barrier() blocks until all submitted work completes.
 * The global pool is initialized in iron_runtime_init().
 */
typedef struct Iron_Pool Iron_Pool;

/* Global pool — initialized in iron_runtime_init() */
extern Iron_Pool *Iron_global_pool;

/* Pool API */
Iron_Pool *Iron_pool_create(const char *name, int thread_count);
void       Iron_pool_destroy(Iron_Pool *pool);
/* Returns the ticket of the work, which names it to Iron_pool_mark_leaked
 * (never 0; other callers ignore it). */
uint64_t   Iron_pool_submit(Iron_Pool *pool, void (*fn)(void *), void *arg);
void       Iron_pool_barrier(Iron_Pool *pool);
/* The work items of one parallel for: Iron_pool_group_wait returns once
 * every item submitted with the group has run (running queued ones on the
 * calling thread meanwhile). Lives on the waiter's stack; guarded by the
 * pool's lock. */
typedef struct Iron_PoolGroup { int pending; } Iron_PoolGroup;
void       Iron_pool_submit_group(Iron_Pool *pool, void (*fn)(void *), void *arg,
                                  Iron_PoolGroup *group);
void       Iron_pool_group_wait(Iron_Pool *pool, Iron_PoolGroup *group);
int        Iron_pool_thread_count(const Iron_Pool *pool);

/* ── Elastic pool (Phase 59 P01b) ─────────────────────────────────────────────
 * Iron_elastic_pool_create returns an Iron_Pool that grows workers on demand
 * (0..max_threads) and retires idle workers after idle_timeout_ms of no work.
 * Elastic pools support the same submit/barrier API as fixed-size pools plus
 * Iron_pool_submit_wait for signalling completion through an Iron_PoolWait.
 */
Iron_Pool *Iron_elastic_pool_create(const char *name,
                                    int max_threads,
                                    int idle_timeout_ms);

/* Read accessors — expose elastic-mode state without leaking struct layout. */
bool Iron_pool_is_elastic(const Iron_Pool *p);
int  Iron_pool_max_threads(const Iron_Pool *p);
int  Iron_pool_live_thread_count(const Iron_Pool *p);
int  Iron_pool_leaked_count(const Iron_Pool *p);

/* Nobody waits any more for the work `ticket` names, and the worker of an
 * elastic pool may be stuck in it. If a worker is running it, the work and
 * the worker are counted out here, once: a barrier no longer waits for the
 * work, and another worker may take the worker's place. The worker keeps
 * its thread, so a pool never has more than max_threads of them, and is
 * counted in again when it comes back (#1852). Returns false, and changes
 * nothing, when no worker is in the work: it is still queued, or done. */
bool Iron_pool_mark_leaked(Iron_Pool *pool, uint64_t ticket);

/* Global elastic I/O pool — initialized in iron_threads_init(). Used by
 * blocking-DNS, blocking-syscall, and other I/O-bound work paths that would
 * otherwise starve Iron_global_pool's CPU workers. */
extern Iron_Pool *Iron_io_pool;

/* ── Iron_PoolWait — abandoned-flag completion primitive (Phase 59 P01b) ────
 * Coordination between a caller that submits I/O work with a deadline and a
 * worker that may outlive the caller's patience. The caller calls wait_ms;
 * on timeout it calls set_abandoned and returns an error. The worker calls
 * worker_finish when its syscall returns — if abandoned, the worker owns the
 * result and must destroy it; otherwise the result is stored on the wait
 * struct and the caller is signalled.
 *
 * The worker may finish between the caller's last wait and its
 * set_abandoned. set_abandoned decides that under the lock of the wait and
 * says who owns the result: true, the worker (it has not finished, and
 * destroys the result when it does); false, the caller (the worker has
 * finished and handed the result over, as on the path without a timeout).
 *
 * The wait struct is allocated by the caller via Iron_poolwait_create and
 * always freed by the caller via Iron_poolwait_destroy. The abandoned-flag
 * variant avoids a refcount at the cost of the caller owning the struct's
 * lifetime even in the leaked-worker case.
 */
typedef struct Iron_PoolWait Iron_PoolWait;

Iron_PoolWait *Iron_poolwait_create(void);
void           Iron_poolwait_destroy(Iron_PoolWait *w);
bool           Iron_poolwait_completed(Iron_PoolWait *w);
/* Block until the worker signals completion, the timeout expires, or an
 * error occurs. Returns 1 on completed, 0 on timeout, -1 on error. A
 * wake-up without either is waited out: 0 means that the time is up. */
int            Iron_poolwait_wait_ms(Iron_PoolWait *w, int timeout_ms);
/* Test hook: wakes who waits on `w` without completing it. */
void           iron_poolwait_test_wake(Iron_PoolWait *w);
uint64_t       iron_pool_test_starts(void);
bool           Iron_poolwait_set_abandoned(Iron_PoolWait *w);
void           Iron_poolwait_worker_finish(Iron_PoolWait *w,
                                           void *result,
                                           void (*result_destructor)(void*));

/* Submit work to an elastic pool AND bind an Iron_PoolWait the worker will
 * signal on completion. Intended for elastic pools (I/O paths); calling this
 * on a fixed-size pool is undefined. */
uint64_t Iron_pool_submit_wait(Iron_Pool *pool,
                               void (*fn)(void *),
                               void *arg,
                               Iron_PoolWait *wait);

/* ── Iron_Handle (future for spawn/await) ────────────────────────────────────
 * Created by spawn; awaited with Iron_handle_wait(). A program holds it
 * through a ticket (iron_task_ticket_create), whose end waits for a task
 * nobody awaited (#3296). A panic in the task ends the program.
 */
typedef struct Iron_Handle {
    iron_thread_t   thread;
    Iron_Pool      *pool;       /* it is a job of, or NULL: it has its own thread */
    _Atomic uint32_t state;     /* how far it is: TASK_* in iron_threads.c */
    bool            boxed_result;
    void          (*drop_result)(void *slot);
    void           *result;
    void           *lent;       /* what the starter told, then what the task tells (iron_lent_tell) */
    bool            lent_stop;  /* iron_lent_awaited_take of the starter */
    void           *token;      /* started in a TaskGroup (#3348), or NULL */
    bool            failed;     /* the result is a Result.Err */
    /* What it runs: one of the two. */
    void          (*fn)(void *);
    void          (*result_fn)(void *, struct Iron_Handle *);
    void           *arg;
} Iron_Handle;

uint8_t *IronWorkerPoolOpen(const char *name, int64_t workers);
void IronWorkerPoolClose(uint8_t *handle);
Iron_Handle *iron_handle_start(Iron_Pool *pool, void (*fn)(void *),
                               void (*result_fn)(void *, Iron_Handle *),
                               void *arg, bool pass_handle);

typedef struct Iron_IronTaskTicket Iron_IronTaskTicket;
Iron_IronTaskTicket *iron_task_ticket_create(Iron_Handle *handle);
Iron_IronTaskTicket *iron_task_ticket_move(Iron_IronTaskTicket *ticket);
void *iron_task_await(Iron_IronTaskTicket *ticket);
/* Lets a task go on with no handle: it releases itself when it finishes.
 * `handle` is not used again. */
void iron_handle_detach(Iron_Handle *handle);

/* ── TaskGroup: tasks that can be asked to stop (#3348) ──────────────────────
 * Manual 7.6. A task started in a group can be asked to stop; whoever asks
 * waits for it. The waits that end early look at the request themselves:
 * nothing is ever stopped in the middle. */
typedef struct IronTaskGroup IronTaskGroup;
uint8_t *IronTaskGroupOpen(void);
/* Waits for every task of the group. */
void     IronTaskGroupClose(uint8_t *group);
void     IronTaskGroupCancel(uint8_t *group);
/* The group of the next bound spawn of this thread, set by generated code
 * right before it starts the task. */
#ifdef IRON_TASKS_VIRTUAL
#define iron_task_group_next (iron_tl()->task_group_next)
#else
extern _Thread_local IronTaskGroup *iron_task_group_next;
#endif

/* Was the task this thread runs asked to stop? False outside a group. */
bool iron_task_cancelled(void);
bool IronTaskCancelled(void);   /* Tasks.cancelled() */
/* How long a wait that cannot be woken may last before it looks at the
 * request again: `ms` itself in a task nobody can ask to stop. */
int  iron_task_wait_slice(int ms);
/* Can the task this thread runs be asked to stop? */
bool iron_task_in_group(void);
/* In such a task: waits until the time is over or the task is asked to stop. */
void iron_task_sleep_ms(int64_t ms);

/* The tasks given to one await_within, all or race. `add` takes them over
 * from their handles, the wait gives them back finished and ends the watch. */
uint8_t *IronTaskWatchOpen(uint8_t *group, int64_t count, const char *call);
void     IronTaskWatchAdd(uint8_t *watch, Iron_IronTaskTicket *ticket);
void     IronTaskWatchWithin(uint8_t *watch, int64_t ms);
void     IronTaskWatchAll(uint8_t *watch);
int64_t  IronTaskWatchRace(uint8_t *watch);

/* Handle API */
/* A bound spawn without a pool starts a thread; `name` is the task's name
 * (may be NULL), for the message when the system refuses the thread. */
Iron_Handle *Iron_handle_create(void (*fn)(void *), void *arg, const char *name);
Iron_Handle *Iron_handle_create_result(
    void (*fn)(void *, Iron_Handle *), void *arg, const char *name);
void         Iron_handle_wait(Iron_Handle *handle);
void         Iron_handle_destroy(Iron_Handle *handle);
void        *iron_future_await(Iron_Handle *handle);
Iron_Handle *iron_handle_create_self_ref(void (*fn)(void *), const char *name);

/* ── Iron_Channel (bounded ring buffer) ──────────────────────────────────────
 * send blocks when the buffer is full; recv blocks when it is empty.
 * try_recv returns immediately with true/false.
 * capacity 0 or 1 is treated as unbuffered (capacity = 1).
 */
typedef struct Iron_Channel Iron_Channel;

/* Channel API. `Channel[T](capacity)` holds items of `item_size` bytes: put
 * moves the item in, take moves the oldest one out. A capacity below 1 or
 * above INT_MAX is a panic with the Iron line of the call (#1878). */
Iron_Channel *(Iron_channel_create_of)(int64_t capacity, size_t item_size,
                                       const char *site_file, int site_line);
#define Iron_channel_create_of(...) (Iron_channel_create_of)(__VA_ARGS__, IRON_SITE)
bool          Iron_channel_put(Iron_Channel *ch, const void *item);
bool          Iron_channel_take(Iron_Channel *ch, void *out);
bool          Iron_channel_recv_timeout(Iron_Channel *ch, void *out, int64_t ms);
bool          Iron_channel_next(Iron_Channel *ch, void *out);   /* take, for `ch.next()` */
/* No item goes in any more, and those that wait are woken (#3611). put then
 * answers false, its item still the caller's; take does once the items that
 * were queued are gone. A second close does nothing. */
void          Iron_channel_close(Iron_Channel *ch);
/* take, in a task that can be asked to stop (#3348): false once it was, and
 * then the items stay in the channel, or as take does. */
bool          Iron_channel_recv_or_stop(Iron_Channel *ch, void *out);
/* put, in such a task: false also when the channel is full and the task was
 * asked to stop, and then `item` is still the caller's. */
bool          Iron_channel_send_or_stop(Iron_Channel *ch, const void *item);
void          Iron_channel_retain(Iron_Channel *ch);
/* The items nobody received are given to `elem_drop`, in their slots; the
 * per-T glue (emit_helpers.c) passes the destructor of the element type
 * when it has one. */
void          Iron_channel_destroy_with(Iron_Channel *ch,
                                        void (*elem_drop)(void *));
void          Iron_channel_destroy(Iron_Channel *ch);
/* The shares of a channel, and the items in its queue, for the question
 * whether an object ends with it (iron_lent_ends_behind). */
uint64_t      Iron_channel_shares(Iron_Channel *ch);
void          Iron_channel_lent_ends(Iron_Channel *ch, IronLentEnds *to, IronLentEndsFn ends);
/* A channel of pointers, for C callers. */
Iron_Channel *Iron_channel_create(int capacity);
bool          Iron_channel_send(Iron_Channel *ch, void *item);
void         *Iron_channel_recv(Iron_Channel *ch);
bool          Iron_channel_try_recv(Iron_Channel *ch, void **out);

/* ── Iron_Mutex (value-wrapping mutex) ───────────────────────────────────────
 * Wraps a value so that all access must go through lock/unlock.
 * Iron_mutex_lock() returns a pointer to the wrapped value.
 */
IRON_NORETURN void iron_lock_gone(const char *what);
typedef struct {
    _Alignas(IRON_CACHELINE) iron_mutex_t lock;
    void           *value;
    size_t          value_size;
    iron_atomic_u64 refs;       /* the owner's and each spawned task's */
    /* The OS id of the thread holding the lock, 0 when free: stored by its
     * holder while it holds it, read by Iron_mutex_lock to turn a lock the
     * thread already holds into a panic, and by debuggers (src/debug).
     * Accessed with __atomic builtins rather than declared _Atomic: as an
     * _Atomic member, lldb on Windows read it as 0 (debug_dap_regress). */
    uint64_t holder;
    int64_t rank;    /* of Mutex(value, rank), when `ranked` (#3344) */
    bool    ranked;
} Iron_Mutex;

/* Mutex API */
/* A spawned task keeps the Mutex, Channel or Arena it captured alive until
 * it finishes (manual 7.1): its env takes a reference with *_retain, and
 * destroy drops one, freeing on the last. Without it the owning block's end
 * freed the object while a task that was never awaited still used it. */
Iron_Mutex *Iron_mutex_create(void *initial_value, size_t size);
void        Iron_mutex_retain(Iron_Mutex *m);
/* Drop one reference of such a shared object; true when it was the last
 * (the caller then frees it). Used by the RWLock glue too. */
bool        iron_shared_release(iron_atomic_u64 *refs);
void       *Iron_mutex_lock(Iron_Mutex *m);   /* returns pointer to value */
void        Iron_mutex_unlock(Iron_Mutex *m);
void        Iron_mutex_destroy(Iron_Mutex *m);
/* Phase 37 rc-balance (M5): element-drop-aware destroy — runs `elem_drop`
 * on the wrapped value before freeing its storage (NULL = free only). */
void        Iron_mutex_destroy_with(Iron_Mutex *m,
                                    void (*elem_drop)(void *));

/* ── Lock order by rank (#3344, a prototype) ─────────────────────────────────
 * Mutex(value, rank) and RWLock(value, rank) opt in. A thread that holds
 * ranked locks may take only one of a lower rank than each; anything else
 * stops the program before it waits (iron_panic_lock_order). Generated code
 * calls these in every build but a --release one, which sets no rank and
 * links none of them. `taken` is called before the lock is acquired and
 * `released` after it was let go, on the thread that does it. */
void Iron_mutex_set_rank(Iron_Mutex *m, int64_t rank);
void Iron_mutex_rank_taken(Iron_Mutex *m, const char *file, int line);
void Iron_mutex_rank_released(Iron_Mutex *m);
void iron_rwlock_set_rank(iron_rwlock_t *l, int64_t rank);
void iron_rwlock_rank_taken(iron_rwlock_t *l, bool shared, const char *file, int line);
void iron_rwlock_rank_released(iron_rwlock_t *l);

/* ── Lock / CondVar raw primitives ───────────────────────────────────────────
 * Thin wrappers around pthread_mutex_t and pthread_cond_t for use in
 * Iron programs that need lower-level synchronisation.
 */
typedef iron_mutex_t    Iron_Lock;
typedef iron_cond_t     Iron_CondVar;

void Iron_lock_init(Iron_Lock *l);
void Iron_lock_acquire(Iron_Lock *l);
void Iron_lock_release(Iron_Lock *l);
void Iron_condvar_init(Iron_CondVar *cv);
void Iron_condvar_wait(Iron_CondVar *cv, Iron_Lock *l);
void Iron_condvar_signal(Iron_CondVar *cv);
void Iron_condvar_broadcast(Iron_CondVar *cv);

/* ── Runtime lifecycle ───────────────────────────────────────────────────────
 * iron_runtime_init(argc, argv) must be called before any Iron_String or Iron_Rc use.
 * It stores argc/argv in file-scope globals for os.args() access and creates
 * Iron_global_pool with (cpu_count - 1) worker threads.
 * Pass (0, NULL) when no args are needed (e.g. in unit tests).
 * iron_runtime_shutdown() releases all runtime resources, unless a task is
 * still running (iron_runtime_tasks_running below): such a task uses the
 * interned strings, the worker pools and its sockets until the process
 * ends, so nothing is released then (#1929, #2049).
 */
void iron_runtime_init(int argc, char **argv);
void iron_runtime_shutdown(void);
/* Whether a task (a spawn on its own thread or a job of a pool) is still
 * running or queued (#1929). The generated `main` asks after `Iron_main`
 * returns and releases the globals only when none is: a task that is still
 * running is stopped with the program (manual 7.1) and reads the globals
 * until then. The jobs of the program's own pools are waited for first
 * when nothing else is running: such a pool belongs to a global, whose
 * release would wait for them. A true answer is remembered:
 * iron_runtime_exit_with_tasks() tells the leak reports at exit that the
 * globals were kept on purpose. */
bool iron_runtime_tasks_running(void);
bool iron_runtime_exit_with_tasks(void);
/* The libraries a program uses (#1612). A library that has initialized its
 * globals leaves here the function that drops them; the program runs them
 * after its own globals are dropped and before the runtime shuts down, the
 * last one left first, so a library ends before the libraries it uses. */
void iron_runtime_library_exit(void (*fn)(void));
void iron_runtime_library_exits(void);
/* The linkage of a library's initialization, `iron_library_init_<package>`:
 * external, for the programs that use the library. A kernel of the
 * standard library is compiled into it and has no consumer; the file that
 * includes one keeps the function to itself, so that a package of the same
 * name can be linked. */
#ifndef IRON_LIBRARY_INIT_LINKAGE
#define IRON_LIBRARY_INIT_LINKAGE
#endif

/* ── Closure fat pointer ─────────────────────────────────────────────────── */
/* All closure values — capturing and non-capturing — use this struct.
 * Non-capturing closures have env = NULL. */
typedef struct {
    void *env;
    void (*fn)(void *);
} Iron_Closure;

/* A capturing closure's env block is shared by every copy of the value
 * (#190): it sits behind a header holding an atomic reference count and
 * the env's own drop function (which releases the captures and frees the
 * block). A copy retains, a drop releases, the last release runs the
 * drop. A NULL env (no captures) is never counted. */
void *iron_closure_env_alloc(size_t env_size, void (*drop)(void *env));
void  iron_closure_env_free(void *env);          /* called by the env drop */
/* `holds(env, cell)`: does this env own a share of that capture cell? Set
 * for envs that capture a `var` (see iron_cell_release_closure); NULL
 * otherwise. */
void  iron_closure_env_set_holds(void *env, bool (*holds)(void *env, void *cell),
                                 void (*cycle_break)(void *env));
/* `ends(env)` names what ends with the env (IronLentEndsFn, #3234), and
 * iron_lent_ends_closure asks it for a function value that is replaced. */
void  iron_closure_env_set_ends(void *env, IronLentEndsFn ends);
void  iron_lent_ends_closure(IronLentEnds *to, const Iron_Closure *c);
/* The number of shares of a capture cell. */
uint64_t iron_cell_count(void *value);

/* A `var` that a closure writes lives in a counted cell (#210): the frame
 * and every closure env that captured it share the cell, so the closure
 * may outlive the frame. The value sits behind the header; `drop`, when
 * set, destroys the value before the cell is freed. */
void *iron_cell_alloc(size_t size, void (*drop)(void *value));
void  iron_cell_retain(void *value);
void  iron_cell_release(void *value);
/* The generation `&x` takes when x lives in a capture cell. */
uint64_t iron_cell_ptr_gen(void *value);
/* Releasing a share of a cell that holds a closure (#246). A lambda stored
 * in the `var` it captures (`factorial = func(n) { ... factorial(n - 1) }`)
 * is a cycle: the cell holds the closure and the closure's env holds the
 * cell. When the share being released is the last one apart from that
 * env's own, and nothing else holds the env, nothing can reach either any
 * more: the cell's closure is cleared and released (which releases the
 * env's share) before this share goes. The env side of the same cycle
 * (the last outside copy of the closure released while the cell still
 * holds it) is handled by the env's cycle_break companion, which
 * iron_closure_release calls before it gives up its own share. */
void  iron_cell_release_closure(void *value);
void  iron_closure_retain(Iron_Closure c);
void  iron_closure_release(Iron_Closure c);
/* Release the function value in a place that the code this runs may still
 * name: a call through the place stops the program (#2805). */
void  iron_closure_end(Iron_Closure *place);

/* Call a closure. Casts fn to the actual signature and passes env as first arg.
 * For void closures with no extra args: IRON_CALL_CLOSURE(c)
 * For closures with args, the emitter writes explicit casts instead. */
#define IRON_CALL_CLOSURE(c) ((c).fn((c).env))

/* ── Collection macros ───────────────────────────────────────────────────────
 * Macro-generated List[T], Map[K,V], and Set[T] collection types.
 *
 * The Iron compiler's monomorphization pass (gen_types.c ensure_monomorphized_type)
 * emits stub struct typedefs with the naming convention Iron_<base>_<csuffix>.
 * These macros generate the matching function implementations.
 *
 * Naming example (from gen_types.c mangle_generic):
 *   List[Int]        -> Iron_List_int64_t   (struct + functions)
 *   Map[String, Int] -> Iron_Map_Iron_String_int64_t (hash table, see IRON_HMAP_DEFINE)
 *   Set[Int]         -> Iron_Set_int64_t
 *
 * Usage:
 *   IRON_LIST_DECL(int64_t, int64_t)   -- declares function prototypes
 *   IRON_LIST_IMPL(int64_t, int64_t)   -- defines function bodies (in .c file)
 *
 * The codegen-emitted struct typedef must already be visible (the codegen
 * output includes it before calling any runtime function).  For the runtime's
 * own test/collection file, use the pre-instantiated common types defined
 * with IRON_CODEGEN_PROVIDES_STRUCTS unset (see iron_collections.c).
 */

/* ── List[T] macros ──────────────────────────────────────────────────────────
 * Expected struct layout (emitted by ensure_monomorphized_type):
 *   typedef struct Iron_List_##suffix {
 *       T       *items;
 *       int64_t  count;
 *       int64_t  capacity;
 *   } Iron_List_##suffix;
 */
/* qsort comparators for list.sort() on numeric and String elements.
 * Floats order NaN after every number so the order is total. */
#define IRON_LIST_CANCEL_SPARE(self) \
    do { if ((self)->capacity < 0) (self)->capacity = -((self)->capacity + 1); } while (0)

#define IRON_SORT_CMP_NUM(name, T) \
    static inline int name(const void *pa, const void *pb) { \
        T a = *(const T *)pa, b = *(const T *)pb; \
        return (a > b) - (a < b); \
    }
IRON_SORT_CMP_NUM(iron_sort_cmp_int8_t,   int8_t)
IRON_SORT_CMP_NUM(iron_sort_cmp_int16_t,  int16_t)
IRON_SORT_CMP_NUM(iron_sort_cmp_int32_t,  int32_t)
IRON_SORT_CMP_NUM(iron_sort_cmp_int64_t,  int64_t)
IRON_SORT_CMP_NUM(iron_sort_cmp_uint8_t,  uint8_t)
IRON_SORT_CMP_NUM(iron_sort_cmp_uint16_t, uint16_t)
IRON_SORT_CMP_NUM(iron_sort_cmp_uint32_t, uint32_t)
IRON_SORT_CMP_NUM(iron_sort_cmp_uint64_t, uint64_t)
#define IRON_SORT_CMP_FLOAT(name, T) \
    static inline int name(const void *pa, const void *pb) { \
        T a = *(const T *)pa, b = *(const T *)pb; \
        if (a != a) return (b != b) ? 0 : 1; \
        if (b != b) return -1; \
        return (a > b) - (a < b); \
    }
IRON_SORT_CMP_FLOAT(iron_sort_cmp_float,  float)
IRON_SORT_CMP_FLOAT(iron_sort_cmp_double, double)
static inline int iron_sort_cmp_Iron_String(const void *pa, const void *pb) {
    return iron_string_compare((const Iron_String *)pa, (const Iron_String *)pb);
}

/* A block a lent value owns, copied for the operation that is given the
 * value (#3098, emit_lent_copy in emit_helpers.c): `p` names the copy
 * afterwards. A block of no bytes is no block. */
#define IRON_LENT_COPY_BLOCK(p, bytes) do { \
        size_t _lb = (bytes); \
        const void *_lf = (const void *)(p); \
        (p) = NULL; \
        if (_lf && _lb) { \
            (p) = iron_mem_alloc(_lb); \
            if (!(p)) iron_oom_abort("copy of a lent value"); \
            iron_mem_copy((p), _lf, _lb); \
        } \
    } while (0)
/* The same for the block of a list of `n` elements of `row` bytes. */
#define IRON_LENT_COPY_LIST(l, T, n, row) do { \
        size_t _lb = (l).items && (n) > 0 ? (size_t)(n) * (row) : 0; \
        const void *_lf = (const void *)(l).items; \
        (l).storage_align = iron_list_copy_alignment((l).storage_align); \
        (l).items = NULL; \
        if (_lb) { \
            (l).items = (T *)IRON_LIST_ALLOC(T, (l).storage_align, _lb); \
            if (!(l).items) iron_oom_abort("copy of a lent list"); \
            iron_mem_copy((l).items, _lf, _lb); \
        } \
    } while (0)

#define IRON_ARCHIVE_LOCAL
#define IRON_LIST_DECL(T, suffix) \
    IRON_ARCHIVE_LOCAL Iron_List_##suffix Iron_List_##suffix##_create(void); \
    IRON_ARCHIVE_LOCAL Iron_List_##suffix Iron_List_##suffix##_create_with_capacity(int64_t cap); \
    IRON_ARCHIVE_LOCAL Iron_List_##suffix Iron_List_##suffix##_clone(const Iron_List_##suffix *src); \
    IRON_ARCHIVE_LOCAL Iron_List_##suffix Iron_List_##suffix##_take(Iron_List_##suffix *self); \
    IRON_ARCHIVE_LOCAL void               Iron_List_##suffix##_push(Iron_List_##suffix *self, T item); \
    IRON_ARCHIVE_LOCAL T                  Iron_List_##suffix##_get(const Iron_List_##suffix *self, int64_t index); \
    IRON_ARCHIVE_LOCAL void               Iron_List_##suffix##_set(Iron_List_##suffix *self, int64_t index, T item); \
    IRON_ARCHIVE_LOCAL T                  Iron_List_##suffix##_pop(Iron_List_##suffix *self); \
    IRON_ARCHIVE_LOCAL int64_t            Iron_List_##suffix##_len(const Iron_List_##suffix *self); \
    IRON_ARCHIVE_LOCAL T                  Iron_List_##suffix##_remove(Iron_List_##suffix *self, int64_t index); \
    IRON_ARCHIVE_LOCAL void               Iron_List_##suffix##_insert(Iron_List_##suffix *self, int64_t index, T item); \
    IRON_ARCHIVE_LOCAL void               Iron_List_##suffix##_reverse(Iron_List_##suffix *self); \
    IRON_ARCHIVE_LOCAL void               Iron_List_##suffix##_clear(Iron_List_##suffix *self); \
    IRON_ARCHIVE_LOCAL void               Iron_List_##suffix##_free(Iron_List_##suffix *self);

/* Bound the doubled element count and its allocation size before multiplying. */
static inline int64_t iron_list_growth_capacity(int64_t capacity, size_t element_size,
                                                const char *site) {
    if ((uint64_t)capacity > INT64_MAX / 2)
        iron_oom_abort(site);
    int64_t next = capacity ? capacity * 2 : 8;
    if ((uint64_t)next > SIZE_MAX / element_size)
        iron_oom_abort(site);
    return next;
}

/* Phase 33 STDLIB-02 (Plan 33-04): IRON_LIST_IMPL is split into
 *   - IRON_LIST_IMPL_CORE  : create / create_with_capacity / push / get / set /
 *                            pop / len  (the lifecycle-agnostic surface)
 *   - the trivial _clone (memcpy) + _free (iron_mem_free(items)) bodies
 * IRON_LIST_IMPL composes CORE + trivial lifecycle (the fast path, used for
 * primitive / trivial-struct element types — Pitfall 5). For element types
 * whose destructor/copy must run per element, the emitter (emit_structs.c
 * emit_mono_list_decls) instead emits IRON_LIST_IMPL_CORE plus a custom
 * element-destructor-aware _free / _clone — see the per-element drop/copy loop
 * gated on od_has_drop_lir / the FileHandle nocopy surface. */
#define IRON_LIST_IMPL_CORE(T, suffix) \
    Iron_List_##suffix Iron_List_##suffix##_take(Iron_List_##suffix *self) { \
        IRON_LIST_CANCEL_SPARE(self); \
        Iron_List_##suffix out = *self; \
        self->items = NULL; self->count = 0; self->capacity = 0; \
        return out; \
    } \
    Iron_List_##suffix Iron_List_##suffix##_create(void) { \
        Iron_List_##suffix l = {0}; \
        l.items = NULL; l.count = 0; l.capacity = 0; \
        return l; \
    } \
    Iron_List_##suffix Iron_List_##suffix##_create_with_capacity(int64_t cap) { \
        Iron_List_##suffix l = {0}; \
        l.count = 0; \
        l.capacity = cap; \
        l.items = NULL; \
        if (cap > 0) { \
            l.items = (T *)IRON_LIST_ALLOC(T, l.storage_align, (size_t)cap * sizeof(T)); \
            if (!l.items) iron_oom_abort("Iron_List_" #suffix "_create_with_capacity"); \
        } \
        return l; \
    } \
    /* The growth is apart so that a push is small enough to go into its \
     * caller, where the element is written in its place from where it was \
     * made, without a copy for the call (#3666). */ \
    static __attribute__((noinline)) void Iron_List_##suffix##_push_grow(Iron_List_##suffix *self) { \
        int64_t new_cap = iron_list_growth_capacity(self->capacity, sizeof(T), \
            "Iron_List_" #suffix "_push: capacity overflow"); \
        T *new_items = (T *)IRON_LIST_REALLOC(T, self->storage_align, self->items, (size_t)self->capacity * sizeof(T), (size_t)new_cap * sizeof(T)); \
        if (!new_items) iron_oom_abort("Iron_List_" #suffix "_push"); \
        self->items = new_items; \
        self->capacity = new_cap; \
    } \
    void Iron_List_##suffix##_push(Iron_List_##suffix *self, T item) { \
        IRON_LIST_CANCEL_SPARE(self); \
        if (self->count >= self->capacity) Iron_List_##suffix##_push_grow(self); \
        self->items[self->count++] = item; \
    } \
    T Iron_List_##suffix##_get(const Iron_List_##suffix *self, int64_t index) { \
        /* LIST-01: unsigned compare rejects negative and >= count in one test */ \
        if ((uint64_t)index >= (uint64_t)self->count) \
            iron_panic_index_oob("Iron_List_" #suffix "_get", 0, index, self->count); \
        return self->items[index]; \
    } \
    void Iron_List_##suffix##_set(Iron_List_##suffix *self, int64_t index, T item) { \
        IRON_LIST_CANCEL_SPARE(self); \
        if ((uint64_t)index >= (uint64_t)self->count) \
            iron_panic_index_oob("Iron_List_" #suffix "_set", 0, index, self->count); \
        self->items[index] = item; \
    } \
    T Iron_List_##suffix##_pop(Iron_List_##suffix *self) { \
        IRON_LIST_CANCEL_SPARE(self); \
        /* LIST-01: pop on empty read items[-1] and corrupted count to -1 */ \
        if (self->count <= 0) \
            iron_panic_index_oob("Iron_List_" #suffix "_pop", 0, -1, self->count); \
        IRON_LIST_HANDOUT_CHECK(self->items, &self->items[self->count - 1], sizeof(T), "pop"); \
        IRON_LENT_HANDOUT_CHECK(&self->items[self->count - 1], sizeof(T), "pop"); \
        IRON_LIST_SLOTS_LEAVE(&self->items[self->count - 1], sizeof(T)); \
        T popped = self->items[--self->count]; \
        IRON_SLOT_LEFT(&self->items[self->count], sizeof(T)); \
        return popped; \
    } \
    T Iron_List_##suffix##_remove(Iron_List_##suffix *self, int64_t index) { \
        IRON_LIST_CANCEL_SPARE(self); \
        /* Removes and returns items[index], shifting the tail down. */ \
        if ((uint64_t)index >= (uint64_t)self->count) \
            iron_panic_index_oob("Iron_List_" #suffix "_remove", 0, index, self->count); \
        IRON_LIST_HANDOUT_CHECK(self->items, &self->items[index], sizeof(T), "remove"); \
        IRON_LENT_HANDOUT_CHECK(&self->items[index], sizeof(T), "remove"); \
        IRON_LIST_SLOTS_LEAVE(&self->items[self->count - 1], sizeof(T)); \
        T removed = self->items[index]; \
        IRON_MATCH_SHIFTED(&self->items[index + 1], &self->items[index], \
                (size_t)(self->count - index - 1) * sizeof(T)); \
        iron_mem_move(&self->items[index], &self->items[index + 1], \
                (size_t)(self->count - index - 1) * sizeof(T)); \
        self->count--; \
        IRON_SLOT_LEFT(&self->items[self->count], sizeof(T)); \
        return removed; \
    } \
    void Iron_List_##suffix##_insert(Iron_List_##suffix *self, int64_t index, T item) { \
        /* index == count appends. */ \
        if ((uint64_t)index > (uint64_t)self->count) \
            iron_panic_index_oob("Iron_List_" #suffix "_insert", 0, index, self->count + 1); \
        IRON_LIST_GROW_CHECK(self->items); \
        Iron_List_##suffix##_push(self, item); \
        IRON_MATCH_SHIFTED(&self->items[index], &self->items[index + 1], \
                (size_t)(self->count - 1 - index) * sizeof(T)); \
        iron_mem_move(&self->items[index + 1], &self->items[index], \
                (size_t)(self->count - 1 - index) * sizeof(T)); \
        self->items[index] = item; \
    } \
    void Iron_List_##suffix##_reverse(Iron_List_##suffix *self) { \
        IRON_LIST_CANCEL_SPARE(self); \
        IRON_LIST_REVERSING(self->items, self->count, sizeof(T)); \
        for (int64_t i = 0, j = self->count - 1; i < j; i++, j--) { \
            T tmp = self->items[i]; \
            self->items[i] = self->items[j]; \
            self->items[j] = tmp; \
        } \
    } \
    int64_t Iron_List_##suffix##_len(const Iron_List_##suffix *self) { \
        return self->count; \
    }

/* Trivial (fast-path) _clone + _free: memcpy / iron_mem_free(items). Used for primitive
 * and trivial-struct element types where no per-element destructor/copy runs. */
#define IRON_LIST_IMPL_TRIVIAL_LIFECYCLE(T, suffix) \
    Iron_List_##suffix Iron_List_##suffix##_clone(const Iron_List_##suffix *src) { \
        Iron_List_##suffix dst; \
        dst.storage_align = iron_list_copy_alignment(src->storage_align); dst.count = src->count; \
        dst.capacity = src->count; \
        if (src->count > 0) { \
            dst.items = (T *)IRON_LIST_ALLOC(T, dst.storage_align, (size_t)src->count * sizeof(T)); \
            if (!dst.items) iron_oom_abort("Iron_List_" #suffix "_clone"); \
            iron_mem_copy(dst.items, src->items, (size_t)src->count * sizeof(T)); \
        } else { \
            dst.items = NULL; \
        } \
        return dst; \
    } \
    void Iron_List_##suffix##_clear(Iron_List_##suffix *self) { \
        IRON_LIST_PIN_CHECK(self->items); \
        IRON_VIEW_RANGE_CHECK(self->items, (size_t)self->count * sizeof(T)); \
        IRON_LENT_BYTES_GONE(self->items, (size_t)self->count * sizeof(T)); \
        IRON_LIST_SLOTS_LEAVE(self->items, (size_t)self->count * sizeof(T)); \
        IRON_LIST_CANCEL_SPARE(self); \
        self->count = 0; \
    } \
    void Iron_List_##suffix##_free(Iron_List_##suffix *self) { \
        IRON_LIST_SLOTS_LEAVE(self->items, (size_t)self->count * sizeof(T)); \
        IRON_LIST_FREE(T, self->storage_align, self->items); \
        self->items = NULL; self->count = 0; self->capacity = 0; \
    }

/* IRON_LIST_IMPL is a full standalone body (NOT a composition of CORE +
 * TRIVIAL) so the `##suffix` paste happens before `suffix` is argument-
 * prescanned — composing would expand `bool`->`_Bool` and break the paste.
 * The CORE / TRIVIAL macros above are for the emitter, which always passes
 * already-mangled (non-keyword) names. */
#define IRON_LIST_IMPL(T, suffix) \
    Iron_List_##suffix Iron_List_##suffix##_take(Iron_List_##suffix *self) { \
        IRON_LIST_CANCEL_SPARE(self); \
        Iron_List_##suffix out = *self; \
        self->items = NULL; self->count = 0; self->capacity = 0; \
        return out; \
    } \
    Iron_List_##suffix Iron_List_##suffix##_create(void) { \
        Iron_List_##suffix l = {0}; \
        l.items = NULL; l.count = 0; l.capacity = 0; \
        return l; \
    } \
    Iron_List_##suffix Iron_List_##suffix##_create_with_capacity(int64_t cap) { \
        Iron_List_##suffix l = {0}; \
        l.count = 0; \
        l.capacity = cap; \
        l.items = NULL; \
        if (cap > 0) { \
            l.items = (T *)IRON_LIST_ALLOC(T, l.storage_align, (size_t)cap * sizeof(T)); \
            if (!l.items) iron_oom_abort("Iron_List_" #suffix "_create_with_capacity"); \
        } \
        return l; \
    } \
    Iron_List_##suffix Iron_List_##suffix##_clone(const Iron_List_##suffix *src) { \
        Iron_List_##suffix dst; \
        dst.storage_align = iron_list_copy_alignment(src->storage_align); dst.count = src->count; \
        dst.capacity = src->count; \
        if (src->count > 0) { \
            dst.items = (T *)IRON_LIST_ALLOC(T, dst.storage_align, (size_t)src->count * sizeof(T)); \
            if (!dst.items) iron_oom_abort("Iron_List_" #suffix "_clone"); \
            iron_mem_copy(dst.items, src->items, (size_t)src->count * sizeof(T)); \
        } else { \
            dst.items = NULL; \
        } \
        return dst; \
    } \
    /* (as in IRON_LIST_IMPL_CORE) */ \
    static __attribute__((noinline)) void Iron_List_##suffix##_push_grow(Iron_List_##suffix *self) { \
        int64_t new_cap = iron_list_growth_capacity(self->capacity, sizeof(T), \
            "Iron_List_" #suffix "_push: capacity overflow"); \
        T *new_items = (T *)IRON_LIST_REALLOC(T, self->storage_align, self->items, (size_t)self->capacity * sizeof(T), (size_t)new_cap * sizeof(T)); \
        if (!new_items) iron_oom_abort("Iron_List_" #suffix "_push"); \
        self->items = new_items; \
        self->capacity = new_cap; \
    } \
    void Iron_List_##suffix##_push(Iron_List_##suffix *self, T item) { \
        IRON_LIST_CANCEL_SPARE(self); \
        if (self->count >= self->capacity) Iron_List_##suffix##_push_grow(self); \
        self->items[self->count++] = item; \
    } \
    T Iron_List_##suffix##_get(const Iron_List_##suffix *self, int64_t index) { \
        /* LIST-01: unsigned compare rejects negative and >= count in one test */ \
        if ((uint64_t)index >= (uint64_t)self->count) \
            iron_panic_index_oob("Iron_List_" #suffix "_get", 0, index, self->count); \
        return self->items[index]; \
    } \
    void Iron_List_##suffix##_set(Iron_List_##suffix *self, int64_t index, T item) { \
        IRON_LIST_CANCEL_SPARE(self); \
        if ((uint64_t)index >= (uint64_t)self->count) \
            iron_panic_index_oob("Iron_List_" #suffix "_set", 0, index, self->count); \
        self->items[index] = item; \
    } \
    T Iron_List_##suffix##_pop(Iron_List_##suffix *self) { \
        IRON_LIST_CANCEL_SPARE(self); \
        /* LIST-01: pop on empty read items[-1] and corrupted count to -1 */ \
        if (self->count <= 0) \
            iron_panic_index_oob("Iron_List_" #suffix "_pop", 0, -1, self->count); \
        IRON_LIST_HANDOUT_CHECK(self->items, &self->items[self->count - 1], sizeof(T), "pop"); \
        IRON_LENT_HANDOUT_CHECK(&self->items[self->count - 1], sizeof(T), "pop"); \
        IRON_LIST_SLOTS_LEAVE(&self->items[self->count - 1], sizeof(T)); \
        return self->items[--self->count]; \
    } \
    T Iron_List_##suffix##_remove(Iron_List_##suffix *self, int64_t index) { \
        IRON_LIST_CANCEL_SPARE(self); \
        /* Removes and returns items[index], shifting the tail down. */ \
        if ((uint64_t)index >= (uint64_t)self->count) \
            iron_panic_index_oob("Iron_List_" #suffix "_remove", 0, index, self->count); \
        IRON_LIST_HANDOUT_CHECK(self->items, &self->items[index], sizeof(T), "remove"); \
        IRON_LENT_HANDOUT_CHECK(&self->items[index], sizeof(T), "remove"); \
        IRON_LIST_SLOTS_LEAVE(&self->items[self->count - 1], sizeof(T)); \
        T removed = self->items[index]; \
        IRON_MATCH_SHIFTED(&self->items[index + 1], &self->items[index], \
                (size_t)(self->count - index - 1) * sizeof(T)); \
        iron_mem_move(&self->items[index], &self->items[index + 1], \
                (size_t)(self->count - index - 1) * sizeof(T)); \
        self->count--; \
        return removed; \
    } \
    void Iron_List_##suffix##_insert(Iron_List_##suffix *self, int64_t index, T item) { \
        /* index == count appends. */ \
        if ((uint64_t)index > (uint64_t)self->count) \
            iron_panic_index_oob("Iron_List_" #suffix "_insert", 0, index, self->count + 1); \
        IRON_LIST_GROW_CHECK(self->items); \
        Iron_List_##suffix##_push(self, item); \
        IRON_MATCH_SHIFTED(&self->items[index], &self->items[index + 1], \
                (size_t)(self->count - 1 - index) * sizeof(T)); \
        iron_mem_move(&self->items[index + 1], &self->items[index], \
                (size_t)(self->count - 1 - index) * sizeof(T)); \
        self->items[index] = item; \
    } \
    void Iron_List_##suffix##_reverse(Iron_List_##suffix *self) { \
        IRON_LIST_CANCEL_SPARE(self); \
        IRON_LIST_REVERSING(self->items, self->count, sizeof(T)); \
        for (int64_t i = 0, j = self->count - 1; i < j; i++, j--) { \
            T tmp = self->items[i]; \
            self->items[i] = self->items[j]; \
            self->items[j] = tmp; \
        } \
    } \
    int64_t Iron_List_##suffix##_len(const Iron_List_##suffix *self) { \
        return self->count; \
    } \
    void Iron_List_##suffix##_clear(Iron_List_##suffix *self) { \
        IRON_LIST_PIN_CHECK(self->items); \
        IRON_VIEW_RANGE_CHECK(self->items, (size_t)self->count * sizeof(T)); \
        IRON_LENT_BYTES_GONE(self->items, (size_t)self->count * sizeof(T)); \
        IRON_LIST_SLOTS_LEAVE(self->items, (size_t)self->count * sizeof(T)); \
        IRON_LIST_CANCEL_SPARE(self); \
        self->count = 0; \
    } \
    void Iron_List_##suffix##_free(Iron_List_##suffix *self) { \
        IRON_LIST_SLOTS_LEAVE(self->items, (size_t)self->count * sizeof(T)); \
        IRON_LIST_FREE(T, self->storage_align, self->items); \
        self->items = NULL; self->count = 0; self->capacity = 0; \
    }

/* SIMD clones can use different register conventions for wide arguments.
 * These adapters keep vector arguments and results in memory at the boundary
 * between an instruction-set-specific clone and the baseline list helpers. */
#define IRON_SIMD_LIST_ADAPTERS(T, suffix) \
    static inline void Iron_List_##suffix##_push_from(Iron_List_##suffix *self, const T *v) { \
        Iron_List_##suffix##_push(self, *v); \
    } \
    static inline void Iron_List_##suffix##_insert_from(Iron_List_##suffix *self, int64_t i, const T *v) { \
        Iron_List_##suffix##_insert(self, i, *v); \
    } \
    static inline void Iron_List_##suffix##_set_from(Iron_List_##suffix *self, int64_t i, const T *v) { \
        Iron_List_##suffix##_set(self, i, *v); \
    } \
    static inline void Iron_List_##suffix##_get_into(const Iron_List_##suffix *self, int64_t i, T *out) { \
        *out = Iron_List_##suffix##_get(self, i); \
    } \
    static inline void Iron_List_##suffix##_remove_into(Iron_List_##suffix *self, int64_t i, T *out) { \
        *out = Iron_List_##suffix##_remove(self, i); \
    } \
    static inline void Iron_List_##suffix##_pop_into(Iron_List_##suffix *self, T *out) { \
        *out = Iron_List_##suffix##_pop(self); \
    }
#define IRON_SIMD_LIST_READ(T, read_into, ...) \
    __extension__ ({ T _iron_list_result; read_into(__VA_ARGS__, &_iron_list_result); _iron_list_result; })

/* ── Collection method macros (map, filter, reduce, forEach, sum) ────────────
 * These macros generate the higher-order collection operations for List[T].
 * The closures follow Iron's uniform calling convention:
 *   fn(void *env, arg0, arg1, ...) — env is always the first parameter.
 */
#define IRON_LIST_COLL_DECL(T, suffix) \
    Iron_List_##suffix Iron_List_##suffix##_map(const Iron_List_##suffix *self, Iron_Closure f); \
    Iron_List_##suffix Iron_List_##suffix##_filter(const Iron_List_##suffix *self, Iron_Closure f); \
    T                  Iron_List_##suffix##_reduce(const Iron_List_##suffix *self, T init, Iron_Closure f); \
    void               Iron_List_##suffix##_forEach(const Iron_List_##suffix *self, Iron_Closure f); \
    T                  Iron_List_##suffix##_sum(const Iron_List_##suffix *self);

/* Implementation uses memcpy for closure fn casts to avoid
 * -Wcast-function-type-mismatch.  Callers must include <string.h>. */
#define IRON_LIST_COLL_IMPL(T, suffix, zero_val) \
    Iron_List_##suffix Iron_List_##suffix##_map(const Iron_List_##suffix *self, Iron_Closure f) { \
        typedef T (*MapFn)(void *, T); \
        MapFn map_fn; \
        iron_mem_copy(&map_fn, &f.fn, sizeof(map_fn)); \
        Iron_List_##suffix result = Iron_List_##suffix##_create(); \
        for (int64_t i = 0; i < self->count; i++) { \
            T val = map_fn(f.env, self->items[i]); \
            Iron_List_##suffix##_push(&result, val); \
        } \
        return result; \
    } \
    Iron_List_##suffix Iron_List_##suffix##_filter(const Iron_List_##suffix *self, Iron_Closure f) { \
        typedef bool (*FilterFn)(void *, T); \
        FilterFn filter_fn; \
        iron_mem_copy(&filter_fn, &f.fn, sizeof(filter_fn)); \
        Iron_List_##suffix result = Iron_List_##suffix##_create(); \
        for (int64_t i = 0; i < self->count; i++) { \
            if (filter_fn(f.env, self->items[i])) { \
                Iron_List_##suffix##_push(&result, self->items[i]); \
            } \
        } \
        return result; \
    } \
    T Iron_List_##suffix##_reduce(const Iron_List_##suffix *self, T init, Iron_Closure f) { \
        typedef T (*ReduceFn)(void *, T, T); \
        ReduceFn reduce_fn; \
        iron_mem_copy(&reduce_fn, &f.fn, sizeof(reduce_fn)); \
        T acc = init; \
        for (int64_t i = 0; i < self->count; i++) { \
            acc = reduce_fn(f.env, acc, self->items[i]); \
        } \
        return acc; \
    } \
    void Iron_List_##suffix##_forEach(const Iron_List_##suffix *self, Iron_Closure f) { \
        typedef void (*ForEachFn)(void *, T); \
        ForEachFn each_fn; \
        iron_mem_copy(&each_fn, &f.fn, sizeof(each_fn)); \
        for (int64_t i = 0; i < self->count; i++) { \
            each_fn(f.env, self->items[i]); \
        } \
    } \
    T Iron_List_##suffix##_sum(const Iron_List_##suffix *self) { \
        T total = zero_val; \
        for (int64_t i = 0; i < self->count; i++) { \
            total = total + self->items[i]; \
        } \
        return total; \
    }

/* ── Hash containers: Map[K, V] and Set[T] ───────────────────────────────────
 * Open addressing with linear probing; slot states EMPTY / FULL / DELETED.
 * The table grows at 70% occupancy (live + tombstones) and never shrinks.
 *
 * The compiler instantiates one table per concrete (K, V) by emitting six
 * small static helpers and then expanding IRON_HMAP_DEFINE (see
 * emit_ensure_map in src/lir/emit_helpers.c):
 *   uint64_t NAME_khash(const K *k);         hash of a key
 *   bool     NAME_keq(const K *a, const K *b); key equality
 *   void     NAME_kcopy(K *k);  NAME_kdrop(K *k);   key copy fixup / drop
 *   void     NAME_vcopy(V *v);  NAME_vdrop(V *v);   value copy fixup / drop
 *   enum { NAME_copy_runs = 0 or 1 };              whether a copy fixup may run
 *                                                  code of the program
 *
 * The glue of a key or a value may run code of the program (a `drop` or
 * `copy` block, the drop of an interface value), which reaches the table
 * under its own name (#2009). So an entry leaves the table before its drop
 * glue runs (remove, put over a key), clear and free take the storage out
 * of the table first (the code sees an empty table; a table that holds
 * something again afterwards stops the program, iron_glue_changed_panic),
 * and a clone pins the storage it reads while copy glue that runs code is
 * at work.
 * Copy fixups are the same ones every other container applies when a value
 * is duplicated (string retain, rc retain, list clone, object copy glue);
 * drops are what scope exit runs. Keys and values are owned by the table:
 * put and add take ownership of their arguments, remove and free drop what
 * they remove, get and get_or hand out a fixed-up copy. Every read by key
 * (has, get, lend, get_or, remove, and the `<table>_lookup` of find that
 * emit_hash_lookup writes) borrows the key: the caller keeps it,
 * and drops it after the call when it is a temporary (#1485). get_or still
 * owns its default. lend is get for a value
 * that holds a nocopy part: the table keeps it, and the caller reads it in
 * place for the rest of the expression (#1313).
 * walk, walk_get and walk_lend are the loop over a map whose keys are copied
 * by code of the program (iron_table_walk): get and lend of the entry the
 * turn is at.
 *
 * A table that is lent by value is pinned by `st` (emit_lent_value, and
 * `_pin` for a map whose value a getter lends). Every operation that
 * changes the table looks at that pin first, of a map and of a set alike
 * (put, add, remove, clear, take): the operation that was lent the table
 * reads a copy of the header, and a change that moves nothing still
 * leaves that copy a length that no longer says what the arrays hold
 * (#2862).
 */
#define IRON_HSLOT_EMPTY   0
#define IRON_HSLOT_FULL    1
#define IRON_HSLOT_DELETED 2

/* splitmix64 finalizer: a strong integer mixer, also used over user hash(). */
static inline uint64_t iron_hash_u64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}
/* FNV-1a over bytes, mixed once more so short keys spread. */
static inline uint64_t iron_hash_bytes(const void *data, size_t n) {
    const unsigned char *p = (const unsigned char *)data;
    uint64_t h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001B3ull; }
    return iron_hash_u64(h);
}
static inline uint64_t iron_hash_f64(double d) {
    if (d == 0.0) d = 0.0;              /* -0.0 and 0.0 compare equal */
    uint64_t bits; iron_mem_copy(&bits, &d, sizeof bits);
    return iron_hash_u64(bits);
}
uint64_t iron_string_hash(const Iron_String *s);

/* A key that is not in the map: `m.get(k)` panics (iron_panic.c). */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void iron_panic_key_missing(const char *site_file, int site_line);
#ifdef IRON_DEBUG_TRAPS_ON
IRON_CHECK_FN IRON_NORETURN void iron_dbg_panic_key_missing(const char *f, int l) {
    if (iron_debug_panic_stop(f, l, "key not found in map")) IRON_DEBUG_BREAK();
    iron_panic_key_missing(f, l);
}
#define iron_panic_key_missing(...) iron_dbg_panic_key_missing(__VA_ARGS__)
#endif

/* Every instantiation lands in the program's single translation unit, so
 * the helpers are static; unused ones must not trip -Wunused-function. */
#if defined(__GNUC__) || defined(__clang__)
#define IRON_HT_FN static inline __attribute__((unused))
#else
#define IRON_HT_FN static inline
#endif
/* m.get(k) panics on a missing key: inlined in --debug builds so the
 * debug trap (IRON_CHECK_FN) stops on the Iron line of the call. */
#ifdef IRON_DEBUG_TRAPS_ON
#define IRON_HT_CHECK_FN IRON_CHECK_FN
#else
#define IRON_HT_CHECK_FN IRON_HT_FN
#endif

/* The table's struct holds only pointers to its keys and values, so it can
 * be declared before they are complete (an implementor of I holding a
 * Map[K, I], #1281); the functions follow once they are. */
#define IRON_HMAP_DEFINE(NAME, K, V) IRON_HMAP_TYPE(NAME, K, V) IRON_HMAP_FUNCS(NAME, K, V)
#define IRON_HMAP_TYPE(NAME, K, V) \
    typedef struct NAME { K *keys; V *vals; uint8_t *st; int64_t count; int64_t used; int64_t cap; } NAME;
/* `ENDS(&value)` is told of the value a `put` is about to replace, before
 * anything of it is released (IRON_LENT_ENDS_CHECK, #3234). */
#define IRON_HMAP_FUNCS(NAME, K, V) IRON_HMAP_FUNCS_ENDS(NAME, K, V, (void))
#define IRON_HMAP_FUNCS_ENDS(NAME, K, V, ENDS) \
    IRON_HT_FN uint8_t *NAME##_pin(const NAME *m) { iron_list_iter_pin(m->st); return m->st; } \
    IRON_HT_FN NAME NAME##_create(void) { NAME m; iron_mem_set(&m, 0, sizeof m); return m; } \
    IRON_HT_FN int64_t NAME##_find(const NAME *m, const K *k) { \
        if (m->cap == 0) return -1; \
        uint64_t mask = (uint64_t)m->cap - 1; \
        uint64_t i = NAME##_khash(k) & mask; \
        for (;;) { \
            uint8_t s = m->st[i]; \
            if (s == IRON_HSLOT_EMPTY) return -1; \
            if (s == IRON_HSLOT_FULL && NAME##_keq(&m->keys[i], k)) return (int64_t)i; \
            i = (i + 1) & mask; \
        } \
    } \
    IRON_HT_FN void NAME##_rehash(NAME *m, int64_t ncap) { \
        K *nk = (K *)iron_mem_alloc((size_t)ncap * sizeof(K)); \
        V *nv = (V *)iron_mem_alloc((size_t)ncap * sizeof(V)); \
        uint8_t *ns = (uint8_t *)iron_mem_calloc((size_t)ncap, 1); \
        if (!nk || !nv || !ns) iron_oom_abort(#NAME "_rehash"); \
        int64_t *to = IRON_TABLE_WALKED(m->st) ? (int64_t *)iron_mem_alloc((size_t)m->cap * sizeof(int64_t)) : NULL; \
        uint64_t mask = (uint64_t)ncap - 1; \
        for (int64_t i = 0; i < m->cap; i++) { \
            if (m->st[i] != IRON_HSLOT_FULL) continue; \
            uint64_t j = NAME##_khash(&m->keys[i]) & mask; \
            while (ns[j] == IRON_HSLOT_FULL) j = (j + 1) & mask; \
            nk[j] = m->keys[i]; nv[j] = m->vals[i]; ns[j] = IRON_HSLOT_FULL; \
            if (to) to[i] = (int64_t)j; \
        } \
        if (to) { iron_table_walks_moved(m->st, ns, to); iron_mem_free(to); } \
        iron_mem_free(m->keys); iron_mem_free(m->vals); iron_mem_free(m->st); \
        m->keys = nk; m->vals = nv; m->st = ns; m->cap = ncap; m->used = m->count; \
    } \
    IRON_HT_FN void NAME##_put(NAME *m, K key, V val) { \
        IRON_LIST_PIN_CHECK(m->st); \
        int64_t at = NAME##_find(m, &key); \
        if (at >= 0) { ENDS(&m->vals[at]); V old = m->vals[at]; m->vals[at] = val; NAME##_kdrop(&key); NAME##_vdrop(&old); return; } \
        if ((m->used + 1) * 10 > m->cap * 7) NAME##_rehash(m, m->cap ? m->cap * 2 : 8); \
        uint64_t mask = (uint64_t)m->cap - 1; \
        uint64_t i = NAME##_khash(&key) & mask; \
        while (m->st[i] == IRON_HSLOT_FULL) i = (i + 1) & mask; \
        if (m->st[i] == IRON_HSLOT_EMPTY) m->used++; \
        m->keys[i] = key; m->vals[i] = val; m->st[i] = IRON_HSLOT_FULL; m->count++; \
    } \
    IRON_HT_FN bool NAME##_has(const NAME *m, K key) { \
        return NAME##_find(m, &key) >= 0; \
    } \
    IRON_HT_CHECK_FN V NAME##_get_at(const NAME *m, K key, const char *site_file, int site_line) { \
        int64_t at = NAME##_find(m, &key); \
        if (at < 0) iron_panic_key_missing(site_file, site_line); \
        V out = m->vals[at]; NAME##_vcopy(&out); return out; \
    } \
    IRON_HT_CHECK_FN V NAME##_lend_at(const NAME *m, K key, const char *site_file, int site_line) { \
        int64_t at = NAME##_find(m, &key); \
        if (at < 0) iron_panic_key_missing(site_file, site_line); \
        return m->vals[at]; \
    } \
    IRON_HT_FN uint8_t *NAME##_walk(const NAME *m) { return iron_table_walk(m->st, m->cap, m->count); } \
    IRON_HT_CHECK_FN V NAME##_walk_lend_at(const NAME *m, const void *walk, const char *site_file, int site_line) { \
        int64_t at = iron_table_walk_next(walk, m->st, m->cap); \
        if (at < 0) iron_panic_key_missing(site_file, site_line); \
        return m->vals[at]; \
    } \
    IRON_HT_CHECK_FN V NAME##_walk_get_at(const NAME *m, const void *walk, const char *site_file, int site_line) { \
        V out = NAME##_walk_lend_at(m, walk, site_file, site_line); NAME##_vcopy(&out); return out; \
    } \
    IRON_HT_FN V NAME##_get_or(const NAME *m, K key, V dflt) { \
        int64_t at = NAME##_find(m, &key); \
        if (at < 0) return dflt; \
        V out = m->vals[at]; NAME##_vcopy(&out); \
        NAME##_vdrop(&dflt); return out; \
    } \
    IRON_HT_FN bool NAME##_remove(NAME *m, K key) { \
        IRON_LIST_PIN_CHECK(m->st); \
        int64_t at = NAME##_find(m, &key); \
        if (at < 0) return false; \
        K k = m->keys[at]; V v = m->vals[at]; \
        IRON_TABLE_LEAVES(m->st, at); \
        m->st[at] = IRON_HSLOT_DELETED; m->count--; \
        NAME##_kdrop(&k); NAME##_vdrop(&v); return true; \
    } \
    IRON_HT_FN int64_t NAME##_len(const NAME *m) { return m->count; } \
    IRON_HT_FN void NAME##_clear(NAME *m) { \
        IRON_LIST_PIN_CHECK(m->st); \
        IRON_TABLE_LEAVES(m->st, -1); \
        NAME w = *m; iron_mem_set(m, 0, sizeof *m); \
        for (int64_t i = 0; i < w.cap; i++) { \
            if (w.st[i] != IRON_HSLOT_FULL) continue; \
            NAME##_kdrop(&w.keys[i]); NAME##_vdrop(&w.vals[i]); \
        } \
        if (m->st) iron_glue_changed_panic(); \
        if (w.st) iron_mem_set(w.st, 0, (size_t)w.cap); \
        *m = w; m->count = 0; m->used = 0; \
    } \
    IRON_HT_FN void NAME##_free(NAME *m) { \
        NAME##_clear(m); \
        iron_mem_free(m->keys); iron_mem_free(m->vals); iron_mem_free(m->st); \
        m->keys = NULL; m->vals = NULL; m->st = NULL; m->cap = 0; \
    } \
    IRON_HT_FN NAME NAME##_clone(const NAME *src) { \
        NAME dst; iron_mem_set(&dst, 0, sizeof dst); \
        if (src->count == 0) return dst; \
        int64_t ncap = 8; while (src->count * 10 > ncap * 7) ncap *= 2; \
        NAME##_rehash(&dst, ncap); \
        const NAME from = *src; \
        if (NAME##_copy_runs) iron_list_iter_pin(from.st); \
        for (int64_t i = 0; i < from.cap; i++) { \
            if (from.st[i] != IRON_HSLOT_FULL) continue; \
            K k = from.keys[i]; V v = from.vals[i]; \
            NAME##_kcopy(&k); NAME##_vcopy(&v); \
            NAME##_put(&dst, k, v); \
        } \
        if (NAME##_copy_runs) iron_list_iter_unpin(from.st); \
        return dst; \
    } \
    IRON_HT_FN NAME NAME##_take(NAME *src) { IRON_LIST_PIN_CHECK(src->st); NAME out = *src; iron_mem_set(src, 0, sizeof *src); return out; }

#define IRON_HSET_DEFINE(NAME, T) IRON_HSET_TYPE(NAME, T) IRON_HSET_FUNCS(NAME, T)
#define IRON_HSET_TYPE(NAME, T) \
    typedef struct NAME { T *items; uint8_t *st; int64_t count; int64_t used; int64_t cap; } NAME;
#define IRON_HSET_FUNCS(NAME, T) \
    IRON_HT_FN NAME NAME##_create(void) { NAME s; iron_mem_set(&s, 0, sizeof s); return s; } \
    IRON_HT_FN int64_t NAME##_find(const NAME *s, const T *k) { \
        if (s->cap == 0) return -1; \
        uint64_t mask = (uint64_t)s->cap - 1; \
        uint64_t i = NAME##_khash(k) & mask; \
        for (;;) { \
            uint8_t st = s->st[i]; \
            if (st == IRON_HSLOT_EMPTY) return -1; \
            if (st == IRON_HSLOT_FULL && NAME##_keq(&s->items[i], k)) return (int64_t)i; \
            i = (i + 1) & mask; \
        } \
    } \
    IRON_HT_FN void NAME##_rehash(NAME *s, int64_t ncap) { \
        T *ni = (T *)iron_mem_alloc((size_t)ncap * sizeof(T)); \
        uint8_t *ns = (uint8_t *)iron_mem_calloc((size_t)ncap, 1); \
        if (!ni || !ns) iron_oom_abort(#NAME "_rehash"); \
        uint64_t mask = (uint64_t)ncap - 1; \
        for (int64_t i = 0; i < s->cap; i++) { \
            if (s->st[i] != IRON_HSLOT_FULL) continue; \
            uint64_t j = NAME##_khash(&s->items[i]) & mask; \
            while (ns[j] == IRON_HSLOT_FULL) j = (j + 1) & mask; \
            ni[j] = s->items[i]; ns[j] = IRON_HSLOT_FULL; \
        } \
        iron_mem_free(s->items); iron_mem_free(s->st); \
        s->items = ni; s->st = ns; s->cap = ncap; s->used = s->count; \
    } \
    IRON_HT_FN bool NAME##_add(NAME *s, T item) { \
        IRON_LIST_PIN_CHECK(s->st); \
        if (NAME##_find(s, &item) >= 0) { NAME##_kdrop(&item); return false; } \
        if ((s->used + 1) * 10 > s->cap * 7) NAME##_rehash(s, s->cap ? s->cap * 2 : 8); \
        uint64_t mask = (uint64_t)s->cap - 1; \
        uint64_t i = NAME##_khash(&item) & mask; \
        while (s->st[i] == IRON_HSLOT_FULL) i = (i + 1) & mask; \
        if (s->st[i] == IRON_HSLOT_EMPTY) s->used++; \
        s->items[i] = item; s->st[i] = IRON_HSLOT_FULL; s->count++; return true; \
    } \
    IRON_HT_FN bool NAME##_has(const NAME *s, T item) { \
        return NAME##_find(s, &item) >= 0; \
    } \
    IRON_HT_FN bool NAME##_remove(NAME *s, T item) { \
        IRON_LIST_PIN_CHECK(s->st); \
        int64_t at = NAME##_find(s, &item); \
        if (at < 0) return false; \
        T k = s->items[at]; s->st[at] = IRON_HSLOT_DELETED; s->count--; \
        NAME##_kdrop(&k); return true; \
    } \
    IRON_HT_FN int64_t NAME##_len(const NAME *s) { return s->count; } \
    IRON_HT_FN void NAME##_clear(NAME *s) { \
        IRON_LIST_PIN_CHECK(s->st); \
        NAME w = *s; iron_mem_set(s, 0, sizeof *s); \
        for (int64_t i = 0; i < w.cap; i++) \
            if (w.st[i] == IRON_HSLOT_FULL) NAME##_kdrop(&w.items[i]); \
        if (s->st) iron_glue_changed_panic(); \
        if (w.st) iron_mem_set(w.st, 0, (size_t)w.cap); \
        *s = w; s->count = 0; s->used = 0; \
    } \
    IRON_HT_FN void NAME##_free(NAME *s) { \
        NAME##_clear(s); iron_mem_free(s->items); iron_mem_free(s->st); \
        s->items = NULL; s->st = NULL; s->cap = 0; \
    } \
    IRON_HT_FN NAME NAME##_clone(const NAME *src) { \
        NAME dst; iron_mem_set(&dst, 0, sizeof dst); \
        if (src->count == 0) return dst; \
        int64_t ncap = 8; while (src->count * 10 > ncap * 7) ncap *= 2; \
        NAME##_rehash(&dst, ncap); \
        const NAME from = *src; \
        if (NAME##_copy_runs) iron_list_iter_pin(from.st); \
        for (int64_t i = 0; i < from.cap; i++) { \
            if (from.st[i] != IRON_HSLOT_FULL) continue; \
            T k = from.items[i]; NAME##_kcopy(&k); NAME##_add(&dst, k); \
        } \
        if (NAME##_copy_runs) iron_list_iter_unpin(from.st); \
        return dst; \
    } \
    IRON_HT_FN NAME NAME##_take(NAME *src) { IRON_LIST_PIN_CHECK(src->st); NAME out = *src; iron_mem_set(src, 0, sizeof *src); return out; }

/* ── Pre-instantiated common collection struct typedefs ──────────────────────
 * The codegen emits its own struct typedefs in the generated C output.
 * Here we define the most common types so that iron_collections.c and
 * test files compile without needing a full codegen pass.
 * C11 permits duplicate compatible typedefs, so codegen output can repeat them.
 */
#ifndef IRON_CODEGEN_PROVIDES_STRUCTS

typedef struct Iron_List_int64_t    { int64_t     *items; int64_t count; int64_t capacity; uint16_t storage_align; } Iron_List_int64_t;
typedef struct Iron_List_int8_t     { int8_t      *items; int64_t count; int64_t capacity; uint16_t storage_align; } Iron_List_int8_t;
typedef struct Iron_List_int16_t    { int16_t     *items; int64_t count; int64_t capacity; uint16_t storage_align; } Iron_List_int16_t;
typedef struct Iron_List_int32_t    { int32_t     *items; int64_t count; int64_t capacity; uint16_t storage_align; } Iron_List_int32_t;
typedef struct Iron_List_uint16_t   { uint16_t    *items; int64_t count; int64_t capacity; uint16_t storage_align; } Iron_List_uint16_t;
typedef struct Iron_List_uint32_t   { uint32_t    *items; int64_t count; int64_t capacity; uint16_t storage_align; } Iron_List_uint32_t;
typedef struct Iron_List_uint64_t   { uint64_t    *items; int64_t count; int64_t capacity; uint16_t storage_align; } Iron_List_uint64_t;
typedef struct Iron_List_double     { double      *items; int64_t count; int64_t capacity; uint16_t storage_align; } Iron_List_double;
typedef struct Iron_List_bool       { bool        *items; int64_t count; int64_t capacity; uint16_t storage_align; } Iron_List_bool;
typedef struct Iron_List_Iron_String { Iron_String *items; int64_t count; int64_t capacity; uint16_t storage_align; } Iron_List_Iron_String;
typedef struct Iron_List_Iron_Closure { Iron_Closure *items; int64_t count; int64_t capacity; uint16_t storage_align; } Iron_List_Iron_Closure;
/* Phase 68 (Plan 68-01): ABI-FLOAT32 + ABI-UINT8 pre-instantiated struct
 * typedefs.
 *
 * Suffix convention matches ironc's emit_type_to_c (src/lir/emit_helpers.c:151):
 *   Float32 → "float"   →  Iron_List_float
 *   UInt8   → "uint8_t" →  Iron_List_uint8_t
 *
 * RESEARCH.md Pitfall #1 flagged the risk that mangle_generic might emit a
 * different suffix for Float32; the probe tests/manual/abi_float32_probe.iron
 * confirmed the suffix is plain `float`.  These typedefs are visible to
 * iron_collections.c so that IRON_LIST_IMPL(float, float) and
 * IRON_LIST_IMPL(uint8_t, uint8_t) expand into well-formed bodies. */
typedef struct Iron_List_float   { float   *items; int64_t count; int64_t capacity; uint16_t storage_align; } Iron_List_float;
typedef struct Iron_List_uint8_t { uint8_t *items; int64_t count; int64_t capacity; uint16_t storage_align; } Iron_List_uint8_t;


#endif /* IRON_CODEGEN_PROVIDES_STRUCTS */

/* Declarations for the pre-instantiated types in iron_collections.c */
IRON_LIST_DECL(int64_t,     int64_t)
IRON_LIST_DECL(int8_t,      int8_t)
IRON_LIST_DECL(int16_t,     int16_t)
IRON_LIST_DECL(int32_t,     int32_t)
IRON_LIST_DECL(uint16_t,    uint16_t)
IRON_LIST_DECL(uint32_t,    uint32_t)
IRON_LIST_DECL(uint64_t,    uint64_t)
IRON_LIST_DECL(double,      double)
IRON_LIST_DECL(bool,        bool)
IRON_LIST_DECL(Iron_String, Iron_String)

/* `func main(args: [String])`: the command-line arguments after the program
 * name, as UTF-8 (iron_string.c). */
Iron_List_Iron_String iron_runtime_args(void);
/* os.iron (iron_os.c). */
bool        Iron_os_has_env(Iron_String name);
Iron_String Iron_os_env_or(Iron_String name, Iron_String fallback);
void        Iron_os_trap_shutdown_signals(void);
int64_t     Iron_os__shutdown_signal(void);
int64_t     Iron_os_pid(void);
/* The site of the call is the last argument, supplied by the macro, as for
 * the String operations that panic. */
void        (Iron_os_exit)(int64_t code, const char *site_file, int site_line);
#define Iron_os_exit(...) (Iron_os_exit)(__VA_ARGS__, IRON_SITE)
int64_t     Iron_os_cpu_count(void);
/* atomic.iron (iron_threads.c): a heap int64 operated on atomically. */
int64_t     Iron_atomicnative_new(int64_t v);
void        Iron_atomicnative_free(int64_t h);
int64_t     Iron_atomicnative_load(int64_t h);
void        Iron_atomicnative_store(int64_t h, int64_t v);
int64_t     Iron_atomicnative_add(int64_t h, int64_t d);
int64_t     Iron_atomicnative_swap(int64_t h, int64_t v);
bool        Iron_atomicnative_cas(int64_t h, int64_t expected, int64_t desired);
IRON_LIST_DECL(Iron_Closure, Iron_Closure)
/* Phase 68 (Plan 68-01): ABI-FLOAT32 + ABI-UINT8 primitive list types.
 * Suffix matches ironc's emit_type_to_c output (emit_helpers.c:151):
 * Float32 → "float", UInt8 → "uint8_t".  See probe
 * tests/manual/abi_float32_probe.iron for end-to-end validation. */
IRON_LIST_DECL(float,       float)
IRON_LIST_DECL(uint8_t,     uint8_t)
IRON_LIST_DECL(int8_t,      int8_t)
IRON_LIST_DECL(int16_t,     int16_t)
IRON_LIST_DECL(uint16_t,    uint16_t)
IRON_LIST_DECL(uint32_t,    uint32_t)
IRON_LIST_DECL(uint64_t,    uint64_t)

/* Collection method declarations for common numeric types */
IRON_LIST_COLL_DECL(int64_t, int64_t)
IRON_LIST_COLL_DECL(int32_t, int32_t)
IRON_LIST_COLL_DECL(double,  double)
/* Phase 68 (Plan 68-01): map/filter/reduce/forEach/sum for float +
 * uint8_t — keeps parity with int32_t/int64_t/double. */
IRON_LIST_COLL_DECL(float,   float)
IRON_LIST_COLL_DECL(uint8_t, uint8_t)
IRON_LIST_COLL_DECL(int8_t,   int8_t)
IRON_LIST_COLL_DECL(int16_t,  int16_t)
IRON_LIST_COLL_DECL(uint16_t, uint16_t)
IRON_LIST_COLL_DECL(uint32_t, uint32_t)
IRON_LIST_COLL_DECL(uint64_t, uint64_t)


/* ── String built-in method declarations (Phase 38) ─────────────────────────
 * Called by code generated by the Iron compiler for s.method() syntax.
 */
Iron_String           Iron_string_upper(Iron_String self);
Iron_String           Iron_string_lower(Iron_String self);
Iron_String           Iron_string_trim(Iron_String self);
bool                  Iron_string_contains(Iron_String self, Iron_String sub);
bool                  Iron_string_starts_with(Iron_String self, Iron_String prefix);
bool                  Iron_string_ends_with(Iron_String self, Iron_String suffix);
Iron_List_Iron_String Iron_string_split(Iron_String self, Iron_String sep);
Iron_List_Iron_String Iron_string_chars(Iron_String self);
Iron_String           Iron_string_replace(Iron_String self, Iron_String old_s, Iron_String new_s);
/* Positions and counts that a String operation checks (#1874): a position
 * or a range outside the string, a value that is no byte and a negative
 * count are panics that name the Iron line, so each of these takes the
 * site last and is called through a macro that supplies `IRON_SITE`, as a
 * map's `get` is. `(Iron_string_char_at)(s, i, file, line)` calls the
 * function itself. */
Iron_String           (Iron_string_substring)(Iron_String self, int64_t start, int64_t end_idx,
                                              const char *site_file, int site_line);
Iron_String           (Iron_string__substring_from)(Iron_String self, int64_t start,
                                                    const char *site_file, int site_line);
Iron_String           (Iron_string_char_at)(Iron_String self, int64_t i,
                                            const char *site_file, int site_line);
#define Iron_string_substring(...)       (Iron_string_substring)(__VA_ARGS__, IRON_SITE)
#define Iron_string__substring_from(...) (Iron_string__substring_from)(__VA_ARGS__, IRON_SITE)
#define Iron_string_char_at(...)         (Iron_string_char_at)(__VA_ARGS__, IRON_SITE)
/* index_of and rindex_of of string.iron: the position, or -1. */
int64_t               Iron_string__index_of(Iron_String self, Iron_String sub);
int64_t               Iron_filehandle__open_fd(Iron_String path, int64_t mode);
/* The operations of an open FileHandle (iron_os.c). Each takes the
 * handle's descriptor and stamp and leaves this thread's last file error
 * at 0 or at the failure. */
Iron_String           Iron_filehandle__path(int64_t fd, int64_t stamp);
Iron_String           Iron_filehandle__read(int64_t fd, int64_t stamp, int64_t max_bytes);
Iron_String           Iron_filehandle__read_at(int64_t fd, int64_t stamp, int64_t offset,
                                               int64_t max_bytes);
int64_t               Iron_filehandle__write(int64_t fd, int64_t stamp, Iron_String data);
int64_t               Iron_filehandle__write_at(int64_t fd, int64_t stamp, int64_t offset,
                                                Iron_String data);
int64_t               Iron_filehandle__sync(int64_t fd, int64_t stamp);
int64_t               Iron_filehandle__truncate(int64_t fd, int64_t stamp, int64_t size);
int64_t               Iron_filehandle__seek(int64_t fd, int64_t stamp, int64_t offset);
int64_t               Iron_filehandle__position(int64_t fd, int64_t stamp);
int64_t               Iron_filehandle__size(int64_t fd, int64_t stamp);
int64_t               Iron_filehandle__try_lock_range(int64_t fd, int64_t stamp, int64_t offset,
                                                      int64_t length, bool shared);
int64_t               Iron_filehandle__unlock_range(int64_t fd, int64_t stamp, int64_t offset,
                                                    int64_t length);
int64_t               Iron_filehandle__range_is_locked(int64_t fd, int64_t stamp, int64_t offset,
                                                       int64_t length);
int64_t               Iron_linereader__newline_at(Iron_String text, int64_t from);
int64_t               Iron_filehandle__error_code(void);
int64_t               Iron_filehandle__error_errno(void);
int64_t               Iron_filehandle__error_count(void);
Iron_String           Iron_filehandle__error_message(void);
int64_t               Iron_string__parse_int(Iron_String self);
int64_t               Iron_string__parse_status(void);
int64_t               Iron_string_to_int_or(Iron_String self, int64_t fallback);
Iron_String           Iron_string_join(Iron_String self, Iron_List_Iron_String parts);
Iron_String           (Iron_string_repeat)(Iron_String self, int64_t n,
                                           const char *site_file, int site_line);
#define Iron_string_repeat(...)          (Iron_string_repeat)(__VA_ARGS__, IRON_SITE)
Iron_String           Iron_string_pad_left(Iron_String self, int64_t width, Iron_String ch);
Iron_String           Iron_string_pad_right(Iron_String self, int64_t width, Iron_String ch);
int64_t               Iron_string_count(Iron_String self, Iron_String sub);

/* ── String primitives added in Phase 59 P01c ────────────────────────────────
 * rindex_of / byte_at / from_byte — the trio Phase 59 needs for URL parsing
 * and generic byte-level access. from_byte is intentionally batched here
 * (instead of landing in P05) so all three primitives arrive in one coherent
 * edit to string.iron.
 */
int64_t               Iron_string__rindex_of(Iron_String self, Iron_String sub);
Iron_String           (Iron_string_from_byte)(int64_t b, const char *site_file, int site_line);
Iron_String           (Iron_string_byte_slice)(Iron_String self, int64_t start, int64_t end_idx,
                                               const char *site_file, int site_line);
#define Iron_string_from_byte(...)       (Iron_string_from_byte)(__VA_ARGS__, IRON_SITE)
#define Iron_string_byte_slice(...)      (Iron_string_byte_slice)(__VA_ARGS__, IRON_SITE)

/* Length and byte accessors used in scanning loops are defined here, inline,
 * so a loop over `s.byte_at(i)` or bounded by `s.len()` / `s.byte_len()`
 * compiles to plain loads: no call per byte and no by-value copy of the
 * string. The heap / SSO layout test is the one iron_string_cstr makes. */
#define IRON_STRING_COUNT_UNKNOWN UINT32_MAX

/* The _p forms take the string by address: the emitter calls them on a
 * named string so that a loop reads the string in place rather than
 * through a per-iteration copy. */

/* Size in bytes of the UTF-8 encoding. */
/* Both layouts are read unconditionally and the flag selects one, so the
 * accessors have no branch and clang can hoist them out of a loop. */
static inline int64_t iron_string_byte_len_p(const Iron_String *s) {
    int64_t heap_len = (int64_t)s->heap.byte_length;
    int64_t sso_len  = (int64_t)s->sso.len;
    return (s->heap.flags & 0x01) ? heap_len : sso_len;
}
static inline const char *iron_string_data_p(const Iron_String *s) {
    const char *heap_data = s->heap.data;
    const char *sso_data  = s->sso.data;
    return (s->heap.flags & 0x01) ? heap_data : sso_data;
}

/* Do two String values own the same thing: both nothing (kept inline), or
 * the same bytes on the heap in the same way? Reads the two values only,
 * never what they point at (#2759, `<T>_round_same`). */
static inline bool iron_string_same_owned(const Iron_String *a, const Iron_String *b) {
    if (a->heap.flags != b->heap.flags) return false;
    if (!(a->heap.flags & 0x01)) return true;
    return a->heap.data == b->heap.data && a->heap.byte_length == b->heap.byte_length;
}
static inline int64_t Iron_string_byte_len(Iron_String self) {
    return iron_string_byte_len_p(&self);
}

/* Byte value at index `i` (0..byte_len-1). An index outside the string is
 * an index out of bounds, as on a list: a panic with the Iron line, the
 * index and the byte length (#1874). */
IRON_CHECK_FN int64_t (iron_string_byte_at_p)(const Iron_String *s, int64_t i,
                                              const char *site_file, int site_line) {
    int64_t n = iron_string_byte_len_p(s);
    if ((uint64_t)i >= (uint64_t)n) iron_panic_index_oob(site_file, site_line, i, n);
    return (int64_t)(unsigned char)iron_string_data_p(s)[i];
}
IRON_CHECK_FN int64_t (Iron_string_byte_at)(Iron_String self, int64_t i,
                                            const char *site_file, int site_line) {
    return (iron_string_byte_at_p)(&self, i, site_file, site_line);
}
#define iron_string_byte_at_p(...) (iron_string_byte_at_p)(__VA_ARGS__, IRON_SITE)
#define Iron_string_byte_at(...)   (Iron_string_byte_at)(__VA_ARGS__, IRON_SITE)

/* `s.byte_at_or(i, default)`: the byte at `i`, or `default` when `i` is
 * outside the string. The fallback is asked for by name: a scanner that
 * reads one byte past its input passes the value that ends its loop. */
static inline int64_t iron_string_byte_at_or_p(const Iron_String *s, int64_t i, int64_t dflt) {
    if ((uint64_t)i >= (uint64_t)iron_string_byte_len_p(s)) return dflt;
    return (int64_t)(unsigned char)iron_string_data_p(s)[i];
}
static inline int64_t Iron_string_byte_at_or(Iron_String self, int64_t i, int64_t dflt) {
    return iron_string_byte_at_or_p(&self, i, dflt);
}

/* Length in characters (code points): the count a string carries, or else
 * the one iron_string_codepoint_count takes once and keeps. */
static inline int64_t iron_string_len_p(const Iron_String *s) {
    if ((s->heap.flags & 0x01) && s->heap.codepoint_count != IRON_STRING_COUNT_UNKNOWN)
        return (int64_t)s->heap.codepoint_count;
    return (int64_t)iron_string_codepoint_count(s);
}
static inline int64_t Iron_string_len(Iron_String self) {
    return iron_string_len_p(&self);
}
void                  Iron_string_release(Iron_String self);

/* Compiler intrinsics: bit operations, wide and overflow arithmetic, bit
 * casts, branch hints, views and StringBuilder (inline helpers). */
#include "runtime/iron_intrinsics.h"

/* Native runtime list declarations above are shared with libiron_runtime.
 * Monomorphic list helpers synthesized below this header live in the
 * archive member that owns their element-specific copy/drop glue. */
#ifdef IRON_BUILDING_ARCHIVE
#undef IRON_ARCHIVE_LOCAL
#define IRON_ARCHIVE_LOCAL static __attribute__((unused))
#endif

#endif /* IRON_RUNTIME_H */
