/* test_runtime_cells.c: the allocator of small cells (iron_cells_impl.h,
 * #3375). A cell is nobody else's while it is out, whichever thread frees
 * it, and memory that is freed is used again. Run a second time with
 * IRON_CELLS=off, where every cell is a block of the C library. */
#include "unity.h"
#include "runtime/iron_runtime.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

void setUp(void) {}
void tearDown(void) {}

/* A cell says in its first and last bytes where it is and how large. */
static unsigned char mark(const void *cell, size_t size) {
    uintptr_t at = (uintptr_t)cell;
    return (unsigned char)((at >> 4) ^ (at >> 12) ^ (at >> 20) ^ size ^ 0x5a);
}
static void *make(size_t size) {
    unsigned char *cell = iron_small_alloc(size);
    if (!cell) abort();
    memset(cell, mark(cell, size), size);
    return cell;
}
static bool intact(const void *cell, size_t size) {
    const unsigned char *b = cell, m = mark(cell, size);
    for (size_t i = 0; i < size; i++)
        if (b[i] != m) return false;
    return true;
}
static bool end(void *cell, size_t size) {
    bool ok = intact(cell, size);
    iron_small_free(cell, size);
    return ok;
}

static uint32_t next_random(uint32_t *x) {
    *x ^= *x << 13; *x ^= *x >> 17; *x ^= *x << 5;
    return *x;
}

static long resident_kb(void) {
#ifdef __linux__
    long pages = -1, skip;
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) return -1;
    if (fscanf(f, "%ld %ld", &skip, &pages) != 2) pages = -1;
    fclose(f);
    return pages < 0 ? -1 : pages * (sysconf(_SC_PAGESIZE) / 1024);
#else
    return -1;
#endif
}
static void assert_grew_less(long before, long kb) {
    /* (AddressSanitizer keeps what is freed for a while, 256 MiB of it.) */
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
    (void)before; (void)kb;
    return;
#endif
#endif
    long after = resident_kb();
    if (before < 0 || after < 0) return;
    char text[96];
    snprintf(text, sizeof text, "resident memory went from %ld to %ld KiB", before, after);
    TEST_ASSERT_TRUE_MESSAGE(after - before < kb, text);
}

/* Every size, past the largest the allocator has a page for, and the page
 * of each used up several times. */
void test_every_size(void) {
    enum { N = 9000 };
    static void *cells[N];
    for (size_t size = 1; size <= 300; size += size < 40 ? 1 : 13) {
        for (int i = 0; i < N; i++) {
            cells[i] = make(size);
            TEST_ASSERT_EQUAL_UINT64(0, (uintptr_t)cells[i] & (size > 8 ? 15 : 7));
        }
        for (int i = 0; i < N; i += 2) TEST_ASSERT_TRUE(end(cells[i], size));
        for (int i = 0; i < N; i += 2) cells[i] = make(size);
        for (int i = N - 1; i >= 0; i--) TEST_ASSERT_TRUE(end(cells[i], size));
    }
    iron_small_free(NULL, 16);
}

/* What one size gave back serves another. */
void test_memory_is_used_again(void) {
    enum { N = 200000 };
    void **cells = malloc(N * sizeof *cells);
    long before = -1;
    for (int round = 0; round < 24; round++) {
        size_t size = (size_t)(1 + round % 6) * 16;
        for (int i = 0; i < N; i++) cells[i] = make(size);
        for (int i = 0; i < N; i++)
            if (!end(cells[i], size)) TEST_FAIL_MESSAGE("a cell was written by another");
        if (round == 7) before = resident_kb();
    }
    free(cells);
    assert_grew_less(before, 16 * 1024);
}

/* One thread makes, another frees. */
enum { HAND = 50000 };
typedef struct { void *cells[HAND]; bool ok; } Hand;
static void *hand_make(void *arg) {
    Hand *h = arg;
    for (int i = 0; i < HAND; i++) h->cells[i] = make(48);
    return NULL;
}
static void *hand_end(void *arg) {
    Hand *h = arg;
    for (int i = 0; i < HAND; i++)
        if (!end(h->cells[i], 48)) h->ok = false;
    return NULL;
}
void test_threads_that_end(void) {
    Hand *h = malloc(sizeof *h);
    h->ok = true;
    long before = -1;
    for (int round = 0; round < 120; round++) {
        iron_thread_t t;
        TEST_ASSERT_EQUAL_INT(0, IRON_THREAD_CREATE(t, hand_make, h));
        IRON_THREAD_JOIN(t);
        if (round % 2) {
            hand_end(h);
        } else {
            TEST_ASSERT_EQUAL_INT(0, IRON_THREAD_CREATE(t, hand_end, h));
            IRON_THREAD_JOIN(t);
        }
        if (round == 20) before = resident_kb();
    }
    TEST_ASSERT_TRUE(h->ok);
    free(h);
    assert_grew_less(before, 16 * 1024);
}

/* A maker that goes on while others free what it made. */
enum { SLOTS = 4096, THREADS = 8, STEPS = 300000 };
typedef struct { size_t size; } Head;
static _Atomic(void *) s_slots[SLOTS];
static _Atomic int     s_bad;
static void *exchange(void *arg) {
    uint32_t x = (uint32_t)(uintptr_t)arg * 2654435761u | 1u;
    for (int i = 0; i < STEPS; i++) {
        uint32_t r = next_random(&x);
        size_t size = 16 + r % 300;
        Head *cell = make(size);
        cell->size = size;
        Head *old = atomic_exchange(&s_slots[(r >> 12) % SLOTS], (void *)cell);
        if (!old) continue;
        size_t was = old->size;
        memset(old, mark(old, was), sizeof *old);
        if (!end(old, was)) atomic_fetch_add(&s_bad, 1);
    }
    return NULL;
}
void test_cells_exchanged_between_threads(void) {
    iron_thread_t t[THREADS];
    long before = -1;
    for (int round = 0; round < 4; round++) {
        for (int i = 0; i < THREADS; i++)
            TEST_ASSERT_EQUAL_INT(0, IRON_THREAD_CREATE(t[i], exchange, (void *)(uintptr_t)(round * THREADS + i + 1)));
        for (int i = 0; i < THREADS; i++) IRON_THREAD_JOIN(t[i]);
        if (round == 0) before = resident_kb();
    }
    for (int i = 0; i < SLOTS; i++) {
        Head *old = atomic_exchange(&s_slots[i], NULL);
        if (!old) continue;
        size_t was = old->size;
        memset(old, mark(old, was), sizeof *old);
        if (!end(old, was)) atomic_fetch_add(&s_bad, 1);
    }
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&s_bad));
    assert_grew_less(before, 32 * 1024);
}

/* While a call reads a view, what it starts in may not be freed, and what
 * lies beside it may: a cell has no header that says how large it is. */
#define BESIDE 200
#define VIEWED 120
#ifndef _WIN32
static void *s_beside[BESIDE];
static void free_the_viewed(void) { iron_small_free(s_beside[VIEWED], 48); }
static void free_the_others(void) {
    for (int i = 0; i < BESIDE; i++)
        if (i != VIEWED) iron_small_free(s_beside[i], 48);
}
/* The signal that ended a process that ran `f`, 0 when it came to its end. */
static int signal_of(void (*f)(void)) {
    fflush(NULL);
    pid_t child = fork();
    if (child == 0) {
        if (!freopen("/dev/null", "w", stderr)) _exit(3);
        f();
        _exit(0);
    }
    int status = -1;
    if (child < 0 || waitpid(child, &status, 0) != child) return -1;
    return WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status) ? -1 : 0;
}
#endif
void test_a_cell_under_a_view(void) {
#ifdef _WIN32
    TEST_IGNORE_MESSAGE("asks for fork()");
#else
    static const unsigned char fills[] = { 0x00, 0x5b, 0xff };
    for (size_t k = 0; k < sizeof fills; k++) {
        for (int i = 0; i < BESIDE; i++) {
            s_beside[i] = iron_small_alloc(48);
            TEST_ASSERT_NOT_NULL(s_beside[i]);
            memset(s_beside[i], fills[k], 48);
        }
        for (int at = 0; at < 48; at += 16) {
            int64_t slot = 0;
            iron_view_pin(&slot, (char *)s_beside[VIEWED] + at, 2, 8);
            TEST_ASSERT_EQUAL_INT(SIGABRT, signal_of(free_the_viewed));
            TEST_ASSERT_EQUAL_INT(0, signal_of(free_the_others));
            iron_view_unpin(&slot);
            TEST_ASSERT_EQUAL_INT(0, signal_of(free_the_viewed));
        }
        for (int i = 0; i < BESIDE; i++) iron_small_free(s_beside[i], 48);
    }
#endif
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_a_cell_under_a_view);
    RUN_TEST(test_every_size);
    RUN_TEST(test_memory_is_used_again);
    RUN_TEST(test_threads_that_end);
    RUN_TEST(test_cells_exchanged_between_threads);
    return UNITY_END();
}
