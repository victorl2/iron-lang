#ifndef IRON_ALLOC_COUNT_H
#define IRON_ALLOC_COUNT_H

/* iron_alloc_count.h: the allocation counters of `iron test --allocations`
 * (#3270, docs/dev/allocation-counts.md).
 *
 * Compiled in only under IRON_COUNT_ALLOCATIONS; any other build sees the
 * empty macros at the end. A test program built with it knows at each
 * allocation
 *
 *   where   the line of the program that runs. Generated code stores it
 *           before each instruction (IRON_ALLOC_AT), and a function gives
 *           back its caller's when it returns (IRON_ALLOC_FUNCTION). Code
 *           of the standard library stores none, so what it allocates is
 *           charged to the line that called it, and so is what a helper the
 *           compiler generates (a copy, a drop) allocates.
 *   who     the calls below replace malloc and its family in the runtime,
 *           the C part of the standard library and generated code. The
 *           outermost one counts, with the size its caller asked for;
 *           what it calls in turn is part of it.
 *   whose   the kind: the program's heap, an arena, the runtime itself. An
 *           allocation that reaches the C library's malloc through none of
 *           these calls comes from foreign code; it is seen where the
 *           program's own malloc can take the place of the C library's.
 *
 * This header stands alone: util/stb_ds_impl.c includes it without the
 * runtime header. */

#ifdef IRON_COUNT_ALLOCATIONS

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    IRON_ALLOC_HEAP,      /* the program and the library */
    IRON_ALLOC_ARENA,     /* a block an arena takes from the heap */
    IRON_ALLOC_RUNTIME,   /* the runtime's own tables, threads and queues */
    IRON_ALLOC_FOREIGN    /* C code outside the runtime */
} IronAllocKind;

typedef struct { const char *file; int line; } IronAllocPlace;
#ifdef IRON_TASKS_VIRTUAL
/* Whose regions are open, and where a task is, belong to the task. */
#include "runtime/iron_task_locals.h"
#define iron_alloc_place (*(IronAllocPlace *)(void *)iron_tl()->alloc_count.bytes)
#else
extern _Thread_local IronAllocPlace iron_alloc_place;
#endif

static inline void iron_alloc_place_restore(const IronAllocPlace *saved) { iron_alloc_place = *saved; }

/* Generated code: the line of the next instruction, and the start of a
 * function. */
#define IRON_ALLOC_AT(...) ((void)(iron_alloc_place = (IronAllocPlace){ __VA_ARGS__ }))
#define IRON_ALLOC_FUNCTION \
    __attribute__((cleanup(iron_alloc_place_restore), unused)) \
    const IronAllocPlace iron_alloc_caller_place = iron_alloc_place

/* Everything between the two is one request, `bytes` large, for `op` (the
 * name of the C function that asks, or a word). */
void iron_alloc_enter(IronAllocKind kind, size_t bytes, bool grows, const char *op);
void iron_alloc_leave(void);
/* `bytes` handed out by an arena. */
void iron_alloc_from_arena(size_t bytes);

/* The calls that replace the C library's: `file` and `op` are where they
 * are written. */
void *iron_alloc_malloc(size_t size, const char *file, const char *op);
void *iron_alloc_calloc(size_t count, size_t size, const char *file, const char *op);
void *iron_alloc_realloc(void *old, size_t size, const char *file, const char *op);
void *iron_alloc_mem(size_t size, const char *file, const char *op);
void *iron_alloc_mem_calloc(size_t count, size_t size, const char *file, const char *op);
void *iron_alloc_mem_realloc(void *old, size_t size, const char *file, const char *op);

/* A region of a test (testing.iron), called by stdlib/iron_testing.c. */
void iron_alloc_region_begin(const char *name);
void iron_alloc_region_end(const char *name);

/* Generated code allocates through iron_mem_* alone and includes no header
 * of the platform. */
#ifndef IRON_ALLOC_COUNT_GENERATED
/* The headers that declare them come first. */
#include <stdlib.h>
#if defined(__linux__) || defined(_WIN32)
#include <malloc.h>
#endif
#define malloc(n)      iron_alloc_malloc((n), __FILE__, __func__)
#define calloc(c, n)   iron_alloc_calloc((c), (n), __FILE__, __func__)
#define realloc(p, n)  iron_alloc_realloc((p), (n), __FILE__, __func__)
#endif
#define iron_mem_alloc(n)      iron_alloc_mem((n), __FILE__, __func__)
#define iron_mem_calloc(c, n)  iron_alloc_mem_calloc((c), (n), __FILE__, __func__)
#define iron_mem_realloc(p, n) iron_alloc_mem_realloc((p), (n), __FILE__, __func__)
/* (Cells are blocks of the C library here, and counted as such.) */
#define iron_small_alloc(n)     iron_mem_alloc(n)
#define iron_small_free(p, n)   ((void)(n), iron_mem_free(p))

#else

#define iron_alloc_enter(kind, bytes, grows, op) ((void)0)
#define iron_alloc_leave()                       ((void)0)
#define iron_alloc_from_arena(bytes)             ((void)0)

#endif
#endif /* IRON_ALLOC_COUNT_H */
