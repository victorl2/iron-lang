/* borrow_cache.c — keys, table and storage of the borrow checker's result
 * cache (#959). See borrow_cache.h for what a key covers and why. */
#include "analyzer/borrow_turn_run.h"
#include "analyzer/borrow_cache.h"
#include "analyzer/borrow_loans.h"
#include "analyzer/channel_methods.h"
#include "hir/stdlib_origin.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/borrow_operands.h"
#include "analyzer/borrow_origins.h"
#include "analyzer/method_index.h"
#include "analyzer/scope.h"
#include "analyzer/thread_safety.h"
#include "analyzer/types.h"
#include "cli/version.h"
#include "util/os.h"
#include "util/pthread_compat.h"
#include "vendor/stb_ds.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <unistd.h>
#endif
#include "util/io_record.h"   /* last: what is read here is recorded */

/* ── Hashing ─────────────────────────────────────────────────────────────── */

static inline uint64_t mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    return h;
}

static uint64_t mix_str(uint64_t h, const char *s) {
    uint64_t f = 0xcbf29ce484222325ull;
    if (!s) return mix(h, 0x6e756c6c);
    for (; *s; s++) f = (f ^ (unsigned char)*s) * 0x100000001b3ull;
    return mix(h, f);
}

static uint64_t hash_bytes(const unsigned char *p, size_t n) {
    uint64_t f = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) f = (f ^ p[i]) * 0x100000001b3ull;
    return f;
}

static _Thread_local uint32_t g_rules_version;

uint32_t iron_borrow_cache_rules_version(void) {
    return g_rules_version ? g_rules_version : IRON_BORROW_RULES_VERSION;
}

void iron_borrow_cache_set_rules_version(uint32_t version) { g_rules_version = version; }

/* ── The table ───────────────────────────────────────────────────────────── */

typedef struct {
    int      code;
    uint32_t span[4];      /* line (relative to the function's), col, end line, end col */
    uint32_t related[4];   /* the same; all 0 when there is none */
    bool     has_related;
    bool     always;        /* an error on every build (Iron_BorrowViolation.always) */
    char    *message, *label, *related_label, *hint;   /* malloc'd or NULL */
    /* The loan path: the role of each step (an index into STEP_ROLES), its
     * span relative to the function as above, and its label. */
    int      step_count;
    uint32_t step_role[IRON_BORROW_MAX_NOTED];
    uint32_t step_span[IRON_BORROW_MAX_NOTED][4];
    char    *step_label[IRON_BORROW_MAX_NOTED];
} StoredViolation;

static const char *const STEP_ROLES[] = { "creation", "origin", "end", "use", "related" };
#define STEP_ROLE_COUNT 5

typedef struct {
    uint64_t         layout;
    uint32_t         generation;   /* the last run that used it */
    int              count;
    StoredViolation *violations;   /* malloc'd; NULL when count == 0 */
    uint64_t         summary;      /* a hash of the function's summary text */
} Entry;

typedef struct { uint64_t key; Entry value; } EntrySlot;

typedef struct {
    EntrySlot *entries;     /* stb_ds hash map */
    uint32_t   generation;
    bool       dirty;
} Table;

/* A table larger than this drops what the current run did not use. */
#define TABLE_MAX_ENTRIES 131072
#define TABLE_MAGIC       0x43425249u   /* "IRBC" */
#define TABLE_FORMAT      3u
#define TABLE_FILE        "table-v1.bin"

static void entry_free(Entry *e) {
    for (int i = 0; i < e->count; i++) {
        free(e->violations[i].message);
        free(e->violations[i].label);
        free(e->violations[i].related_label);
        free(e->violations[i].hint);
        for (int k = 0; k < e->violations[i].step_count; k++) free(e->violations[i].step_label[k]);
    }
    free(e->violations);
    memset(e, 0, sizeof(*e));
}

static void table_clear(Table *t) {
    for (ptrdiff_t i = 0; i < hmlen(t->entries); i++) entry_free(&t->entries[i].value);
    hmfree(t->entries);
    t->entries = NULL;
}

static void table_evict(Table *t) {
    if (hmlen(t->entries) <= TABLE_MAX_ENTRIES) return;
    for (ptrdiff_t i = hmlen(t->entries) - 1; i >= 0; i--) {
        if (t->entries[i].value.generation == t->generation) continue;
        uint64_t key = t->entries[i].key;
        entry_free(&t->entries[i].value);
        (void)hmdel(t->entries, key);
    }
}

static char *dup_or_null(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *d = (char *)malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

/* ── Reading and writing the table file ──────────────────────────────────── */

typedef struct { const unsigned char *p; size_t n, at; bool bad; } Reader;

static uint32_t rd_u32(Reader *r) {
    if (r->bad || r->n - r->at < 4) { r->bad = true; return 0; }
    uint32_t v;
    memcpy(&v, r->p + r->at, 4);
    r->at += 4;
    return v;
}

static uint64_t rd_u64(Reader *r) {
    if (r->bad || r->n - r->at < 8) { r->bad = true; return 0; }
    uint64_t v;
    memcpy(&v, r->p + r->at, 8);
    r->at += 8;
    return v;
}

/* A string: its length, then its bytes; UINT32_MAX for NULL. */
static char *rd_str(Reader *r) {
    uint32_t len = rd_u32(r);
    if (r->bad || len == UINT32_MAX) return NULL;
    if (r->n - r->at < len) { r->bad = true; return NULL; }
    char *s = (char *)malloc((size_t)len + 1);
    if (!s) { r->bad = true; return NULL; }
    memcpy(s, r->p + r->at, len);
    s[len] = '\0';
    r->at += len;
    return s;
}

static void table_parse(Table *t, const unsigned char *data, size_t n) {
    if (n < 28) return;
    uint64_t sum;
    memcpy(&sum, data + n - 8, 8);
    if (sum != hash_bytes(data, n - 8)) return;
    Reader r = { data, n - 8, 0, false };
    if (rd_u32(&r) != TABLE_MAGIC || rd_u32(&r) != TABLE_FORMAT ||
        rd_u32(&r) != iron_borrow_cache_rules_version())
        return;
    t->generation = rd_u32(&r);
    uint32_t count = rd_u32(&r);
    for (uint32_t i = 0; i < count && !r.bad; i++) {
        uint64_t key = rd_u64(&r);
        Entry e;
        memset(&e, 0, sizeof(e));
        e.layout = rd_u64(&r);
        e.generation = rd_u32(&r);
        uint32_t nv = rd_u32(&r);
        e.summary = rd_u64(&r);
        if (r.bad || nv > 4096) { r.bad = true; entry_free(&e); break; }
        if (nv > 0) {
            e.violations = (StoredViolation *)calloc(nv, sizeof(StoredViolation));
            if (!e.violations) { r.bad = true; entry_free(&e); break; }
        }
        for (uint32_t k = 0; k < nv && !r.bad; k++) {
            StoredViolation *v = &e.violations[k];
            e.count = (int)k + 1;
            v->code = (int)rd_u32(&r);
            for (int j = 0; j < 4; j++) v->span[j] = rd_u32(&r);
            v->has_related = rd_u32(&r) != 0;
            v->always = rd_u32(&r) != 0;
            for (int j = 0; j < 4; j++) v->related[j] = rd_u32(&r);
            v->message = rd_str(&r);
            v->label = rd_str(&r);
            v->related_label = rd_str(&r);
            v->hint = rd_str(&r);
            uint32_t ns = rd_u32(&r);
            if (ns > IRON_BORROW_MAX_NOTED) { r.bad = true; break; }
            for (uint32_t k = 0; k < ns && !r.bad; k++) {
                v->step_count = (int)k + 1;
                v->step_role[k] = rd_u32(&r);
                if (v->step_role[k] >= STEP_ROLE_COUNT) r.bad = true;
                for (int j = 0; j < 4; j++) v->step_span[k][j] = rd_u32(&r);
                v->step_label[k] = rd_str(&r);
            }
        }
        if (r.bad) { entry_free(&e); break; }
        hmput(t->entries, key, e);
    }
    /* Damaged past the checksum cannot happen by accident; keep nothing. */
    if (r.bad) table_clear(t);
}

static void table_load(Table *t, const char *dir) {
    char path[4096];
    if (snprintf(path, sizeof(path), "%s/%s", dir, TABLE_FILE) >= (int)sizeof(path)) return;
    /* The table has keys of its own: what it holds is what the analysis
     * would find again, so a result kept for the whole command does not
     * depend on it (util/io_record.h). */
    FILE *f = (fopen)(path, "rb");
    if (!f) return;
    unsigned char *data = NULL;
    long size = -1;
    if (fseek(f, 0, SEEK_END) == 0) size = ftell(f);
    if (size > 0 && size < (64L << 20) && fseek(f, 0, SEEK_SET) == 0) {
        data = (unsigned char *)malloc((size_t)size);
        if (data && fread(data, 1, (size_t)size, f) != (size_t)size) {
            free(data);
            data = NULL;
        }
    }
    fclose(f);
    if (data) table_parse(t, data, (size_t)size);
    free(data);
}

typedef struct { unsigned char *p; size_t n, cap; bool bad; } Writer;

static void wr_bytes(Writer *w, const void *src, size_t n) {
    if (w->bad) return;
    if (w->n + n > w->cap) {
        size_t cap = w->cap ? w->cap * 2 : 4096;
        while (cap < w->n + n) cap *= 2;
        unsigned char *p = (unsigned char *)realloc(w->p, cap);
        if (!p) { w->bad = true; return; }
        w->p = p;
        w->cap = cap;
    }
    memcpy(w->p + w->n, src, n);
    w->n += n;
}

static void wr_u32(Writer *w, uint32_t v) { wr_bytes(w, &v, 4); }
static void wr_u64(Writer *w, uint64_t v) { wr_bytes(w, &v, 8); }

static void wr_str(Writer *w, const char *s) {
    if (!s) { wr_u32(w, UINT32_MAX); return; }
    size_t n = strlen(s);
    wr_u32(w, (uint32_t)n);
    wr_bytes(w, s, n);
}

/* Every directory of `dir`, like `mkdir -p`. */
static void make_dirs(const char *dir) {
    char path[4096];
    size_t n = strlen(dir);
    if (n == 0 || n >= sizeof(path)) return;
    memcpy(path, dir, n + 1);
    for (size_t i = 1; i <= n; i++) {
        if (path[i] != '/' && path[i] != '\\' && path[i] != '\0') continue;
        char keep = path[i];
        path[i] = '\0';
        (void)mkdir(path, 0755);
        path[i] = keep;
    }
}

/* Builds and checks of one package may run at the same time: the table is
 * written whole to a file of its own and renamed over the old one, so a
 * reader sees one complete table or the other. Two writers lose nothing
 * but each other's new entries. */
static void table_save(Table *t, const char *dir) {
    Writer w = { NULL, 0, 0, false };
    wr_u32(&w, TABLE_MAGIC);
    wr_u32(&w, TABLE_FORMAT);
    wr_u32(&w, iron_borrow_cache_rules_version());
    wr_u32(&w, t->generation);
    wr_u32(&w, (uint32_t)hmlen(t->entries));
    for (ptrdiff_t i = 0; i < hmlen(t->entries); i++) {
        const Entry *e = &t->entries[i].value;
        wr_u64(&w, t->entries[i].key);
        wr_u64(&w, e->layout);
        wr_u32(&w, e->generation);
        wr_u32(&w, (uint32_t)e->count);
        wr_u64(&w, e->summary);
        for (int k = 0; k < e->count; k++) {
            const StoredViolation *v = &e->violations[k];
            wr_u32(&w, (uint32_t)v->code);
            for (int j = 0; j < 4; j++) wr_u32(&w, v->span[j]);
            wr_u32(&w, v->has_related ? 1u : 0u);
            wr_u32(&w, v->always ? 1u : 0u);
            for (int j = 0; j < 4; j++) wr_u32(&w, v->related[j]);
            wr_str(&w, v->message);
            wr_str(&w, v->label);
            wr_str(&w, v->related_label);
            wr_str(&w, v->hint);
            wr_u32(&w, (uint32_t)v->step_count);
            for (int k = 0; k < v->step_count; k++) {
                wr_u32(&w, v->step_role[k]);
                for (int j = 0; j < 4; j++) wr_u32(&w, v->step_span[k][j]);
                wr_str(&w, v->step_label[k]);
            }
        }
    }
    if (!w.bad) wr_u64(&w, hash_bytes(w.p, w.n));
    if (w.bad) { free(w.p); return; }

    char final_path[4096], tmp[4096];
    if (snprintf(final_path, sizeof(final_path), "%s/%s", dir, TABLE_FILE) >=
            (int)sizeof(final_path) ||
        snprintf(tmp, sizeof(tmp), "%s/%s.XXXXXX", dir, TABLE_FILE) >=
            (int)sizeof(tmp)) {
        free(w.p);
        return;
    }
    make_dirs(dir);
    int fd = mkstemp(tmp);
    if (fd >= 0) {
        FILE *f = fdopen(fd, "wb");
        bool ok = false;
        if (f) {
            ok = fwrite(w.p, 1, w.n, f) == w.n;
            if (fclose(f) != 0) ok = false;
        } else {
            close(fd);
        }
        if (ok) {
#ifdef _WIN32
            ok = MoveFileExA(tmp, final_path, MOVEFILE_REPLACE_EXISTING) != 0;
#else
            ok = rename(tmp, final_path) == 0;
#endif
        }
        if (!ok) (void)remove(tmp);
    }
    free(w.p);
}

/* ── Configuration ───────────────────────────────────────────────────────── */

static _Thread_local char *g_dir;
static _Thread_local bool  g_disabled;
static _Thread_local int   g_min_funcs = -1;

void iron_borrow_cache_config_reset(void) {
    free(g_dir);
    g_dir = NULL;
    g_disabled = false;
    g_min_funcs = -1;
}

void iron_borrow_cache_config_set_min_funcs(int n) { g_min_funcs = n < 0 ? -1 : n; }

int iron_borrow_cache_min_funcs(void) {
    if (g_min_funcs >= 0) return g_min_funcs;
    const char *env = getenv("IRON_BORROW_CACHE_MIN_FUNCS");
    if (env && env[0]) {
        char *end = NULL;
        long n = strtol(env, &end, 10);
        if (end && *end == '\0' && n >= 0 && n <= 1000000) return (int)n;
    }
    return IRON_BORROW_CACHE_MIN_FUNCS;
}

void iron_borrow_cache_config_set_dir(const char *dir) {
    free(g_dir);
    g_dir = (dir && dir[0]) ? dup_or_null(dir) : NULL;
}

void iron_borrow_cache_config_disable(void) { g_disabled = true; }

const char *iron_borrow_cache_config_dir(void) { return g_disabled ? NULL : g_dir; }

void iron_borrow_cache_make_dir(const char *dir) { make_dirs(dir); }

/* ── The language server's table ─────────────────────────────────────────── */

static Table           g_memory;
static pthread_mutex_t g_memory_lock;
static pthread_once_t  g_memory_once = PTHREAD_ONCE_INIT;

static void memory_init(void) { pthread_mutex_init(&g_memory_lock, NULL); }

void iron_borrow_cache_memory_clear(void) {
    pthread_once(&g_memory_once, memory_init);
    pthread_mutex_lock(&g_memory_lock);
    table_clear(&g_memory);
    g_memory.generation = 0;
    pthread_mutex_unlock(&g_memory_lock);
}

/* ── One run ─────────────────────────────────────────────────────────────── */

struct Iron_BorrowCache {
    Table *table;       /* &g_memory, or `own` */
    Table  own;
    bool   in_memory;
    char  *dir;         /* malloc'd; NULL in memory */
    uint32_t generation;
};

Iron_BorrowCache *iron_borrow_cache_open(bool in_memory, int funcs) {
    if (g_disabled) return NULL;
    if (!in_memory && !g_dir) return NULL;
    if (!in_memory && funcs < iron_borrow_cache_min_funcs()) return NULL;
    Iron_BorrowCache *c = (Iron_BorrowCache *)calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->in_memory = in_memory;
    if (in_memory) {
        pthread_once(&g_memory_once, memory_init);
        pthread_mutex_lock(&g_memory_lock);
        c->generation = ++g_memory.generation;
        pthread_mutex_unlock(&g_memory_lock);
        c->table = &g_memory;
        return c;
    }
    c->dir = dup_or_null(g_dir);
    if (!c->dir) { free(c); return NULL; }
    table_load(&c->own, c->dir);
    c->own.generation++;
    c->generation = c->own.generation;
    c->table = &c->own;
    return c;
}

static const char *arena_dup(Iron_Arena *arena, const char *s) {
    return s ? iron_arena_strdup(arena, s, strlen(s)) : NULL;
}

static Iron_Span span_at(const Iron_BorrowFunc *fn, const uint32_t rel[4]) {
    Iron_Span s;
    s.filename = fn->decl->span.filename;
    s.line = fn->decl->span.line + rel[0];
    s.col = rel[1];
    s.end_line = fn->decl->span.line + rel[2];
    s.end_col = rel[3];
    return s;
}

bool iron_borrow_cache_lookup(Iron_BorrowCache *cache, const Iron_BorrowKeys *keys, int u,
                              uint64_t key, const Iron_BorrowFunc *fn, Iron_Arena *arena,
                              Iron_BorrowViolation **violations, int *count) {
    *violations = NULL;
    *count = 0;
    if (!cache || !fn || !fn->decl) return false;
    if (cache->in_memory) pthread_mutex_lock(&g_memory_lock);
    bool hit = false;
    ptrdiff_t at = hmgeti(cache->table->entries, key);
    if (at >= 0) {
        Entry *e = &cache->table->entries[at].value;
        /* The summary is inferred on every build, before the keys are
         * made, so it is only checked: an entry made under another summary
         * is not this one. */
        if (e->summary == mix_str(0, fn->summary) &&
            (e->count == 0 || e->layout == iron_borrow_key_layout(keys, u))) {
            hit = true;
            e->generation = cache->generation;
            if (e->count > 0) {
                Iron_BorrowViolation *out = (Iron_BorrowViolation *)iron_arena_alloc(
                    arena, sizeof(Iron_BorrowViolation) * (size_t)e->count,
                    _Alignof(Iron_BorrowViolation));
                if (!out) {
                    hit = false;
                } else {
                    for (int i = 0; i < e->count; i++) {
                        const StoredViolation *v = &e->violations[i];
                        memset(&out[i], 0, sizeof(out[i]));
                        out[i].code = v->code;
                        out[i].always = v->always;
                        out[i].span = span_at(fn, v->span);
                        if (v->has_related) out[i].related_span = span_at(fn, v->related);
                        out[i].message = arena_dup(arena, v->message);
                        out[i].label = arena_dup(arena, v->label);
                        out[i].related_label = arena_dup(arena, v->related_label);
                        out[i].hint = arena_dup(arena, v->hint);
                        if (v->step_count > 0) {
                            Iron_DiagStep *steps = (Iron_DiagStep *)iron_arena_alloc(
                                arena, sizeof(Iron_DiagStep) * (size_t)v->step_count,
                                _Alignof(Iron_DiagStep));
                            if (steps) {
                                for (int k = 0; k < v->step_count; k++) {
                                    steps[k].role = STEP_ROLES[v->step_role[k]];
                                    steps[k].span = span_at(fn, v->step_span[k]);
                                    steps[k].label = arena_dup(arena, v->step_label[k]);
                                }
                                out[i].steps = steps;
                                out[i].step_count = v->step_count;
                            }
                        }
                    }
                    *violations = out;
                    *count = e->count;
                }
            }
        }
    }
    if (cache->in_memory) pthread_mutex_unlock(&g_memory_lock);
    return hit;
}

static bool same_file(const char *a, const char *b) {
    return a == b || (a && b && strcmp(a, b) == 0);
}

/* A position as an offset from the function's first line. False when it
 * is not in the function's file or lies above it: such a position would
 * not move with the function. */
static bool span_rel(const Iron_BorrowFunc *fn, Iron_Span s, uint32_t rel[4]) {
    Iron_Span d = fn->decl->span;
    if (!same_file(s.filename, d.filename) || s.line < d.line || s.end_line < d.line) return false;
    /* In another function further down the file: it moves on its own. */
    if (d.end_line >= d.line && (s.line > d.end_line || s.end_line > d.end_line)) return false;
    rel[0] = s.line - d.line;
    rel[1] = s.col;
    rel[2] = s.end_line - d.line;
    rel[3] = s.end_col;
    return true;
}

void iron_borrow_cache_store(Iron_BorrowCache *cache, uint64_t key, uint64_t layout,
                             const Iron_BorrowFunc *fn,
                             const Iron_BorrowViolation *violations, int count) {
    if (!cache || !fn || !fn->decl || count < 0) return;
    Entry e;
    memset(&e, 0, sizeof(e));
    e.layout = layout;
    e.generation = cache->generation;
    e.summary = mix_str(0, fn->summary);
    if (count > 0) {
        e.violations = (StoredViolation *)calloc((size_t)count, sizeof(StoredViolation));
        if (!e.violations) { entry_free(&e); return; }
    }
    for (int i = 0; i < count; i++) {
        const Iron_BorrowViolation *src = &violations[i];
        StoredViolation *v = &e.violations[i];
        e.count = i + 1;
        v->code = src->code;
        v->always = src->always;
        v->has_related = src->related_span.line != 0;
        if (!span_rel(fn, src->span, v->span) ||
            (v->has_related && !span_rel(fn, src->related_span, v->related))) {
            entry_free(&e);
            return;
        }
        v->message = dup_or_null(src->message);
        v->label = dup_or_null(src->label);
        v->related_label = dup_or_null(src->related_label);
        v->hint = dup_or_null(src->hint);
        if ((src->message && !v->message) || (src->label && !v->label) ||
            (src->related_label && !v->related_label) || (src->hint && !v->hint)) {
            entry_free(&e);
            return;
        }
        /* A path is stored whole or the function is not stored at all, so
         * a replay shows what a run of the rules shows (I6). */
        if (src->step_count > IRON_BORROW_MAX_NOTED) { entry_free(&e); return; }
        for (int k = 0; k < src->step_count; k++) {
            const Iron_DiagStep *st = &src->steps[k];
            int role = -1;
            for (int r = 0; r < STEP_ROLE_COUNT; r++)
                if (strcmp(st->role, STEP_ROLES[r]) == 0) role = r;
            v->step_count = k + 1;
            v->step_role[k] = (uint32_t)(role < 0 ? 0 : role);
            v->step_label[k] = dup_or_null(st->label);
            if (role < 0 || !span_rel(fn, st->span, v->step_span[k]) ||
                (st->label && !v->step_label[k])) {
                entry_free(&e);
                return;
            }
        }
    }
    if (cache->in_memory) pthread_mutex_lock(&g_memory_lock);
    Table *t = cache->table;
    ptrdiff_t at = hmgeti(t->entries, key);
    if (at >= 0) entry_free(&t->entries[at].value);
    hmput(t->entries, key, e);
    t->dirty = true;
    if (cache->in_memory) {
        /* The server has no end of run: keep the table bounded here. */
        if (hmlen(t->entries) > TABLE_MAX_ENTRIES) {
            for (ptrdiff_t i = hmlen(t->entries) - 1; i >= 0; i--) {
                if (t->entries[i].value.generation + 4 > cache->generation) continue;
                uint64_t old = t->entries[i].key;
                entry_free(&t->entries[i].value);
                (void)hmdel(t->entries, old);
            }
            if (hmlen(t->entries) > TABLE_MAX_ENTRIES) table_clear(t);
        }
        pthread_mutex_unlock(&g_memory_lock);
    }
}

void iron_borrow_cache_close(Iron_BorrowCache *cache) {
    if (!cache) return;
    if (!cache->in_memory) {
        if (cache->own.dirty) {
            table_evict(&cache->own);
            table_save(&cache->own, cache->dir);
        }
        table_clear(&cache->own);
        free(cache->dir);
    }
    free(cache);
}

/* ── Keys ────────────────────────────────────────────────────────────────── */

typedef struct { const void *key; uint64_t value; } MemoSlot;
typedef struct { const Iron_Node *key; int value; } UnitSlot;
typedef struct { uint64_t key; int value; } NameSlot;

struct Iron_BorrowKeys {
    Iron_Program    *program;
    Iron_BorrowFunc *funcs;
    int              count;
    Iron_Arena      *arena;
    const struct Iron_BorrowSummaries *summaries;
    /* Program-wide facts the thread rule reads, hashed when the first
     * function that starts a task is keyed. */
    uint64_t    global_writes;
    bool        global_writes_known;
    uint64_t    hidden_reach;
    bool        hidden_reach_known;
    bool        cur_has_task;
    Iron_MethodIndex *methods;   /* built at the first interface call */
    /* The values made `threadsafe func` in the unit being read
     * (iron_thread_sites_in): the thread rule reads what the function
     * each one is does (#2175). NULL for a unit with none. */
    struct { const Iron_Node *key; int value; } *promises;

    UnitSlot   *unit_of;      /* declaration -> unit */
    /* Names are looked up by their hash: no text is copied. */
    NameSlot   *by_name;      /* type and method name -> unit */
    NameSlot   *by_method;    /* method name -> the last unit with it */
    int        *same_method;  /* per unit: the one before it with its name, or -1 */
    NameSlot   *drop_types;   /* object names with a `drop` block */
    /* What the blocks of the library stubs of the program change, as their
     * stubs state it: a function that holds a value runs them without
     * naming them, so every key has it (#1635). */
    uint64_t    library_blocks;
    MemoSlot   *type_memo;    /* Iron_Type -> its hash */
    MemoSlot   *decl_memo;    /* object, enum, function declaration -> its hash */

    /* Declarations whose hash is being computed, innermost last, and the
     * lowest index among them a type reached again (a recursive type): a
     * hash that depends on one still open is not complete and is not
     * remembered. */
    const void **open;
    int          cut_low;
    /* A hash stopped before the end of a type: no unit is cacheable. */
    bool         truncated;

    /* Per unit. */
    uint64_t *local;      /* everything but the stamps of what it calls */
    bool     *cacheable;
    int     **edges;      /* units it names, in order of appearance (stb_ds) */

    /* Groups: strongly connected components, callees first. */
    int *group_of;
    int *group_start;     /* group g is order[group_start[g] .. group_start[g + 1]) */
    int *order;
    int  group_count;
    int      *ordinal;     /* per unit: its place among its group's members */
    uint64_t *group_hash;  /* per group: what its members' keys share */
    bool     *group_hashed;

    /* The unit being read. */
    int      cur;
    uint64_t h;
    /* The last type hashed: most neighbours in a body share one. */
    const Iron_Type *last_type;
    uint64_t         last_sig;
};

static uint64_t type_sig(Iron_BorrowKeys *k, const Iron_Type *t, int depth);

/* How deep a type is hashed. A rule reads fields at most 32 objects deep
 * (borrow_threads.c) and one object takes two levels here. */
#define TYPE_SIG_MAX_DEPTH 256

static const Iron_Type *field_type(const Iron_Field *fd) {
    return fd->resolved_type ? fd->resolved_type : fd->field_type_cached;
}

/* Is `decl` open? Records the cut when it is. */
static bool reached_again(Iron_BorrowKeys *k, const void *decl) {
    for (int i = (int)arrlen(k->open) - 1; i >= 0; i--) {
        if (k->open[i] != decl) continue;
        if (i < k->cut_low) k->cut_low = i;
        return true;
    }
    return false;
}

/* Closes the innermost open declaration and remembers its hash if it is
 * complete. */
static void close_decl(Iron_BorrowKeys *k, const void *decl, uint64_t h) {
    int index = (int)arrlen(k->open) - 1;
    (void)arrpop(k->open);
    if (k->cut_low >= index) {
        k->cut_low = INT_MAX;
        hmput(k->decl_memo, decl, h);
    }
}

/* The facts a rule reads about an object type: its fields and their types,
 * `nocopy`, whether it has a `drop` block. */
static uint64_t object_sig(Iron_BorrowKeys *k, const Iron_ObjectDecl *od, int depth) {
    if (!od) return 0x0b;
    ptrdiff_t at = hmgeti(k->decl_memo, (const void *)od);
    if (at >= 0) return k->decl_memo[at].value;
    uint64_t h = mix_str(0x0b1ec7, od->name);
    if (reached_again(k, od)) return h;
    arrput(k->open, (const void *)od);
    h = mix(h, od->is_nocopy ? 1 : 0);
    h = mix_str(h, od->extends_name);
    h = mix(h, od->hints & IRON_HINT_NOBORROW);
    h = mix(h, od->name && hmgeti(k->drop_types, mix_str(0, od->name)) >= 0 ? 1 : 0);
    h = mix(h, (uint64_t)od->field_count);
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Node *fn = od->fields[i];
        if (!fn || fn->kind != IRON_NODE_FIELD) { h = mix(h, 0x3f); continue; }
        const Iron_Field *fd = (const Iron_Field *)fn;
        h = mix_str(h, fd->name);
        h = mix(h, fd->is_var ? 1 : 0);
        h = mix(h, fd->is_threadsafe);
        h = mix(h, fd->is_pub ? 1 : 0);
        const Iron_Type *ft = field_type(fd);
        h = mix(h, ft ? type_sig(k, ft, depth + 1) : (fd->type_ann ? 0x756e : 0x6e6f));
    }
    close_decl(k, od, h);
    return h;
}

static uint64_t type_sig(Iron_BorrowKeys *k, const Iron_Type *t, int depth) {
    if (!t) return 0x6e756c;
    if (t == k->last_type) return k->last_sig;
    /* Deeper than any type a rule follows: the hash would leave something
     * out, so nothing of this program is cached. */
    if (depth > TYPE_SIG_MAX_DEPTH) {
        k->truncated = true;
        return 0x64656570;
    }
    ptrdiff_t at = hmgeti(k->type_memo, (const void *)t);
    if (at >= 0) {
        k->last_type = t;
        k->last_sig = k->type_memo[at].value;
        return k->last_sig;
    }
    uint64_t h = mix(0x7479, (uint64_t)t->kind);
    switch ((int)t->kind) {
        case IRON_TYPE_PTR:
            h = mix(h, t->ptr.is_unchecked);
            h = mix(h, type_sig(k, t->ptr.pointee, depth + 1));
            break;
        case IRON_TYPE_NULLABLE: h = mix(h, type_sig(k, t->nullable.inner, depth + 1)); break;
        case IRON_TYPE_RC:
            h = mix(h, type_sig(k, t->rc.inner, depth + 1));
            h = mix(h, iron_borrow_may_hold_handle(k->program, t->rc.inner) ? 1 : 0);
            break;
        case IRON_TYPE_WEAK_RC:  h = mix(h, type_sig(k, t->weak_rc.inner, depth + 1)); break;
        case IRON_TYPE_ARRAY:
            h = mix(h, (uint64_t)(int64_t)t->array.size);
            h = mix(h, t->array.is_bounded ? 1 : 0);
            h = mix(h, type_sig(k, t->array.elem, depth + 1));
            break;
        case IRON_TYPE_VIEW:
            h = mix(h, t->view.is_mut ? 1 : 0);
            h = mix(h, type_sig(k, t->view.elem, depth + 1));
            break;
        case IRON_TYPE_FUNC:
            h = mix(h, t->func.is_threadsafe);
            h = mix(h, (uint64_t)t->func.param_count);
            for (int i = 0; i < t->func.param_count; i++)
                h = mix(h, type_sig(k, t->func.param_types[i], depth + 1));
            h = mix(h, type_sig(k, t->func.return_type, depth + 1));
            break;
        case IRON_TYPE_TUPLE:
            h = mix(h, (uint64_t)t->tuple.elem_count);
            for (int i = 0; i < t->tuple.elem_count; i++)
                h = mix(h, type_sig(k, t->tuple.elem_types[i], depth + 1));
            break;
        case IRON_TYPE_OBJECT:
            h = mix(h, t->has_user_copy_cached && !t->has_user_copy_transitive);
            h = mix(h, object_sig(k, t->object.decl, depth + 1));
            h = mix(h, type_sig(k, t->object.elem, depth + 1));
            h = mix(h, type_sig(k, t->object.elem2, depth + 1));
            break;
        case IRON_TYPE_ENUM: {
            const Iron_EnumDecl *ed = t->enu.decl;
            h = mix_str(h, ed ? ed->name : NULL);
            h = mix_str(h, t->enu.mangled_name);
            h = mix(h, (uint64_t)t->enu.type_arg_count);
            for (int i = 0; i < t->enu.type_arg_count; i++)
                h = mix(h, type_sig(k, t->enu.type_args[i], depth + 1));
            if (!ed) break;
            h = mix(h, ed->has_payloads ? 1 : 0);
            h = mix(h, (uint64_t)ed->variant_count);
            if (reached_again(k, ed)) break;
            arrput(k->open, (const void *)ed);
            for (int v = 0; v < ed->variant_count; v++) {
                const Iron_Node *vn = ed->variants[v];
                if (!vn || vn->kind != IRON_NODE_ENUM_VARIANT) { h = mix(h, 0x3f); continue; }
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)vn;
                h = mix_str(h, ev->name);
                h = mix(h, (uint64_t)ev->payload_count);
                for (int p = 0; p < ev->payload_count; p++) {
                    const Iron_Type *pt = (t->enu.variant_payload_types &&
                                           t->enu.variant_payload_types[v])
                                              ? t->enu.variant_payload_types[v][p] : NULL;
                    h = mix(h, type_sig(k, pt, depth + 1));
                }
            }
            /* An enum's hash depends on its type arguments, so it is kept
             * per type, not per declaration. */
            {
                int index = (int)arrlen(k->open) - 1;
                (void)arrpop(k->open);
                if (k->cut_low >= index) k->cut_low = INT_MAX;
            }
            break;
        }
        case IRON_TYPE_INTERFACE:
            h = mix(h, t->interface.decl && t->interface.decl->is_threadsafe);
            h = mix_str(h, t->interface.decl ? t->interface.decl->name : NULL);
            /* (Decided by the objects that implement it, #4122.) */
            h = mix(h, k->program && iron_borrow_interface_holds_function(k->program, t));
            break;
        case IRON_TYPE_GENERIC_PARAM:
            h = mix(h, t->generic_param.is_threadsafe);
            h = mix_str(h, t->generic_param.name);
            break;
        default:
            break;
    }
    /* Complete only when nothing it reached is still open. */
    if (k->cut_low == INT_MAX) hmput(k->type_memo, (const void *)t, h);
    return h;
}

/* A take: its place as a path of fields and one index, which is a literal
 * or a slot. */
static uint64_t take_sig(uint64_t h, const Iron_BorrowTake *t) {
    h = mix(h, (uint64_t)t->slot);
    h = mix(h, (uint64_t)(t->index_slot + 1));
    h = mix(h, (uint64_t)t->condition);
    h = mix(h, t->awaited ? 1u : 0u);
    for (const Iron_Node *e = t->place; e;) {
        if (e->kind == IRON_NODE_FIELD_ACCESS) {
            h = mix_str(h, ((const Iron_FieldAccess *)e)->field);
            e = ((const Iron_FieldAccess *)e)->object;
        } else if (e->kind == IRON_NODE_INDEX) {
            const Iron_Node *index = ((const Iron_IndexExpr *)e)->index;
            h = mix(h, 0x5b5d);
            if (t->index_slot < 0 && index && index->kind == IRON_NODE_INT_LIT)
                h = mix_str(h, ((const Iron_IntLit *)index)->value);
            e = ((const Iron_IndexExpr *)e)->object;
        } else {
            break;
        }
    }
    return h;
}

static uint64_t mix_fixed(uint64_t h, const Iron_BorrowFixedSet *set) {
    h = mix(h, (uint64_t)set->count);
    for (int i = 0; i < set->count; i++) {
        const Iron_BorrowFixed *f = &set->items[i];
        h = mix(mix(mix(h, (uint64_t)f->what), f->by), f->when);
        h = mix(mix_str(mix_str(h, f->at), f->field), (uint64_t)f->element | (uint64_t)f->inside << 1);
    }
    return h;
}

/* Everything a rule reads from a summary but the positions of its causes,
 * which only appear in the text of a diagnostic (iron_borrow_key_layout). */
static uint64_t summary_sig(const Iron_BorrowSummary *s) {
    if (!s) return 0x6e6f73;
    uint64_t h = mix(0x73756d, (uint64_t)s->param_count);
    h = mix(h, (s->has_self ? 1u : 0u) | (s->has_result ? 2u : 0u) | (s->reads_globals ? 4u : 0u) |
                   (s->writes_globals ? 8u : 0u) | (s->detaches ? 16u : 0u) |
                   (s->declared ? 32u : 0u) | (s->touches_guarded ? 64u : 0u) |
                   (s->handle_lock ? 4096u : 0u) | (s->runs_unknown ? 8192u : 0u) |
                   (s->calls_foreign ? 16384u : 0u) | (s->runs_any ? 1048576u : 0u) | (s->takes_held ? 2097152u : 0u) | (s->all_in_view ? 32768u : 0u) |
                   (s->locks ? 65536u : 0u) | (s->by_hand ? 131072u : 0u) |
                   (s->shared_lock ? 262144u : 0u) |
                   (s->main_thread ? 128u : 0u) | (s->integer_function ? 256u : 0u) |
                   (s->reads_elements ? 512u : 0u) | (s->appends_element ? 1024u : 0u) |
                   (s->returns_pointer_arg ? 2048u : 0u) | (s->steady ? 524288u : 0u) |
                   (s->passes ? 1048576u : 0u));
    /* The label is in the text of the report. */
    h = mix(h, s->block_touches);
    h = mix_str(h, s->calls_field);
    h = mix(h, (uint64_t)s->take_count);
    h = mix(h, s->takes_only);
    for (int i = 0; i < s->take_count; i++) h = take_sig(h, &s->takes[i]);
    if (s->main_thread) h = mix_str(h, s->main_thread);
    h = mix_str(h, s->unfollowed_call ? s->unfollowed_call : "");
    h = mix_str(h, s->unfollowed_field ? s->unfollowed_field : "");
    for (int i = 0; i < s->param_count; i++) {
        const Iron_BorrowParamSummary *p = &s->params[i];
        h = mix_str(h, p->name);
        h = mix(h, (p->to_result ? 1u : 0u) | (p->escapes ? 2u : 0u) | (p->restructures ? 4u : 0u) |
                       (p->resets ? 8u : 0u) | (p->pointer ? 16u : 0u) | (p->stale ? 32u : 0u) |
                       (p->writes ? 64u : 0u) | (p->lent ? 128u : 0u) |
                       (p->releases ? 262144u : 0u) | (p->consumes ? 65536u : 0u) | (p->task.line ? 131072u : 0u) | ((uint64_t)p->direct << 8));
        if (p->task.line) {
            h = mix(h, p->task.line);
            h = mix_str(h, p->task.filename);
        }
        h = mix(h, p->to_param);
        h = mix(h, p->short_args);
        h = mix(h, p->replaces ^ 0x7265706c61636573ull);
        h = mix(h, p->then_uses + (p->calls ? 0x9e3779b97f4a7c15ull : 0u));
        h = mix(h, p->changes ? 0x6368616e676573ull : 0u);
        h = mix(h, (uint64_t)p->shared_writes | (uint64_t)p->moves << 8 | (uint64_t)p->updates << 9 | (uint64_t)p->behind << 16);
        h = mix(mix(h, p->behind_hands), p->run_hands);
        h = mix(mix(mix(h, p->run_hands_locked), p->caught_hands), p->beside ^ p->caught_hands_locked * 0x9e3779b97f4a7c15ull);
        h = mix(h, p->graph_hands);
        h = mix(mix(mix(mix(h, p->gives_hands), p->gives_graph_hands), p->adds_hands), p->takes_hands);
        h = mix(h, p->hands);
        if (p->hands_field) h = mix_str(h, p->hands_field);
        if (p->runs_field) h = mix_str(mix(h, 0x72756e73ull), p->runs_field);
        h = mix_fixed(h, &p->fixed);
    }
    for (int i = 0; i < s->task_fact_count; i++) {
        const Iron_TaskFact *fact = &s->task_facts[i];
        h = mix_str(mix(h, (uint64_t)fact->kind | (fact->alone ? 256u : 0u)), fact->name);
        h = mix_str(mix(h, fact->at.line), fact->at.filename);
    }
    h = mix(mix(mix(h, (uint64_t)s->own_field_count), s->own_fields_known), s->own_changes);
    for (int i = 0; i < s->own_field_count; i++) {
        const Iron_BorrowOwnField *f = &s->own_fields[i];
        h = mix(mix_str(mix(h, (uint64_t)f->slot), f->name), (f->reads ? 1u : 0u) | (f->late ? 2u : 0u) | (f->sets ? 4u : 0u) |
                                                                    (f->passes ? 8u : 0u) | (f->leaves_stale ? 16u : 0u) |
                                                                    (f->shares ? 32u : 0u) | (f->takes ? 64u : 0u) |
                                                                    (f->outlives ? 128u : 0u) | (f->stores ? 256u : 0u) | (f->returns ? 512u : 0u));
        h = mix_str(h, f->stale_by);
    }
    h = mix(h, (uint64_t)s->into_count);
    for (int i = 0; i < s->into_count; i++) {
        const Iron_BorrowInto *in = &s->into[i];
        h = mix(mix(mix(h, (uint64_t)(in->to + 1)), (uint64_t)(in->slot + 1)), (uint64_t)in->depth);
        h = mix_str(mix_str(h, in->field), in->global_name);
        h = mix(h, in->global ? 1u : 0u);
        for (int k = 0; k < in->depth; k++) h = mix(mix_str(h, in->steps[k]), (uint64_t)(in->index[k] + 1));
    }
    h = mix(h, (uint64_t)s->shared_type_count);
    for (int i = 0; i < s->shared_type_count; i++) h = mix_str(h, s->shared_types[i]);
    /* The thread rule names the global and the function that touches it. */
    h = mix(h, (uint64_t)s->read_global_count);
    for (int i = 0; i < s->read_global_count; i++) {
        h = mix_str(h, s->read_globals[i].name);
        h = mix_str(h, s->read_globals[i].in);
        h = mix(h, s->read_globals[i].decl ? 1u : 0u);
        h = mix(h, s->read_globals[i].open);
    }
    h = mix(h, (uint64_t)s->written_global_count);
    for (int i = 0; i < s->written_global_count; i++) {
        h = mix_str(h, s->written_globals[i].name);
        h = mix_str(h, s->written_globals[i].in);
        h = mix(h, s->written_globals[i].decl ? 1u : 0u);
        h = mix(h, s->written_globals[i].assigned ? 1u : 0u);
        h = mix(h, s->written_globals[i].open);
    }
    h = mix(h, (uint64_t)s->changed_global_count);
    for (int i = 0; i < s->changed_global_count; i++) {
        h = mix_str(h, s->changed_globals[i].name);
        h = mix_str(h, s->changed_globals[i].in);
        h = mix(h, (s->changed_globals[i].decl ? 1u : 0u) | (s->changed_globals[i].renamed ? 2u : 0u));
        h = mix_fixed(h, &s->changed_globals[i].fixed);
        h = mix(h, s->changed_globals[i].open);
    }
    h = mix(h, (uint64_t)s->handed_global_count);
    for (int i = 0; i < s->handed_global_count; i++) {
        h = mix_str(h, s->handed_globals[i].name);
        h = mix(h, s->handed_globals[i].decl ? 1u : 0u);
        h = mix(h, s->handed_globals[i].hands);
        h = mix_fixed(h, &s->handed_globals[i].fixed);
    }
    h = mix(h, (uint64_t)s->tensor_global_count << 32 | s->result_tensors);
    for (int i = 0; i < s->tensor_global_count; i++) {
        const Iron_BorrowGlobal *g = &s->tensor_globals[i];
        h = mix(mix_str(h, g->name), (g->decl ? 1u : 0u) | (uint64_t)g->behind << 1);
        h = mix(mix(h, g->behind_hands), g->run_hands);
        h = mix(mix(mix(mix(h, g->run_hands_locked), g->caught_hands), g->beside ^ g->caught_hands_locked * 0x9e3779b97f4a7c15ull), g->gets);
        h = mix(mix(mix(h, g->graph_hands), g->gets_run), g->gets_caught);
        h = mix(mix(mix(mix(h, g->gives_hands), g->gives_graph_hands), g->adds_hands), g->takes_hands);
    }
    h = mix(h, (uint64_t)s->tensor_move_count);
    for (int i = 0; i < s->tensor_move_count; i++) {
        const Iron_BorrowMove *m = &s->tensor_moves[i];
        h = mix(mix_str(mix_str(h, m->from), m->to), (m->from_decl ? 1u : 0u) | (m->to_decl ? 2u : 0u));
    }
    return h;
}

/* The positions a diagnostic quotes from a summary. */
static uint64_t summary_causes(const Iron_BorrowSummary *s, uint64_t h) {
    if (!s) return h;
    for (int i = 0; i < s->task_fact_count; i++) {
        Iron_Span at = s->task_facts[i].at;
        h = mix(mix_str(h, at.filename), ((uint64_t)at.line << 32) | at.col);
    }
    for (int i = 0; i < s->param_count; i++) {
        for (int f = 0; f <= IRON_BORROW_FACT_COUNT; f++) {
            Iron_Span c = f == IRON_BORROW_FACT_COUNT ? s->params[i].task : s->params[i].cause[f];
            if (c.line == 0) continue;
            h = mix_str(h, c.filename);
            h = mix(h, ((uint64_t)c.line << 32) | c.col);
            h = mix(h, ((uint64_t)c.end_line << 32) | c.end_col);
        }
    }
    return h;
}

static uint64_t params_sig(Iron_BorrowKeys *k, uint64_t h, Iron_Node **params, int count) {
    h = mix(h, (uint64_t)count);
    for (int i = 0; i < count; i++) {
        const Iron_Node *pn = params[i];
        if (!pn || pn->kind != IRON_NODE_PARAM) { h = mix(h, 0x3f); continue; }
        const Iron_Param *p = (const Iron_Param *)pn;
        h = mix(h, (p->is_var ? 1u : 0u) | (p->is_mut_receiver ? 2u : 0u));
        h = mix(h, type_sig(k, p->resolved_type, 0));
    }
    return h;
}

/* What a caller reads about a function it names: its signature, whether it
 * has an Iron body, and its summary. Its stamp is added when the key is
 * made (iron_borrow_key), once it is known. */
static uint64_t callee_sig(Iron_BorrowKeys *k, const Iron_Node *d) {
    ptrdiff_t at = hmgeti(k->decl_memo, (const void *)d);
    if (at >= 0) return k->decl_memo[at].value;
    uint64_t h = mix(0xca11, (uint64_t)d->kind);
    if (d->kind == IRON_NODE_FUNC_DECL) {
        const Iron_FuncDecl *fd = (const Iron_FuncDecl *)d;
        h = mix_str(h, fd->name);
        h = mix(h, (fd->is_extern ? 1u : 0u) | (fd->is_readonly ? 2u : 0u) | (fd->is_pure ? 4u : 0u));
        h = params_sig(k, h, fd->params, fd->param_count);
        h = mix(h, type_sig(k, fd->resolved_return_type, 0));
    } else if (d->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        h = mix_str(h, md->type_name);
        h = mix_str(h, md->method_name);
        /* The thread rule reads the tier of a method called on a captured
         * `var` (#1829). */
        h = mix(h, (md->is_static ? 1u : 0u) | (md->is_readonly ? 2u : 0u) | (md->is_pure ? 4u : 0u));
        h = params_sig(k, h, md->params, md->param_count);
        h = mix(h, type_sig(k, md->resolved_return_type, 0));
    }
    h = mix(h, iron_borrow_decl_is_foreign(d) ? 1 : 0);
    h = mix(h, summary_sig(iron_borrow_summary_of(k->summaries, d)));
    /* A caller outside the callee's package reads its contract instead
     * (borrow_contract.h): the key covers both. */
    {
        const Iron_BorrowSummary *contract = iron_borrow_summary_contract_of(k->summaries, d);
        if (contract) h = mix(mix(h, 0xc0de), summary_sig(contract));
    }
    h = mix_str(h, iron_borrow_direct_store_field(d));
    const Iron_Ident *global = NULL;
    const Iron_Field *field = iron_borrow_stored_global_write(d, &global);
    if (field) {
        h = mix_str(h, global->name);
        h = mix_str(h, global->resolved_sym->decl_node->span.filename);
        h = mix_str(h, field->name);
    }
    {
        Iron_Node **params = NULL;
        int count = 0;
        bool has_body = false;
        if (d->kind == IRON_NODE_FUNC_DECL) {
            params = ((const Iron_FuncDecl *)d)->params;
            count = ((const Iron_FuncDecl *)d)->param_count;
            has_body = ((const Iron_FuncDecl *)d)->body != NULL;
        } else if (d->kind == IRON_NODE_METHOD_DECL) {
            params = ((const Iron_MethodDecl *)d)->params;
            count = ((const Iron_MethodDecl *)d)->param_count;
            has_body = ((const Iron_MethodDecl *)d)->body != NULL;
        }
        for (int i = 0; has_body && i < count; i++) {
            const Iron_Node *pn = params[i];
            if (!pn || pn->kind != IRON_NODE_PARAM) continue;
            const Iron_Type *pt = ((const Iron_Param *)pn)->resolved_type;
            /* B7 reads whether it only reads through a `shared` parameter. */
            if (pt && pt->kind == IRON_TYPE_RC) {
                h = mix(h, 0x726400u + (iron_borrow_param_only_read(k->summaries, d, pn) ? 1u : 0u));
                h = mix(h, 0x726500u + (iron_borrow_param_plainly_read(k->summaries, d, pn) ? 1u : 0u));
            }
        }
        /* B3 reads the bodies of a callee that takes a function, and of
         * what it hands the function to, for the loops that are running
         * while the function is called: over its parameters, under its
         * receiver and over globals. For the signature of an interface
         * method, those of its implementations. Whether it calls the
         * function is in its summary. */
        for (int i = 0; i < count; i++) {
            const Iron_Node *pn = params[i];
            if (!pn || pn->kind != IRON_NODE_PARAM) continue;
            const Iron_Type *pt = ((const Iron_Param *)pn)->resolved_type;
            if (pt && pt->kind == IRON_TYPE_NULLABLE) pt = pt->nullable.inner;
            if (pt && pt->kind == IRON_TYPE_FUNC) {
                h = mix(h, iron_borrow_param_loops_hash(k->summaries, d, i));
                if (has_body) h = mix(h, iron_borrow_param_read_runs(k->summaries, d, i) ? 0x7272 : 0x6e72);
            }
        }
    }
    /* B3 also reads which lists a callee changes, through what it calls. */
    if (d->kind == IRON_NODE_FUNC_DECL || d->kind == IRON_NODE_METHOD_DECL)
        h = mix(h, iron_borrow_structural_effects_hash(d));
    if (k->cut_low == INT_MAX) hmput(k->decl_memo, (const void *)d, h);
    return h;
}

/* A callee that gives an argument (or a value of a type argument) to a
 * task: the caller is checked with what its argument may hide (#1467). */
static bool callee_gives_to_task(const Iron_BorrowKeys *k, const Iron_Node *callee) {
    const Iron_BorrowSummary *s = callee ? iron_borrow_summary_of(k->summaries, callee) : NULL;
    if (!s) return false;
    if (s->task_fact_count) return true;
    for (int i = 0; i < s->param_count; i++)
        if (s->params[i].task.line) return true;
    return false;
}

/* `d` runs where the function being keyed says so: by a name, as an `init`,
 * or as a block a value runs. When it leaves a task the thread rule asks the
 * whole program about it, and so does the key (#3702). */
static uint64_t runs_sig(Iron_BorrowKeys *k, const Iron_Node *d) {
    if (callee_gives_to_task(k, d)) k->cur_has_task = true;
    return callee_sig(k, d);
}

static void name_unit(Iron_BorrowKeys *k, int u) {
    k->h = mix(k->h, runs_sig(k, k->funcs[u].decl));
    arrput(k->edges[k->cur], u);
}

/* The functions a function value of a call may be (#2582): B3 reads the
 * call once more for each of them, and no name in this unit need show it
 * (the initializer of a global `val`, what a callee returns). The body of a
 * lambda written in another unit has no hash: the unit is checked every
 * time. */
static void name_readings(Iron_BorrowKeys *k, const Iron_Node *e) {
    const Iron_Node *decl = k->funcs[k->cur].decl;
    int count = 0;
    const Iron_Node *const *may =
        e ? iron_borrow_function_readings(k->summaries, decl, e, &count) : NULL;
    for (int i = 0; i < count; i++) {
        if (may[i]->kind == IRON_NODE_LAMBDA) {
            const Iron_Span *in = &decl->span, *at = &may[i]->span;
            bool here = in->filename && at->filename && strcmp(in->filename, at->filename) == 0 &&
                        at->line >= in->line && at->end_line <= in->end_line;
            if (!here) k->cacheable[k->cur] = false;
        } else if (may[i]->kind == IRON_NODE_FUNC_DECL) {
            ptrdiff_t at = hmgeti(k->unit_of, may[i]);
            if (at >= 0) name_unit(k, k->unit_of[at].value);
            else k->h = mix(k->h, callee_sig(k, may[i]));
        } else {
            k->h = mix(k->h, 0x706d);
        }
    }
}

/* The object or enum a method is called on, by name; NULL for an
 * interface, a generic parameter, a type name or an unknown type. */
static const char *receiver_type_name(const Iron_Type *t) {
    for (int i = 0; t && i < 8; i++) {
        switch ((int)t->kind) {
            case IRON_TYPE_NULLABLE: t = t->nullable.inner; continue;
            case IRON_TYPE_RC:       t = t->rc.inner; continue;
            case IRON_TYPE_WEAK_RC:  t = t->weak_rc.inner; continue;
            case IRON_TYPE_PTR:      t = t->ptr.pointee; continue;
            case IRON_TYPE_OBJECT:   return t->object.decl ? t->object.decl->name : NULL;
            case IRON_TYPE_ENUM:     return t->enu.decl ? t->enu.decl->name : NULL;
            default:                 return NULL;
        }
    }
    return NULL;
}

static uint64_t method_id(const char *type, const char *method) {
    return mix_str(mix_str(0x6d, type), method);
}

/* The units a method call may reach: the method of the receiver's type
 * when that is known, else every method of that name. */
static void name_method(Iron_BorrowKeys *k, const Iron_Type *receiver, const char *method) {
    if (!method) return;
    const char *type = receiver_type_name(receiver);
    if (type) {
        ptrdiff_t at = hmgeti(k->by_name, method_id(type, method));
        if (at >= 0) { name_unit(k, k->by_name[at].value); return; }
    }
    ptrdiff_t at = hmgeti(k->by_method, mix_str(0, method));
    if (at < 0) return;
    for (int u = k->by_method[at].value; u >= 0; u = k->same_method[u]) name_unit(k, u);
}

/* The expressions whose type a rule may read: every one that names or
 * produces a value. A literal, a comparison and an arithmetic result have
 * the type their tokens and operands give them. */
static bool is_typed_expr(Iron_NodeKind kind) {
    switch ((int)kind) {
        case IRON_NODE_IDENT: case IRON_NODE_UNARY:
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_FIELD_ACCESS:
        case IRON_NODE_INDEX: case IRON_NODE_SLICE: case IRON_NODE_LAMBDA:
        case IRON_NODE_HEAP: case IRON_NODE_RC: case IRON_NODE_WEAK_RC_NULL:
        case IRON_NODE_COMPTIME: case IRON_NODE_AWAIT:
        case IRON_NODE_CONSTRUCT: case IRON_NODE_ARRAY_LIT: case IRON_NODE_ENUM_CONSTRUCT:
            return true;
        default:
            return false;
    }
}

static bool key_visit(Iron_Visitor *v, Iron_Node *node) {
    Iron_BorrowKeys *k = (Iron_BorrowKeys *)v->ctx;
    if (is_typed_expr(node->kind))
        k->h = mix(k->h, type_sig(k, ((const Iron_ExprNode *)node)->resolved_type, 0));
    /* The `drop` and `copy` blocks its value may run are calls made here:
     * B3 and the thread rule read what they change and touch. */
    if (node->kind >= IRON_NODE_INT_LIT && node->kind <= IRON_NODE_AWAIT) {
        const Iron_Node **blocks =
            iron_borrow_operand_blocks_of(((const Iron_ExprNode *)node)->resolved_type);
        for (int i = 0; i < (int)arrlen(blocks); i++)
            if (blocks[i] != k->funcs[k->cur].decl) k->h = mix(k->h, runs_sig(k, blocks[i]));
        /* (And which of them one value runs, #3673.) */
        if (arrlen(blocks) > 0)
            k->h = mix(k->h, iron_borrow_operand_ways_hash(((const Iron_ExprNode *)node)->resolved_type));
    }
    /* Those of the value an assignment or the end of a block ends: for an
     * interface value the blocks of its implementors, which another object
     * may join without a change of anything named here (#2614). */
    if (node->kind == IRON_NODE_ASSIGN || node->kind == IRON_NODE_VAL_DECL ||
        node->kind == IRON_NODE_VAR_DECL) {
        const Iron_Node **ends = NULL;
        iron_borrow_blocks_replaced(k->funcs[k->cur].decl, node, &ends);
        /* (And of a local, which ends with its block, #3130.) */
        int names = node->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)node)->binding_count : 0;
        for (int i = 0; i == 0 || i < names; i++) {
            Iron_EndBlocks local = { NULL, NULL };
            iron_borrow_blocks_of_local(node, i, &local);
            for (int b = 0; b < (int)arrlen(local.owned); b++) arrput(ends, local.owned[b]);
            for (int b = 0; b < (int)arrlen(local.late); b++) arrput(ends, local.late[b]);
            arrfree(local.owned);
            arrfree(local.late);
        }
        k->h = mix(k->h, (uint64_t)arrlen(ends));
        for (int i = 0; i < (int)arrlen(ends); i++)
            if (ends[i] != k->funcs[k->cur].decl) k->h = mix(k->h, runs_sig(k, ends[i]));
        arrfree(ends);
    }

    /* A value made a `threadsafe func` is checked as a task that calls it
     * is: against the globals any function writes. One that is a global
     * `val` is read through its initializer, which is no part of this
     * unit: a function it names is named here, and the body of a lambda
     * has no hash, so the unit is checked every time. */
    if (k->promises && hmgeti(k->promises, (const Iron_Node *)node) >= 0) {
        k->cur_has_task = true;
        const Iron_Node *fn = iron_borrow_promised_function(node);
        if (fn && fn != iron_borrow_function_value(node)) {
            if (fn->kind == IRON_NODE_FUNC_DECL) {
                ptrdiff_t at = hmgeti(k->unit_of, fn);
                if (at >= 0) name_unit(k, k->unit_of[at].value);
                else k->h = mix(k->h, runs_sig(k, fn));
            } else {
                k->cacheable[k->cur] = false;
            }
        }
    }

    if (node->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)node;
        if (!ce->desugared) name_readings(k, ce->callee);
        for (int i = 0; i < ce->arg_count; i++) name_readings(k, ce->args[i]);
    } else if (node->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)node;
        name_readings(k, node);
        for (int i = 0; i < mc->arg_count; i++) name_readings(k, mc->args[i]);
    } else if (node->kind == IRON_NODE_CONSTRUCT) {
        const Iron_ConstructExpr *cx = (const Iron_ConstructExpr *)node;
        for (int i = 0; i < cx->arg_count; i++) name_readings(k, cx->args[i]);
    }

    switch ((int)node->kind) {
        case IRON_NODE_PARAM:
            k->h = mix(k->h, type_sig(k, ((const Iron_Param *)node)->resolved_type, 0));
            break;
        case IRON_NODE_VAL_DECL:
            k->h = mix(k->h, type_sig(k, ((const Iron_ValDecl *)node)->declared_type, 0));
            break;
        case IRON_NODE_VAR_DECL:
            k->h = mix(k->h, type_sig(k, ((const Iron_VarDecl *)node)->declared_type, 0));
            break;
        case IRON_NODE_IDENT: {
            const Iron_Symbol *sym = ((const Iron_Ident *)node)->resolved_sym;
            if (!sym) { k->h = mix(k->h, 0x3f); break; }
            k->h = mix(k->h, ((uint64_t)sym->sym_kind << 8) | (sym->is_mutable ? 1u : 0u) |
                                 (sym->is_extern ? 2u : 0u));
            k->h = mix(k->h, sym->decl_node ? (uint64_t)sym->decl_node->kind : 0x6e);
            k->h = mix(k->h, type_sig(k, sym->type, 0));
            /* `T(args)` written as a call runs T's `init`, if it has one. */
            if (sym->sym_kind == IRON_SYM_TYPE && sym->name) {
                ptrdiff_t at = hmgeti(k->by_name, method_id(sym->name, "init"));
                if (at >= 0) name_unit(k, k->by_name[at].value);
                else k->h = mix(k->h, 0x6e6f696e);
            }
            if (sym->decl_node && (sym->decl_node->kind == IRON_NODE_FUNC_DECL ||
                                   sym->decl_node->kind == IRON_NODE_METHOD_DECL)) {
                ptrdiff_t at = hmgeti(k->unit_of, (const Iron_Node *)sym->decl_node);
                if (at >= 0) name_unit(k, k->unit_of[at].value);
                else k->h = mix(k->h, runs_sig(k, sym->decl_node));
            }
            /* A global that holds functions: what they do. */
            const Iron_Node *code = iron_borrow_global_code(k->summaries, node);
            if (code) {
                k->h = mix(k->h, runs_sig(k, code));
            }
            break;
        }
        case IRON_NODE_METHOD_CALL: {
            /* The thread rule also runs on a function that only sends. */
            if (((const Iron_MethodCallExpr *)node)->method &&
                iron_channel_sends(((const Iron_MethodCallExpr *)node)->method))
                k->cur_has_task = true;
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)node;
            const Iron_Type *rt = mc->object && is_typed_expr(mc->object->kind)
                                      ? ((const Iron_ExprNode *)mc->object)->resolved_type : NULL;
            /* What a read guard hands out may hold an interface value, and
             * whether a method of it can write is for its implementors to
             * say (guard_use_writes). */
            if (rt && rt->kind == IRON_TYPE_OBJECT && rt->object.decl && rt->object.decl->name &&
                strcmp(rt->object.decl->name, "RWReadGuard") == 0)
                k->cur_has_task = true;
            name_method(k, rt, mc->method);
            /* What the rules read at this call: for an interface receiver
             * the signature in the interface, whose summary joins those
             * of the types that implement it. Which types do is in no
             * method's own hash. */
            const Iron_Node *callee = iron_borrow_callee_of(k->summaries, node);
            if (callee) k->h = mix(k->h, runs_sig(k, callee));
            /* Whether an interface method with no tier may change its
             * receiver is decided by the tiers of its implementations
             * (#1829), which may have no unit of their own. */
            const Iron_Type *it = rt;
            while (it && it->kind == IRON_TYPE_NULLABLE) it = it->nullable.inner;
            if (it && it->kind == IRON_TYPE_INTERFACE && it->interface.decl &&
                it->interface.decl->name && mc->method && k->program) {
                if (!k->methods)
                    k->methods = iron_method_index_new(k->program->decls, k->program->decl_count);
                k->h = mix(k->h, iron_method_index_iface_may_mutate(
                                     k->methods, it->interface.decl->name, mc->method) ? 0x6d75 : 0x726f);
            }
            break;
        }
        case IRON_NODE_SPAWN:
            k->cur_has_task = true;
            break;
        case IRON_NODE_FOR:
            if (((const Iron_ForStmt *)node)->is_parallel) k->cur_has_task = true;
            break;
        case IRON_NODE_CONSTRUCT:
            /* `T(args)` runs T's `init`. */
            name_method(k, ((const Iron_ExprNode *)node)->resolved_type, "init");
            break;
        default:
            break;
    }
    return true;
}

/* Everything about unit `u` but the stamps of the functions it names. */
static void read_unit(Iron_BorrowKeys *k, int u) {
    const Iron_BorrowFunc *fn = &k->funcs[u];
    const Iron_Node *d = fn->decl;
    uint64_t tokens = 0;
    const Iron_Directive *dirs = NULL;
    int dir_count = 0;
    const Iron_Type *ret = NULL;
    if (d->kind == IRON_NODE_FUNC_DECL) {
        const Iron_FuncDecl *fd = (const Iron_FuncDecl *)d;
        tokens = fd->token_hash;
        dirs = fd->directives;
        dir_count = fd->directive_count;
        ret = fd->resolved_return_type;
    } else if (d->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        tokens = md->token_hash;
        dirs = md->directives;
        dir_count = md->directive_count;
        ret = md->resolved_return_type;
    }
    k->cacheable[u] = tokens != 0 && !iron_borrow_structural_block_meets_global(d);
    k->cur = u;
    k->h = mix(mix(0x1b0c, iron_borrow_cache_rules_version()), tokens);
    k->h = mix_str(k->h, IRON_VERSION_STRING);
    k->h = mix_str(k->h, fn->name);
    k->h = mix_str(k->h, fn->summary);
    k->h = mix(k->h, summary_sig(iron_borrow_summary_of(k->summaries, d)));
    k->h = mix(k->h, (uint64_t)dir_count);
    for (int i = 0; i < dir_count; i++) {
        k->h = mix_str(k->h, dirs[i].key);
        k->h = mix_str(k->h, dirs[i].value);
    }
    k->h = mix(k->h, type_sig(k, ret, 0));
    Iron_Visitor v = { k, key_visit, NULL };
    k->cur_has_task = false;
    const Iron_Node *const *sites = NULL;
    int site_count = iron_thread_sites_in(k->program, &d->span, &sites);
    for (int i = 0; i < site_count; i++) hmput(k->promises, sites[i], 0);
    iron_ast_walk((Iron_Node *)d, &v);
    hmfree(k->promises);
    k->promises = NULL;
    /* The thread rule asks which globals any function writes, and labels
     * the write: a function that starts a task depends on all of them. */
    if (k->cur_has_task) {
        if (!k->global_writes_known) {
            k->global_writes = iron_borrow_global_writes_hash(k->program, k->summaries);
            k->global_writes_known = true;
        }
        k->h = mix(k->h, k->global_writes);
        /* And what interface values and closures reach. */
        if (!k->hidden_reach_known) {
            k->hidden_reach = iron_borrow_hidden_reach_hash(k->program, k->summaries);
            k->hidden_reach = mix(k->hidden_reach, iron_borrow_interface_locks_hash(k->program));
            k->hidden_reach_known = true;
        }
        k->h = mix(k->h, k->hidden_reach);
        /* And what its loops do in the bodies of what they call (#3818). */
        k->h = mix(k->h, iron_borrow_turn_run_hash(k->summaries, k->program, d));
    }
    k->local[u] = k->h;
}

/* ── Order: strongly connected components, callees first (Tarjan) ────────── */

typedef struct {
    Iron_BorrowKeys *k;
    int *index, *low, *stack;
    int *path, *edge;      /* the search's own stack: a unit and its next edge */
    bool *on_stack;
    int next, top, placed;
} Scc;

static int int_cmp(const void *a, const void *b) {
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

/* One group is complete: `u` and what is above it on the stack. */
static void scc_close(Scc *s, int u) {
    Iron_BorrowKeys *k = s->k;
    int g = k->group_count++;
    k->group_start[g] = s->placed;
    for (;;) {
        int w = s->stack[--s->top];
        s->on_stack[w] = false;
        k->group_of[w] = g;
        k->order[s->placed++] = w;
        if (w == u) break;
    }
    k->group_start[g + 1] = s->placed;
    /* Members in declaration order: a key must not depend on the order the
     * search happened to reach them in. */
    int *m = &k->order[k->group_start[g]];
    int n = s->placed - k->group_start[g];
    if (n > 1) qsort(m, (size_t)n, sizeof(int), int_cmp);
    for (int i = 0; i < n; i++) k->ordinal[m[i]] = i;
}

/* The search from `root`, with its own stack: a chain of calls as long as
 * the program has functions must not be as deep in the compiler's. */
static void scc_visit(Scc *s, int root) {
    Iron_BorrowKeys *k = s->k;
    int depth = 0;
    s->path[depth] = root;
    s->edge[depth] = 0;
    s->index[root] = s->low[root] = s->next++;
    s->stack[s->top++] = root;
    s->on_stack[root] = true;
    while (depth >= 0) {
        int u = s->path[depth];
        if (s->edge[depth] < (int)arrlen(k->edges[u])) {
            int w = k->edges[u][s->edge[depth]++];
            if (s->index[w] < 0) {
                depth++;
                s->path[depth] = w;
                s->edge[depth] = 0;
                s->index[w] = s->low[w] = s->next++;
                s->stack[s->top++] = w;
                s->on_stack[w] = true;
            } else if (s->on_stack[w] && s->index[w] < s->low[u]) {
                s->low[u] = s->index[w];
            }
            continue;
        }
        if (s->low[u] == s->index[u]) scc_close(s, u);
        depth--;
        if (depth >= 0 && s->low[u] < s->low[s->path[depth]]) s->low[s->path[depth]] = s->low[u];
    }
}

static const char *unit_method_name(const Iron_Node *d) {
    if (d->kind != IRON_NODE_METHOD_DECL) return NULL;
    const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
    return md->is_drop ? "drop" : md->is_copy ? "copy" : md->method_name;
}

Iron_BorrowKeys *iron_borrow_keys_build(Iron_Program *program, Iron_BorrowFunc *funcs,
                                        int count,
                                        const struct Iron_BorrowSummaries *summaries,
                                        Iron_Arena *arena) {
    if (!program || !funcs || count <= 0) return NULL;
    Iron_BorrowKeys *k = (Iron_BorrowKeys *)calloc(1, sizeof(*k));
    if (!k) return NULL;
    k->program = program;
    k->funcs = funcs;
    k->count = count;
    k->arena = arena;
    k->summaries = summaries;
    k->cut_low = INT_MAX;
    size_t n = (size_t)count;
    k->local = (uint64_t *)calloc(n, sizeof(uint64_t));
    k->cacheable = (bool *)calloc(n, sizeof(bool));
    k->edges = (int **)calloc(n, sizeof(int *));
    k->same_method = (int *)calloc(n, sizeof(int));
    k->group_of = (int *)calloc(n, sizeof(int));
    k->group_start = (int *)calloc(n + 1, sizeof(int));
    k->order = (int *)calloc(n, sizeof(int));
    k->ordinal = (int *)calloc(n, sizeof(int));
    k->group_hash = (uint64_t *)calloc(n, sizeof(uint64_t));
    k->group_hashed = (bool *)calloc(n, sizeof(bool));
    Scc s;
    memset(&s, 0, sizeof(s));
    s.k = k;
    s.index = (int *)malloc(n * sizeof(int));
    s.low = (int *)calloc(n, sizeof(int));
    s.stack = (int *)calloc(n, sizeof(int));
    s.on_stack = (bool *)calloc(n, sizeof(bool));
    s.path = (int *)calloc(n, sizeof(int));
    s.edge = (int *)calloc(n, sizeof(int));
    if (!k->local || !k->cacheable || !k->edges || !k->same_method || !k->group_of ||
        !k->group_start || !k->order || !k->ordinal || !k->group_hash || !k->group_hashed ||
        !s.index || !s.low || !s.stack || !s.on_stack || !s.path || !s.edge) {
        free(s.index); free(s.low); free(s.stack); free(s.on_stack); free(s.path); free(s.edge);
        iron_borrow_keys_free(k);
        return NULL;
    }
    for (int i = 0; i < program->decl_count + program->prelude_decl_count; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d) continue;
        bool block = iron_borrow_decl_is_library_block(d) ||
                     (d->kind == IRON_NODE_FUNC_DECL &&
                      iron_origin_is_stub_changes_types(d->span.filename, ((const Iron_FuncDecl *)d)->name));
        if (block) k->library_blocks = mix(mix(k->library_blocks, 0xb10c), iron_borrow_structural_effects_hash(d));
    }
    for (int u = 0; u < count; u++) {
        const Iron_Node *d = funcs[u].decl;
        hmput(k->unit_of, d, u);
        k->same_method[u] = -1;
        if (d->kind != IRON_NODE_METHOD_DECL) continue;
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        const char *method = unit_method_name(d);
        if (!method) continue;
        if (md->type_name) {
            hmput(k->by_name, method_id(md->type_name, method), u);
            if (md->is_drop) hmput(k->drop_types, mix_str(0, md->type_name), 1);
        }
        uint64_t id = mix_str(0, method);
        ptrdiff_t at = hmgeti(k->by_method, id);
        if (at >= 0) k->same_method[u] = k->by_method[at].value;
        hmput(k->by_method, id, u);
    }

    /* A function without a body is never keyed: what its callers read of
     * it is callee_sig's. A global initializer is always analyzed. */
    for (int u = 0; u < count; u++) {
        const Iron_Node *d = funcs[u].decl;
        if (funcs[u].stamp == IRON_BORROW_STAMP_FOREIGN) continue;
        if (d->kind == IRON_NODE_FUNC_DECL || d->kind == IRON_NODE_METHOD_DECL) read_unit(k, u);
    }

    for (int u = 0; u < count; u++) s.index[u] = -1;
    for (int u = 0; u < count; u++)
        if (s.index[u] < 0) scc_visit(&s, u);
    free(s.index); free(s.low); free(s.stack); free(s.on_stack); free(s.path); free(s.edge);
    if (k->truncated) memset(k->cacheable, 0, n * sizeof(bool));
    return k;
}

void iron_borrow_keys_free(Iron_BorrowKeys *k) {
    if (!k) return;
    for (int u = 0; k->edges && u < k->count; u++) arrfree(k->edges[u]);
    iron_method_index_free(k->methods);
    hmfree(k->unit_of);
    hmfree(k->by_name);
    hmfree(k->by_method);
    hmfree(k->drop_types);
    hmfree(k->promises);
    free(k->same_method);
    hmfree(k->type_memo);
    hmfree(k->decl_memo);
    arrfree(k->open);
    free(k->local); free(k->cacheable); free(k->edges);
    free(k->group_of); free(k->group_start); free(k->order);
    free(k->ordinal); free(k->group_hash); free(k->group_hashed);
    free(k);
}

int iron_borrow_keys_group_count(const Iron_BorrowKeys *k) { return k ? k->group_count : 0; }

const int *iron_borrow_keys_group(const Iron_BorrowKeys *k, int g, int *n) {
    *n = k->group_start[g + 1] - k->group_start[g];
    return &k->order[k->group_start[g]];
}

bool iron_borrow_keys_cacheable(const Iron_BorrowKeys *k, int u) { return k->cacheable[u]; }

static bool layout_visit(Iron_Visitor *v, Iron_Node *node) {
    uint64_t *st = (uint64_t *)v->ctx;   /* [0] the hash, [1] the first line */
    uint32_t base = (uint32_t)st[1];
    st[0] = mix(st[0], ((uint64_t)(node->span.line - base) << 32) | node->span.col);
    st[0] = mix(st[0], ((uint64_t)(node->span.end_line - base) << 32) | node->span.end_col);
    return true;
}

/* Only a result with violations has positions to keep right, so this is
 * computed when one is stored or found, not for every function. */
uint64_t iron_borrow_key_layout(const Iron_BorrowKeys *k, int u) {
    const Iron_Node *d = k->funcs[u].decl;
    uint64_t st[2] = { 0x1a70, d->span.line };
    Iron_Visitor v = { st, layout_visit, NULL };
    iron_ast_walk((Iron_Node *)d, &v);
    /* A message may quote the line of a callee that causes it. */
    for (ptrdiff_t e = 0; e < arrlen(k->edges[u]); e++) {
        const Iron_Node *callee = k->funcs[k->edges[u][e]].decl;
        st[0] = summary_causes(iron_borrow_summary_of(k->summaries, callee), st[0]);
        /* Or the line of its contract (borrow_contract.h). */
        const Iron_BorrowSummary *contract = iron_borrow_summary_contract_of(k->summaries, callee);
        if (contract) st[0] = summary_causes(contract, mix(st[0], 0xc0de));
    }
    return st[0] ? st[0] : 1;
}

uint64_t iron_borrow_key(const Iron_BorrowKeys *k, int u) {
    int g = k->group_of[u];
    /* What the members of a group share is hashed once, when the first of
     * them is asked for: the stamps of what the group calls outside itself
     * are known by then (callees first), and a ring of n functions would
     * otherwise cost n times the group for each of its n members. */
    if (!k->group_hashed[g]) {
        int n;
        const int *members = iron_borrow_keys_group(k, g, &n);
        uint64_t h = mix(0x6b6579, (uint64_t)n);
        h = mix(h, k->library_blocks);
        for (int i = 0; i < n; i++) {
            int m = members[i];
            h = mix(h, k->local[m]);
            for (ptrdiff_t e = 0; e < arrlen(k->edges[m]); e++) {
                int w = k->edges[m][e];
                /* A member's stamp follows from the group's own key: say
                 * which member it is. */
                if (k->group_of[w] == g) h = mix(h, 0x100u + (uint64_t)k->ordinal[w]);
                else h = mix(h, (uint64_t)k->funcs[w].stamp);
            }
        }
        k->group_hash[g] = h;
        k->group_hashed[g] = true;
    }
    return mix(k->group_hash[g], (uint64_t)k->ordinal[u]);
}
