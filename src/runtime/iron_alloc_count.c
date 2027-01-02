/* iron_alloc_count.c: the counters behind `iron test --allocations`. See
 * iron_alloc_count.h; compiled into a test program only by that option. */

#include "runtime/iron_runtime.h"

#ifdef IRON_COUNT_ALLOCATIONS

/* This file is what the replaced calls run: it uses the real ones. */
#undef malloc
#undef calloc
#undef realloc
#undef iron_mem_alloc
#undef iron_mem_calloc
#undef iron_mem_realloc

#include "runtime/iron_spin.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The program's own malloc takes the place of the C library's, which it
 * calls: so an allocation by a linked library or by the C library itself is
 * seen too. Known to work with glibc; a sanitizer has a malloc of its own. */
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#define IRON_ALLOC_SANITIZED 1
#endif
#endif
#if defined(__linux__) && defined(__GLIBC__) && !defined(IRON_ALLOC_SANITIZED)
#define IRON_ALLOC_SEES_FOREIGN 1
#endif

#ifndef IRON_TASKS_VIRTUAL
_Thread_local IronAllocPlace iron_alloc_place;
#endif

/* Nothing here allocates: the tables have a fixed size, and what does not
 * fit is counted as such. */
enum { MAX_REGIONS = 32, MAX_OPEN = 16, NAME_BYTES = 96, TABLE = 8192, KINDS = 4 };

typedef struct { uint64_t count, grown, bytes; } Sum;

typedef struct {
    char     name[NAME_BYTES];
    uint64_t passes;
    int      open;                        /* threads that are inside */
    int      counting;                    /* of these, past the warm-up */
    Sum      own[KINDS], others[KINDS];
    Sum      arena;                       /* what arenas handed out */
    uint64_t unlisted;                    /* allocations the table had no room for */
} Region;

typedef struct {
    const char *file, *op;                /* literals of the program */
    int         line, region;
    uint8_t     kind;
    bool        others, used;
    Sum         sum;
} Line;

static iron_spin_t s_lock = IRON_SPIN_INIT;
static Region      s_regions[MAX_REGIONS];
static int         s_nregions;
static Line        s_lines[TABLE];
static int         s_nlines;
static uint64_t    s_warmup = 1;
static const char *s_report;              /* the file the runner reads */
static _Atomic int s_counting;            /* regions past their warm-up */

#ifdef IRON_TASKS_VIRTUAL
typedef struct {
    IronAllocPlace place;                 /* first: iron_alloc_place */
    int  depth, nopen, open[MAX_OPEN];
    bool counts[MAX_OPEN];
} TaskCounts;
_Static_assert(sizeof(TaskCounts) <= sizeof(IronTlAllocCount), "IronTlAllocCount is too small");
#define TASK_COUNTS ((TaskCounts *)(void *)iron_tl()->alloc_count.bytes)
#define t_depth  (TASK_COUNTS->depth)
#define t_open   (TASK_COUNTS->open)
#define t_counts (TASK_COUNTS->counts)
#define t_nopen  (TASK_COUNTS->nopen)
#else
static _Thread_local int  t_depth;
static _Thread_local int  t_open[MAX_OPEN];
static _Thread_local bool t_counts[MAX_OPEN];
static _Thread_local int  t_nopen;
#endif

static void add(Sum *s, size_t bytes, bool grows) {
    s->count++;
    s->grown += grows;
    s->bytes += bytes;
}

static void add_line(int region, IronAllocKind kind, bool others, size_t bytes, bool grows, const char *op) {
    const char *file = iron_alloc_place.file;
    int line = file ? iron_alloc_place.line : 0;
    uint64_t h = ((uint64_t)(uintptr_t)file * 31 + (uint64_t)(uintptr_t)op) * UINT64_C(0x9E3779B97F4A7C15);
    h = (h ^ (uint64_t)line * 1000003 ^ (uint64_t)region << 40 ^ (uint64_t)kind << 50 ^ (uint64_t)others << 55) *
        UINT64_C(0xD6E8FEB86659FD93);
    for (size_t i = (size_t)(h >> 40) % TABLE;; i = (i + 1) % TABLE) {
        Line *l = &s_lines[i];
        if (!l->used) {
            if (s_nlines == TABLE - 1) { s_regions[region].unlisted++; return; }
            s_nlines++;
            *l = (Line){ .file = file, .op = op, .line = line, .region = region,
                         .kind = (uint8_t)kind, .others = others, .used = true };
        } else if (l->file != file || l->op != op || l->line != line || l->region != region ||
                   l->kind != kind || l->others != others) {
            continue;
        }
        add(&l->sum, bytes, grows);
        return;
    }
}

static void record(IronAllocKind kind, size_t bytes, bool grows, const char *op) {
    if (atomic_load_explicit(&s_counting, memory_order_relaxed) == 0) return;
    iron_spin_lock(&s_lock);
    if (t_nopen > 0) {
        for (int i = 0; i < t_nopen; i++) {
            if (!t_counts[i]) continue;
            add(&s_regions[t_open[i]].own[kind], bytes, grows);
            add_line(t_open[i], kind, false, bytes, grows, op);
        }
    } else {
        for (int r = 0; r < s_nregions; r++) {
            if (!s_regions[r].counting) continue;
            add(&s_regions[r].others[kind], bytes, grows);
            add_line(r, kind, true, bytes, grows, op);
        }
    }
    iron_spin_unlock(&s_lock);
}

void iron_alloc_enter(IronAllocKind kind, size_t bytes, bool grows, const char *op) {
    if (t_depth++ == 0) record(kind, bytes, grows, op);
}

void iron_alloc_leave(void) { t_depth--; }

void iron_alloc_from_arena(size_t bytes) {
    if (atomic_load_explicit(&s_counting, memory_order_relaxed) == 0) return;
    iron_spin_lock(&s_lock);
    for (int i = 0; i < t_nopen; i++)
        if (t_counts[i]) add(&s_regions[t_open[i]].arena, bytes, false);
    iron_spin_unlock(&s_lock);
}

/* ── The replaced calls ──────────────────────────────────────────────── */

static bool starts(const char *s, const char *with) { return strncmp(s, with, strlen(with)) == 0; }

static IronAllocKind kind_of(const char *path, const char *op) {
    const char *file = path;
    for (const char *c = path; *c; c++)
        if (*c == '/' || *c == '\\') file = c + 1;
    if (strcmp(file, "iron_arena_rt.c") == 0) return IRON_ALLOC_ARENA;
#ifdef IRON_TASKS_VIRTUAL
    if (starts(file, "iron_tasks_")) return IRON_ALLOC_RUNTIME;
#endif
    if (strcmp(file, "iron_heap_track.c") == 0)
        return starts(op, "iron_list_") ? IRON_ALLOC_HEAP : IRON_ALLOC_RUNTIME;   /* a list that grows */
    if (strcmp(file, "iron_threads.c") == 0)
        return starts(op, "Iron_mutex") || starts(op, "Iron_channel") || starts(op, "Iron_atomic")
                   ? IRON_ALLOC_HEAP : IRON_ALLOC_RUNTIME;
    if (strcmp(file, "iron_os.c") == 0 && (starts(op, "iron_thread") || starts(op, "fh_"))) return IRON_ALLOC_RUNTIME;
    if (strcmp(file, "iron_panic.c") == 0 || strcmp(file, "iron_leakcheck.c") == 0 ||
        strcmp(file, "iron_testing.c") == 0 || strcmp(file, "stb_ds.h") == 0)
        return IRON_ALLOC_RUNTIME;
    return IRON_ALLOC_HEAP;
}

#define COUNTED(bytes, grows, call) do {                                  \
        iron_alloc_enter(kind_of(file, op), (bytes), (grows), op);        \
        void *_p = (call);                                                \
        iron_alloc_leave();                                               \
        return _p;                                                        \
    } while (0)

void *iron_alloc_malloc(size_t n, const char *file, const char *op) { COUNTED(n, false, malloc(n)); }
void *iron_alloc_calloc(size_t c, size_t n, const char *file, const char *op) { COUNTED(c * n, false, calloc(c, n)); }
void *iron_alloc_realloc(void *p, size_t n, const char *file, const char *op) { COUNTED(n, p != NULL, realloc(p, n)); }
void *iron_alloc_mem(size_t n, const char *file, const char *op) { COUNTED(n, false, iron_mem_alloc(n)); }
void *iron_alloc_mem_calloc(size_t c, size_t n, const char *file, const char *op) { COUNTED(c * n, false, iron_mem_calloc(c, n)); }
void *iron_alloc_mem_realloc(void *p, size_t n, const char *file, const char *op) { COUNTED(n, p != NULL, iron_mem_realloc(p, n)); }

#ifdef IRON_ALLOC_SEES_FOREIGN
extern void *__libc_malloc(size_t);
extern void *__libc_calloc(size_t, size_t);
extern void *__libc_realloc(void *, size_t);
extern void *__libc_memalign(size_t, size_t);

#define FOREIGN(bytes, grows) do { if (t_depth == 0) record(IRON_ALLOC_FOREIGN, (bytes), (grows), "C code"); } while (0)

__attribute__((no_builtin)) void *malloc(size_t n) { FOREIGN(n, false); return __libc_malloc(n); }
__attribute__((no_builtin)) void *calloc(size_t c, size_t n) { FOREIGN(c * n, false); return __libc_calloc(c, n); }
__attribute__((no_builtin)) void *realloc(void *p, size_t n) { FOREIGN(n, p != NULL); return __libc_realloc(p, n); }
__attribute__((no_builtin)) void *memalign(size_t a, size_t n) { FOREIGN(n, false); return __libc_memalign(a, n); }
__attribute__((no_builtin)) void *aligned_alloc(size_t a, size_t n) { FOREIGN(n, false); return __libc_memalign(a, n); }
__attribute__((no_builtin)) int posix_memalign(void **out, size_t a, size_t n) {
    if (a < sizeof(void *) || (a & (a - 1))) return EINVAL;
    FOREIGN(n, false);
    void *p = __libc_memalign(a, n);
    if (!p) return ENOMEM;
    *out = p;
    return 0;
}
#endif

/* ── The report ──────────────────────────────────────────────────────── */

/* What asked, in the words of the program: `op` is the name of a C
 * function, whose type names are the compiler's. */
static const char *op_words(const char *op) {
    static const struct { const char *end, *words; } ends[] = {
        { "_clone", "copy" }, { "_copied", "copy" }, { "_copy", "copy" }, { "_to_list", "copy" },
        { "_push", "push" }, { "_push_grow", "push" }, { "_push_from", "push" }, { "_insert", "insert" }, { "_insert_from", "insert" },
        { "_rehash", "map or set grows" }, { "_with_capacity", "new list" }, { "_slice", "copy of a part" },
    };
    static const struct { const char *start, *words; } from[] = {
        { "iron_list_", "list" }, { "iron_closure_env", "closure" }, { "iron_fill", "fill" },
        { "Iron_channel", "channel" }, { "Iron_mutex", "mutex" }, { "Iron_atomic", "atomic" },
        { "rc_page", "page of shared values" }, { "handle_start", "task" }, { "iron_thread", "thread" },
        { "iron_sb_", "text" }, { "iron_str", "text" }, { "iron__str", "text" }, { "Iron_str", "text" }, { "iron_mem_", "value" },
        /* a function the compiler wrote, or one of the program's */
        { "Iron_List_", "list" }, { "Iron_", "value" }, { "iron__", "value" },
    };
    size_t n = strlen(op);
    for (size_t i = 0; i < sizeof(ends) / sizeof(ends[0]); i++) {
        size_t k = strlen(ends[i].end);
        if (n > k && strcmp(op + n - k, ends[i].end) == 0) return ends[i].words;
    }
    for (size_t i = 0; i < sizeof(from) / sizeof(from[0]); i++)
        if (starts(op, from[i].start)) return from[i].words;
    return op;                     /* a function of the library's C part */
}

static void print_sum(FILE *f, const Sum *s) {
    fprintf(f, "%llu allocation%s", (unsigned long long)s->count, s->count == 1 ? "" : "s");
    if (s->grown) fprintf(f, " (%llu to grow a block)", (unsigned long long)s->grown);
    fprintf(f, ", %llu bytes", (unsigned long long)s->bytes);
}

/* The text of a source line, without what stands around it. */
static void print_source(FILE *f, const char *file, int line) {
    char text[512], path[4096];
    if (!file || line < 1) return;
    /* The files of a package are named from its root. */
    const char *root = getenv("IRON_TEST_SOURCES");
    bool whole_path = file[0] == '/' || file[0] == '\\' || (file[0] && file[1] == ':');
    snprintf(path, sizeof(path), "%s%s%s", root && !whole_path ? root : "", root && !whole_path ? "/" : "", file);
    FILE *src = fopen(path, "r");
    if (!src) return;
    int at = 1;
    bool have = false;
    while (at <= line && fgets(text, sizeof(text), src)) {
        bool whole = strchr(text, '\n') != NULL;
        if (at == line) { have = true; break; }
        if (whole) at++;
    }
    fclose(src);
    if (!have) return;
    char *s = text;
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n > 0 && (unsigned char)s[n - 1] <= ' ') n--;
    if (n > 100) { n = 100; while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--; }
    if (n > 0) fprintf(f, "        | %.*s\n", (int)n, s);
}

static int line_order(const void *pa, const void *pb) {
    const Line *a = pa, *b = pb;
    if (a->used != b->used) return a->used ? -1 : 1;
    if (!a->used) return 0;
    if (a->region != b->region) return a->region < b->region ? -1 : 1;
    if (a->others != b->others) return a->others ? 1 : -1;
    if (a->kind != b->kind) return a->kind < b->kind ? -1 : 1;
    int c = strcmp(a->file ? a->file : "", b->file ? b->file : "");
    if (c) return c;
    if (a->line != b->line) return a->line < b->line ? -1 : 1;
    return strcmp(op_words(a->op), op_words(b->op));
}

/* The lines of one kind, and one entry for each line and thing that asked. */
static void print_lines(FILE *f, int region, IronAllocKind kind, bool others) {
    const char *file = NULL;
    int line = -1;
    for (int i = 0; i < s_nlines; i++) {
        Line l = s_lines[i];
        if (l.region != region || l.kind != kind || l.others != others) continue;
        while (i + 1 < s_nlines && line_order(&s_lines[i], &s_lines[i + 1]) == 0) {
            const Sum *more = &s_lines[++i].sum;
            l.sum.count += more->count;
            l.sum.grown += more->grown;
            l.sum.bytes += more->bytes;
        }
        if (line >= 0 && (l.line != line || strcmp(l.file ? l.file : "", file ? file : "") != 0))
            print_source(f, file, line);
        file = l.file;
        line = l.line;
        if (file) fprintf(f, "      %s:%d: ", file, line);
        else fprintf(f, "      outside the lines of the program: ");
        print_sum(f, &l.sum);
        fprintf(f, ": %s\n", op_words(l.op));
    }
    if (line >= 0) print_source(f, file, line);
}

static void print_kind(FILE *f, int region, IronAllocKind kind, const char *label) {
    const Sum *s = &s_regions[region].own[kind];
    fprintf(f, "    %-14s ", label);
    if (s->count == 0) { fprintf(f, "none\n"); return; }
    print_sum(f, s);
    fprintf(f, "\n");
    print_lines(f, region, kind, false);
}

static void write_report(void) {
    t_depth++;                     /* the report's own files are not the program's */
    atomic_store(&s_counting, 0);
    iron_spin_lock(&s_lock);
    qsort(s_lines, TABLE, sizeof(s_lines[0]), line_order);
    FILE *f = s_nregions > 0 ? fopen(s_report, "w") : NULL;
    for (int r = 0; f && r < s_nregions; r++) {
        const Region *g = &s_regions[r];
        if (g->passes <= s_warmup) {
            fprintf(f, "region \"%s\": not measured: %llu pass%s, and the first %llu %s warm-up\n", g->name,
                    (unsigned long long)g->passes, g->passes == 1 ? "" : "es",
                    (unsigned long long)s_warmup, s_warmup == 1 ? "is" : "are");
            continue;
        }
        uint64_t n = g->passes - s_warmup;
        fprintf(f, "region \"%s\": %llu pass%s after %llu of warm-up\n", g->name,
                (unsigned long long)n, n == 1 ? "" : "es", (unsigned long long)s_warmup);
        if (g->open) fprintf(f, "    the test ended inside the region: its last pass is not complete\n");
        print_kind(f, r, IRON_ALLOC_HEAP, "heap");
        fprintf(f, "    %-14s ", "arena");
        if (g->arena.count == 0 && g->own[IRON_ALLOC_ARENA].count == 0) {
            fprintf(f, "none\n");
        } else {
            fprintf(f, "%llu value%s, %llu bytes; from the heap: ", (unsigned long long)g->arena.count,
                    g->arena.count == 1 ? "" : "s", (unsigned long long)g->arena.bytes);
            if (g->own[IRON_ALLOC_ARENA].count == 0) fprintf(f, "none\n");
            else {
                print_sum(f, &g->own[IRON_ALLOC_ARENA]);
                fprintf(f, "\n");
                print_lines(f, r, IRON_ALLOC_ARENA, false);
            }
        }
        print_kind(f, r, IRON_ALLOC_RUNTIME, "runtime");
#ifdef IRON_ALLOC_SEES_FOREIGN
        print_kind(f, r, IRON_ALLOC_FOREIGN, "foreign calls");
#else
        fprintf(f, "    %-14s not observed on this platform\n", "foreign calls");
#endif
        Sum others = { 0, 0, 0 };
        for (int k = 0; k < KINDS; k++) {
            others.count += g->others[k].count;
            others.grown += g->others[k].grown;
            others.bytes += g->others[k].bytes;
        }
        fprintf(f, "    %-14s ", "other threads");
        if (others.count == 0) fprintf(f, "none\n");
        else {
            print_sum(f, &others);
            fprintf(f, " while the region was open\n");
            for (int k = 0; k < KINDS; k++) print_lines(f, r, (IronAllocKind)k, true);
        }
        if (g->unlisted)
            fprintf(f, "    %llu allocations are in the totals and not in the lines: too many different lines\n",
                    (unsigned long long)g->unlisted);
    }
    if (f) {
        fprintf(f, "not observed: memory that does not come from malloc (mmap, the stack, a GPU)"
#ifndef IRON_ALLOC_SEES_FOREIGN
                   ", and what C code outside the runtime allocates"
#endif
                   "\n");
        fclose(f);
    }
    iron_spin_unlock(&s_lock);
    t_depth--;
}

/* What the runner asks for (iron_testing.h), before main. */
__attribute__((constructor)) static void read_options(void) {
    const char *warmup = getenv("IRON_TEST_WARMUP");
    if (warmup && *warmup) s_warmup = strtoull(warmup, NULL, 10);
    s_report = getenv("IRON_TEST_ALLOCATIONS");
    if (s_report && *s_report) atexit(write_report);
}

/* ── Regions ─────────────────────────────────────────────────────────── */

/* The region of that name, made at its first pass. (locked) */
static int region_named(const char *name) {
    char key[NAME_BYTES];
    snprintf(key, sizeof(key), "%s", name);
    for (int r = 0; r < s_nregions; r++)
        if (strcmp(s_regions[r].name, key) == 0) return r;
    if (s_nregions == MAX_REGIONS) return -1;
    memcpy(s_regions[s_nregions].name, key, sizeof(key));
    return s_nregions++;
}

void iron_alloc_region_begin(const char *name) {
    if (t_nopen == MAX_OPEN) iron_panic_test_input("more than 16 regions of a test lie inside each other");
    iron_spin_lock(&s_lock);
    int r = region_named(name);
    bool counts = false;
    if (r >= 0) {
        Region *g = &s_regions[r];
        counts = ++g->passes > s_warmup;
        g->open++;
        if (counts && g->counting++ == 0) atomic_fetch_add(&s_counting, 1);
        t_open[t_nopen] = r;
        t_counts[t_nopen++] = counts;
    }
    iron_spin_unlock(&s_lock);
    if (r < 0) iron_panic_test_input("a test marks more than 32 different regions");
}

void iron_alloc_region_end(const char *name) {
    if (t_nopen == 0 || strncmp(s_regions[t_open[t_nopen - 1]].name, name, NAME_BYTES - 1) != 0) {
        char what[NAME_BYTES + 96];
        snprintf(what, sizeof(what), "Region.end(\"%.*s\") does not end the region begun last on this thread",
                 NAME_BYTES - 1, name);
        iron_panic_test_input(what);
    }
    iron_spin_lock(&s_lock);
    Region *g = &s_regions[t_open[--t_nopen]];
    g->open--;
    if (t_counts[t_nopen] && --g->counting == 0) atomic_fetch_sub(&s_counting, 1);
    iron_spin_unlock(&s_lock);
}

#endif /* IRON_COUNT_ALLOCATIONS */
