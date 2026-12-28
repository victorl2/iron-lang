#define IRON_STRING_COUNT_FUNCTIONS   /* the two functions are defined here */
#include "runtime/iron_sched.h"
#include "iron_runtime.h"
#include "runtime/iron_rc_page.h"
#include <stdatomic.h>   /* string / list refcounts are C11 atomics on every platform */
#include "runtime/iron_panic.h"  /* Phase 19-02: iron_panic_init_from_env */

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>

/* stb_ds hash map — STB_DS_IMPLEMENTATION is in src/util/stb_ds_impl.c */
#include "vendor/stb_ds.h"

/* A heap string's characters are shared by every copy of the value: the
 * allocations have their own atomic count. Immutable paged strings use the
 * count on their bounded backing page. The last release frees the allocation
 * or page. Interned literals belong to the runtime. */
typedef struct {
    _Atomic uint64_t rc;
    uint32_t         capacity;   /* a string is shorter than 4 GiB */
    _Atomic uint32_t chars;      /* 0: not counted yet */
} IronStrHdr;

/* A new heap string is not counted (#3397): most programs read, cut and
 * write text without asking how many characters it has. Its value says
 * IRON_STRING_COUNT_UNKNOWN, and the first iron_string_codepoint_count puts
 * the number in the block, where every copy of the value finds it. Threads
 * that share the string may count it at the same time: they store the same
 * number, and nothing else is published by it, so relaxed order is enough.
 *
 * All values of one block that say "unknown" have the same length, so one
 * number serves them: only iron_string_concat_append makes a longer value in
 * the same block, and that one carries its count. */

static char *iron__str_alloc(size_t byte_len, const char *where) {
    /* The length of a string is a 32-bit field (and UINT32_MAX marks a
     * character count not taken yet): a longer string would silently keep
     * only the low 32 bits of its length. Every heap string is allocated
     * here, so this is the one place that refuses it. */
    if (byte_len >= (size_t)UINT32_MAX)
        iron_oom_abort("iron_string.c: string longer than 4 GiB");
    IronStrHdr *h = (IronStrHdr *)malloc(sizeof(IronStrHdr) + byte_len + 1);
    if (!h) iron_oom_abort(where);
    atomic_init(&h->rc, 1);
    atomic_init(&h->chars, 0);
    h->capacity = 0;
    return (char *)(h + 1);
}

static inline IronStrHdr *iron__str_hdr(const Iron_String *s) {
    return ((IronStrHdr *)s->heap.data) - 1;
}

static inline bool iron__str_counted(const Iron_String *s) {
    return (s->heap.flags & 0x01) && !(s->heap.flags & 0x02);
}

static void iron__str_free(Iron_String *s) {
    if (s->heap.flags & IRON_STRING_PAGED) iron_page_release(iron_string_storage_page(s));
    else {
        IRON_VIEW_FREE_CHECK(iron__str_hdr(s));
        free(iron__str_hdr(s));
    }
}

/* ── Intern table ────────────────────────────────────────────────────────── */

/* Key: heap-allocated C string (owned by the table)
 * Value: the interned Iron_String (which points into the same key buffer) */
static struct { char *key; Iron_String value; } *s_intern_table = NULL;
/* Interned strings that hold a zero byte (`"a\0b"`, #453): the table
 * above is keyed by C string, which would make them equal to their prefix.
 * They are rare (literals with `\0` or `\x00`), so a list searched by
 * length and bytes keeps them apart. */
static Iron_String *s_intern_bin = NULL;

static iron_mutex_t s_intern_lock;
static iron_once_t s_intern_once = IRON_ONCE_INIT;
static void iron__init_intern_lock(void) {
    IRON_MUTEX_INIT(s_intern_lock);
}
static inline void iron__ensure_intern_lock(void) {
    iron_once(&s_intern_once, iron__init_intern_lock);
}

/* ── UTF-8 helpers ───────────────────────────────────────────────────────── */

/* How many of the bytes from `d`, in whole blocks, come before the first
 * block that holds a byte which is not ASCII. The fixed inner loop compiles
 * to vector instructions. */
#define ASCII_BLOCK 64
static size_t ascii_blocks(const char *d, size_t n) {
    size_t i = 0;
    for (; n - i >= ASCII_BLOCK; i += ASCII_BLOCK) {
        unsigned char any = 0;
        for (size_t k = 0; k < ASCII_BLOCK; k++) any |= (unsigned char)d[i + k];
        if (any & 0x80) break;
    }
    return i;
}

/* Vectors of bytes that can be interleaved: clang, and GCC from 12. */
#if defined(__clang__) || (defined(__GNUC__) && __GNUC__ >= 12)
#define CODEPOINT_CHUNKS 1

/* How many bytes the sequence of this lead byte has. A byte that leads none
 * counts as four, as in the loop of walk_codepoints. The number is a digit
 * of the constant, by the high half of the byte. */
static inline size_t codepoint_step(char lead) {
    return (size_t)(UINT64_C(0x4322444411111111) >> (((unsigned char)lead >> 4) * 4)) & 7;
}

typedef unsigned char TextBlock __attribute__((vector_size(16)));

/* Sixteen rows of sixteen bytes become its columns: four times over, row k
 * is interleaved with row k + 8. */
static inline void text_transpose(TextBlock *rows) {
    for (int round = 0; round < 4; round++) {
        TextBlock out[16];
        for (size_t k = 0; k < 8; k++) {
            TextBlock a = rows[k], b = rows[k + 8];
            out[2 * k] = __builtin_shufflevector(a, b, 0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21,
                                                 6, 22, 7, 23);
            out[2 * k + 1] = __builtin_shufflevector(a, b, 8, 24, 9, 25, 10, 26, 11, 27, 12, 28,
                                                     13, 29, 14, 30, 15, 31);
        }
        memcpy(rows, out, sizeof(out));
    }
}

/* The characters of the CODEPOINT_CHUNK bytes at `d`, from byte `*at` on;
 * `*at` becomes where the first character after them starts, from their end.
 *
 * Where a character starts depends on the one before, so a plain walk waits
 * for every byte it reads, and on binary data guesses most of its branches
 * wrong. Here one walk goes through each part of the chunk, as if a
 * character started at the part's first byte, sixteen parts to a vector,
 * and a walk is one number: how many bytes of its character are still to
 * come. Two walks that meet stay together from there, and they soon do:
 * what is left is to walk from the real start of each part until its walk
 * is met, and to take the difference. */
#define CODEPOINT_GROUPS 4
#define CODEPOINT_PARTS  (16 * CODEPOINT_GROUPS)
#define CODEPOINT_PART   256
#define CODEPOINT_CHUNK  (CODEPOINT_PARTS * CODEPOINT_PART)
static size_t chunk_codepoints(const char *d, size_t *at) {
    unsigned char left[CODEPOINT_PARTS];   /* past the end of the part */
    uint32_t steps[CODEPOINT_PARTS] = { 0 };
    for (size_t g = 0; g < CODEPOINT_GROUPS; g++) {
        const char *group = d + g * 16 * CODEPOINT_PART;
        TextBlock to_come = { 0 };
        for (size_t from = 0; from < CODEPOINT_PART; from += 128) {
            TextBlock starts = { 0 };      /* at most 128 */
            for (size_t r = from; r < from + 128; r += 16) {
                TextBlock text[16];
                for (size_t k = 0; k < 16; k++) memcpy(&text[k], group + k * CODEPOINT_PART + r, 16);
                text_transpose(text);
                for (size_t k = 0; k < 16; k++) {
                    TextBlock ch = text[k];
                    TextBlock lead = (TextBlock)(to_come == 0);
                    TextBlock follow = ((TextBlock)(ch >= 0x80) & 3) -
                                       ((TextBlock)((ch & 0xE0) == 0xC0) & 2) -
                                       ((TextBlock)((ch & 0xF0) == 0xE0) & 1);
                    starts -= lead;
                    to_come = (lead & follow) | (~lead & (to_come - 1));
                }
            }
            unsigned char n[16];
            memcpy(n, &starts, 16);
            for (size_t k = 0; k < 16; k++) steps[16 * g + k] += n[k];
        }
        memcpy(left + 16 * g, &to_come, 16);
    }
    size_t count = 0, real = *at;
    for (size_t k = 0; k < CODEPOINT_PARTS; k++) {
        const char *part = d + k * CODEPOINT_PART;
        size_t walked = 0;
        while (real != walked && (real < CODEPOINT_PART || walked < CODEPOINT_PART)) {
            if (real < walked) {
                real += codepoint_step(part[real]);
                count++;
            } else {
                walked += codepoint_step(part[walked]);
                count--;
            }
        }
        count += steps[k];
        /* Met: this walk ends where the other did. */
        if (real == walked) real = CODEPOINT_PART + left[k];
        real -= CODEPOINT_PART;
    }
    *at = real;
    return count;
}
#endif /* CODEPOINT_CHUNKS */

/* Counts the characters of `d` from byte `start`. Each step goes over the
 * whole sequence its lead byte announces, also when the text ends before
 * the sequence does; `*over` is how far the last step went past the end. */
static void walk_codepoints(const char *d, size_t n, size_t start,
                            size_t *count, size_t *over) {
    size_t c = 0, i = start;
    while (i < n) {
        /* A step of one byte per character, for as long as all are ASCII. */
        size_t ascii = ascii_blocks(d + i, n - i);
        c += ascii;
        i += ascii;
#ifdef CODEPOINT_CHUNKS
        if (n - i >= CODEPOINT_CHUNK) {
            size_t next = 0;
            c += chunk_codepoints(d + i, &next);
            i += CODEPOINT_CHUNK + next;
            continue;
        }
#endif
        size_t stop = n - i > ASCII_BLOCK ? i + ASCII_BLOCK : n;
        while (i < stop) {
            unsigned char ch = (unsigned char)d[i];
            if      ((ch & 0x80) == 0x00) i += 1;
            else if ((ch & 0xE0) == 0xC0) i += 2;
            else if ((ch & 0xF0) == 0xE0) i += 3;
            else                          i += 4;
            c++;
        }
    }
    *count = c;
    *over = i > n ? i - n : 0;
}

static size_t count_codepoints(const char *data, size_t byte_len) {
    size_t count, over;
    walk_codepoints(data, byte_len, 0, &count, &over);
    return count;
}

/* ── Iron_String construction ────────────────────────────────────────────── */

Iron_String iron_string_from_cstr(const char *cstr, size_t byte_len) {
    Iron_String s;
    memset(&s, 0, sizeof(s));

    if (byte_len <= IRON_STRING_SSO_MAX) {
        /* Inline / SSO path.
         * sso.data has IRON_STRING_SSO_MAX+1 slots, so data[byte_len] is valid
         * even when byte_len == IRON_STRING_SSO_MAX. */
        if (cstr && byte_len > 0) {
            memcpy(s.sso.data, cstr, byte_len);
        }
        s.sso.data[byte_len] = '\0';
        s.sso.len = (uint8_t)byte_len;
    } else {
        /* Heap path */
        /* FIX-02: replace Phase 65 silent-truncation fallback with iron_oom_abort
         * for consistent OOM reporting (AUDIT-06 §21). */
        /* FIX-03 / AUDIT-04 §10: SAFETY — cross-reference. Phase 65 audit row
         * §4.10 flagged the silent SSO-truncation fallback on OOM as
         * "caller cannot detect truncation". That fallback was REMOVED in
         * Phase 67-06 (commit 85e925c) — the path now calls iron_oom_abort
         * with a named location literal, so a grep of stderr during any
         * OOM run pinpoints this exact site. Row 10 is closed by that
         * earlier FIX-02 edit; no additional work required. */
        char *buf = iron__str_alloc(byte_len, "iron_string.c:iron_string_from_cstr");
        memcpy(buf, cstr, byte_len);
        buf[byte_len] = '\0';
        s.heap.data            = buf;
        s.heap.byte_length     = (uint32_t)byte_len;
        s.heap.codepoint_count = IRON_STRING_COUNT_UNKNOWN;
        s.heap.flags           = 0x01; /* is_heap */
    }
    return s;
}

/* A string of `byte_len` bytes that the caller fills through `*bytes`
 * before the value is used, so a producer (a digest, a cipher, a decoder)
 * writes its output in place instead of into a scratch buffer that is then
 * copied. `*s` must stay where it is until iron_string_seal_bytes: an
 * inline string's bytes live inside the struct. */
void iron_string_alloc_bytes(Iron_String *s, size_t byte_len, char **bytes) {
    memset(s, 0, sizeof(*s));
    if (byte_len <= IRON_STRING_SSO_MAX) {
        s->sso.len = (uint8_t)byte_len;
        *bytes = s->sso.data;
        return;
    }
    char *buf = iron__str_alloc(byte_len, "iron_string.c:iron_string_alloc_bytes");
    buf[byte_len] = '\0';
    s->heap.data        = buf;
    s->heap.byte_length = (uint32_t)byte_len;
    s->heap.codepoint_count = IRON_STRING_COUNT_UNKNOWN;
    s->heap.flags       = 0x01; /* is_heap */
    *bytes = buf;
}

void iron_string_alloc_paged(Iron_String *s, size_t len, char **dst, IronRcPage **cursor) {
    if (cursor && len > IRON_STRING_SSO_MAX && len <= 2048) {
        void *page;
        char *data = iron_page_alloc(cursor, len + 1, &page);
        if (data) {
            *dst = data;
            iron_string_init_on_page(s, data, len, page, IRON_STRING_COUNT_UNKNOWN, 0);
            return;
        }
    }
    iron_string_alloc_bytes(s, len, dst);
}

/* Finishes a string from iron_string_alloc_bytes once its bytes are
 * written: keeps the first `byte_len` of them (no more than were
 * allocated). A heap string that shrank to the inline size moves inline,
 * the form every short string has. */
void iron_string_seal_bytes(Iron_String *s, size_t byte_len) {
    s->heap.flags &= (uint8_t)~(IRON_STRING_JSON_PLAIN | IRON_STRING_JSON_UTF8);
    if (s->heap.flags & 0x01) {
        if (byte_len > s->heap.byte_length) byte_len = s->heap.byte_length;
        if (byte_len <= IRON_STRING_SSO_MAX) {
            Iron_String small = iron_string_from_cstr(s->heap.data, byte_len);
            iron_string_release(s);
            *s = small;
            return;
        }
        s->heap.data[byte_len]  = '\0';
        s->heap.byte_length     = (uint32_t)byte_len;
        s->heap.codepoint_count = IRON_STRING_COUNT_UNKNOWN;
        if (!(s->heap.flags & IRON_STRING_PAGED))
            atomic_store_explicit(&iron__str_hdr(s)->chars, 0, memory_order_relaxed);
        return;
    }
    if (byte_len > s->sso.len) byte_len = s->sso.len;
    s->sso.len = (uint8_t)byte_len;
    s->sso.data[byte_len] = '\0';
}

Iron_String iron_string_from_literal(const char *lit, size_t byte_len) {
    Iron_String s = iron_string_from_cstr(lit, byte_len);
    return iron_string_intern(s);
}

/* ── Iron_String accessors ───────────────────────────────────────────────── */

const char *iron_string_cstr(const Iron_String *s) {
    if (s->heap.flags & 0x01) {
        return s->heap.data;
    }
    return s->sso.data;
}

const char *(iron_string_extern_arg)(const Iron_String *s, const char *site_file, int site_line) {
    const char *data = iron_string_cstr(s);
    size_t len = iron_string_byte_len(s);
    const char *zero = len ? (const char *)memchr(data, 0, len) : NULL;
    if (zero)
        iron_panic_extern_string_zero(site_file, site_line, (int64_t)(zero - data), (int64_t)len);
    return data;
}

size_t iron_string_byte_len(const Iron_String *s) {
    if (s->heap.flags & 0x01) {
        return (size_t)s->heap.byte_length;
    }
    return (size_t)s->sso.len;
}

size_t iron_string_codepoint_count(const Iron_String *s) {
    if (s->heap.flags & 0x01) {
        if (s->heap.codepoint_count != IRON_STRING_COUNT_UNKNOWN)
            return (size_t)s->heap.codepoint_count;
        /* A string on a page is at most 2 KiB and has no block of its own. */
        if (!iron__str_counted(s) || (s->heap.flags & IRON_STRING_PAGED))
            return count_codepoints(s->heap.data, (size_t)s->heap.byte_length);
        IronStrHdr *h = iron__str_hdr(s);
        size_t chars = atomic_load_explicit(&h->chars, memory_order_relaxed);
        if (chars == 0) {
            chars = count_codepoints(s->heap.data, (size_t)s->heap.byte_length);
            atomic_store_explicit(&h->chars, (uint32_t)chars, memory_order_relaxed);
        }
        return chars;
    }
    /* SSO: count on demand (strings <= 23 bytes, cheap) */
    return count_codepoints(s->sso.data, (size_t)s->sso.len);
}

bool (iron_string_equals)(const Iron_String *a, const Iron_String *b) {
    size_t la = iron_string_byte_len(a);
    size_t lb = iron_string_byte_len(b);
    if (la != lb) return false;
    return memcmp(iron_string_cstr(a), iron_string_cstr(b), la) == 0;
}

/* Lexicographic order by bytes, which for UTF-8 is code point order.
 * Returns <0, 0 or >0 like memcmp. */
int iron_string_compare(const Iron_String *a, const Iron_String *b) {
    size_t la = iron_string_byte_len(a);
    size_t lb = iron_string_byte_len(b);
    int c = memcmp(iron_string_cstr(a), iron_string_cstr(b), la < lb ? la : lb);
    if (c != 0) return c;
    return (la > lb) - (la < lb);
}

Iron_String iron_string_concat(const Iron_String *a, const Iron_String *b) {
    /* Phase 96 STR-01: defense-in-depth NULL guard — the compiler-side
     * lowering at hir_lower.c always emits two valid Iron_String pointers,
     * but partial chains and future generated-call paths may insert NULL
     * for "empty operand" without an extra null check. Treating NULL as
     * empty matches the CONTEXT.md "NULL operand = empty string" decision
     * and keeps the helper crash-free in isolation (test_string_concat.c).
     * The static const is zero-initialised: heap.flags = 0 (SSO variant)
     * with sso.len = 0, which iron_string_byte_len + iron_string_cstr
     * already handle correctly. */
    static const Iron_String iron_string_empty_const;
    if (!a) a = &iron_string_empty_const;
    if (!b) b = &iron_string_empty_const;

    size_t la    = iron_string_byte_len(a);
    size_t lb    = iron_string_byte_len(b);
    size_t total = la + lb;

    if (total <= IRON_STRING_SSO_MAX) {
        Iron_String s;
        memset(&s, 0, sizeof(s));
        memcpy(s.sso.data,      iron_string_cstr(a), la);
        memcpy(s.sso.data + la, iron_string_cstr(b), lb);
        s.sso.data[total] = '\0';
        s.sso.len         = (uint8_t)total;
        return s;
    }

    /* The length is 32 bits: a longer result would be cut silently. */
    if (total >= (size_t)UINT32_MAX)
        iron_oom_abort("iron_string_concat: string longer than 4 GiB");
    /* FIX-02: replace Phase 65 silent empty-string fallback with iron_oom_abort. */
    char *buf = iron__str_alloc(total, "iron_string.c:iron_string_concat");
    memcpy(buf,      iron_string_cstr(a), la);
    memcpy(buf + la, iron_string_cstr(b), lb);
    buf[total] = '\0';

    Iron_String s;
    memset(&s, 0, sizeof(s));
    s.heap.data            = buf;
    s.heap.byte_length     = (uint32_t)total;
    s.heap.codepoint_count = IRON_STRING_COUNT_UNKNOWN;
    s.heap.flags           = 0x01; /* is_heap */
    return s;
}

/* ── Appending ───────────────────────────────────────────────────────────
 * `s += t` (#597). iron_string_concat allocates exactly and copies both
 * sides, so building a string piece by piece was quadratic. The appended
 * result here is allocated with room to grow (the capacity is kept in the
 * header's spare word), and when the left side is the only reference to
 * its buffer and the new bytes fit, they are written in place: the result
 * shares the buffer (one more reference), and the caller's release of the
 * old value then leaves the result as the buffer's only owner. The old
 * value's view is unchanged (its length did not change); nothing else can
 * see the buffer.
 *
 * The character count stays exact and incremental: walk_codepoints steps
 * over a whole sequence from each lead byte, so a string whose last
 * sequence is cut short makes the walk end past its last byte. The heap
 * string's spare byte _padding[0] records that overshoot (0x80 | bytes)
 * for strings made here; for any other string it is computed once. */
Iron_String iron_string_concat_append(const Iron_String *a, const Iron_String *b) {
    static const Iron_String empty_const;
    if (!a) a = &empty_const;
    if (!b) b = &empty_const;
    size_t la = iron_string_byte_len(a), lb = iron_string_byte_len(b);
    size_t total = la + lb;
    if (total <= IRON_STRING_SSO_MAX) return iron_string_concat(a, b);
    if (total >= (size_t)UINT32_MAX)
        iron_oom_abort("iron_string_concat_append: string longer than 4 GiB");
    const char *ad = iron_string_cstr(a);
    const char *bd = iron_string_cstr(b);

    /* characters of the result: those of a, then b walked from where a's
     * last step ended */
    size_t ca, over;
    bool a_heap = (a->heap.flags & 0x01) != 0;
    if (a_heap && a->heap.codepoint_count != IRON_STRING_COUNT_UNKNOWN &&
        (a->heap._padding[0] & 0x80)) {
        ca = a->heap.codepoint_count;
        over = a->heap._padding[0] & 0x7f;
    } else {
        walk_codepoints(ad, la, 0, &ca, &over);
    }
    size_t cb, over2;
    if (over >= lb) { cb = 0; over2 = over - lb; }
    else walk_codepoints(bd, lb, over, &cb, &over2);
    size_t count = ca + cb;

    Iron_String s;
    if (iron__str_counted(a) && !(a->heap.flags & IRON_STRING_PAGED)) {
        IronStrHdr *h = iron__str_hdr(a);
        size_t cap = h->capacity ? (size_t)h->capacity : la;
        if (atomic_load_explicit(&h->rc, memory_order_acquire) == 1 && cap >= total) {
            memcpy(a->heap.data + la, bd, lb);
            a->heap.data[total] = '\0';
            atomic_fetch_add_explicit(&h->rc, 1, memory_order_relaxed);
            s = *a;
            s.heap.flags &= (uint8_t)~(IRON_STRING_JSON_PLAIN | IRON_STRING_JSON_UTF8);
            s.heap.byte_length     = (uint32_t)total;
            s.heap.codepoint_count = (uint32_t)count;
            s.heap._padding[0]     = (uint8_t)(0x80 | over2);
            return s;
        }
    }
    size_t cap = total < 2 * la ? 2 * la : total;
    if (cap < 64) cap = 64;
    if (cap >= (size_t)UINT32_MAX) cap = total;
    char *buf = iron__str_alloc(cap, "iron_string.c:iron_string_concat_append");
    (((IronStrHdr *)buf) - 1)->capacity = (uint32_t)cap;
    memcpy(buf, ad, la);
    memcpy(buf + la, bd, lb);
    buf[total] = '\0';
    memset(&s, 0, sizeof(s));
    s.heap.data            = buf;
    s.heap.byte_length     = (uint32_t)total;
    s.heap.codepoint_count = (uint32_t)count;
    s.heap._padding[0]     = (uint8_t)(0x80 | over2);
    s.heap.flags           = 0x01; /* is_heap */
    return s;
}

/* ── Interning ───────────────────────────────────────────────────────────── */

/* Thread-safety contract (WEB-RUNTIME-01):
 *
 * The intern table is protected by a single mutex `s_intern_lock` that
 * covers the entire shgeti/shput critical section. Lock initialization
 * uses `pthread_once` (POSIX) or `InitOnceExecuteOnce` (Win32), both of
 * which provide sequentially-consistent happens-before for first-reader
 * visibility of the mutex.
 *
 * Under Emscripten + SharedArrayBuffer + -pthread:
 *   - Worker threads calling iron_string_intern() block on
 *     pthread_mutex_lock, which maps to Atomics.wait. This is permitted
 *     on non-main (Web Worker) threads.
 *   - The main browser thread calls iron_string_intern() indirectly only
 *     via iron_runtime_init() at program start, before any worker spawn.
 *     That lock acquire is uncontested and returns immediately, which is
 *     safe on the main thread (no actual Atomics.wait suspension).
 *   - PROXY_TO_PTHREAD is a forbidden emcc flag (WEB-BUILD-07), so
 *     iron_runtime_init genuinely runs on the browser main thread; the
 *     uncontested-at-init invariant is enforced by compile-time flag
 *     policy.
 *
 * A double-checked read path using IRON_ATOMIC_LOAD on a snapshot pointer
 * is NOT required: the single-mutex pattern is race-free. This invariant
 * is empirically verified by tests/unit/test_string_intern_race.c under
 * ThreadSanitizer. If that test ever reports a data race, THIS COMMENT
 * IS WRONG and a DCL upgrade is required — see CONTEXT.md for the
 * upgrade playbook.
 */
/* FIX-03 / AUDIT-04 §11: iron_string_intern OWNERSHIP CONTRACT.
 *
 * iron_string_intern takes ownership of the input Iron_String's heap
 * allocation (`s.heap.data` when s.heap.flags & 0x01 is set AND the
 * is_interned bit 0x02 is NOT yet set). If the input's content is already
 * present in the intern table, this function frees the input's heap.data
 * and returns the existing interned copy — the caller MUST NOT retain any
 * pointer derived from `s.heap.data` (such as a prior `iron_string_cstr(&s)`
 * result) after this call, because that pointer is a use-after-free.
 *
 * Callers MUST discard the input Iron_String value after interning and use
 * the returned Iron_String instead. The Iron compiler's string-literal
 * interning path (iron_string_from_literal in this file) already follows
 * this contract: it assigns the return value to the same local and
 * immediately uses that returned value. Any future caller that wants to
 * keep both the input and the interned copy around must copy the input's
 * bytes into a fresh Iron_String FIRST and then intern the copy.
 *
 * This comment makes the pre-existing runtime contract grep-visible. No
 * code change — the contract is enforced by convention on every Iron
 * string-literal path, not by runtime assertion (an assertion would
 * require modifying s, but s is a by-value Iron_String argument, so any
 * mutation dies with the function call). */
Iron_String iron_string_intern(Iron_String s) {
    const char *cstr = iron_string_cstr(&s);
    size_t      blen = iron_string_byte_len(&s);
    /* An interned string is never freed and may have no block (a literal in
     * static storage): its count is in the value. */
    if (blen > IRON_STRING_SSO_MAX)
        s.heap.codepoint_count = (uint32_t)iron_string_codepoint_count(&s);

    iron__ensure_intern_lock();
    IRON_MUTEX_LOCK(s_intern_lock);

    if (blen > 0 && memchr(cstr, 0, blen) != NULL) {
        for (ptrdiff_t bi = 0; bi < arrlen(s_intern_bin); bi++) {
            Iron_String *e = &s_intern_bin[bi];
            if (iron_string_byte_len(e) == blen &&
                memcmp(iron_string_cstr(e), cstr, blen) == 0) {
                Iron_String existing = *e;
                IRON_MUTEX_UNLOCK(s_intern_lock);
                if (iron__str_counted(&s)) iron_string_release(&s);
                return existing;
            }
        }
        Iron_String bin = s;
        if (blen > IRON_STRING_SSO_MAX) bin.heap.flags |= 0x02;
        arrput(s_intern_bin, bin);
        IRON_MUTEX_UNLOCK(s_intern_lock);
        return bin;
    }

    ptrdiff_t idx = shgeti(s_intern_table, cstr);
    if (idx >= 0) {
        Iron_String existing = s_intern_table[idx].value;
        IRON_MUTEX_UNLOCK(s_intern_lock);
        /* FIX-03 / AUDIT-04 §11: free the heap allocation of the input
         * string if not yet interned. After this point `cstr` (computed
         * above from &s.heap.data) is dangling; DO NOT touch it again in
         * this function, and callers MUST discard their local copy of s. */
        if (iron__str_counted(&s)) iron_string_release(&s);
        return existing;
    }

    /* New entry — build an interned copy */
    Iron_String interned;
    memset(&interned, 0, sizeof(interned));

    if (blen <= IRON_STRING_SSO_MAX) {
        interned = s; /* already inline */
    } else {
        /* Heap string: mark as interned (intern table key owns a separate copy) */
        interned = s;
        interned.heap.flags |= 0x02;
    }

    shput(s_intern_table, cstr, interned);

    IRON_MUTEX_UNLOCK(s_intern_lock);
    return interned;
}

void iron_string_retain(const Iron_String *s) {
    if (!s || !iron__str_counted(s)) return;
    if (s->heap.flags & IRON_STRING_PAGED) iron_page_retain(iron_string_storage_page(s));
    else (void)IRON_ATOMIC_U64_FETCH_ADD_RELAXED(iron__str_hdr(s)->rc, 1);
}

void iron_string_release(Iron_String *s) {
    if (!s) return;
    if (iron__str_counted(s) && (s->heap.flags & IRON_STRING_PAGED)) {
        iron_page_release(iron_string_storage_page(s));
    } else if (iron__str_counted(s)) {
        IRON_HB_BEFORE(&iron__str_hdr(s)->rc);
        uint64_t prev = IRON_ATOMIC_U64_FETCH_SUB_RELEASE(iron__str_hdr(s)->rc, 1);
        if (prev == 1) {
            IRON_ATOMIC_FENCE_ACQUIRE();
            IRON_HB_AFTER(&iron__str_hdr(s)->rc);
            iron__str_free(s);
        }
    } else if (!(s->heap.flags & 0x01)) {
        /* The text lies in the String itself: a view of it would go on with
         * the bytes of the next value (#3004). */
        IRON_VIEW_TEXT_CHECK(s, sizeof *s);
    }
    memset(s, 0, sizeof(*s));
}

/* Forward declarations for the thread subsystem (implemented in iron_threads.c) */
void iron_threads_init(void);
void iron_threads_shutdown(void);

/* ── Runtime lifecycle ───────────────────────────────────────────────────── */

/* Stored during iron_runtime_init for later access by iron_os_args().
 * Windows reads the arguments from the process's own command line. */
#ifndef _WIN32
static int    s_iron_argc = 0;
static char **s_iron_argv = NULL;
#endif

#ifdef _WIN32
int  iron_os_utf8_args(char ***out);            /* iron_os.c */
void iron_os_utf8_args_free(char **v, int n);
#endif

Iron_List_Iron_String iron_runtime_args(void) {
    Iron_List_Iron_String args = Iron_List_Iron_String_create();
#ifdef _WIN32
    char **v = NULL;
    int n = iron_os_utf8_args(&v);
    for (int i = 1; i < n; i++)
        if (v[i]) Iron_List_Iron_String_push(&args, iron_string_from_cstr(v[i], strlen(v[i])));
    iron_os_utf8_args_free(v, n);
#else
    for (int i = 1; i < s_iron_argc; i++)
        if (s_iron_argv && s_iron_argv[i])
            Iron_List_Iron_String_push(&args, iron_string_from_cstr(s_iron_argv[i],
                                                                   strlen(s_iron_argv[i])));
#endif
    return args;
}

void iron_runtime_init(int argc, char **argv) {
#ifdef _WIN32
    (void)argc;
    (void)argv;
#else
    s_iron_argc = argc;
    s_iron_argv = argv;
#endif
    /* glibc otherwise creates up to eight arenas per CPU. Configure its
     * bounded default before the runtime creates any worker threads. */
    iron_allocator_init();
    /* The thread whose Time.sleep a trapped signal ends (iron_os.c). */
    iron_os_note_main_thread();
    /* Before the first lock is taken and the first thread starts. */
    iron_sched_init_from_env();
    iron__ensure_intern_lock();
    IRON_MUTEX_LOCK(s_intern_lock);
    if (s_intern_table == NULL) {
        sh_new_strdup(s_intern_table);
    }
    IRON_MUTEX_UNLOCK(s_intern_lock);
    iron_threads_init();

    /* Phase 19: heap-tracker allocation-id counter (debug builds use it
     * in IronAllocHdr; release builds set it for forward-compat).
     * Atomic init is idempotent across repeated iron_runtime_init calls
     * (unit-test harness pattern) per the existing s_intern_table /
     * iron_threads_init conventions in this file. */
    IRON_ATOMIC_U64_INIT(iron_alloc_id_counter, 0);

#ifdef IRON_DEBUG_ALLOCATOR
    /* Phase 31 GA1 (Plan 31-01): debug allocator init + atexit leak dump.
     * iron_debug_alloc_init() is idempotent (guards its own once-flag). The
     * atexit registration is guarded by a local once-flag so a repeated
     * iron_runtime_init in a unit-test harness does NOT double-register the
     * dump (atexit has no deregister; double-registering would print twice).
     * The DBG-07 release opt-in (#else) lands in Plan 31-03; leave a marker.
     *   Plan 31-03: iron_leakcheck_init_from_env()   (IRON_LEAK_CHECK opt-in) */
    iron_debug_alloc_init();
    {
        static bool s_leak_dump_registered = false;
        if (!s_leak_dump_registered) {
            atexit(iron_leak_dump);
            s_leak_dump_registered = true;
        }
    }
#else
    /* Phase 31 DBG-07 (Plan 31-03): release-build opt-in leak check. Reads
     * IRON_LEAK_CHECK once and, only when set to "1", arms the side-table
     * (src/runtime/iron_leakcheck.c) + registers atexit(iron_leakcheck_dump).
     * When unset (the default) this does nothing — no lock, no atexit, and the
     * alloc/free hooks early-return at zero cost so the release binary is
     * byte-for-byte behaviourally unchanged. No poison in release. */
    iron_leakcheck_init_from_env();
#endif

    /* Phase 19-02: cache IRON_PANIC_FORMAT env variable BEFORE any
     * allocation can panic (Pitfall 6: getenv-once-at-init). Idempotent
     * across repeated iron_runtime_init calls. Must come AFTER alloc-id
     * init since panic formatting may reference the alloc-id field on
     * stale-deref. */
    iron_panic_init_from_env();

    /* Phase 59 P01c: network runtime hooks — WSAStartup (Windows) and
     * SIGPIPE=SIG_IGN (POSIX). Both hooks are idempotent:
     *   - Iron_net_wsa_startup_once is refcounted under an internal mutex
     *   - iron_net_install_sigpipe_ignore is a plain signal() SIG_IGN
     * so repeated iron_runtime_init calls (unit tests that init per test)
     * are safe. The return value of Iron_net_wsa_startup_once is ignored
     * here because a WSAStartup failure is rare and the runtime has no
     * panic channel — downstream socket APIs will surface IRON_ERR_NET_*
     * on their first use. */
    (void)Iron_net_wsa_startup_once();
    iron_net_install_sigpipe_ignore();
}

static void (**s_library_exits)(void);
static size_t s_library_exit_count;
static size_t s_library_exit_cap;

/* Called on the main thread, before main and after it returns. */
void iron_runtime_library_exit(void (*fn)(void)) {
    if (!fn) return;
    if (s_library_exit_count == s_library_exit_cap) {
        size_t cap = s_library_exit_cap ? s_library_exit_cap * 2 : 8;
        void (**grown)(void) = (void (**)(void))realloc(s_library_exits, cap * sizeof(*grown));
        if (!grown) iron_oom_abort("iron_string.c:iron_runtime_library_exit");
        s_library_exits = grown;
        s_library_exit_cap = cap;
    }
    s_library_exits[s_library_exit_count++] = fn;
}

void iron_runtime_library_exits(void) {
    /* A task that is still running may be inside a library: its globals
     * stay, like the program's (#1929). */
    if (iron_runtime_tasks_running()) return;
    while (s_library_exit_count > 0) s_library_exits[--s_library_exit_count]();
    free(s_library_exits);
    s_library_exits = NULL;
    s_library_exit_cap = 0;
}

void iron_runtime_shutdown(void) {
    /* A task that is still running uses the runtime until the process
     * ends (#1929, #2049): it reads interned strings, hands work to the
     * worker pools and uses its sockets. Nothing is released under it,
     * the program goes straight to the process exit. */
    if (iron_runtime_tasks_running()) return;

    /* Phase 59 P01c: tear down network runtime hooks BEFORE thread pool
     * teardown so any elastic-I/O pool worker still holding a socket
     * doesn't race with WSACleanup. (On POSIX this is a no-op so the
     * ordering only matters on Windows.) */
    Iron_net_wsa_cleanup_once();

#ifdef IRON_DEBUG_ALLOCATOR
    /* Release the blocks the debug allocator retains for its poison /
     * free-site guarantees, so they are not left behind as reachable garbage. */
    iron_debug_quarantine_drain();
#endif

    /* Shut down thread pool before freeing strings */
    iron_threads_shutdown();
    iron_lent_thread_end();

    iron__ensure_intern_lock();
    IRON_MUTEX_LOCK(s_intern_lock);
    /* FIX-03 / AUDIT-04 §12: SAFETY — verify shput key-storage independence.
     *
     * Phase 65 audit row §4.12 worried that `iron_runtime_shutdown` might
     * double-free: freeing v->heap.data below and then shfree'ing the
     * intern table could free the same bytes twice if the stb_ds shmap
     * stored the VALUE's heap.data pointer as its KEY (aliasing).
     *
     * Verification (audited at 67-07):
     *   1. s_intern_table is initialized with `sh_new_strdup(s_intern_table)`
     *      in iron_runtime_init above (line ~235). `sh_new_strdup` tells
     *      stb_ds to call `strdup()` on every key passed to `shput`,
     *      producing an independent heap copy owned by the shmap.
     *   2. The `shput(s_intern_table, cstr, interned)` call in
     *      iron_string_intern passes `cstr = iron_string_cstr(&s)` as the
     *      key. For the heap path, this returns `s.heap.data`. stb_ds
     *      strdup's this pointer's content into a fresh heap block.
     *   3. The VALUE stored is `interned`, which is `s` itself (see
     *      intern function body `interned = s;`). So `interned.heap.data`
     *      IS s.heap.data — the same pointer returned by iron_string_cstr.
     *   4. At shutdown: we free `v->heap.data` (the ORIGINAL pointer from
     *      step 3), THEN `shfree(s_intern_table)` which frees the stb_ds
     *      strdup'd KEY copy from step 1. These are TWO DIFFERENT heap
     *      blocks — no double-free.
     *
     * The two-pointer separation depends critically on `sh_new_strdup`
     * being called in iron_runtime_init. If anyone ever replaces it with
     * `sh_new_arena` or plain `shput` (without strdup), the shutdown path
     * below becomes a double-free. Enforce at review: search for
     * sh_new_strdup in this file — it MUST be the shmap initializer. */
    /* Free heap-allocated string data stored in the intern table values */
    for (ptrdiff_t i = 0; i < shlen(s_intern_table); i++) {
        Iron_String *v = &s_intern_table[i].value;
        if ((v->heap.flags & 0x01) && v->heap.data) {
            iron__str_free(v);
        }
    }
    shfree(s_intern_table);
    s_intern_table = NULL;
    for (ptrdiff_t i = 0; i < arrlen(s_intern_bin); i++) {
        Iron_String *v = &s_intern_bin[i];
        if ((v->heap.flags & 0x01) && v->heap.data) iron__str_free(v);
    }
    arrfree(s_intern_bin);
    s_intern_bin = NULL;
    IRON_MUTEX_UNLOCK(s_intern_lock);
}

/* ── String built-in methods (Phase 38) ─────────────────────────────────── */

/* ── UTF-8 helpers: String positions count code points ─────────────────── */

/* Length of the UTF-8 sequence led by byte c (an invalid or continuation
 * byte counts as a 1-byte unit, so malformed input never stalls a walk). */
static size_t utf8_seq_len(unsigned char c) {
    if (c < 0x80) return 1;
    if (c >= 0xC0 && c < 0xE0) return 2;
    if (c >= 0xE0 && c < 0xF0) return 3;
    if (c >= 0xF0 && c < 0xF8) return 4;
    return 1;
}

/* Byte offset of code point `cp` (clamped to [0, len]). */
static size_t utf8_cp_to_byte(const char *s, size_t len, int64_t cp) {
    size_t b = 0;
    while (cp > 0 && b < len) {
        size_t n = utf8_seq_len((unsigned char)s[b]);
        b = (b + n > len) ? len : b + n;
        cp--;
    }
    return b;
}

/* Number of code points in the first `bytes` bytes. */
static int64_t utf8_byte_to_cp(const char *s, size_t bytes) {
    int64_t cp = 0;
    size_t b = 0;
    while (b < bytes) {
        b += utf8_seq_len((unsigned char)s[b]);
        cp++;
    }
    return cp;
}

/* Decode the code point at s[*b] and advance *b; malformed bytes decode
 * as themselves. */
static uint32_t utf8_decode(const char *s, size_t len, size_t *b) {
    unsigned char c = (unsigned char)s[*b];
    size_t n = utf8_seq_len(c);
    if (n == 1 || *b + n > len) { (*b)++; return c; }
    uint32_t cp = (n == 2) ? (c & 0x1Fu) : (n == 3) ? (c & 0x0Fu) : (c & 0x07u);
    for (size_t k = 1; k < n; k++) {
        unsigned char cc = (unsigned char)s[*b + k];
        if ((cc & 0xC0) != 0x80) { (*b)++; return c; }
        cp = (cp << 6) | (cc & 0x3Fu);
    }
    *b += n;
    return cp;
}

static size_t utf8_encode(uint32_t cp, char *out) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6)); out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12)); out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18)); out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* Simple (one-to-one) case mapping for ASCII, Latin-1, Latin Extended-A,
 * Greek and Cyrillic. Characters outside those blocks are unchanged. */
/* The first occurrence of needle[0..nlen) in hay[0..hlen), or NULL. A
 * string may hold zero bytes (String.from_byte(0), manual 1.4): strstr
 * stopped at the first one, and an empty C needle ("\0x") matched at
 * every position, so count() ran past the end of the string. */
static const char *iron__memfind(const char *hay, size_t hlen,
                                 const char *needle, size_t nlen) {
    if (nlen == 0) return hay;
    if (nlen > hlen) return NULL;
    const char *last = hay + (hlen - nlen);
    for (const char *p = hay; p <= last; p++) {
        p = (const char *)memchr(p, (unsigned char)needle[0], (size_t)(last - p) + 1);
        if (!p) return NULL;
        if (memcmp(p, needle, nlen) == 0) return p;
    }
    return NULL;
}

/* Simple Unicode case mapping (#637): the generated tables cover every
 * character with a one-to-one upper or lower case form (the old tables
 * stopped at Latin Extended-A and the unaccented Greek and Cyrillic
 * letters, so "\u03ac".upper() kept its case). Characters whose case form
 * is several characters keep theirs. */
#include "runtime/iron_casemap.h"

static uint32_t case_lookup(const IronCaseRun *runs, size_t n, uint32_t c) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (c < runs[mid].first) hi = mid;
        else if (c > runs[mid].last) lo = mid + 1;
        else {
            if ((c - runs[mid].first) % runs[mid].step != 0) return c;
            return (uint32_t)((int64_t)c + runs[mid].delta);
        }
    }
    return c;
}

static uint32_t cp_to_upper(uint32_t c) {
    if (c < 0x80) return (c >= 'a' && c <= 'z') ? c - 32 : c;
    return case_lookup(iron_case_upper, sizeof(iron_case_upper) / sizeof(iron_case_upper[0]), c);
}

static uint32_t cp_to_lower(uint32_t c) {
    if (c < 0x80) return (c >= 'A' && c <= 'Z') ? c + 32 : c;
    return case_lookup(iron_case_lower, sizeof(iron_case_lower) / sizeof(iron_case_lower[0]), c);
}

static Iron_String map_case(Iron_String self, uint32_t (*map)(uint32_t),
                            const char *who) {
    const char *s   = iron_string_cstr(&self);
    size_t      len = iron_string_byte_len(&self);
    /* A mapped character grows by at most half (2 -> 3 UTF-8 bytes, an
     * ASCII letter stays ASCII): 2x plus 4 bounds every case. */
    char *buf = (char *)malloc(len * 2 + 4);
    if (!buf) iron_oom_abort(who);
    size_t b = 0, o = 0;
    while (b < len) {
        size_t before = b;
        uint32_t cp = utf8_decode(s, len, &b);
        uint32_t m = map(cp);
        if (m == cp) {
            memcpy(buf + o, s + before, b - before);
            o += b - before;
        } else {
            o += utf8_encode(m, buf + o);
        }
    }
    buf[o] = '\0';
    Iron_String result = iron_string_from_cstr(buf, o);
    free(buf);
    return result;
}

Iron_String Iron_string_upper(Iron_String self) {
    return map_case(self, cp_to_upper, "iron_string.c:Iron_string_upper");
}

Iron_String Iron_string_lower(Iron_String self) {
    return map_case(self, cp_to_lower, "iron_string.c:Iron_string_lower");
}

Iron_String Iron_string_trim(Iron_String self) {
    const char *s   = iron_string_cstr(&self);
    size_t      len = iron_string_byte_len(&self);
    size_t start = 0, end = len;
    /* The ASCII whitespace to_int and to_float skip; a zero byte or another
     * control character is not whitespace. */
#define IRON_TRIM_WS(c) ((c) == ' ' || (c) == '\t' || (c) == '\n' || (c) == '\r' || \
                         (c) == '\v' || (c) == '\f')
    while (start < end && IRON_TRIM_WS(s[start])) start++;
    while (end > start && IRON_TRIM_WS(s[end-1])) end--;
#undef IRON_TRIM_WS
    return iron_string_from_cstr(s + start, end - start);
}

bool Iron_string_contains(Iron_String self, Iron_String sub) {
    return iron__memfind(iron_string_cstr(&self), iron_string_byte_len(&self),
                         iron_string_cstr(&sub), iron_string_byte_len(&sub)) != NULL;
}

bool Iron_string_starts_with(Iron_String self, Iron_String prefix) {
    const char *s    = iron_string_cstr(&self);
    size_t      slen = iron_string_byte_len(&self);
    const char *p    = iron_string_cstr(&prefix);
    size_t      plen = iron_string_byte_len(&prefix);
    if (plen > slen) return false;
    return memcmp(s, p, plen) == 0;
}

bool Iron_string_ends_with(Iron_String self, Iron_String suffix) {
    const char *s      = iron_string_cstr(&self);
    size_t      slen   = iron_string_byte_len(&self);
    const char *sfx    = iron_string_cstr(&suffix);
    size_t      sfxlen = iron_string_byte_len(&suffix);
    if (sfxlen > slen) return false;
    return memcmp(s + slen - sfxlen, sfx, sfxlen) == 0;
}

int64_t Iron_string__index_of(Iron_String self, Iron_String sub) {
    const char *s   = iron_string_cstr(&self);
    const char *hit = iron__memfind(s, iron_string_byte_len(&self),
                                    iron_string_cstr(&sub), iron_string_byte_len(&sub));
    if (!hit) return -1;
    return utf8_byte_to_cp(s, (size_t)(hit - s));
}

/* The character (code point) at position i. A position outside the string
 * is an index out of bounds, as on a list: a panic with the Iron line, the
 * position and the length in characters (#1874). */
Iron_String (Iron_string_char_at)(Iron_String self, int64_t i,
                                  const char *site_file, int site_line) {
    const char *s   = iron_string_cstr(&self);
    size_t      len = iron_string_byte_len(&self);
    if (i < 0 || (uint64_t)i >= (uint64_t)len)
        iron_panic_index_oob(site_file, site_line, i, iron_string_len_p(&self));
    size_t b = utf8_cp_to_byte(s, len, i);
    if (b >= len) iron_panic_index_oob(site_file, site_line, i, iron_string_len_p(&self));
    size_t n = utf8_seq_len((unsigned char)s[b]);
    if (b + n > len) n = len - b;
    return iron_string_from_cstr(s + b, n);
}

/* Number of characters (code points). */
/* Iron_string_len and Iron_string_byte_len are inline in iron_runtime.h. */

int64_t Iron_string_count(Iron_String self, Iron_String sub) {
    const char *s    = iron_string_cstr(&self);
    size_t      slen = iron_string_byte_len(&self);
    const char *d    = iron_string_cstr(&sub);
    size_t      dlen = iron_string_byte_len(&sub);
    if (dlen == 0) return 0;
    int64_t cnt = 0;
    const char *p = s, *end = s + slen;
    while ((p = iron__memfind(p, (size_t)(end - p), d, dlen)) != NULL) { cnt++; p += dlen; }
    return cnt;
}

/* ── String built-in methods — wave 2 (Phase 38 Plan 02) ────────────────── */

/* Each character (code point) as its own String. */
Iron_List_Iron_String Iron_string_chars(Iron_String self) {
    Iron_List_Iron_String result = Iron_List_Iron_String_create();
    const char *s    = iron_string_cstr(&self);
    size_t      slen = iron_string_byte_len(&self);
    size_t b = 0;
    while (b < slen) {
        size_t n = utf8_seq_len((unsigned char)s[b]);
        if (b + n > slen) n = slen - b;
        Iron_List_Iron_String_push(&result, iron_string_from_cstr(s + b, n));
        b += n;
    }
    return result;
}

Iron_List_Iron_String Iron_string_split(Iron_String self, Iron_String sep) {
    Iron_List_Iron_String result = Iron_List_Iron_String_create();
    const char *s    = iron_string_cstr(&self);
    size_t      slen = iron_string_byte_len(&self);
    const char *d    = iron_string_cstr(&sep);
    size_t      dlen = iron_string_byte_len(&sep);

    if (dlen == 0) {
        /* empty separator: each character is its own element */
        Iron_List_Iron_String_free(&result);
        return Iron_string_chars(self);
    }

    const char *cur = s;
    const char *end = s + slen;
    while (cur <= end) {
        const char *hit = (cur < end) ? iron__memfind(cur, (size_t)(end - cur), d, dlen) : NULL;
        if (!hit) hit = end;
        Iron_String part = iron_string_from_cstr(cur, (size_t)(hit - cur));
        Iron_List_Iron_String_push(&result, part);
        if (hit == end) break;
        cur = hit + dlen;
    }
    return result;
}

Iron_String Iron_string_join(Iron_String self, Iron_List_Iron_String parts) {
    const char *sep    = iron_string_cstr(&self);
    size_t      seplen = iron_string_byte_len(&self);
    int64_t     n      = Iron_List_Iron_String_len(&parts);
    if (n == 0) return iron_string_from_cstr("", 0);

    size_t total = 0;
    for (int64_t i = 0; i < n; i++) {
        Iron_String item = Iron_List_Iron_String_get(&parts, i);
        total += iron_string_byte_len(&item);
    }
    total += (size_t)(n > 0 ? n - 1 : 0) * seplen;

    /* FIX-02: replace silent empty-string fallback with iron_oom_abort. */
    char *buf = (char *)malloc(total + 1);
    if (!buf) iron_oom_abort("iron_string.c:Iron_string_join");
    char *p = buf;
    for (int64_t i = 0; i < n; i++) {
        if (i > 0) { memcpy(p, sep, seplen); p += seplen; }
        Iron_String item = Iron_List_Iron_String_get(&parts, i);
        size_t ilen = iron_string_byte_len(&item);
        memcpy(p, iron_string_cstr(&item), ilen);
        p += ilen;
    }
    *p = '\0';
    Iron_String result = iron_string_from_cstr(buf, total);
    free(buf);
    return result;
}

Iron_String Iron_string_replace(Iron_String self, Iron_String old_s, Iron_String new_s) {
    const char *s      = iron_string_cstr(&self);
    size_t      slen   = iron_string_byte_len(&self);
    const char *oldc   = iron_string_cstr(&old_s);
    size_t      oldlen = iron_string_byte_len(&old_s);
    const char *newc   = iron_string_cstr(&new_s);
    size_t      newlen = iron_string_byte_len(&new_s);

    if (oldlen == 0) { iron_string_retain(&self); return self; } /* no-op: empty old pattern */

    /* First pass: count occurrences to size the output buffer */
    size_t count = 0;
    const char *p = s, *send = s + slen;
    while ((p = iron__memfind(p, (size_t)(send - p), oldc, oldlen)) != NULL) { count++; p += oldlen; }

    size_t total = slen + count * (newlen - oldlen);
    /* FIX-02: replace silent self-return fallback with iron_oom_abort. */
    char *buf = (char *)malloc(total + 1);
    if (!buf) iron_oom_abort("iron_string.c:Iron_string_replace");

    char *out = buf;
    const char *cur = s;
    while (1) {
        const char *hit = iron__memfind(cur, (size_t)(send - cur), oldc, oldlen);
        if (!hit) {
            /* copy remainder */
            size_t tail = (size_t)((s + slen) - cur);
            memcpy(out, cur, tail);
            out += tail;
            break;
        }
        /* copy segment before hit */
        size_t seg = (size_t)(hit - cur);
        memcpy(out, cur, seg); out += seg;
        /* copy replacement */
        memcpy(out, newc, newlen); out += newlen;
        cur = hit + oldlen;
    }
    *out = '\0';
    Iron_String result = iron_string_from_cstr(buf, total);
    free(buf);
    return result;
}

/* Characters [start, end_idx) by code point position. The range must lie
 * inside the string, 0 <= start <= end_idx <= length in characters, as a
 * slice of a list must: anything else is a panic with the Iron line, the
 * range and the length (#1874). */
Iron_String (Iron_string_substring)(Iron_String self, int64_t start, int64_t end_idx,
                                    const char *site_file, int site_line) {
    const char *s   = iron_string_cstr(&self);
    size_t      len = iron_string_byte_len(&self);
    /* A position past the byte length is past the character length too, so
     * the characters are only counted for a range that may be valid. */
    if (start < 0 || end_idx < start || (uint64_t)end_idx > (uint64_t)len ||
        end_idx > iron_string_len_p(&self))
        iron_panic_view_range(site_file, site_line, start, end_idx, iron_string_len_p(&self));
    size_t bs = utf8_cp_to_byte(s, len, start);
    size_t be = utf8_cp_to_byte(s, len, end_idx);
    return iron_string_from_cstr(s + bs, be - bs);
}

/* `s[a..]`: the characters from position `start` to the end. */
Iron_String (Iron_string__substring_from)(Iron_String self, int64_t start,
                                          const char *site_file, int site_line) {
    return (Iron_string_substring)(self, start, iron_string_len_p(&self), site_file, site_line);
}

/* ── Text to number (manual 9.2, #1868) ──────────────────────────────────
 *
 * A number may have ASCII whitespace around it and nothing else: "42 "
 * and " 42\n" are 42, while "", "3x" and "4 5" are not numbers. Each
 * parser returns the value (0 when there is none) and leaves in
 * iron_parse_status why, for String.to_int() and to_float() to turn into
 * a ParseError:
 *   0      a number
 *   1      no text, or only whitespace
 *   2      a number the type cannot hold
 *   3 + p  the character at position p (in characters) is not part of a
 *          number; p is the length of the text when it stops too early
 * A zero byte inside the text is a character like any other. */
#define IRON_PARSE_OK     0
#define IRON_PARSE_EMPTY  1
#define IRON_PARSE_RANGE  2
#define IRON_PARSE_AT     3

static _Thread_local int64_t iron_parse_status = IRON_PARSE_OK;

int64_t Iron_string__parse_status(void) { return iron_parse_status; }

static bool iron_parse_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

/* The status for text [s, end) that stops being a number at `bad`. */
static int64_t iron_parse_bad_at(const char *s, const char *bad) {
    int64_t chars = 0;
    for (const char *p = s; p < bad; p++)
        if (((unsigned char)*p & 0xC0) != 0x80) chars++;
    return IRON_PARSE_AT + chars;
}

/* After the number: only whitespace may follow. */
static int64_t iron_parse_tail(const char *s, const char *p, const char *end) {
    while (p < end && iron_parse_space(*p)) p++;
    return p == end ? IRON_PARSE_OK : iron_parse_bad_at(s, p);
}

static int64_t iron_parse_int(const char *s, const char *end, int64_t *status) {
    const char *p = s;
    while (p < end && iron_parse_space(*p)) p++;
    if (p == end) { *status = IRON_PARSE_EMPTY; return 0; }
    bool negative = false;
    if (*p == '+' || *p == '-') { negative = *p == '-'; p++; }
    if (p == end || *p < '0' || *p > '9') { *status = iron_parse_bad_at(s, p); return 0; }
    /* Accumulate as a negative number: its range is the wider one. */
    int64_t value = 0;
    bool overflow = false;
    for (; p < end && *p >= '0' && *p <= '9'; p++) {
        int digit = *p - '0';
        if (overflow) continue;
        if (value < (INT64_MIN + digit) / 10) { overflow = true; continue; }
        value = value * 10 - digit;
    }
    int64_t tail = iron_parse_tail(s, p, end);
    if (tail != IRON_PARSE_OK) { *status = tail; return 0; }
    if (overflow || (!negative && value == INT64_MIN)) { *status = IRON_PARSE_RANGE; return 0; }
    *status = IRON_PARSE_OK;
    return negative ? value : -value;
}

#include "runtime/iron_pow5.h"
#include "runtime/iron_decimal.h"

/* The digits from `p`, appended to `*value` (which wraps: only the caller
 * knows how many digits it holds). Returns where they end. The text is
 * [s, end). Digits are read in groups of up to eight without a branch on how
 * many there are, because the lengths of numbers in a file are hard to
 * predict. */
static const char *iron_parse_digits(const char *s, const char *p, const char *end, uint64_t *value) {
    uint64_t v = *value;
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    static const uint32_t pow10[] = {1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000};
    while (p < end && end - s >= 8) {
        uint64_t w;
        if (end - p >= 8) memcpy(&w, p, 8);
        else {
            /* The last eight bytes of the text, without those before `p`. */
            memcpy(&w, end - 8, 8);
            w >>= 8 * (8 - (end - p));
        }
        w ^= UINT64_C(0x3030303030303030);
        /* A digit is 0 to 9 now; any other byte sets its top bit here. A
         * carry out of such a byte only reaches bytes after it. */
        uint64_t other = (w | (w + UINT64_C(0x7676767676767676))) & UINT64_C(0x8080808080808080);
        int digits = other ? __builtin_ctzll(other) >> 3 : 8;
        if (digits == 0) break;
        w <<= 8 * (8 - digits); /* as many zeros in front as are missing */
        /* Join neighbours: to pairs, to groups of four, to the number. */
        w = (w * 2561) >> 8;
        w = ((w & UINT64_C(0x00FF00FF00FF00FF)) * 6553601) >> 16;
        w = ((w & UINT64_C(0x0000FFFF0000FFFF)) * UINT64_C(42949672960001)) >> 32;
        v = v * pow10[digits] + w;
        p += digits;
        if (digits < 8) break;
    }
#endif
    while (p < end && *p >= '0' && *p <= '9') v = v * 10 + (uint64_t)(*p++ - '0');
    *value = v;
    return p;
}

/* Whether the processor rounds to nearest (foreign code can change it). The
 * two sums differ in every other mode; `volatile` keeps the compiler from
 * working them out. */
static bool iron_rounds_to_nearest(void) {
    static const volatile float tiny = 1e-38f;
    float t = tiny;
    return t + 1.0f == 1.0f - t;
}

/* The Float nearest to value * 10^exponent. False when this quick way does
 * not give it: the result is subnormal or out of range, or the processor
 * does not round to nearest. */
static bool iron_decimal_to_double(uint64_t value, int64_t exponent, bool negative, double *out) {
    static const double pow10[] = {
        1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11,
        1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
    };
    if (value == 0) { *out = negative ? -0.0 : 0.0; return true; }
    if (!iron_rounds_to_nearest()) return false;
    if (value <= (UINT64_C(1) << 53) && exponent >= -22 && exponent <= 22) {
        /* Both operands are exact, so the one operation rounds once. */
        double d = (double)value;
        d = exponent < 0 ? d / pow10[-exponent] : d * pow10[exponent];
        *out = negative ? -d : d;
        return true;
    }
    if (exponent < -342 || exponent > 308) return false;
    /* Lemire (2021), Mushtak and Lemire (2023); the same steps as
     * json_kernel_decimal_bits in kernels/json.iron. */
    const uint64_t *scale = iron_pow5_128[exponent + 342];
    int zeros = __builtin_clzll(value);
    uint64_t w = value << zeros;
    uint64_t hi = iron_mul_hi_u64(w, scale[0]), lo = w * scale[0];
    if ((hi & 511) == 511) {
        uint64_t sum = lo + iron_mul_hi_u64(w, scale[1]);
        hi += sum < lo;
        lo = sum;
    }
    int upper = (int)(hi >> 63), shift = upper + 9;
    uint64_t mantissa = hi >> shift;
    int64_t power = ((217706 * exponent) >> 16) + 63 + upper - zeros + 1023;
    if (power <= 0) return false;
    /* Exactly between two Floats: round to the even one. */
    if (lo <= 1 && exponent >= -4 && exponent <= 23 && (mantissa & 3) == 1 && mantissa << shift == hi)
        mantissa &= ~UINT64_C(1);
    mantissa = (mantissa + (mantissa & 1)) >> 1;
    if (mantissa >= UINT64_C(1) << 53) {
        mantissa = UINT64_C(1) << 52;
        power++;
    }
    if (power >= 2047) return false;
    uint64_t bits = (mantissa & ~(UINT64_C(1) << 52)) | (uint64_t)power << 52 | (uint64_t)negative << 63;
    memcpy(out, &bits, sizeof bits);
    return true;
}

/* A decimal number: an optional sign, digits with an optional fraction (or
 * a fraction alone), an optional exponent; or one of the three words the
 * formatter writes for a value that has no digits: "inf", "-inf" and
 * "NaN", in exactly that spelling, so that the text of every Float reads
 * back as the same value (#1820). strtod also takes hexadecimal floats,
 * "infinity", "+inf", "nan(...)" and any letter case, which are not
 * numbers in Iron's text form, so the shape is checked here first. */
static double iron_parse_float(const char *s, const char *end, int64_t *status) {
    const char *p = s;
    while (p < end && iron_parse_space(*p)) p++;
    if (p == end) { *status = IRON_PARSE_EMPTY; return 0.0; }
    const char *start = p;
    {
        const char *w = p;
        bool minus = *w == '-';
        if (minus) w++;
        bool is_inf = end - w >= 3 && memcmp(w, "inf", 3) == 0;
        bool is_nan = !minus && end - w >= 3 && memcmp(w, "NaN", 3) == 0;
        if (is_inf || is_nan) {
            int64_t tail = iron_parse_tail(s, w + 3, end);
            if (tail != IRON_PARSE_OK) { *status = tail; return 0.0; }
            *status = IRON_PARSE_OK;
            if (is_nan) return (double)NAN;
            return minus ? -(double)INFINITY : (double)INFINITY;
        }
    }
    bool negative = *p == '-';
    if (*p == '+' || *p == '-') p++;
    const char *digits = p;
    uint64_t value = 0;
    p = iron_parse_digits(s, p, end, &value);
    bool int_digits = p > digits;
    bool frac_digits = false;
    int64_t digit_count = p - digits, exponent = 0;
    if (p < end && *p == '.') {
        const char *dot = p;
        p++;
        const char *f = p;
        p = iron_parse_digits(s, p, end, &value);
        frac_digits = p > f;
        exponent = f - p;
        digit_count += p - f;
        if (!int_digits && !frac_digits) { *status = iron_parse_bad_at(s, dot); return 0.0; }
    }
    if (!int_digits && !frac_digits) { *status = iron_parse_bad_at(s, p); return 0.0; }
    if (p < end && (*p == 'e' || *p == 'E')) {
        p++;
        bool minus = p < end && *p == '-';
        if (p < end && (*p == '+' || *p == '-')) p++;
        const char *e = p;
        uint64_t power = 0;
        p = iron_parse_digits(s, p, end, &power);
        if (p == e) { *status = iron_parse_bad_at(s, p); return 0.0; }
        if (p - e > 9) digit_count = INT64_MAX; /* may have wrapped: to strtod */
        else exponent += minus ? -(int64_t)power : (int64_t)power;
    }
    int64_t tail = iron_parse_tail(s, p, end);
    if (tail != IRON_PARSE_OK) { *status = tail; return 0.0; }
    /* Up to 19 digits, zeros in front not counted, `value` holds them all. */
    if (digit_count > 19 && digit_count != INT64_MAX)
        for (const char *z = digits; z < end && (*z == '0' || *z == '.'); z++) digit_count -= *z == '0';
    double quick;
    if (digit_count <= 19 && iron_decimal_to_double(value, exponent, negative, &quick)) {
        *status = IRON_PARSE_OK;
        return quick;
    }
    /* The text ends in a zero byte and only whitespace follows the number,
     * so strtod reads exactly [start, p). */
    double v = strtod(start, NULL);
    /* Past the largest Float is out of range; a value too small to tell
     * from zero rounds to it, as every other digit past the precision
     * does. */
    if (v == HUGE_VAL || v == -HUGE_VAL) { *status = IRON_PARSE_RANGE; return 0.0; }
    *status = IRON_PARSE_OK;
    return v;
}

int64_t Iron_string__parse_int(Iron_String self) {
    const char *s = iron_string_cstr(&self);
    return iron_parse_int(s, s + iron_string_byte_len(&self), &iron_parse_status);
}

double Iron_string__parse_float(Iron_String self) {
    const char *s = iron_string_cstr(&self);
    return iron_parse_float(s, s + iron_string_byte_len(&self), &iron_parse_status);
}

int64_t Iron_string_to_int_or(Iron_String self, int64_t fallback) {
    const char *s = iron_string_cstr(&self);
    int64_t status;
    int64_t v = iron_parse_int(s, s + iron_string_byte_len(&self), &status);
    return status == IRON_PARSE_OK ? v : fallback;
}

double Iron_string_to_float_or(Iron_String self, double fallback) {
    const char *s = iron_string_cstr(&self);
    /* Nearly every number in a file is digits, a point, digits, with nothing
     * around them. */
    double quick;
    if (iron_decimal_text((const uint8_t *)s, iron_string_byte_len(&self), &quick) && iron_rounds_to_nearest())
        return quick;
    int64_t status;
    double v = iron_parse_float(s, s + iron_string_byte_len(&self), &status);
    return status == IRON_PARSE_OK ? v : fallback;
}

/* The string n times. A count of zero is the empty string; a negative count
 * is a panic with the Iron line and the count, as for fill(n, v) (#1874). */
Iron_String (Iron_string_repeat)(Iron_String self, int64_t n,
                                 const char *site_file, int site_line) {
    const char *s   = iron_string_cstr(&self);
    size_t      len = iron_string_byte_len(&self);
    if (n < 0) iron_panic_repeat_count(site_file, site_line, n);
    if (n == 0 || len == 0) return iron_string_from_cstr("", 0);
    if ((uint64_t)n > (uint64_t)((SIZE_MAX - 1) / len))
        iron_oom_abort("iron_string.c:Iron_string_repeat");
    size_t total = len * (size_t)n;
    /* FIX-02: replace silent empty-string fallback with iron_oom_abort. */
    char *buf = (char *)malloc(total + 1);
    if (!buf) iron_oom_abort("iron_string.c:Iron_string_repeat");
    for (int64_t i = 0; i < n; i++)
        memcpy(buf + (size_t)i * len, s, len);
    buf[total] = '\0';
    Iron_String result = iron_string_from_cstr(buf, total);
    free(buf);
    return result;
}

Iron_String Iron_string_pad_left(Iron_String self, int64_t width, Iron_String ch) {
    /* width counts characters; the pad is the first character of ch. */
    const char *s    = iron_string_cstr(&self);
    size_t      slen = iron_string_byte_len(&self);
    const char *pad  = iron_string_cstr(&ch);
    size_t      plen = iron_string_byte_len(&ch);
    size_t      pn   = plen > 0 ? utf8_seq_len((unsigned char)pad[0]) : 1;
    if (pn > plen && plen > 0) pn = plen;
    const char *pc   = plen > 0 ? pad : " ";

    int64_t chars = (int64_t)iron_string_codepoint_count(&self);
    /* The result is owned by the caller: hand out a reference of its own. */
    if (chars >= width) { iron_string_retain(&self); return self; }
    size_t pad_count = (size_t)(width - chars);
    if (pad_count > (SIZE_MAX - 1 - slen) / pn)
        iron_oom_abort("iron_string.c:Iron_string_pad_left");
    size_t total     = slen + pad_count * pn;
    char *buf = (char *)malloc(total + 1);
    if (!buf) iron_oom_abort("iron_string.c:Iron_string_pad_left");
    size_t o = 0;
    for (size_t i = 0; i < pad_count; i++) { memcpy(buf + o, pc, pn); o += pn; }
    memcpy(buf + o, s, slen); o += slen;
    buf[o] = '\0';
    Iron_String result = iron_string_from_cstr(buf, o);
    free(buf);
    return result;
}

Iron_String Iron_string_pad_right(Iron_String self, int64_t width, Iron_String ch) {
    /* width counts characters; the pad is the first character of ch. */
    const char *s    = iron_string_cstr(&self);
    size_t      slen = iron_string_byte_len(&self);
    const char *pad  = iron_string_cstr(&ch);
    size_t      plen = iron_string_byte_len(&ch);
    size_t      pn   = plen > 0 ? utf8_seq_len((unsigned char)pad[0]) : 1;
    if (pn > plen && plen > 0) pn = plen;
    const char *pc   = plen > 0 ? pad : " ";

    int64_t chars = (int64_t)iron_string_codepoint_count(&self);
    /* The result is owned by the caller: hand out a reference of its own. */
    if (chars >= width) { iron_string_retain(&self); return self; }
    size_t pad_count = (size_t)(width - chars);
    if (pad_count > (SIZE_MAX - 1 - slen) / pn)
        iron_oom_abort("iron_string.c:Iron_string_pad_right");
    size_t total     = slen + pad_count * pn;
    char *buf = (char *)malloc(total + 1);
    if (!buf) iron_oom_abort("iron_string.c:Iron_string_pad_right");
    size_t o = 0;
    memcpy(buf + o, s, slen); o += slen;
    for (size_t i = 0; i < pad_count; i++) { memcpy(buf + o, pc, pn); o += pn; }
    buf[o] = '\0';
    Iron_String result = iron_string_from_cstr(buf, o);
    free(buf);
    return result;
}

/* ── Phase 59 P01c: rindex_of / byte_at / from_byte ─────────────────────── */

/* Character position of the rightmost occurrence of `sub` in `self`, or -1.
 * An empty `sub` occurs at every position, the last being the end of the
 * string, as index_of("") finds it at 0. */
int64_t Iron_string__rindex_of(Iron_String self, Iron_String sub) {
    const char *s    = iron_string_cstr(&self);
    const char *d    = iron_string_cstr(&sub);
    size_t      slen = iron_string_byte_len(&self);
    size_t      dlen = iron_string_byte_len(&sub);
    if (dlen == 0) return utf8_byte_to_cp(s, slen);
    if (dlen > slen) return -1;
    /* Scan right-to-left, returning the first (rightmost) hit. */
    for (size_t i = slen - dlen + 1; i-- > 0; ) {
        if (memcmp(s + i, d, dlen) == 0) return utf8_byte_to_cp(s, i);
    }
    return -1;
}

/* Iron_string_byte_at is inline in iron_runtime.h. */

/* Bytes [start, end) of the string, the byte counterpart of substring for
 * binary data (digests, ciphertexts, packets). The range must lie inside
 * the string, 0 <= start <= end_idx <= byte length, else a panic with the
 * Iron line, the range and the length (#1874). */
Iron_String (Iron_string_byte_slice)(Iron_String self, int64_t start, int64_t end_idx,
                                     const char *site_file, int site_line) {
    size_t len = iron_string_byte_len(&self);
    if (start < 0 || end_idx < start || (uint64_t)end_idx > (uint64_t)len)
        iron_panic_view_range(site_file, site_line, start, end_idx, (int64_t)len);
    return iron_string_from_cstr(iron_string_cstr(&self) + start, (size_t)(end_idx - start));
}

/* Build a 1-byte string from `b` (0..255). Caller is responsible for any
 * UTF-8 validity concerns — this is a byte constructor, not a codepoint
 * constructor. A value outside 0..255 is no byte: a panic with the Iron
 * line and the value (#1874). */
Iron_String (Iron_string_from_byte)(int64_t b, const char *site_file, int site_line) {
    if (b < 0 || b > 255) iron_panic_byte_value(site_file, site_line, b);
    char buf[1];
    buf[0] = (char)(b & 0xff);
    return iron_string_from_cstr(buf, 1);
}

/* `s.release()`: strings are freed with their owners (#182); kept for
 * source compatibility and does nothing. */
void Iron_string_release(Iron_String self) {
    (void)self;
}

/* ── Views and StringBuilder (iron_intrinsics.h) ───────────────────────── */

/* Length of the well-formed UTF-8 sequence at p[0..n), or 0 when it is not
 * one (overlong forms, surrogates and code points above U+10FFFF are not). */
static int iron__utf8_seq(const uint8_t *p, int64_t n) {
    uint8_t c = p[0];
    if (c < 0x80) return 1;
    int len; uint32_t cp;
    if (c >= 0xC2 && c <= 0xDF) { len = 2; cp = c & 0x1F; }
    else if (c >= 0xE0 && c <= 0xEF) { len = 3; cp = c & 0x0F; }
    else if (c >= 0xF0 && c <= 0xF4) { len = 4; cp = c & 0x07; }
    else return 0;
    if (n < len) return 0;
    for (int i = 1; i < len; i++) {
        if ((p[i] & 0xC0) != 0x80) return 0;
        cp = (cp << 6) | (p[i] & 0x3F);
    }
    if (len == 3 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) return 0;
    if (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)) return 0;
    return len;
}

/* ── UTF-16 for foreign boundaries (#1454) ───────────────────────────────── */

/* Bytes of the UTF-8 form of units[0..count), written to `out` when it is
 * not NULL; -1 for an unpaired surrogate, -2 when the result would pass
 * `limit` bytes. Never reads units[count] or later. */
static int64_t iron__utf16_to_utf8(const uint16_t *units, int64_t count,
                                   char *out, int64_t limit) {
    int64_t n = 0;
    for (int64_t i = 0; i < count; i++) {
        uint32_t u = units[i];
        int k;
        if (u < 0x80) k = 1;
        else if (u < 0x800) k = 2;
        else if (u < 0xD800 || u > 0xDFFF) k = 3;
        else {
            if (u > 0xDBFF || i + 1 >= count) return -1;
            uint32_t lo = units[i + 1];
            if (lo < 0xDC00 || lo > 0xDFFF) return -1;
            u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
            i++;
            k = 4;
        }
        if (n > limit - k) return -2;
        if (out) {
            uint8_t *o = (uint8_t *)out + n;
            if (k == 1) {
                o[0] = (uint8_t)u;
            } else if (k == 2) {
                o[0] = (uint8_t)(0xC0 | u >> 6);
                o[1] = (uint8_t)(0x80 | (u & 0x3F));
            } else if (k == 3) {
                o[0] = (uint8_t)(0xE0 | u >> 12);
                o[1] = (uint8_t)(0x80 | (u >> 6 & 0x3F));
                o[2] = (uint8_t)(0x80 | (u & 0x3F));
            } else {
                o[0] = (uint8_t)(0xF0 | u >> 18);
                o[1] = (uint8_t)(0x80 | (u >> 12 & 0x3F));
                o[2] = (uint8_t)(0x80 | (u >> 6 & 0x3F));
                o[3] = (uint8_t)(0x80 | (u & 0x3F));
            }
        }
        n += k;
    }
    return n;
}

bool iron_string_from_utf16(Iron_String *out, const uint16_t *units, int64_t count) {
    memset(out, 0, sizeof(*out));                 /* the empty string */
    if (count == IRON_NUL_TERMINATED) {
        if (!units) return false;
        count = 0;
        while (units[count]) count++;
    }
    if (count < 0) return false;
    if (count == 0) return true;
    if (!units) return false;
    /* A string holds at most UINT32_MAX - 1 bytes; a larger result from a
     * library's count is an error here, not an abort in the allocator. */
    int64_t bytes = iron__utf16_to_utf8(units, count, NULL, (int64_t)UINT32_MAX - 1);
    if (bytes < 0) return false;
    char *dst;
    iron_string_alloc_bytes(out, (size_t)bytes, &dst);
    int64_t written = iron__utf16_to_utf8(units, count, dst, bytes);
    iron_string_seal_bytes(out, (size_t)bytes);
    if (written == bytes) return true;
    iron_string_release(out);                     /* changed while it was read */
    memset(out, 0, sizeof(*out));
    return false;
}

int64_t iron_utf16_from_utf8(const char *utf8, int64_t bytes, bool terminate,
                             uint16_t *out, int64_t capacity) {
    if (bytes == IRON_NUL_TERMINATED) {
        if (!utf8) return -1;
        bytes = 0;
        while (utf8[bytes]) bytes++;
    }
    if (bytes < 0) return -1;
    if (!utf8) {
        if (bytes != 0) return -1;
        utf8 = "";
    }
    const uint8_t *p = (const uint8_t *)utf8;
    /* Validate and size the whole text first: an error, like a short
     * buffer, leaves the buffer untouched. */
    int64_t need = terminate ? 1 : 0;
    for (int64_t i = 0; i < bytes; ) {
        if (terminate && p[i] == 0) return -1;
        int k = iron__utf8_seq(p + i, bytes - i);
        if (!k) return -1;
        need += k == 4 ? 2 : 1;
        i += k;
    }
    if (!out || capacity < need) return need;
    /* The text is read a second time here, and is the caller's: when other
     * code changes it meanwhile, neither what is read nor what is written
     * leaves the two buffers. */
    int64_t o = 0, room = need - (terminate ? 1 : 0);
    for (int64_t i = 0; i < bytes; ) {
        uint8_t seq[4] = {0};
        memcpy(seq, p + i, (size_t)(bytes - i < 4 ? bytes - i : 4));
        int k = iron__utf8_seq(seq, bytes - i);
        if (!k || o + (k == 4 ? 2 : 1) > room) return -1;
        uint32_t c = seq[0];
        if (k == 1) {
            out[o++] = (uint16_t)c;
        } else if (k == 2) {
            out[o++] = (uint16_t)((c & 0x1F) << 6 | (seq[1] & 0x3F));
        } else if (k == 3) {
            out[o++] = (uint16_t)((c & 0x0F) << 12 | (uint32_t)(seq[1] & 0x3F) << 6
                                  | (seq[2] & 0x3F));
        } else {
            uint32_t cp = (c & 0x07) << 18 | (uint32_t)(seq[1] & 0x3F) << 12
                          | (uint32_t)(seq[2] & 0x3F) << 6 | (seq[3] & 0x3F);
            cp -= 0x10000;
            out[o++] = (uint16_t)(0xD800 + (cp >> 10));
            out[o++] = (uint16_t)(0xDC00 + (cp & 0x3FF));
        }
        i += k;
    }
    if (o != room) return -1;
    if (terminate) out[o++] = 0;
    return need;
}

bool iron_bytes_valid_utf8(Iron_View_uint8_t b) {
    int64_t i = 0;
    while (i < b.len) {
        int k = iron__utf8_seq(b.ptr + i, b.len - i);
        if (!k) return false;
        i += k;
    }
    return true;
}

Iron_String iron_bytes_to_string_exact(Iron_View_uint8_t b) {
    return iron_string_from_cstr((const char *)b.ptr, (size_t)(b.len > 0 ? b.len : 0));
}

/* The bytes of a string as a view of it. */
static Iron_View_uint8_t string_view(Iron_String *s) {
    return (Iron_View_uint8_t){ (uint8_t *)iron_string_cstr(s), (int64_t)iron_string_byte_len(s) };
}

/* The bytes behind a view may be those of a mapped file, which another
 * process can write at any time (#3610). So what is checked is the copy that
 * the String keeps, never the view it was made from. */
bool iron_bytes_to_text(Iron_View_uint8_t b, Iron_String *out) {
    /* Longer than a String can be: an error where it is no text, and the
     * copy stops the program where it is. */
    if (b.len >= (int64_t)UINT32_MAX && !iron_bytes_valid_utf8(b)) return false;
    *out = iron_bytes_to_string_exact(b);
    if (iron_bytes_valid_utf8(string_view(out))) return true;
    iron_string_release(out);
    memset(out, 0, sizeof(*out));
    return false;
}

/* A copy of the bytes with each maximal invalid sequence replaced by
 * U+FFFD (one per byte that starts no valid sequence). */
Iron_String iron_bytes_to_string(Iron_View_uint8_t from) {
    Iron_String copy = iron_bytes_to_string_exact(from);
    Iron_View_uint8_t b = string_view(&copy);
    if (iron_bytes_valid_utf8(b)) return copy;
    size_t cap = (size_t)b.len * 3 + 1, w = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) iron_oom_abort("iron_bytes_to_string");
    int64_t i = 0;
    while (i < b.len) {
        int k = iron__utf8_seq(b.ptr + i, b.len - i);
        if (k) { memcpy(buf + w, b.ptr + i, (size_t)k); w += (size_t)k; i += k; }
        else { buf[w++] = (char)0xEF; buf[w++] = (char)0xBF; buf[w++] = (char)0xBD; i++; }
    }
    Iron_String s = iron_string_from_cstr(buf, w);
    free(buf);
    iron_string_release(&copy);
    return s;
}

/* The variable of a `for` loop is the bytes of its element, and a builder
 * in them is the address of its buffer. The round pins that buffer where
 * the element may be changed under it (emit_lent_stmt, #2539), and what
 * moves the buffer or gives it away stops the program here: growing the
 * builder, finish(), and the release of a builder that is replaced or
 * dropped. The fast path is one relaxed load of the pin count, on paths
 * that call the allocator anyway. */
#define IRON_SB_PIN_CHECK(data)                                                     \
    do {                                                                            \
        const void *_pc = (const void *)(uintptr_t)(data);                          \
        if (_pc && atomic_load_explicit(&iron_list_pin_count, memory_order_relaxed) && \
            iron_builder_is_pinned(_pc))                                            \
            iron_sb_pinned_panic();                                                 \
    } while (0)

/* StringBuilder storage is a heap string block (IronStrHdr, bytes, one
 * spare byte for the NUL) so finish() can hand it to a String as is. */
void iron_sb_grow_to(Iron_SBRT *sb, int64_t cap) {
    if (cap < sb->length || cap > (int64_t)UINT32_MAX - 1 ||
        (uint64_t)cap > SIZE_MAX - sizeof(IronStrHdr) - 1)
        iron_oom_abort("StringBuilder: a string is at most 4 GiB");
    IronStrHdr *old = sb->data ? ((IronStrHdr *)(uintptr_t)sb->data) - 1 : NULL;
    IRON_SB_PIN_CHECK(sb->data);
    IRON_VIEW_FREE_CHECK(old);
    IronStrHdr *h = (IronStrHdr *)realloc(old, sizeof(IronStrHdr) + (size_t)cap + 1);
    if (!h) iron_oom_abort("StringBuilder");
    if (!old) { atomic_init(&h->rc, 1); atomic_init(&h->chars, 0); h->capacity = 0; }
    sb->data = (int64_t)(uintptr_t)(h + 1);
    sb->capacity = cap;
}

void iron_sb_grow(Iron_SBRT *sb, int64_t extra) {
    if (sb->capacity < 0) sb->capacity = sb->length;
    if (extra < 0) extra = 0;
    int64_t need = sb->length + extra;
    if (need < sb->length || need > (int64_t)UINT32_MAX - 1)
        iron_oom_abort("StringBuilder: a string is at most 4 GiB");
    int64_t cap = sb->capacity ? sb->capacity * 2 : 32;
    if (cap < need) cap = need;
    if (cap > (int64_t)UINT32_MAX - 1) cap = (int64_t)UINT32_MAX - 1;
    iron_sb_grow_to(sb, cap);
}

Iron_String iron_sb_finish_with_slack(Iron_SBRT *sb, int64_t allowed_slack) {
    if (sb->capacity < 0) sb->capacity = sb->length;
    Iron_String s;
    memset(&s, 0, sizeof s);
    char *data = (char *)(uintptr_t)sb->data;
    size_t len = (size_t)sb->length;
    IRON_SB_PIN_CHECK(sb->data);
    if (!data || len <= IRON_STRING_SSO_MAX) {
        s = iron_string_from_cstr(data ? data : "", len);
        if (data) {
            IRON_VIEW_FREE_CHECK(((IronStrHdr *)data) - 1);
            free(((IronStrHdr *)data) - 1);
        }
    } else {
        IronStrHdr *h = ((IronStrHdr *)data) - 1;
        /* Give back a large unused tail. */
        if (sb->capacity - (int64_t)len > allowed_slack) {
            IRON_VIEW_FREE_CHECK(h);
            IronStrHdr *nh = (IronStrHdr *)realloc(h, sizeof(IronStrHdr) + len + 1);
            if (nh) { h = nh; data = (char *)(h + 1); }
        }
        data[len] = '\0';
        s.heap.data = data;
        s.heap.byte_length = (uint32_t)len;
        s.heap.codepoint_count = IRON_STRING_COUNT_UNKNOWN;
        s.heap.flags = 0x01;
    }
    sb->data = 0;
    sb->length = 0;
    sb->capacity = 0;
    return s;
}

Iron_String iron_sb_finish(Iron_SBRT *sb) {
    return iron_sb_finish_with_slack(sb, 4096);
}

void Iron_stringbuilder__release(int64_t data) {
    IRON_SB_PIN_CHECK(data);
    if (data) {
        IRON_VIEW_FREE_CHECK(((IronStrHdr *)(uintptr_t)data) - 1);
        free(((IronStrHdr *)(uintptr_t)data) - 1);
    }
}

void iron_sb_push_uint(void *sb, uint64_t n) {
    char tmp[20];
    int k = 20;
    do { tmp[--k] = (char)('0' + n % 10); n /= 10; } while (n);
    Iron_View_uint8_t v = { (uint8_t *)tmp + k, 20 - k };
    iron_sb_push_bytes(sb, v);
}

void iron_sb_push_int(void *sb, int64_t n) {
    if (n < 0) {
        iron_sb_push_byte(sb, '-');
        iron_sb_push_uint(sb, 0u - (uint64_t)n);
    } else {
        iron_sb_push_uint(sb, (uint64_t)n);
    }
}
