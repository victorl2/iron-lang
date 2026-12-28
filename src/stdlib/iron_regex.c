/* iron_regex.c: the regular expression engine of src/stdlib/regex.iron.
 *
 *   parser      pattern -> syntax tree, or an error with its position
 *   compiler    syntax tree -> a program for a machine that reads bytes.
 *               A class of characters becomes the byte sequences that
 *               encode them, so text is never decoded and a byte that is
 *               not part of valid UTF-8 matches nothing
 *   simulation  runs the program over the text with every thread at once
 *               (Pike's algorithm), in time bounded by the size of the
 *               program times the length of the text, with captures
 *   automaton   the same search as a deterministic automaton whose states
 *               are made when the text first needs them: one table read
 *               for each byte. It finds the end of the match, and one for
 *               the pattern read backwards finds the start. Its memory is
 *               bounded; when a text needs new states all the time, the
 *               simulation takes over
 *   literals    runs of bytes that every match contains. A vector search
 *               for one of them passes over the text that cannot match
 *
 * Nothing here backtracks and nothing recurses on the text; the parser and
 * the compiler recurse on the nesting of the pattern, which is limited. */

#include "iron_regex.h"
#include "iron_regex_unicode.h"

#include <stdatomic.h>
#if defined(__x86_64__)
#include <immintrin.h>
#elif defined(__ARM_NEON) && defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* What a pattern may be, so that no pattern, however it was made, takes
 * unreasonable time or memory. */
#define RX_MAX_REPEAT  1000
#define RX_MAX_NEST    250
#define RX_MAX_PROGRAM 200000      /* instructions and transitions */
#define RX_MAX_SLOTS   4000000     /* threads times positions per thread */

#define RX_MAX_CHAR 0x10FFFFu
#define RX_INF      (-1)

static void *rx_alloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) iron_oom_abort("regex");
    return p;
}

static void *rx_grow(void *old, size_t n) {
    void *p = realloc(old, n ? n : 1);
    if (!p) iron_oom_abort("regex");
    return p;
}

/* Makes room for one more element of an array {ptr, count, cap}. */
#define RX_ROOM(ptr, count, cap) do { \
    if ((count) == (cap)) { \
        (cap) = (cap) ? (cap) * 2 : 16; \
        (ptr) = rx_grow((ptr), (size_t)(cap) * sizeof *(ptr)); \
    } } while (0)

/* ── Memory of the parser and the compiler, given back at once ──────────── */

typedef struct RxChunk { struct RxChunk *next; size_t used, size; } RxChunk;
typedef struct { RxChunk *head; } RxArena;

static void *ar_alloc(RxArena *a, size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (!a->head || a->head->size - a->head->used < n) {
        size_t size = n > 8000 ? n : 8000;
        RxChunk *c = rx_alloc(sizeof(RxChunk) + 16 + size);
        c->next = a->head;
        c->used = 0;
        c->size = size;
        a->head = c;
    }
    uint8_t *base = (uint8_t *)(((uintptr_t)(a->head + 1) + 15) & ~(uintptr_t)15);
    void *p = base + a->head->used;
    a->head->used += n;
    return p;
}

static void ar_free(RxArena *a) {
    while (a->head) {
        RxChunk *next = a->head->next;
        free(a->head);
        a->head = next;
    }
}

/* ── Sets of characters ─────────────────────────────────────────────────── */

typedef struct { uint32_t lo, hi; } RxRange;
typedef struct { RxRange *r; int n, cap; } RxSet;

static void set_add(RxSet *s, uint32_t lo, uint32_t hi) {
    RX_ROOM(s->r, s->n, s->cap);
    s->r[s->n++] = (RxRange){lo, hi};
}

static int range_order(const void *a, const void *b) {
    const RxRange *x = a, *y = b;
    if (x->lo != y->lo) return x->lo < y->lo ? -1 : 1;
    return x->hi < y->hi ? -1 : x->hi > y->hi;
}

/* Sorted, and no two ranges touch. */
static void set_tidy(RxSet *s) {
    if (s->n < 2) return;
    qsort(s->r, (size_t)s->n, sizeof *s->r, range_order);
    int out = 0;
    for (int i = 1; i < s->n; i++) {
        if (s->r[i].lo <= s->r[out].hi || s->r[i].lo == s->r[out].hi + 1) {
            if (s->r[i].hi > s->r[out].hi) s->r[out].hi = s->r[i].hi;
        } else {
            s->r[++out] = s->r[i];
        }
    }
    s->n = out + 1;
}

/* Everything in 0 .. max that is not in the set. */
static void set_negate(RxSet *s, uint32_t max) {
    RxSet out = {0};
    uint32_t next = 0;
    bool done = false;
    set_tidy(s);
    for (int i = 0; i < s->n && !done; i++) {
        if (s->r[i].lo > next) set_add(&out, next, s->r[i].lo - 1);
        if (s->r[i].hi >= max) done = true;
        else next = s->r[i].hi + 1;
    }
    if (!done) set_add(&out, next, max);
    free(s->r);
    *s = out;
}

/* Adds the characters equal to one of the set when case is ignored. */
static void set_fold(RxSet *s, bool bytes) {
    set_tidy(s);
    int n = s->n;
    if (bytes) {
        for (int i = 0; i < n; i++) {
            RxRange r = s->r[i];
            for (uint32_t c = 'a'; c <= 'z'; c++) {
                if (r.lo <= c && c <= r.hi) set_add(s, c - 32, c - 32);
                if (r.lo <= c - 32 && c - 32 <= r.hi) set_add(s, c, c);
            }
        }
    } else {
        int total = (int)(sizeof iron_regex_fold / sizeof *iron_regex_fold);
        for (int i = 0; i < n; i++) {
            RxRange r = s->r[i];
            int a = 0, b = total;
            while (a < b) {
                int m = (a + b) / 2;
                if (iron_regex_fold[m][0] < r.lo) a = m + 1; else b = m;
            }
            for (; a < total && iron_regex_fold[a][0] <= r.hi; a++)
                set_add(s, iron_regex_fold[a][1], iron_regex_fold[a][1]);
        }
    }
    set_tidy(s);
}

/* ── Syntax tree ────────────────────────────────────────────────────────── */

enum { N_EMPTY, N_CLASS, N_CAT, N_ALT, N_REP, N_CAP, N_ASSERT };

/* What must hold between two bytes. Bits, since the simulation computes
 * all of them for a position at once. */
enum {
    A_TEXT_START = 1, A_TEXT_END = 2, A_LINE_START = 4, A_LINE_END = 8,
    A_WORD = 16, A_NOT_WORD = 32,
};

typedef struct RxNode RxNode;
struct RxNode {
    uint8_t  type;
    bool     nullable;          /* can match the empty text */
    bool     lazy;              /* N_REP */
    uint8_t  assertion;         /* N_ASSERT */
    int      min, max;          /* N_REP; N_CAP keeps its number in min */
    int      n;                 /* N_CLASS: ranges; N_CAT, N_ALT: children */
    RxRange *ranges;            /* tidy, within what the mode can match */
    RxNode **kids;              /* N_REP and N_CAP have one */
};

/* ── Parser ─────────────────────────────────────────────────────────────── */

enum { F_CASE = 1, F_MULTI = 2, F_DOTALL = 4, F_SPACE = 8 };

typedef struct {
    const uint8_t    *pat;
    int64_t           len, at;
    bool              bytes;
    int               flags;
    int               depth;
    int               groups;
    char            **names;    /* by group number, NULL without a name */
    int               names_cap;
    RxArena          *arena;
    iron_regex_error *err;
    RxNode          **stack;    /* children of the lists being read */
    int               stack_n, stack_cap;
} RxParser;

static RxNode *px_fail(RxParser *p, int kind, int64_t at, const char *text) {
    if (!p->err->kind) {
        p->err->kind = kind;
        p->err->at = at;
        snprintf(p->err->text, sizeof p->err->text, "%s", text);
    }
    return NULL;
}
#define INVALID(at, text)     px_fail(p, IRON_REGEX_INVALID, (at), (text))
#define UNSUPPORTED(at, text) px_fail(p, IRON_REGEX_UNSUPPORTED, (at), (text))

static bool px_at(const RxParser *p, const char *s) {
    size_t n = strlen(s);
    return (size_t)(p->len - p->at) >= n && memcmp(p->pat + p->at, s, n) == 0;
}

static int px_peek(const RxParser *p) { return p->at < p->len ? p->pat[p->at] : -1; }

/* The length of the valid UTF-8 character at s[0], 0 when there is none. */
static int utf8_len(const uint8_t *s, int64_t n) {
    if (n <= 0) return 0;
    uint8_t c = s[0];
    if (c < 0x80) return 1;
    if (c < 0xC2 || c > 0xF4) return 0;
    if (n < 2) return 0;
    if (c < 0xE0) return (s[1] & 0xC0) == 0x80 ? 2 : 0;
    uint8_t lo = c == 0xE0 ? 0xA0 : c == 0xF0 ? 0x90 : 0x80;
    uint8_t hi = c == 0xED ? 0x9F : c == 0xF4 ? 0x8F : 0xBF;
    if (s[1] < lo || s[1] > hi || n < 3 || (s[2] & 0xC0) != 0x80) return 0;
    if (c < 0xF0) return 3;
    return n >= 4 && (s[3] & 0xC0) == 0x80 ? 4 : 0;
}

/* The character at `at`; the pattern is known to be valid UTF-8. */
static uint32_t px_char(RxParser *p) {
    const uint8_t *s = p->pat + p->at;
    int n = utf8_len(s, p->len - p->at);
    p->at += n;
    switch (n) {
        case 1:  return s[0];
        case 2:  return (uint32_t)(s[0] & 0x1F) << 6 | (s[1] & 0x3F);
        case 3:  return (uint32_t)(s[0] & 0x0F) << 12 | (uint32_t)(s[1] & 0x3F) << 6 | (s[2] & 0x3F);
        default: return (uint32_t)(s[0] & 0x07) << 18 | (uint32_t)(s[1] & 0x3F) << 12
                      | (uint32_t)(s[2] & 0x3F) << 6 | (s[3] & 0x3F);
    }
}

static RxNode *node_new(RxParser *p, int type) {
    RxNode *n = ar_alloc(p->arena, sizeof *n);
    memset(n, 0, sizeof *n);
    n->type = (uint8_t)type;
    return n;
}

static RxNode *node_assert(RxParser *p, int which) {
    RxNode *n = node_new(p, N_ASSERT);
    n->assertion = (uint8_t)which;
    n->nullable = true;
    return n;
}

static uint32_t px_max(const RxParser *p) { return p->bytes ? 0xFF : RX_MAX_CHAR; }

/* A class node of the set, which it frees. */
static RxNode *node_class(RxParser *p, RxSet *s) {
    set_tidy(s);
    if (!p->bytes) {
        /* The surrogates are not characters: valid UTF-8 has none. */
        RxSet out = {0};
        for (int i = 0; i < s->n; i++) {
            RxRange r = s->r[i];
            if (r.hi < 0xD800 || r.lo > 0xDFFF) { set_add(&out, r.lo, r.hi); continue; }
            if (r.lo < 0xD800) set_add(&out, r.lo, 0xD7FF);
            if (r.hi > 0xDFFF) set_add(&out, 0xE000, r.hi);
        }
        free(s->r);
        *s = out;
    }
    RxNode *n = node_new(p, N_CLASS);
    n->n = s->n;
    n->ranges = ar_alloc(p->arena, (size_t)s->n * sizeof(RxRange));
    if (s->n) memcpy(n->ranges, s->r, (size_t)s->n * sizeof(RxRange));
    free(s->r);
    *s = (RxSet){0};
    return n;
}

/* The nodes on the stack from `base` on as one node. */
static RxNode *node_list(RxParser *p, int type, int base) {
    int n = p->stack_n - base;
    RxNode *out;
    if (n == 0) {
        out = node_new(p, N_EMPTY);
        out->nullable = true;
    } else if (n == 1) {
        out = p->stack[base];
    } else {
        out = node_new(p, type);
        out->n = n;
        out->kids = ar_alloc(p->arena, (size_t)n * sizeof *out->kids);
        memcpy(out->kids, p->stack + base, (size_t)n * sizeof *out->kids);
        out->nullable = type == N_CAT;
        for (int i = 0; i < n; i++) {
            if (type == N_CAT && !out->kids[i]->nullable) out->nullable = false;
            if (type == N_ALT && out->kids[i]->nullable) out->nullable = true;
        }
    }
    p->stack_n = base;
    return out;
}

static void px_push(RxParser *p, RxNode *n) {
    RX_ROOM(p->stack, p->stack_n, p->stack_cap);
    p->stack[p->stack_n++] = n;
}

/* One character of the pattern, as text: with the flags in force. */
static RxNode *node_char(RxParser *p, uint32_t c, bool from_escape) {
    if (p->bytes && c > 0x7F && !from_escape) {
        /* A character beyond ASCII is its UTF-8 bytes. */
        uint8_t b[4];
        int n = 0;
        if (c < 0x800) {
            b[n++] = (uint8_t)(0xC0 | c >> 6);
        } else {
            if (c < 0x10000) {
                b[n++] = (uint8_t)(0xE0 | c >> 12);
            } else {
                b[n++] = (uint8_t)(0xF0 | c >> 18);
                b[n++] = (uint8_t)(0x80 | (c >> 12 & 0x3F));
            }
            b[n++] = (uint8_t)(0x80 | (c >> 6 & 0x3F));
        }
        b[n++] = (uint8_t)(0x80 | (c & 0x3F));
        int base = p->stack_n;
        for (int i = 0; i < n; i++) {
            RxSet s = {0};
            set_add(&s, b[i], b[i]);
            px_push(p, node_class(p, &s));
        }
        return node_list(p, N_CAT, base);
    }
    RxSet s = {0};
    set_add(&s, c, c);
    if (p->flags & F_CASE) set_fold(&s, p->bytes);
    return node_class(p, &s);
}

static bool ascii_letter(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static bool ascii_digit(int c) { return c >= '0' && c <= '9'; }
static bool word_byte(int c) { return ascii_letter(c) || ascii_digit(c) || c == '_'; }

/* \d, \w, \s and their complements. */
static void add_perl_class(RxParser *p, RxSet *out, int which) {
    RxSet s = {0};
    switch (which | 32) {
        case 'd': set_add(&s, '0', '9'); break;
        case 's': set_add(&s, '\t', '\r'); set_add(&s, ' ', ' '); break;
        default:  set_add(&s, '0', '9'); set_add(&s, 'A', 'Z');
                  set_add(&s, '_', '_'); set_add(&s, 'a', 'z'); break;
    }
    if (which < 'a') set_negate(&s, px_max(p));
    for (int i = 0; i < s.n; i++) set_add(out, s.r[i].lo, s.r[i].hi);
    free(s.r);
}

/* \p{..} and \P{..}, with `at` after the p. */
static bool add_property(RxParser *p, RxSet *out, bool negated, int64_t start) {
    if (p->bytes) {
        UNSUPPORTED(start, "\\p is for text, and this pattern matches bytes");
        return false;
    }
    char name[3] = {0};
    int n = 0;
    if (px_peek(p) == '{') {
        p->at++;
        if (px_peek(p) == '^') { negated = !negated; p->at++; }
        while (p->at < p->len && p->pat[p->at] != '}') {
            if (n < 2) name[n] = (char)p->pat[p->at];
            n++;
            p->at++;
        }
        if (p->at == p->len) { INVALID(start, "\\p{ without its }"); return false; }
        p->at++;
    } else if (ascii_letter(px_peek(p))) {
        name[n++] = (char)p->pat[p->at++];
    }
    if (n == 0) { INVALID(start, "\\p without the name of a category, as in \\p{Lu}"); return false; }
    uint32_t wanted = 0;
    if (n <= 2) {
        for (int i = 0; iron_regex_gc_names[2 * i]; i++)
            if (iron_regex_gc_names[2 * i] == name[0] && (n == 1 || iron_regex_gc_names[2 * i + 1] == name[1]))
                wanted |= 1u << i;
    }
    if (!wanted) {
        UNSUPPORTED(start, "\\p takes a Unicode general category, one letter or two, as L or Lu");
        return false;
    }
    RxSet s = {0};
    int total = (int)(sizeof iron_regex_gc / sizeof *iron_regex_gc);
    for (int i = 0; i < total; i++) {
        if (!(wanted >> (iron_regex_gc[i] & 0xFF) & 1)) continue;
        uint32_t last = i + 1 < total ? (iron_regex_gc[i + 1] >> 8) - 1 : RX_MAX_CHAR;
        set_add(&s, iron_regex_gc[i] >> 8, last);
    }
    if (p->flags & F_CASE) set_fold(&s, false);
    if (negated) set_negate(&s, RX_MAX_CHAR);
    for (int i = 0; i < s.n; i++) set_add(out, s.r[i].lo, s.r[i].hi);
    free(s.r);
    return true;
}

static int hex_digit(int c) {
    if (ascii_digit(c)) return c - '0';
    c |= 32;
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* An escape that stands for one character, with `at` on the byte after the
 * backslash: the character, or -1 with an error. */
static int64_t px_escaped_char(RxParser *p) {
    int64_t start = p->at - 1;
    int c = px_peek(p);
    if (c < 0) { INVALID(start, "a \\ at the end of the pattern"); return -1; }
    if (c > 0x7F) { INVALID(start, "a \\ before a character that needs none"); return -1; }
    p->at++;
    switch (c) {
        case 'n': return '\n';
        case 'r': return '\r';
        case 't': return '\t';
        case 'f': return '\f';
        case 'v': return '\v';
        case 'a': return '\a';
        case 'x': {
            uint32_t v = 0;
            int digits = 0;
            if (px_peek(p) == '{') {
                p->at++;
                while (hex_digit(px_peek(p)) >= 0) {
                    if (v <= RX_MAX_CHAR) v = v * 16 + (uint32_t)hex_digit(px_peek(p));
                    digits++;
                    p->at++;
                }
                if (px_peek(p) != '}' || !digits) {
                    INVALID(start, "\\x{ takes hexadecimal digits and a }");
                    return -1;
                }
                p->at++;
            } else {
                for (; digits < 2 && hex_digit(px_peek(p)) >= 0; digits++)
                    v = v * 16 + (uint32_t)hex_digit(p->pat[p->at++]);
                if (digits != 2) { INVALID(start, "\\x takes two hexadecimal digits, or \\x{...}"); return -1; }
            }
            if (p->bytes && v > 0xFF) { INVALID(start, "a \\x{...} over FF in a pattern that matches bytes"); return -1; }
            if (v > RX_MAX_CHAR || (v >= 0xD800 && v <= 0xDFFF)) {
                INVALID(start, "\\x{...} is not a Unicode character");
                return -1;
            }
            return v;
        }
        default: break;
    }
    if (ascii_letter(c)) { INVALID(start, "an escape that means nothing"); return -1; }
    if (ascii_digit(c)) { INVALID(start, "an escaped digit: a character by its number is \\x41"); return -1; }
    return c;
}

static const struct { const char *name; uint8_t r[8]; } k_posix[] = {
    {"alnum", {'0', '9', 'A', 'Z', 'a', 'z'}}, {"alpha", {'A', 'Z', 'a', 'z'}},
    {"ascii", {0, 127}},                       {"blank", {'\t', '\t', ' ', ' '}},
    {"cntrl", {0, 31, 127, 127}},              {"digit", {'0', '9'}},
    {"graph", {'!', '~'}},                     {"lower", {'a', 'z'}},
    {"print", {' ', '~'}},                     {"punct", {'!', '/', ':', '@', '[', '`', '{', '~'}},
    {"space", {'\t', '\r', ' ', ' '}},         {"upper", {'A', 'Z'}},
    {"word", {'0', '9', 'A', 'Z', '_', '_', 'a', 'z'}},
    {"xdigit", {'0', '9', 'A', 'F', 'a', 'f'}},
};

/* A character in a class, for one end of a range: -1 on error, -2 when it
 * was a set (\d, \p{..}), which went into `sets`. */
static int64_t px_class_item(RxParser *p, RxSet *sets) {
    int64_t start = p->at;
    if (px_peek(p) != '\\') {
        uint32_t c = px_char(p);
        if (p->bytes && c > 0x7F) {
            INVALID(start, "a class of a pattern that matches bytes holds bytes: write \\xE9");
            return -1;
        }
        return c;
    }
    p->at++;
    int c = px_peek(p);
    if (c > 0 && strchr("dwsDWS", c)) {
        p->at++;
        add_perl_class(p, sets, c);
        return -2;
    }
    if (c == 'p' || c == 'P') {
        p->at++;
        return add_property(p, sets, c == 'P', start) ? -2 : -1;
    }
    if (c == 'b') { INVALID(start, "\\b in a class: a backspace is \\x08"); return -1; }
    return px_escaped_char(p);
}

static RxNode *px_class(RxParser *p) {
    int64_t start = p->at++;
    RxSet chars = {0}, sets = {0};     /* only `chars` is folded */
    bool negated = false, first = true;
    if (px_peek(p) == '^') { negated = true; p->at++; }
    for (;; first = false) {
        int c = px_peek(p);
        if (c < 0) { INVALID(start, "a [ without its ]"); goto fail; }
        if (c == ']' && !first) { p->at++; break; }
        if (px_at(p, "[:")) {
            const uint8_t *name = p->pat + p->at + 2;
            int64_t left = p->len - p->at - 2, n = 0;
            while (n < left && (ascii_letter(name[n]) || name[n] == '^')) n++;
            if (n + 1 < left && name[n] == ':' && name[n + 1] == ']') {
                int64_t skip = n + 4;
                bool other = n > 0 && name[0] == '^';
                if (other) { name++; n--; }
                int k = -1;
                for (int i = 0; i < (int)(sizeof k_posix / sizeof *k_posix); i++)
                    if ((int64_t)strlen(k_posix[i].name) == n && memcmp(k_posix[i].name, name, (size_t)n) == 0) k = i;
                if (k < 0) { INVALID(p->at, "no class has this name"); goto fail; }
                RxSet s = {0};
                for (int i = 0; i < 8 && k_posix[k].r[i + 1]; i += 2) set_add(&s, k_posix[k].r[i], k_posix[k].r[i + 1]);
                if (p->flags & F_CASE) set_fold(&s, true);
                if (other) set_negate(&s, px_max(p));
                for (int i = 0; i < s.n; i++) set_add(&sets, s.r[i].lo, s.r[i].hi);
                free(s.r);
                p->at += skip;
                continue;
            }
        }
        int64_t item = p->at;
        if (c == '-' && !first && p->at + 1 < p->len && p->pat[p->at + 1] != ']') {
            INVALID(item, "a - in a class is first, last or escaped");
            goto fail;
        }
        int64_t lo = px_class_item(p, &sets);
        if (lo == -1) goto fail;
        if (px_peek(p) == '-' && p->at + 1 < p->len && p->pat[p->at + 1] != ']') {
            p->at++;
            int64_t hi = lo == -2 || px_at(p, "[:") ? -2 : px_class_item(p, &sets);
            if (hi == -1) goto fail;
            if (hi == -2) { INVALID(item, "a range that does not go from a character to a character"); goto fail; }
            if (hi < lo) { INVALID(item, "a range whose end comes before its start"); goto fail; }
            set_add(&chars, (uint32_t)lo, (uint32_t)hi);
        } else if (lo >= 0) {
            set_add(&chars, (uint32_t)lo, (uint32_t)lo);
        }
    }
    if (p->flags & F_CASE) set_fold(&chars, p->bytes);
    for (int i = 0; i < sets.n; i++) set_add(&chars, sets.r[i].lo, sets.r[i].hi);
    free(sets.r);
    if (negated) set_negate(&chars, px_max(p));
    return node_class(p, &chars);
fail:
    free(chars.r);
    free(sets.r);
    return NULL;
}

/* White space and comments between items, under (?x). */
static void px_skip_space(RxParser *p) {
    if (!(p->flags & F_SPACE)) return;
    while (p->at < p->len) {
        int c = p->pat[p->at];
        if (c == '#') {
            while (p->at < p->len && p->pat[p->at] != '\n') p->at++;
        } else if (c == ' ' || (c >= '\t' && c <= '\r')) {
            p->at++;
        } else {
            return;
        }
    }
}

static RxNode *px_alternation(RxParser *p);

/* The name of a group, with `at` on its first character. */
static char *px_group_name(RxParser *p, int64_t group_at) {
    int64_t start = p->at;
    while (p->at < p->len && word_byte(p->pat[p->at])) p->at++;
    size_t n = (size_t)(p->at - start);
    if (px_peek(p) != '>') {
        INVALID(group_at, "the name of a group is letters, digits and _, and ends with >");
        return NULL;
    }
    if (n == 0 || ascii_digit(p->pat[start])) {
        INVALID(group_at, "the name of a group starts with a letter or _");
        return NULL;
    }
    p->at++;
    for (int i = 1; i <= p->groups; i++) {
        if (p->names[i] && strlen(p->names[i]) == n && memcmp(p->names[i], p->pat + start, n) == 0) {
            INVALID(group_at, "two groups with one name");
            return NULL;
        }
    }
    char *name = rx_alloc(n + 1);
    memcpy(name, p->pat + start, n);
    name[n] = 0;
    return name;
}

/* A group, or the flags of (?i), which is an empty node with *flags_only. */
static RxNode *px_group(RxParser *p, bool *flags_only) {
    int64_t start = p->at++;
    int saved = p->flags;
    int number = 0;
    char *name = NULL;
    *flags_only = false;
    if (px_peek(p) == '*') return UNSUPPORTED(start, "a backtracking verb");
    if (px_peek(p) == '?') {
        p->at++;
        if (px_at(p, "=") || px_at(p, "!")) return UNSUPPORTED(start, "look-ahead");
        if (px_at(p, "<=") || px_at(p, "<!")) return UNSUPPORTED(start, "look-behind");
        if (px_at(p, ">")) return UNSUPPORTED(start, "an atomic group");
        if (px_at(p, "(")) return UNSUPPORTED(start, "a conditional");
        if (px_at(p, "|")) return UNSUPPORTED(start, "a branch reset group");
        if (px_at(p, "P=")) return UNSUPPORTED(start, "a backreference");
        if (px_at(p, "#")) return UNSUPPORTED(start, "a (?#...) comment: (?x) allows # comments");
        if (px_at(p, "P>") || px_at(p, "R") || px_at(p, "&") || ascii_digit(px_peek(p)))
            return UNSUPPORTED(start, "recursion into a group");
        if (px_at(p, "'")) return UNSUPPORTED(start, "a name in quotes: write (?<name>...)");
        if (px_at(p, "P<") || px_at(p, "<")) {
            p->at += p->pat[p->at] == 'P' ? 2 : 1;
            name = px_group_name(p, start);
            if (!name) return NULL;
            number = 1;
        } else {
            bool on = true, any = false;
            int flags = p->flags;
            for (;; p->at++) {
                int c = px_peek(p), bit;
                if (c == 'i') bit = F_CASE;
                else if (c == 'm') bit = F_MULTI;
                else if (c == 's') bit = F_DOTALL;
                else if (c == 'x') bit = F_SPACE;
                else if (c == '-' && on) { on = false; any = false; continue; }
                else break;
                any = true;
                flags = on ? flags | bit : flags & ~bit;
            }
            int c = px_peek(p);
            if (c < 0) return INVALID(start, "a ( without its )");
            if ((c != ':' && c != ')') || (!any && (c == ')' || !on)))
                return ascii_letter(c) || c == '^' ? UNSUPPORTED(start, "the flags are i, m, s and x")
                                                   : INVALID(start, "(? starts nothing here");
            p->at++;
            p->flags = flags;
            if (c == ')') {
                *flags_only = true;
                return node_list(p, N_CAT, p->stack_n);
            }
        }
    } else {
        number = 1;
    }
    if (number) {
        number = ++p->groups;
        while (number >= p->names_cap) {
            int cap = p->names_cap ? p->names_cap * 2 : 8;
            p->names = rx_grow(p->names, (size_t)cap * sizeof *p->names);
            memset(p->names + p->names_cap, 0, (size_t)(cap - p->names_cap) * sizeof *p->names);
            p->names_cap = cap;
        }
        p->names[number] = name;
    }
    if (++p->depth > RX_MAX_NEST) return px_fail(p, IRON_REGEX_TOO_LARGE, start, "groups nested over 250 deep");
    RxNode *inner = px_alternation(p);
    p->depth--;
    if (!inner) return NULL;
    if (px_peek(p) != ')') return INVALID(start, "a ( without its )");
    p->at++;
    p->flags = saved;
    if (!number) return inner;
    RxNode *n = node_new(p, N_CAP);
    n->min = number;
    n->n = 1;
    n->kids = ar_alloc(p->arena, sizeof *n->kids);
    n->kids[0] = inner;
    n->nullable = inner->nullable;
    return n;
}

static RxNode *px_escape(RxParser *p) {
    int64_t start = p->at++;
    int c = px_peek(p);
    switch (c) {
        case 'd': case 'D': case 'w': case 'W': case 's': case 'S': {
            RxSet s = {0};
            p->at++;
            add_perl_class(p, &s, c);
            return node_class(p, &s);
        }
        case 'p': case 'P': {
            RxSet s = {0};
            p->at++;
            if (!add_property(p, &s, c == 'P', start)) { free(s.r); return NULL; }
            return node_class(p, &s);
        }
        case 'b': p->at++; return node_assert(p, A_WORD);
        case 'B': p->at++; return node_assert(p, A_NOT_WORD);
        case 'A': p->at++; return node_assert(p, A_TEXT_START);
        case 'z': p->at++; return node_assert(p, A_TEXT_END);
        case 'Z': return UNSUPPORTED(start, "\\Z, which engines disagree about: the end of the text is \\z");
        case 'G': case 'K': case 'Q': case 'E': case 'R': case 'X': case 'C': case 'N': case 'h': case 'H': case 'V':
            return UNSUPPORTED(start, "an escape of another engine");
        case 'k': case 'g': return UNSUPPORTED(start, "a backreference");
        case 'u': case 'U': return UNSUPPORTED(start, "an escape of another engine: a character by its number is \\x{20AC}");
        default: break;
    }
    if (c >= '1' && c <= '9') return UNSUPPORTED(start, "a backreference");
    bool hex = c == 'x';
    int64_t v = px_escaped_char(p);
    if (v < 0) return NULL;
    return node_char(p, (uint32_t)v, hex);
}

/* The repetition at `at`: false when there is none, or on an error. */
static bool px_repeat(RxParser *p, int *min, int *max) {
    int c = px_peek(p);
    int64_t start = p->at;
    if (c == '*') { *min = 0; *max = RX_INF; p->at++; return true; }
    if (c == '+') { *min = 1; *max = RX_INF; p->at++; return true; }
    if (c == '?') { *min = 0; *max = 1; p->at++; return true; }
    if (c != '{') return false;
    p->at++;
    int v[2] = {0, 0}, digits[2] = {0, 0};
    bool comma = false;
    for (int i = 0; i < 2; i++) {
        for (; ascii_digit(px_peek(p)); p->at++, digits[i]++)
            if (v[i] <= RX_MAX_REPEAT) v[i] = v[i] * 10 + (px_peek(p) - '0');
        if (i == 0) {
            if (px_peek(p) != ',') break;
            comma = true;
            p->at++;
        }
    }
    if (px_peek(p) != '}' || !digits[0]) {
        INVALID(start, "a { that is not a repetition such as {2,5} is written \\{");
        return false;
    }
    p->at++;
    *min = v[0];
    *max = !comma ? v[0] : digits[1] ? v[1] : RX_INF;
    if (v[0] > RX_MAX_REPEAT || v[1] > RX_MAX_REPEAT) {
        px_fail(p, IRON_REGEX_TOO_LARGE, start, "a repetition of more than 1000 times");
        return false;
    }
    if (*max != RX_INF && *max < *min) {
        INVALID(start, "a repetition whose maximum is below its minimum");
        return false;
    }
    return true;
}

static RxNode *px_sequence(RxParser *p) {
    int base = p->stack_n;
    for (;;) {
        px_skip_space(p);
        int64_t start = p->at;
        int c = px_peek(p);
        bool repeatable = true;
        RxNode *item;
        if (c < 0 || c == '|' || c == ')') return node_list(p, N_CAT, base);
        switch (c) {
            case '(': {
                bool flags_only;
                item = px_group(p, &flags_only);
                repeatable = !flags_only;
                break;
            }
            case '[': item = px_class(p); break;
            case '\\': item = px_escape(p); break;
            case '.': {
                RxSet s = {0};
                p->at++;
                if (p->flags & F_DOTALL) {
                    set_add(&s, 0, px_max(p));
                } else {
                    set_add(&s, 0, '\n' - 1);
                    set_add(&s, '\n' + 1, px_max(p));
                }
                item = node_class(p, &s);
                break;
            }
            case '^': p->at++; item = node_assert(p, p->flags & F_MULTI ? A_LINE_START : A_TEXT_START); break;
            case '$': p->at++; item = node_assert(p, p->flags & F_MULTI ? A_LINE_END : A_TEXT_END); break;
            case '*': case '+': case '?': return INVALID(start, "a repetition with nothing before it");
            case '{': return INVALID(start, "a { that is not a repetition such as {2,5} is written \\{");
            default: item = node_char(p, px_char(p), false); break;
        }
        if (!item) return NULL;
        if (item->type == N_ASSERT && c != '(') repeatable = false;
        px_skip_space(p);
        int64_t rep_at = p->at;
        int min, max;
        if (px_repeat(p, &min, &max)) {
            if (!repeatable) return INVALID(rep_at, "a repetition with nothing before it");
            RxNode *rep = node_new(p, N_REP);
            rep->min = min;
            rep->max = max;
            rep->n = 1;
            rep->kids = ar_alloc(p->arena, sizeof *rep->kids);
            rep->kids[0] = item;
            rep->nullable = min == 0 || item->nullable;
            if (px_peek(p) == '?') { rep->lazy = true; p->at++; }
            else if (px_peek(p) == '+') return UNSUPPORTED(rep_at, "a possessive repetition");
            px_skip_space(p);
            int again = px_peek(p);
            if (again == '*' || again == '+' || again == '?' || again == '{')
                return INVALID(p->at, "a repetition of a repetition: put the first one in (?:...)");
            item = rep;
        } else if (p->err->kind) {
            return NULL;
        }
        px_push(p, item);
    }
}

static RxNode *px_alternation(RxParser *p) {
    int base = p->stack_n;
    for (;;) {
        RxNode *n = px_sequence(p);
        if (!n) return NULL;
        px_push(p, n);
        if (px_peek(p) != '|') return node_list(p, N_ALT, base);
        p->at++;
    }
}

/* ── Program ────────────────────────────────────────────────────────────── */

enum { I_SET, I_SPLIT, I_ASSERT, I_SAVE, I_MATCH };

typedef struct {
    uint8_t  op;
    uint8_t  assertion;     /* I_ASSERT */
    uint32_t a;             /* I_SET: first transition; else the next instruction */
    uint32_t b;             /* I_SET: transitions; I_SPLIT: the other next
                             * instruction, tried second; I_SAVE: slot */
} RxInst;

/* On a byte in lo .. hi, go to `next`. */
typedef struct { uint32_t next; uint8_t lo, hi; } RxTrans;

typedef struct {
    RxInst  *inst;
    RxTrans *trans;
    int      n, cap, tn, tcap;
    uint32_t start;
    uint32_t loop;          /* start, or else skip one byte and again */
    int      sets;          /* I_SET instructions, and the match */
} RxProgram;

#define RX_LITERAL  16      /* bytes of a literal that are looked at */
#define RX_LITERALS 4

/* Fits the bytes b with ((b & mask) - low) <= span: one byte, a letter in
 * both cases, or a range. */
typedef struct { uint8_t at, mask, low, span; } RxTest;

/* A run of bytes, each one of a set, that every match contains. */
typedef struct {
    int      n;
    int      offset;        /* from the start of the match, -1 when it varies */
    int      tests;         /* the rarest places of the run, for the vectors */
    RxTest   test[3];
    bool     masks;         /* a test has a mask */
    uint16_t fits[256];     /* bit i: the byte is in set i */
} RxLiteral;

#define RX_CACHES 8

typedef struct RxCache RxCache;

struct iron_regex {
    bool        bytes;
    int         groups;
    char      **names;
    RxProgram   prog;
    RxProgram   back;       /* the pattern read from its end; empty when it
                             * is too large, and then there is no automaton */
    bool        nullable;
    /* Bytes the program never tells apart have one number. */
    uint8_t     kind[256];
    int         kinds;
    RxLiteral  *literals;   /* the rarest first, by a guess */
    int         nliterals;
    bool        exact;      /* the first literal is the whole pattern */
    bool        in_line;    /* no match holds a line feed */
    bool        wide;       /* the processor has AVX2 */
    /* Working memory of searches that are not running, for the next ones. */
    _Atomic(RxCache *) caches[RX_CACHES];
};

/* ── Compiler ───────────────────────────────────────────────────────────── */

typedef struct {
    RxProgram *out;
    bool       bytes;
    bool       back;        /* read from the end */
    int64_t    work;
    bool       too_large;
} RxCompiler;

static bool cc_spend(RxCompiler *c, int64_t n) {
    c->work += n;
    if (c->work > 4 * (int64_t)RX_MAX_PROGRAM || c->out->n + c->out->tn > RX_MAX_PROGRAM) c->too_large = true;
    return !c->too_large;
}

static uint32_t cc_inst(RxCompiler *c, int op, uint32_t a, uint32_t b) {
    RxProgram *g = c->out;
    RX_ROOM(g->inst, g->n, g->cap);
    g->inst[g->n] = (RxInst){(uint8_t)op, 0, a, b};
    if (op == I_SET || op == I_MATCH) g->sets++;
    return (uint32_t)g->n++;
}

static void cc_trans(RxCompiler *c, uint8_t lo, uint8_t hi, uint32_t next) {
    RxProgram *g = c->out;
    RX_ROOM(g->trans, g->tn, g->tcap);
    g->trans[g->tn++] = (RxTrans){next, lo, hi};
}

/* A class of characters as the automaton of the byte sequences that encode
 * them, without two nodes that do the same. Node 0 is the end. */
typedef struct { int first, n; } RxDagNode;
typedef struct { uint8_t lo, hi; int to; } RxDagEdge;
typedef struct {
    RxDagNode *node;
    RxDagEdge *edge;
    int        n, cap, en, ecap;
    int        full[4];     /* the node of any k continuation bytes, or 0 */
} RxDag;

/* The node with the edges from `first` on: an old one when there is one. */
static int dag_node(RxDag *d, int first) {
    int n = d->en - first;
    for (int i = d->n - 1; i > 0; i--) {
        if (d->node[i].n != n) continue;
        const RxDagEdge *a = d->edge + d->node[i].first, *b = d->edge + first;
        int k = 0;
        while (k < n && a[k].lo == b[k].lo && a[k].hi == b[k].hi && a[k].to == b[k].to) k++;
        if (k == n) { d->en = first; return i; }
    }
    RX_ROOM(d->node, d->n, d->cap);
    d->node[d->n] = (RxDagNode){first, n};
    return d->n++;
}

typedef struct { RxDagEdge e[64]; int n; } RxEdges;

static void edges_add(RxEdges *s, uint8_t lo, uint8_t hi, int to) {
    if (s->n && s->e[s->n - 1].to == to && s->e[s->n - 1].hi + 1 == lo) s->e[s->n - 1].hi = hi;
    else s->e[s->n++] = (RxDagEdge){lo, hi, to};
}

/* The node that reads the last `k` bytes of the characters of r[0 .. n)
 * that lie in base .. base + 64^k - 1. 0 when k is 0. */
static int dag_tail(RxDag *d, const RxRange *r, int n, uint32_t base, int k) {
    if (k == 0) return 0;
    uint32_t span = 1u << (6 * (k - 1));
    bool all = r[0].lo <= base && r[0].hi >= base + 64 * span - 1;
    if (all && d->full[k]) return d->full[k];
    RxEdges out;
    out.n = 0;
    int i = 0;
    if (all) edges_add(&out, 0x80, 0xBF, dag_tail(d, r, n, base, k - 1));
    for (uint32_t b = 0; b < 64 && !all; b++) {
        uint32_t lo = base + b * span, hi = lo + span - 1;
        while (i < n && r[i].hi < lo) i++;
        if (i == n) break;
        if (r[i].lo > hi) continue;
        edges_add(&out, (uint8_t)(0x80 + b), (uint8_t)(0x80 + b), dag_tail(d, r + i, n - i, lo, k - 1));
    }
    int first = d->en;
    for (int e = 0; e < out.n; e++) {
        RX_ROOM(d->edge, d->en, d->ecap);
        d->edge[d->en++] = out.e[e];
    }
    int node = dag_node(d, first);
    if (all) d->full[k] = node;
    return node;
}

/* The leads of the sequences of k + 1 bytes, for the characters lo .. hi. */
static void dag_leads(RxDag *d, const RxRange *r, int n, uint32_t lo, uint32_t hi, int k, uint8_t lead, RxDagEdge **out,
                      int *on, int *ocap) {
    RxRange *part = rx_alloc((size_t)n * sizeof *part);
    int m = 0;
    for (int i = 0; i < n; i++) {
        if (r[i].hi < lo || r[i].lo > hi) continue;
        part[m++] = (RxRange){r[i].lo > lo ? r[i].lo : lo, r[i].hi < hi ? r[i].hi : hi};
    }
    uint32_t span = 1u << (6 * k);
    int i = 0;
    for (uint32_t b = lo / span; b <= hi / span; b++) {
        uint32_t from = b * span, to = from + span - 1;
        while (i < m && part[i].hi < from) i++;
        if (i == m) break;
        if (part[i].lo > to) continue;
        int node = dag_tail(d, part + i, m - i, from, k);
        uint8_t byte = (uint8_t)(lead + b);
        if (*on && (*out)[*on - 1].to == node && (*out)[*on - 1].hi + 1 == byte) { (*out)[*on - 1].hi = byte; continue; }
        RX_ROOM(*out, *on, *ocap);
        (*out)[(*on)++] = (RxDagEdge){byte, byte, node};
    }
    free(part);
}

static int trans_order(const void *a, const void *b) {
    const RxTrans *x = a, *y = b;
    if (x->lo != y->lo) return x->lo < y->lo ? -1 : 1;
    return x->next < y->next ? -1 : x->next > y->next;
}

/* The class read from its last byte: at a node, the edges that come into
 * it. More than one of them can fit a byte. */
static uint32_t cc_class_back(RxCompiler *c, const RxDag *d, const RxDagEdge *root, int rn, uint32_t next) {
    RxProgram *g = c->out;
    int *count = rx_alloc((size_t)(d->n + 1) * sizeof *count);
    memset(count, 0, (size_t)(d->n + 1) * sizeof *count);
    for (int e = 0; e < d->en; e++) count[d->edge[e].to]++;
    for (int e = 0; e < rn; e++) count[root[e].to]++;
    /* One instruction for each node, in one block, and its transitions. */
    uint32_t first = (uint32_t)g->n;
    int at = g->tn;
    for (int i = 0; i < d->n; i++) {
        cc_inst(c, I_SET, (uint32_t)at, 0);
        at += count[i];
    }
    while (g->tn < at) cc_trans(c, 0, 0, next);
    for (int i = 1; i < d->n; i++) {
        for (int e = 0; e < d->node[i].n; e++) {
            const RxDagEdge *x = &d->edge[d->node[i].first + e];
            RxInst *to = &g->inst[first + (uint32_t)x->to];
            g->trans[to->a + to->b++] = (RxTrans){first + (uint32_t)i, x->lo, x->hi};
        }
    }
    for (int e = 0; e < rn; e++) {
        RxInst *to = &g->inst[first + (uint32_t)root[e].to];
        g->trans[to->a + to->b++] = (RxTrans){next, root[e].lo, root[e].hi};
    }
    for (int i = 0; i < d->n; i++) {
        const RxInst *in = &g->inst[first + (uint32_t)i];
        qsort(g->trans + in->a, in->b, sizeof(RxTrans), trans_order);
    }
    free(count);
    return first;
}

static uint32_t cc_class(RxCompiler *c, const RxNode *x, uint32_t next) {
    bool plain = c->bytes || x->n == 0 || x->ranges[x->n - 1].hi < 0x80;
    if (plain) {
        uint32_t first = (uint32_t)c->out->tn;
        for (int i = 0; i < x->n; i++) cc_trans(c, (uint8_t)x->ranges[i].lo, (uint8_t)x->ranges[i].hi, next);
        return cc_inst(c, I_SET, first, (uint32_t)x->n);
    }
    RxDag d = {0};
    RxDagEdge *root = NULL;
    int rn = 0, rcap = 0;
    RX_ROOM(d.node, d.n, d.cap);
    d.node[d.n++] = (RxDagNode){0, 0};
    for (int i = 0; i < x->n && x->ranges[i].lo < 0x80; i++) {
        RX_ROOM(root, rn, rcap);
        root[rn++] = (RxDagEdge){(uint8_t)x->ranges[i].lo, (uint8_t)(x->ranges[i].hi < 0x80 ? x->ranges[i].hi : 0x7F), 0};
    }
    dag_leads(&d, x->ranges, x->n, 0x80, 0x7FF, 1, 0xC0, &root, &rn, &rcap);
    dag_leads(&d, x->ranges, x->n, 0x800, 0xFFFF, 2, 0xE0, &root, &rn, &rcap);
    dag_leads(&d, x->ranges, x->n, 0x10000, RX_MAX_CHAR, 3, 0xF0, &root, &rn, &rcap);
    if (c->back) {
        uint32_t entry = cc_class_back(c, &d, root, rn, next);
        cc_spend(c, d.n + d.en);
        free(root);
        free(d.node);
        free(d.edge);
        return entry;
    }
    /* A node's edges go to nodes made before it. */
    uint32_t *at = rx_alloc((size_t)d.n * sizeof *at);
    at[0] = next;
    for (int i = 1; i < d.n; i++) {
        uint32_t first = (uint32_t)c->out->tn;
        for (int e = 0; e < d.node[i].n; e++) {
            const RxDagEdge *g = &d.edge[d.node[i].first + e];
            cc_trans(c, g->lo, g->hi, at[g->to]);
        }
        at[i] = cc_inst(c, I_SET, first, (uint32_t)d.node[i].n);
    }
    uint32_t first = (uint32_t)c->out->tn;
    for (int e = 0; e < rn; e++) cc_trans(c, root[e].lo, root[e].hi, at[root[e].to]);
    uint32_t entry = cc_inst(c, I_SET, first, (uint32_t)rn);
    cc_spend(c, d.n + d.en);
    free(at);
    free(root);
    free(d.node);
    free(d.edge);
    return entry;
}

/* Two ways on, `x` before `rest` unless `lazy`. */
static uint32_t cc_split(RxCompiler *c, uint32_t x, uint32_t rest, bool lazy) {
    return lazy ? cc_inst(c, I_SPLIT, rest, x) : cc_inst(c, I_SPLIT, x, rest);
}

/* Writes the instructions of `x` that go on to `next`; where they start. */
static uint32_t cc_node(RxCompiler *c, const RxNode *x, uint32_t next) {
    if (!cc_spend(c, 1)) return next;
    switch (x->type) {
        case N_CLASS: return cc_class(c, x, next);
        case N_CAT:
            for (int i = 0; i < x->n; i++) next = cc_node(c, x->kids[c->back ? i : x->n - 1 - i], next);
            return next;
        case N_ALT: {
            uint32_t rest = cc_node(c, x->kids[x->n - 1], next);
            for (int i = x->n - 2; i >= 0; i--) rest = cc_inst(c, I_SPLIT, cc_node(c, x->kids[i], next), rest);
            return rest;
        }
        case N_CAP: {
            if (c->back) return cc_node(c, x->kids[0], next);
            uint32_t end = cc_inst(c, I_SAVE, next, (uint32_t)x->min * 2 + 1);
            uint32_t body = cc_node(c, x->kids[0], end);
            return cc_inst(c, I_SAVE, body, (uint32_t)x->min * 2);
        }
        case N_ASSERT: {
            uint32_t i = cc_inst(c, I_ASSERT, next, 0);
            int a = x->assertion;
            if (c->back && a < A_WORD) {
                /* The byte before is the one that comes next. */
                a = a == A_TEXT_START ? A_TEXT_END : a == A_TEXT_END ? A_TEXT_START
                  : a == A_LINE_START ? A_LINE_END : A_LINE_START;
            }
            c->out->inst[i].assertion = (uint8_t)a;
            return i;
        }
        case N_REP: {
            const RxNode *k = x->kids[0];
            int copies = x->min;
            if (x->max == RX_INF) {
                uint32_t loop = cc_split(c, 0, next, x->lazy);
                uint32_t body = cc_node(c, k, loop);
                if (x->lazy) c->out->inst[loop].b = body; else c->out->inst[loop].a = body;
                if (x->min > 0) {
                    next = body;
                    copies--;
                } else {
                    /* x* where x can be empty is (x+)?, so that a round
                     * that matched nothing leaves the loop in its turn and
                     * not after everything the loop was still to try. */
                    next = k->nullable ? cc_split(c, body, next, x->lazy) : loop;
                }
            } else {
                uint32_t rest = next;
                for (int i = x->min; i < x->max && !c->too_large; i++)
                    next = cc_split(c, cc_node(c, k, next), rest, x->lazy);
            }
            for (int i = 0; i < copies && !c->too_large; i++) next = cc_node(c, k, next);
            return next;
        }
        default: return next;
    }
}

/* The numbers of the bytes, from the ends of every range of the program. */
static void number_bytes(iron_regex *re) {
    bool ends[257] = {false};
    const RxProgram *g = &re->prog;
    int asserted = 0;
    for (int i = 0; i < g->tn; i++) ends[g->trans[i].lo] = ends[g->trans[i].hi + 1] = true;
    for (int i = 0; i < g->n; i++)
        if (g->inst[i].op == I_ASSERT) asserted |= g->inst[i].assertion;
    if (asserted & (A_LINE_START | A_LINE_END)) ends['\n'] = ends['\n' + 1] = true;
    if (asserted & (A_WORD | A_NOT_WORD))
        for (int b = 1; b < 256; b++)
            if (word_byte(b) != word_byte(b - 1)) ends[b] = true;
    int kind = 0;
    for (int b = 0; b < 256; b++) {
        if (b && ends[b]) kind++;
        re->kind[b] = (uint8_t)kind;
    }
    re->kinds = kind + 1;
}

static void compile_back(iron_regex *re, const RxNode *root) {
    RxCompiler c = {.out = &re->back, .bytes = re->bytes, .back = true};
    uint32_t match = cc_inst(&c, I_MATCH, 0, 0);
    re->back.start = cc_node(&c, root, match);
    if (!cc_spend(&c, 0)) {
        free(re->back.inst);
        free(re->back.trans);
        re->back = (RxProgram){0};
    }
    number_bytes(re);
}

/* ── Literals ───────────────────────────────────────────────────────────── */

typedef struct { uint64_t bits[4]; } RxBytes;

static void bytes_add(RxBytes *s, int lo, int hi) {
    for (int b = lo; b <= hi; b++) s->bits[b >> 6] |= 1ull << (b & 63);
}
static bool bytes_has(const RxBytes *s, int b) { return s->bits[b >> 6] >> (b & 63) & 1; }

typedef struct {
    iron_regex *re;
    RxBytes     run[RX_LITERAL];
    int         n;
    int64_t     offset;     /* of the run, -1 when it varies */
    double      odds[RX_LITERALS];
    bool        broken;     /* the pattern is not one run */
    int         budget;
} RxLiterals;

/* How often a byte is seen in text, about, in thousandths. */
static double byte_odds(int b) {
    if (b == ' ') return 120;
    if (b >= '0' && b <= '9') return 25;
    if (ascii_letter(b)) {
        static const uint8_t lower[26] = {60, 14, 28, 34, 90, 18, 18, 36, 56, 4, 8, 38, 24,
                                          54, 58, 20, 3, 50, 52, 68, 24, 10, 14, 5, 16, 4};
        return b >= 'a' ? lower[b - 'a'] : 6;
    }
    if (b == 0 || b == '\n' || (b < 0x80 && strchr(".,\"-_:/=", b))) return 14;
    return b >= 0x80 ? 8 : 3;
}

/* The narrowest test that every byte of the set passes. */
static RxTest set_test(const RxBytes *s, int at, double *odds) {
    int lo = 255, hi = 0, all = 0xFF, any = 0;
    for (int b = 0; b < 256; b++) {
        if (!bytes_has(s, b)) continue;
        if (b < lo) lo = b;
        hi = b;
        all &= b;
        any |= b;
    }
    RxTest t = {(uint8_t)at, 0xFF, (uint8_t)lo, (uint8_t)(hi - lo)};
    int differ = all ^ any;
    if (hi != lo && !(differ & (differ - 1))) t = (RxTest){(uint8_t)at, (uint8_t)~differ, (uint8_t)all, 0};
    double sum = 0;
    for (int b = 0; b < 256; b++)
        if ((uint8_t)((b & t.mask) - t.low) <= t.span) sum += byte_odds(b);
    *odds = sum < 1000 ? sum / 1000 : 1;
    return t;
}

/* The run ends here: keeps it when it is one of the rarest. */
static void run_end(RxLiterals *w) {
    if (!w->n) return;
    RxLiteral l = {.n = w->n, .offset = w->offset < 0 || w->offset > 1 << 20 ? -1 : (int)w->offset};
    double odds[3] = {1, 1, 1};
    for (int i = 0; i < w->n; i++) {
        for (int b = 0; b < 256; b++)
            if (bytes_has(&w->run[i], b)) l.fits[b] |= (uint16_t)(1u << i);
        double o;
        RxTest t = set_test(&w->run[i], i, &o);
        for (int k = 0; k < 3; k++) {
            if (o >= odds[k]) continue;
            double was = odds[k];
            RxTest old = l.test[k];
            odds[k] = o;
            l.test[k] = t;
            o = was;
            t = old;
        }
    }
    while (l.tests < 3 && odds[l.tests] < 1) l.tests++;
    for (int k = 0; k < l.tests; k++) l.masks |= l.test[k].mask != 0xFF;
    double all = odds[0] * odds[1] * odds[2];
    iron_regex *re = w->re;
    if (l.tests && all < 0.05) {
        int at = re->nliterals;
        while (at > 0 && all < w->odds[at - 1]) at--;
        if (at < RX_LITERALS) {
            if (re->nliterals < RX_LITERALS) re->nliterals++;
            for (int i = re->nliterals - 1; i > at; i--) {
                re->literals[i] = re->literals[i - 1];
                w->odds[i] = w->odds[i - 1];
            }
            re->literals[at] = l;
            w->odds[at] = all;
        }
    }
    if (w->offset >= 0) w->offset += w->n;
    w->n = 0;
}

static void run_byte(RxLiterals *w, const RxBytes *s) {
    if (w->n == RX_LITERAL) {
        run_end(w);
        w->broken = true;
    }
    w->run[w->n++] = *s;
}

/* What follows can be at any distance. */
static void run_gap(RxLiterals *w) {
    run_end(w);
    w->offset = -1;
    w->broken = true;
}

/* The bytes of a class that takes one byte, or of its only character.
 * 0 when it is neither. */
static int class_bytes(const RxNode *x, bool bytes, RxBytes out[4]) {
    memset(out, 0, 4 * sizeof *out);
    if (!x->n) return 0;
    uint32_t c = x->ranges[0].lo;
    if (bytes || x->ranges[x->n - 1].hi < 0x80) {
        for (int i = 0; i < x->n; i++) bytes_add(&out[0], (int)x->ranges[i].lo, (int)x->ranges[i].hi);
        return 1;
    }
    if (x->n > 1 || x->ranges[0].hi != c) return 0;
    int n = c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
    for (int i = n - 1; i > 0; i--, c >>= 6) bytes_add(&out[i], (int)(0x80 | (c & 0x3F)), (int)(0x80 | (c & 0x3F)));
    c |= n == 2 ? 0xC0 : n == 3 ? 0xE0 : 0xF0;
    bytes_add(&out[0], (int)c, (int)c);
    return n;
}

/* The sets that the first bytes of any match of `x` are in. *whole when
 * they are all of the match, whatever it is. */
static int first_bytes(RxLiterals *w, const RxNode *x, RxBytes *out, int room, bool *whole) {
    *whole = false;
    if (--w->budget < 0) return 0;
    switch (x->type) {
        case N_EMPTY:
        case N_ASSERT:
            *whole = true;
            return 0;
        case N_CLASS: {
            RxBytes b[4];
            int n = class_bytes(x, w->re->bytes, b);
            if (!n || n > room) return 0;
            memcpy(out, b, (size_t)n * sizeof *b);
            *whole = true;
            return n;
        }
        case N_CAP: return first_bytes(w, x->kids[0], out, room, whole);
        case N_CAT: {
            int n = 0;
            for (int i = 0; i < x->n; i++) {
                n += first_bytes(w, x->kids[i], out + n, room - n, whole);
                if (!*whole) return n;
            }
            return n;
        }
        case N_ALT: {
            int n = first_bytes(w, x->kids[0], out, room, whole);
            for (int i = 1; i < x->n; i++) {
                RxBytes other[RX_LITERAL];
                bool all;
                int m = first_bytes(w, x->kids[i], other, room, &all);
                if (m != n || !all) *whole = false;
                if (m < n) n = m;
                for (int k = 0; k < n; k++)
                    for (int j = 0; j < 4; j++) out[k].bits[j] |= other[k].bits[j];
            }
            return n;
        }
        default: {
            int n = 0;
            for (int i = 0; i < x->min; i++) {
                int m = first_bytes(w, x->kids[0], out + n, room - n, whole);
                n += m;
                if (!*whole || !m) break;
            }
            *whole = x->min == x->max && (*whole || !x->min);
            return n;
        }
    }
}

static void walk_literals(RxLiterals *w, const RxNode *x) {
    if (--w->budget < 0) {
        run_gap(w);
        return;
    }
    switch (x->type) {
        case N_EMPTY: return;
        case N_ASSERT:
            w->re->exact = false;
            return;
        case N_CAP:
            w->re->exact = false;
            walk_literals(w, x->kids[0]);
            return;
        case N_CAT:
            for (int i = 0; i < x->n; i++) walk_literals(w, x->kids[i]);
            return;
        case N_CLASS: {
            RxBytes b[4];
            int n = class_bytes(x, w->re->bytes, b);
            for (int i = 0; i < n; i++) run_byte(w, &b[i]);
            if (!n) run_gap(w);
            return;
        }
        case N_ALT: {
            RxBytes b[RX_LITERAL];
            bool whole;
            int n = first_bytes(w, x, b, RX_LITERAL, &whole);
            for (int i = 0; i < n; i++) run_byte(w, &b[i]);
            w->re->exact = false;
            if (!whole) run_gap(w);
            return;
        }
        default:
            for (int i = 0; i < x->min; i++) {
                /* The last time stands next to what follows. */
                if (i && i == x->min - 1 && x->max != x->min) run_gap(w);
                walk_literals(w, x->kids[0]);
                if (w->budget < 0) return;
            }
            if (x->max != x->min && x->min < 2) {
                run_gap(w);
                if (x->min) walk_literals(w, x->kids[0]);
            }
            return;
    }
}

static void find_literals(iron_regex *re, const RxNode *root) {
    RxLiterals w = {.re = re, .budget = 20000};
    re->literals = rx_alloc(RX_LITERALS * sizeof *re->literals);
    re->exact = true;
    walk_literals(&w, root);
    run_end(&w);
    if (w.broken || re->nliterals != 1) re->exact = false;
#if defined(__x86_64__)
    re->wide = iron_simd_cpu_features() & 2u;
#endif
}

static bool literal_at(const RxLiteral *l, const uint8_t *p) {
    unsigned miss = 0;
    for (int i = 0; i < l->n; i++) miss |= ~(unsigned)l->fits[p[i]] & (1u << i);
    return !miss;
}

/* The search looks at RX_BLOCK places at a time. A place passes when the
 * bytes at its tests fit; then the whole run is compared.
 * NAME_loop gives the place, or ~ the first one it did not look at. */
#define RX_INLINE static inline __attribute__((always_inline))
#define RX_SEARCH(NAME, ATTRIBUTE, TESTS, HITS)                                                                     \
    ATTRIBUTE static int64_t NAME##_loop(const RxLiteral *l, const uint8_t *text, int64_t at, int64_t end) {        \
        TESTS                                                                                                       \
        int64_t i = at;                                                                                             \
        for (; i + RX_BLOCK <= end; i += RX_BLOCK) {                                                                \
            uint64_t hits = HITS;                                                                                   \
            for (; hits; hits &= hits - 1) {                                                                        \
                int64_t p = i + __builtin_ctzll(hits);                                                              \
                if (literal_at(l, text + p)) return p;                                                              \
            }                                                                                                       \
        }                                                                                                           \
        return ~i;                                                                                                  \
    }

#define RX_BLOCK 64
#if defined(__x86_64__)

typedef struct { __m128i mask, low, span; } RxTest128;
typedef struct { __m256i mask, low, span; } RxTest256;

RX_INLINE RxTest128 test128(const RxLiteral *l, int k) {
    const RxTest *t = &l->test[k < l->tests ? k : 0];
    return (RxTest128){_mm_set1_epi8((char)t->mask), _mm_set1_epi8((char)t->low), _mm_set1_epi8((char)t->span)};
}
RX_INLINE __m128i fit128(RxTest128 t, const uint8_t *p) {
    __m128i v = _mm_sub_epi8(_mm_and_si128(_mm_loadu_si128((const __m128i *)p), t.mask), t.low);
    return _mm_cmpeq_epi8(_mm_min_epu8(v, t.span), v);
}
RX_INLINE uint64_t hits128(RxTest128 a, RxTest128 b, RxTest128 c, const uint8_t *p, const uint8_t *q, const uint8_t *r) {
    uint64_t hits = 0;
    for (int k = 0; k < 64; k += 16) {
        __m128i v = _mm_and_si128(_mm_and_si128(fit128(a, p + k), fit128(b, q + k)), fit128(c, r + k));
        hits |= (uint64_t)(uint32_t)_mm_movemask_epi8(v) << k;
    }
    return hits;
}
__attribute__((target("avx2"), always_inline)) static inline RxTest256 test256(const RxLiteral *l, int k) {
    const RxTest *t = &l->test[k < l->tests ? k : 0];
    return (RxTest256){_mm256_set1_epi8((char)t->mask), _mm256_set1_epi8((char)t->low), _mm256_set1_epi8((char)t->span)};
}
__attribute__((target("avx2"), always_inline)) static inline __m256i fit256(const RxTest256 *t, const uint8_t *p) {
    __m256i v = _mm256_sub_epi8(_mm256_and_si256(_mm256_loadu_si256((const __m256i *)p), t->mask), t->low);
    return _mm256_cmpeq_epi8(_mm256_min_epu8(v, t->span), v);
}
__attribute__((target("avx2"), always_inline)) static inline uint64_t hits256(const RxTest256 *a, const RxTest256 *b, const RxTest256 *c,
                                                                              const uint8_t *p, const uint8_t *q, const uint8_t *r) {
    __m256i x = _mm256_and_si256(_mm256_and_si256(fit256(a, p), fit256(b, q)), fit256(c, r));
    __m256i y = _mm256_and_si256(_mm256_and_si256(fit256(a, p + 32), fit256(b, q + 32)), fit256(c, r + 32));
    return (uint64_t)(uint32_t)_mm256_movemask_epi8(x) | (uint64_t)(uint32_t)_mm256_movemask_epi8(y) << 32;
}

#define RX_PLACES const int pa = l->test[0].at, pb = l->test[l->tests > 1 ? 1 : 0].at, pc = l->test[l->tests > 2 ? 2 : 0].at;
RX_SEARCH(sse2, , RX_PLACES const RxTest128 a = test128(l, 0); const RxTest128 b = test128(l, 1); const RxTest128 c = test128(l, 2);,
          hits128(a, b, c, text + i + pa, text + i + pb, text + i + pc))
RX_SEARCH(avx2, __attribute__((target("avx2"))),
          RX_PLACES const RxTest256 a = test256(l, 0); const RxTest256 b = test256(l, 1); const RxTest256 c = test256(l, 2);,
          hits256(&a, &b, &c, text + i + pa, text + i + pb, text + i + pc))
#define RX_LOOP(re, l, text, at, end) ((re)->wide ? avx2_loop(l, text, at, end) : sse2_loop(l, text, at, end))

#elif defined(__ARM_NEON) && defined(__aarch64__)

typedef struct { uint8x16_t mask, low, span; } RxTestNeon;

RX_INLINE RxTestNeon test_neon(const RxLiteral *l, int k) {
    const RxTest *t = &l->test[k < l->tests ? k : 0];
    return (RxTestNeon){vdupq_n_u8(t->mask), vdupq_n_u8(t->low), vdupq_n_u8(t->span)};
}
RX_INLINE uint8x16_t fit_neon(RxTestNeon t, const uint8_t *p, bool masks) {
    uint8x16_t v = vld1q_u8(p);
    return vcleq_u8(vsubq_u8(masks ? vandq_u8(v, t.mask) : v, t.low), t.span);
}
RX_INLINE uint64_t hits_neon(RxTestNeon a, RxTestNeon b, RxTestNeon c, const uint8_t *p, const uint8_t *q, const uint8_t *r,
                             bool masks) {
    uint8x16_t v[4];
    for (int k = 0; k < 4; k++)
        v[k] = vandq_u8(vandq_u8(fit_neon(a, p + 16 * k, masks), fit_neon(b, q + 16 * k, masks)), fit_neon(c, r + 16 * k, masks));
    uint8x16_t any = vorrq_u8(vorrq_u8(v[0], v[1]), vorrq_u8(v[2], v[3]));
    if (!vmaxvq_u32(vreinterpretq_u32_u8(any))) return 0;
    const uint8x16_t bit = vreinterpretq_u8_u64(vdupq_n_u64(0x8040201008040201u));
    uint8x16_t x = vpaddq_u8(vandq_u8(v[0], bit), vandq_u8(v[1], bit));
    uint8x16_t y = vpaddq_u8(vandq_u8(v[2], bit), vandq_u8(v[3], bit));
    x = vpaddq_u8(x, y);
    return vgetq_lane_u64(vreinterpretq_u64_u8(vpaddq_u8(x, x)), 0);
}

#define RX_PLACES const int pa = l->test[0].at, pb = l->test[l->tests > 1 ? 1 : 0].at, pc = l->test[l->tests > 2 ? 2 : 0].at;
#define RX_TESTS RX_PLACES const RxTestNeon a = test_neon(l, 0); const RxTestNeon b = test_neon(l, 1); const RxTestNeon c = test_neon(l, 2);
RX_SEARCH(neon, , RX_TESTS, hits_neon(a, b, c, text + i + pa, text + i + pb, text + i + pc, false))
RX_SEARCH(neon_mask, , RX_TESTS, hits_neon(a, b, c, text + i + pa, text + i + pb, text + i + pc, true))
#define RX_LOOP(re, l, text, at, end) ((l)->masks ? neon_mask_loop(l, text, at, end) : neon_loop(l, text, at, end))

#endif

/* The first place at or after `at` where the literal is, or -1. */
static int64_t literal_find(const iron_regex *re, const RxLiteral *l, const uint8_t *text, int64_t len, int64_t at) {
    int64_t end = len - l->n + 1;       /* the places it can be at */
    (void)re;
#ifdef RX_LOOP
    if (end - at >= RX_BLOCK) {
        int64_t r = RX_LOOP(re, l, text, at, end);
        if (r >= 0) return r;
        at = ~r;
    }
#endif
    for (; at < end; at++)
        if (literal_at(l, text + at)) return at;
    return -1;
}

/* ── Making and freeing ─────────────────────────────────────────────────── */

static void cache_free(RxCache *c);

void iron_regex_free(iron_regex *re) {
    if (!re) return;
    for (int i = 0; i < RX_CACHES; i++) cache_free(atomic_load(&re->caches[i]));
    for (int i = 0; i <= re->groups; i++) free(re->names[i]);
    free(re->names);
    free(re->prog.inst);
    free(re->prog.trans);
    free(re->back.inst);
    free(re->back.trans);
    free(re->literals);
    free(re);
}

int iron_regex_groups(const iron_regex *re) { return re->groups; }
int iron_regex_size(const iron_regex *re) { return re->prog.n + re->prog.tn; }

iron_regex *iron_regex_new(const uint8_t *pattern, size_t len, bool bytes, iron_regex_error *err) {
    RxArena arena = {0};
    RxParser parser = {.pat = pattern, .len = (int64_t)len, .bytes = bytes, .arena = &arena, .err = err};
    RxParser *p = &parser;
    memset(err, 0, sizeof *err);
    parser.names_cap = 8;
    parser.names = rx_alloc(8 * sizeof *parser.names);
    memset(parser.names, 0, 8 * sizeof *parser.names);

    RxNode *root = NULL;
    for (int64_t i = 0; i < parser.len && !err->kind;) {
        int n = utf8_len(pattern + i, parser.len - i);
        if (!n) INVALID(i, "the pattern is not valid UTF-8");
        i += n;
    }
    if (!err->kind) root = px_alternation(p);
    if (root && parser.at < parser.len) root = INVALID(parser.at, "a ) without its (");

    iron_regex *re = rx_alloc(sizeof *re);
    memset(re, 0, sizeof *re);
    for (int i = 0; i < RX_CACHES; i++) atomic_init(&re->caches[i], NULL);
    re->bytes = bytes;
    re->groups = parser.groups;
    re->names = parser.names;
    if (root) {
        RxCompiler c = {.out = &re->prog, .bytes = bytes};
        re->nullable = root->nullable;
        uint32_t match = cc_inst(&c, I_MATCH, 0, 0);
        re->prog.start = cc_node(&c, root, match);
        re->in_line = true;
        for (int i = 0; i < re->prog.tn; i++)
            if (re->prog.trans[i].lo <= '\n' && '\n' <= re->prog.trans[i].hi) re->in_line = false;
        find_literals(re, root);
        uint32_t any = (uint32_t)re->prog.tn;
        cc_trans(&c, 0, 0xFF, 0);
        any = cc_inst(&c, I_SET, any, 1);
        re->prog.loop = cc_inst(&c, I_SPLIT, re->prog.start, any);
        re->prog.trans[re->prog.tn - 1].next = re->prog.loop;
        if (!cc_spend(&c, 0) || (int64_t)re->prog.sets * (re->groups + 1) * 2 > RX_MAX_SLOTS)
            px_fail(p, IRON_REGEX_TOO_LARGE, (int64_t)len, "the compiled pattern is too large");
        else
            compile_back(re, root);
    }
    free(parser.stack);
    ar_free(&arena);
    if (err->kind) {
        iron_regex_free(re);
        return NULL;
    }
    return re;
}

/* ── Simulation ─────────────────────────────────────────────────────────── */

/* The threads of one position, in order of priority. A thread waits at an
 * instruction that reads a byte, or at the match. */
typedef struct {
    uint32_t *pc;
    int64_t  *slots;         /* nslots for each thread */
    int       n;
} RxThreads;

/* `restore` >= 0: put `value` back in that slot. */
typedef struct { uint32_t pc; int32_t restore; int64_t value; } RxFrame;

/* What is before the first byte that a state reads. */
enum RxBefore { B_TEXT_START = 1, B_LINE_START = 2, B_WORD = 4 };

typedef struct {
    uint32_t first, n;       /* its instructions in RxDfa.pcs */
    bool     idle;           /* no match has begun */
    uint8_t  before;         /* RxBefore, of the byte that led to it */
    bool     waits;          /* its threads are still to be followed */
} RxState;

/* The automaton of one program. A state is the threads that wait at a
 * position, in order: instructions that read a byte, and the match. When
 * one of them comes to an assertion, which is decided when the next byte is
 * known, the state is instead the places where the threads begin, and they
 * are followed then. To follow them up to the assertion and go on from
 * there would forget what was visited, and with it the order. */
typedef struct {
    const RxProgram *g;
    bool       longest;      /* of the threads that match, the last one wins:
                              * for the program that reads backwards */
    int        asked;        /* RxBefore bits that the program asks for */
    int        width;        /* transitions of a state: the kinds of bytes,
                              * and the end of the text */
    uint32_t  *next;         /* width for each state */
    RxState   *state;
    int        states, state_cap;
    uint32_t  *pcs;
    int        pcs_n, pcs_cap;
    uint32_t  *table;        /* open hash table of state numbers + 1 */
    uint32_t   table_size;
    uint32_t   start[2][4];  /* by anchored, and by what is before: a state
                              * + 1, or 0 */
    uint32_t  *seen, round;  /* as in RxCache */
    uint32_t  *stack;
    int        stack_cap;
    uint32_t  *list, *made, *begin;  /* room for the threads of one state */
    uint32_t  *idle;         /* the threads of the unanchored start */
    int        idle_n;
    uint8_t    skip;         /* RxSkip: which idle states have RX_IDLE */
    unsigned   cleared;      /* how often the states were thrown away */
    bool       off;          /* one state does not fit */
} RxDfa;

/* How the search passes over text that cannot match.
 *   S_START  the literal is at a known distance from the start of a match:
 *            whenever no match has begun, to the next one
 *   S_LINE   it is anywhere in the match, and no match holds a line feed:
 *            after every line feed, to the line of the next one */
enum RxSkip { S_NONE, S_START, S_LINE };

struct RxCache {
    RxDfa     ahead, back;
    int       literal;       /* the one looked for */
    int       lead;          /* S_LINE: one at a known distance, or -1 */
    bool      chosen;
    bool      sampled;       /* chosen by looking at a text */
    int64_t   skips, skipped;
    RxThreads now, next;
    int       nslots;        /* the slots there is room for */
    uint32_t *seen;          /* by instruction: the round that visited it */
    uint32_t  round;
    RxFrame  *stack;
    int       stack_cap;
    int64_t  *cur;
};

static void dfa_free(RxDfa *d) {
    free(d->next);
    free(d->state);
    free(d->pcs);
    free(d->table);
    free(d->seen);
    free(d->stack);
    free(d->list);
    free(d->made);
    free(d->idle);
    free(d->begin);
}

static void cache_free(RxCache *c) {
    if (!c) return;
    free(c->now.pc);
    free(c->now.slots);
    free(c->next.pc);
    free(c->next.slots);
    free(c->seen);
    free(c->stack);
    free(c->cur);
    dfa_free(&c->ahead);
    dfa_free(&c->back);
    free(c);
}

static RxCache *cache_take(iron_regex *re) {
    for (int i = 0; i < RX_CACHES; i++) {
        if (!atomic_load_explicit(&re->caches[i], memory_order_relaxed)) continue;
        RxCache *c = atomic_exchange_explicit(&re->caches[i], NULL, memory_order_acquire);
        if (c) return c;
    }
    RxCache *c = rx_alloc(sizeof *c);
    memset(c, 0, sizeof *c);
    c->nslots = -1;
    return c;
}

static void cache_give(iron_regex *re, RxCache *c) {
    for (int i = 0; i < RX_CACHES; i++) {
        RxCache *none = NULL;
        if (atomic_compare_exchange_strong_explicit(&re->caches[i], &none, c, memory_order_release, memory_order_relaxed)) return;
    }
    cache_free(c);
}

static void cache_room(RxCache *c, const RxProgram *g, int nslots) {
    if (c->nslots >= nslots) return;
    size_t sets = (size_t)g->sets;
    if (c->nslots < 0) {
        c->now.pc = rx_alloc(sets * sizeof(uint32_t));
        c->next.pc = rx_alloc(sets * sizeof(uint32_t));
        c->seen = rx_alloc((size_t)g->n * sizeof(uint32_t));
        memset(c->seen, 0, (size_t)g->n * sizeof(uint32_t));
        c->round = 0;
    }
    c->now.slots = rx_grow(c->now.slots, sets * (size_t)nslots * sizeof(int64_t));
    c->next.slots = rx_grow(c->next.slots, sets * (size_t)nslots * sizeof(int64_t));
    c->cur = rx_grow(c->cur, (size_t)(nslots + 1) * sizeof(int64_t));
    c->nslots = nslots;
}

static void new_round(RxCache *c, const RxProgram *g) {
    if (++c->round == 0) {
        memset(c->seen, 0, (size_t)g->n * sizeof(uint32_t));
        c->round = 1;
    }
}

/* What holds at position `at`. */
static int assertions_at(const uint8_t *text, int64_t len, int64_t at) {
    int before = at > 0 ? text[at - 1] : -1, after = at < len ? text[at] : -1;
    int out = 0;
    if (before < 0) out |= A_TEXT_START | A_LINE_START;
    if (before == '\n') out |= A_LINE_START;
    if (after < 0) out |= A_TEXT_END | A_LINE_END;
    if (after == '\n') out |= A_LINE_END;
    out |= word_byte(before) != word_byte(after) ? A_WORD : A_NOT_WORD;
    return out;
}

/* Whether `at` is inside a valid UTF-8 character. */
static bool inside_char(const uint8_t *text, int64_t len, int64_t at) {
    if (at <= 0 || at >= len || (text[at] & 0xC0) != 0x80) return false;
    for (int64_t s = at - 1; s >= 0 && s >= at - 3; s--)
        if ((text[s] & 0xC0) != 0x80) return s + utf8_len(text + s, len - s) > at;
    return false;
}

static void push_frame(RxCache *c, int *n, RxFrame f) {
    RX_ROOM(c->stack, *n, c->stack_cap);
    c->stack[(*n)++] = f;
}

/* Adds the thread at `pc` to `to`, with the slots in c->cur, after going
 * through every instruction that reads nothing. */
static void add_thread(RxCache *c, const RxProgram *g, RxThreads *to, uint32_t pc, int64_t at, int holds, int nslots) {
    int n = 0;
    push_frame(c, &n, (RxFrame){pc, -1, 0});
    while (n) {
        RxFrame f = c->stack[--n];
        if (f.restore >= 0) { c->cur[f.restore] = f.value; continue; }
        pc = f.pc;
        while (c->seen[pc] != c->round) {
            const RxInst *i = &g->inst[pc];
            c->seen[pc] = c->round;
            if (i->op == I_SET || i->op == I_MATCH) {
                to->pc[to->n] = pc;
                if (nslots) memcpy(to->slots + (size_t)to->n * (size_t)nslots, c->cur, (size_t)nslots * sizeof(int64_t));
                to->n++;
                break;
            }
            if (i->op == I_ASSERT && !(holds & i->assertion)) break;
            if (i->op == I_SPLIT) push_frame(c, &n, (RxFrame){i->b, -1, 0});
            if (i->op == I_SAVE && (int)i->b < nslots) {
                push_frame(c, &n, (RxFrame){0, (int32_t)i->b, c->cur[i->b]});
                c->cur[i->b] = at;
            }
            pc = i->a;
        }
    }
}

/* The leftmost match that starts at `from` or, unless `anchored`, after it,
 * and ends at `to` or before. */
static bool simulate(const iron_regex *re, RxCache *c, const uint8_t *text, int64_t len, int64_t from, int64_t to,
                     bool anchored, int64_t *slots, int nslots) {
    const RxProgram *g = &re->prog;
    bool found = false;
    cache_room(c, g, nslots);
    c->now.n = 0;
    new_round(c, g);
    for (int64_t at = from;; at++) {
        /* c->seen holds the threads of `now`, all at this position. */
        int holds = -1;
        if (!found && (at == from || !anchored) && (re->bytes || !inside_char(text, len, at))) {
            for (int i = 0; i < nslots; i++) c->cur[i] = -1;
            if (nslots) c->cur[0] = at;
            add_thread(c, g, &c->now, g->start, at, assertions_at(text, len, at), nslots);
        }
        if (!c->now.n && (found || anchored)) break;
        new_round(c, g);
        c->next.n = 0;
        for (int i = 0; i < c->now.n; i++) {
            const RxInst *in = &g->inst[c->now.pc[i]];
            const int64_t *mine = c->now.slots + (size_t)i * (size_t)nslots;
            if (in->op == I_MATCH) {
                found = true;
                if (!nslots) return true;
                memcpy(slots, mine, (size_t)nslots * sizeof(int64_t));
                slots[1] = at;
                break;      /* the threads after this one come second to it */
            }
            if (at >= to) continue;
            uint8_t b = text[at];
            const RxTrans *t = g->trans + in->a, *end = t + in->b;
            for (; t < end && t->lo <= b; t++) {
                if (b > t->hi) continue;
                if (holds < 0) holds = assertions_at(text, len, at + 1);
                if (nslots) memcpy(c->cur, mine, (size_t)nslots * sizeof(int64_t));
                add_thread(c, g, &c->next, t->next, at + 1, holds, nslots);
            }
        }
        RxThreads swap = c->now;
        c->now = c->next;
        c->next = swap;
        if (at >= to) break;
    }
    return found;
}

/* ── Automaton ──────────────────────────────────────────────────────────── */

#ifndef RX_DFA_BYTES               /* a test makes it small */
#define RX_DFA_BYTES (2 << 20)     /* for the states of one automaton */
#endif

/* A transition is the first transition of the state it leads to, and these
 * bits. The match ended before the byte that was read: whether an assertion
 * at its end holds is known only then. State 0 has no threads. */
#define RX_STOP    0x80000000u     /* look at the rest of the bits */
#define RX_MATCHED 0x40000000u
#define RX_UNKNOWN 0xFFFFFFFFu     /* not computed yet */
#define RX_IDLE    0x20000000u     /* no match has begun: a literal can be looked for */
#define RX_STATE   0x1FFFFFFFu

static void dfa_clear(RxDfa *d) {
    d->states = 0;
    d->pcs_n = 0;
    memset(d->table, 0, d->table_size * sizeof *d->table);
    memset(d->start, 0, sizeof d->start);
}

static void dfa_dead(RxDfa *d);

static size_t dfa_state_bytes(const RxDfa *d) {
    return (size_t)d->width * sizeof *d->next + sizeof *d->state + 4 * sizeof *d->table;
}

/* The number of the state with the `n` threads of `made`, made when it is
 * new. When there is no room, every other state goes first. */
static uint32_t dfa_state(RxDfa *d, uint32_t *made, int n, bool waits, int before) {
    /* What came before matters only to assertions. */
    before = waits ? before & d->asked : 0;
    if (d->longest) {
        /* The order means nothing: one order for one set. */
        for (int i = 1; i < n; i++) {
            uint32_t pc = made[i];
            int k = i;
            for (; k > 0 && made[k - 1] > pc; k--) made[k] = made[k - 1];
            made[k] = pc;
        }
    }
    uint32_t hash = 2166136261u ^ (uint32_t)before;
    for (int i = 0; i < n; i++) hash = (hash ^ made[i]) * 16777619u;
    hash ^= hash >> 15;
    uint32_t mask = d->table_size - 1, at = hash & mask;
    for (; d->table[at]; at = (at + 1) & mask) {
        const RxState *s = &d->state[d->table[at] - 1];
        if (s->n == (uint32_t)n && s->before == before &&
            memcmp(d->pcs + s->first, made, (size_t)n * sizeof(uint32_t)) == 0)
            return d->table[at] - 1;
    }
    size_t used = (size_t)d->states * dfa_state_bytes(d) + (size_t)d->pcs_n * sizeof(uint32_t);
    size_t more = dfa_state_bytes(d) + (size_t)n * sizeof(uint32_t);
    if (used + more > RX_DFA_BYTES && d->states > 1) {
        dfa_clear(d);
        d->cleared++;
        dfa_dead(d);
        at = hash & mask;
        while (d->table[at]) at = (at + 1) & mask;
    }
    if (d->states == d->state_cap) {
        d->state_cap = d->state_cap ? d->state_cap * 2 : 16;
        d->state = rx_grow(d->state, (size_t)d->state_cap * sizeof *d->state);
        d->next = rx_grow(d->next, (size_t)d->state_cap * (size_t)d->width * sizeof *d->next);
    }
    while (d->pcs_cap - d->pcs_n < n) {
        d->pcs_cap = d->pcs_cap ? d->pcs_cap * 2 : 256;
        d->pcs = rx_grow(d->pcs, (size_t)d->pcs_cap * sizeof *d->pcs);
    }
    if (n) memcpy(d->pcs + d->pcs_n, made, (size_t)n * sizeof(uint32_t));
    d->state[d->states] = (RxState){(uint32_t)d->pcs_n, (uint32_t)n,
        n == d->idle_n && memcmp(made, d->idle, (size_t)n * sizeof(uint32_t)) == 0, (uint8_t)before, waits};
    d->pcs_n += n;
    memset(d->next + (size_t)d->states * (size_t)d->width, 0xFF, (size_t)d->width * sizeof *d->next);
    d->table[at] = (uint32_t)++d->states;
    return (uint32_t)d->states - 1;
}

/* Makes the state without threads, which is number 0. */
static void dfa_dead(RxDfa *d) {
    if (!d->state_cap) {
        d->state_cap = 16;
        d->state = rx_grow(d->state, 16 * sizeof *d->state);
        d->next = rx_grow(d->next, 16 * (size_t)d->width * sizeof *d->next);
    }
    d->state[0] = (RxState){0, 0, false, 0, false};
    for (int i = 0; i < d->width; i++) d->next[i] = RX_STOP;
    uint32_t hash = 2166136261u;
    hash ^= hash >> 15;
    d->table[hash & (d->table_size - 1)] = 1;
    d->states = 1;
}

static void dfa_round(RxDfa *d) {
    if (++d->round == 0) {
        memset(d->seen, 0, (size_t)d->g->n * sizeof *d->seen);
        d->round = 1;
    }
}

/* Follows the thread that begins at `pc` to the instructions where it waits
 * for a byte, or matches, and appends them to `out`. An assertion in `holds`
 * is passed. One that is not ends the thread, and sets *asks. */
static int dfa_follow(RxDfa *d, uint32_t pc, int holds, bool *asks, uint32_t *out, int n) {
    int depth = 0;
    for (;;) {
        while (d->seen[pc] != d->round) {
            const RxInst *i = &d->g->inst[pc];
            d->seen[pc] = d->round;
            if (i->op == I_SET || i->op == I_MATCH) { out[n++] = pc; break; }
            if (i->op == I_ASSERT && !(holds & i->assertion)) {
                *asks = true;
                break;
            }
            if (i->op == I_SPLIT) {
                RX_ROOM(d->stack, depth, d->stack_cap);
                d->stack[depth++] = i->b;
            }
            pc = i->a;
        }
        if (!depth) return n;
        pc = d->stack[--depth];
    }
}

static void dfa_init(RxDfa *d, const iron_regex *re, const RxProgram *g, bool longest) {
    d->g = g;
    d->longest = longest;
    d->width = re->kinds + 1;
    for (int i = 0; i < g->n; i++) {
        if (g->inst[i].op != I_ASSERT) continue;
        int a = g->inst[i].assertion;
        d->asked |= a == A_TEXT_START ? B_TEXT_START : a == A_LINE_START ? B_LINE_START : a >= A_WORD ? B_WORD : 0;
    }
    d->seen = rx_alloc((size_t)g->n * sizeof *d->seen);
    memset(d->seen, 0, (size_t)g->n * sizeof *d->seen);
    d->list = rx_alloc((size_t)g->n * sizeof *d->list);
    d->made = rx_alloc((size_t)g->n * sizeof *d->made);
    d->begin = rx_alloc((size_t)g->n * sizeof *d->begin);
    if (!longest) {
        d->idle = rx_alloc((size_t)g->n * sizeof *d->idle);
        d->round = 1;
        bool asks = false;
        d->idle_n = dfa_follow(d, g->loop, 0, &asks, d->idle, 0);
        if (asks) {
            d->idle[0] = g->loop;
            d->idle_n = 1;
        }
    }
    d->table_size = 64;
    while (d->table_size < 2 * RX_DFA_BYTES / dfa_state_bytes(d)) d->table_size *= 2;
    d->table = rx_alloc(d->table_size * sizeof *d->table);
    d->off = dfa_state_bytes(d) + (size_t)g->n * sizeof(uint32_t) > RX_DFA_BYTES / 4;
    dfa_clear(d);
    dfa_dead(d);
}

/* The start state for a search with the byte `before` before it, -1 at the
 * edge of the text. */
static uint32_t dfa_start(RxDfa *d, bool anchored, int before) {
    int which = before < 0 ? 0 : before == '\n' ? 1 : word_byte(before) ? 2 : 3;
    uint32_t *known = &d->start[anchored][which];
    if (*known) return *known - 1;
    static const uint8_t flags[4] = {B_TEXT_START | B_LINE_START, B_LINE_START, B_WORD, 0};
    dfa_round(d);
    bool asks = false;
    uint32_t begin = anchored ? d->g->start : d->g->loop;
    int n = dfa_follow(d, begin, 0, &asks, d->made, 0);
    if (asks) {
        d->made[0] = begin;
        n = 1;
    }
    uint32_t s = dfa_state(d, d->made, n, asks, flags[which]);     /* may forget d->start */
    *known = s + 1;
    return s;
}

/* The transition of state `s` on `byte`, of the kind `kind`; -1 is the edge
 * of the text. */
static uint32_t dfa_step(RxDfa *d, uint32_t s, int byte, int kind) {
    const RxProgram *g = d->g;
    RxState st = d->state[s];
    const uint32_t *list = d->pcs + st.first;
    int n = (int)st.n;
    if (st.waits) {
        int holds = 0;
        if (st.before & B_TEXT_START) holds |= A_TEXT_START;
        if (st.before & B_LINE_START) holds |= A_LINE_START;
        if (byte < 0) holds |= A_TEXT_END | A_LINE_END;
        if (byte == '\n') holds |= A_LINE_END;
        holds |= !(st.before & B_WORD) != !word_byte(byte) ? A_WORD : A_NOT_WORD;
        dfa_round(d);
        int m = 0;
        bool asks;
        for (int i = 0; i < n; i++) m = dfa_follow(d, list[i], holds, &asks, d->list, m);
        list = d->list;
        n = m;
    }
    dfa_round(d);
    uint32_t out = 0;
    int made = 0, begun = 0;
    bool asks = false;
    for (int i = 0; i < n; i++) {
        const RxInst *in = &g->inst[list[i]];
        if (in->op == I_MATCH) {
            out = RX_STOP | RX_MATCHED;
            if (!d->longest) break;     /* the threads after it come second */
            continue;
        }
        if (byte < 0) continue;
        const RxTrans *t = g->trans + in->a, *end = t + in->b;
        for (; t < end && t->lo <= byte; t++)
            if (byte <= t->hi && d->seen[t->next] != d->round) {
                d->begin[begun++] = t->next;
                made = dfa_follow(d, t->next, 0, &asks, d->made, made);
            }
    }
    if (!begun) {
        out |= RX_STOP;
    } else {
        int before = byte == '\n' ? B_LINE_START : word_byte(byte) ? B_WORD : 0;
        unsigned cleared = d->cleared;
        uint32_t to = dfa_state(d, asks ? d->begin : d->made, asks ? begun : made, asks, before);
        out |= to * (uint32_t)d->width;
        if (d->skip && d->state[to].idle && (d->skip == S_START || byte == '\n')) out |= RX_STOP | RX_IDLE;
        if (cleared != d->cleared) return out;      /* `s` is gone */
    }
    d->next[(size_t)s * (size_t)d->width + (size_t)kind] = out;
    return out;
}

/* The start of the line that holds text[at], or `from` if that is later. */
static int64_t line_start(const uint8_t *text, int64_t from, int64_t at) {
    while (at - from >= 8) {
        uint64_t w;
        memcpy(&w, text + at - 8, 8);
        w ^= 0x0A0A0A0A0A0A0A0Au;
        if ((w - 0x0101010101010101u) & ~w & 0x8080808080808080u) break;
        at -= 8;
    }
    while (at > from && text[at - 1] != '\n') at--;
    return at;
}

/* The first place at or after `at` where a match can start, as far as the
 * literals tell, or -1. */
static int64_t skip_to(const iron_regex *re, RxCache *c, const uint8_t *text, int64_t len, int64_t at) {
    const RxLiteral *l = &re->literals[c->literal];
    if (c->ahead.skip == S_START) {
        int64_t hit = literal_find(re, l, text, len, at + l->offset);
        return hit < 0 ? -1 : hit - l->offset;
    }
    for (;;) {
        int64_t hit = literal_find(re, l, text, len, at);
        if (hit < 0) return -1;
        at = line_start(text, at, hit);
        if (c->lead < 0) return at;
        const RxLiteral *lead = &re->literals[c->lead];
        int64_t first = literal_find(re, lead, text, len, at + lead->offset);
        if (first < 0) return -1;
        at = first - lead->offset;
        if (at <= hit) return at;
    }
}

static void dfa_skip(RxCache *c, int skip) {
    if (c->ahead.skip == skip) return;
    /* The transitions know about it. */
    c->ahead.skip = (uint8_t)skip;
    dfa_clear(&c->ahead);
    dfa_dead(&c->ahead);
}

#ifndef RX_SAMPLE               /* a test makes it small */
#define RX_SAMPLE 16384
#endif

/* Chooses the literal: the first one by the guess, and in the first text
 * that is long enough the one that is seen least. */
static void choose_literal(const iron_regex *re, RxCache *c, const uint8_t *text, int64_t len, int64_t from) {
    bool sample = len - from >= RX_SAMPLE;
    int best = -1;
    int64_t least = INT64_MAX;
    c->chosen = true;
    c->sampled = sample;
    for (int i = 0; i < re->nliterals && least; i++) {
        const RxLiteral *l = &re->literals[i];
        if (l->offset < 0 && !re->in_line) continue;
        int64_t seen = 0;
        if (sample) {
            int64_t end = from + RX_SAMPLE;
            for (int64_t p = from; seen < least && (p = literal_find(re, l, text, end, p)) >= 0; p++) seen++;
        }
        if (seen >= least) continue;
        least = seen;
        best = i;
    }
    c->literal = best;
    c->lead = -1;
    if (best < 0) return;
    if (re->literals[best].offset >= 0) {
        dfa_skip(c, S_START);
        return;
    }
    for (int i = 0; i < re->nliterals && c->lead < 0; i++)
        if (re->literals[i].offset >= 0) c->lead = i;
    dfa_skip(c, S_LINE);
}

enum { RX_NONE, RX_FOUND, RX_GAVE_UP };

/* Runs the automaton over text[from .. to), or from `from` down to `to`
 * when d->longest, and gives where the match ends (or starts), and how many
 * bytes it read when there is none. With `any` it stops at the first end it
 * sees. */
static int dfa_run(RxCache *c, RxDfa *d, const iron_regex *re, const uint8_t *text, int64_t len, int64_t from, int64_t to,
                   bool anchored, bool any, int64_t *where, int64_t *read) {
    const bool back = d->longest;
    const uint8_t *kind = re->kind;
    bool found = false;
    if (!back && !anchored && d->skip) {
        from = skip_to(re, c, text, len, from);
        if (from < 0) return RX_NONE;
    }
    *read = 0;
    int64_t at = from, mark = from;
    int strikes = 0;
    int before = back ? (from < len ? text[from] : -1) : (from > 0 ? text[from - 1] : -1);
    uint32_t s = dfa_start(d, anchored, before) * (uint32_t)d->width;
    const uint32_t *next = d->next;
    for (;;) {
        uint32_t t;
        int byte;
        if (!back) {
            while (to - at >= 4) {
                t = next[s + kind[text[at]]];
                if (t & RX_STOP) break;
                s = t;
                t = next[s + kind[text[at + 1]]];
                if (t & RX_STOP) { at += 1; break; }
                s = t;
                t = next[s + kind[text[at + 2]]];
                if (t & RX_STOP) { at += 2; break; }
                s = t;
                t = next[s + kind[text[at + 3]]];
                if (t & RX_STOP) { at += 3; break; }
                s = t;
                at += 4;
            }
            byte = at < len ? text[at] : -1;
        } else {
            while (at > to) {
                t = next[s + kind[text[at - 1]]];
                if (t & RX_STOP) break;
                s = t;
                at--;
            }
            byte = at > 0 ? text[at - 1] : -1;
        }
        int k = byte < 0 ? re->kinds : kind[byte];
        t = next[s + (uint32_t)k];
        if (t == RX_UNKNOWN) {
            unsigned cleared = d->cleared;
            int states = d->states;
            t = dfa_step(d, s / (uint32_t)d->width, byte, k);
            next = d->next;
            if (cleared != d->cleared) {
                /* The states are used up. Going on pays only when each of
                 * them has served for some bytes. */
                int64_t done = at > mark ? at - mark : mark - at;
                if (done < 10 * (int64_t)states && ++strikes >= 3) return RX_GAVE_UP;
                mark = at;
            }
        }
        if (t & RX_STOP) {
            if (t & RX_MATCHED) {
                found = true;
                *where = at;
                if (any) return RX_FOUND;
            }
            bool idle = t & RX_IDLE;
            t &= RX_STATE;
            if (!t) break;
            if (idle && at < to) {
                int64_t start = skip_to(re, c, text, len, ++at);
                if (start < 0) return RX_NONE;
                c->skips++;
                c->skipped += start - at;
                if (c->skips >= 64) {
                    /* When the literal is everywhere, looking for it costs
                     * more than it saves. */
                    if (c->skipped < 16 * c->skips) dfa_skip(c, S_NONE);
                    c->skips = c->skipped = 0;
                }
                mark += start - at;
                at = start;
                s = dfa_start(d, false, at > 0 ? text[at - 1] : -1) * (uint32_t)d->width;
                next = d->next;
                continue;
            }
        }
        if (at == to) break;        /* that byte only told how it ends */
        s = t;
        at += back ? -1 : 1;
    }
    *read = at > from ? at - from : from - at;
    return found ? RX_FOUND : RX_NONE;
}

/* The span of the leftmost match, or with `any` only whether there is one,
 * by the automaton. */
static int dfa_find(iron_regex *re, RxCache *c, const uint8_t *text, int64_t len, int64_t from, bool any, int64_t *span) {
    if (!re->back.n) return RX_GAVE_UP;
    if (!c->ahead.g) {
        dfa_init(&c->ahead, re, &re->prog, false);
        dfa_init(&c->back, re, &re->back, true);
    }
    if (c->ahead.off || c->back.off) return RX_GAVE_UP;
    if (re->exact) {
        int64_t at = literal_find(re, &re->literals[0], text, len, from);
        if (at < 0) return RX_NONE;
        span[0] = at;
        span[1] = at + re->literals[0].n;
        return RX_FOUND;
    }
    if (re->nliterals && !c->sampled && (!c->chosen || len - from >= RX_SAMPLE)) choose_literal(re, c, text, len, from);
    bool cut = !re->bytes && re->nullable;      /* can match inside a character */
    /* No match starts before the place that skip_to gives. When one starts
     * there the way back is not needed. When none does, the next place is
     * tried, as long as the bytes read in vain are few for the distance. */
    for (int64_t credit = 256; c->ahead.skip && credit > 0; from++, credit++) {
        int64_t was = from;
        from = skip_to(re, c, text, len, from);
        if (from < 0) return RX_NONE;
        if (c->ahead.skip == S_LINE && c->lead < 0) break;
        credit += from - was;
        int64_t read;
        int r = dfa_run(c, &c->ahead, re, text, len, from, len, true, any, &span[1], &read);
        span[0] = from;
        if (r != RX_NONE) return r;
        credit -= read;
    }
    int64_t read;
    for (;;) {
        int64_t end;
        int r = dfa_run(c, &c->ahead, re, text, len, from, len, false, any && !cut, &end, &read);
        if (r != RX_FOUND || (any && !cut)) return r;
        r = dfa_run(c, &c->back, re, text, len, end, from, true, false, &span[0], &read);
        if (r != RX_FOUND) return RX_GAVE_UP;
        span[1] = end;
        if (!cut || span[0] < end || !inside_char(text, len, end)) return RX_FOUND;
        from = end + 1;
    }
}

bool iron_regex_search_by(iron_regex *re, int engine, const uint8_t *text, int64_t len, int64_t from, int64_t *slots,
                          int nslots) {
    if (from > len) return false;
    RxCache *c = cache_take(re);
    int64_t span[2];
    int r = engine == IRON_REGEX_SIMULATION ? RX_GAVE_UP : dfa_find(re, c, text, len, from, nslots == 0, span);
    bool found = r == RX_FOUND;
    if (r == RX_GAVE_UP) {
        found = simulate(re, c, text, len, from, len, false, slots, nslots);
    } else if (found && nslots == 2) {
        slots[0] = span[0];
        slots[1] = span[1];
    } else if (found && nslots) {
        /* The groups, now that it is known where the match is. */
        found = simulate(re, c, text, len, span[0], span[1], true, slots, nslots);
    }
    cache_give(re, c);
    return found;
}

bool iron_regex_search(iron_regex *re, const uint8_t *text, int64_t len, int64_t from, int64_t *slots, int nslots) {
    return iron_regex_search_by(re, IRON_REGEX_BEST, text, len, from, slots, nslots);
}

bool iron_regex_search_after(iron_regex *re, const uint8_t *text, int64_t len, int64_t start, int64_t end, int64_t *slots,
                             int nslots) {
    /* After an empty match the search goes on one byte later: from the
     * same place it would find it again. */
    if (start == end) return iron_regex_search(re, text, len, end + 1, slots, nslots);
    int64_t two[2];
    int64_t *s = nslots ? slots : two;
    if (!iron_regex_search(re, text, len, end, s, nslots ? nslots : 2)) return false;
    if (s[0] == end && s[1] == end) return iron_regex_search(re, text, len, end + 1, slots, nslots);
    return true;
}

/* ── For regex.iron ─────────────────────────────────────────────────────── */

static _Thread_local iron_regex_error rx_last;

#define RX(handle) ((iron_regex *)(intptr_t)(handle))

int64_t Iron_regexnative_compile(Iron_String pattern, bool bytes) {
    return (int64_t)(intptr_t)iron_regex_new((const uint8_t *)iron_string_cstr(&pattern), iron_string_byte_len(&pattern),
                                             bytes, &rx_last);
}
int64_t Iron_regexnative_error_kind(void) { return rx_last.kind; }
int64_t Iron_regexnative_error_at(void) { return rx_last.at; }
Iron_String Iron_regexnative_error_text(void) { return iron_string_from_cstr(rx_last.text, strlen(rx_last.text)); }
void Iron_regexnative_free(int64_t handle) { iron_regex_free(RX(handle)); }
int64_t Iron_regexnative_group_count(int64_t handle) { return RX(handle)->groups; }

int64_t Iron_regexnative_group_index(int64_t handle, Iron_String name) {
    const iron_regex *re = RX(handle);
    const char *s = iron_string_cstr(&name);
    size_t n = iron_string_byte_len(&name);
    for (int i = 1; i <= re->groups; i++)
        if (re->names[i] && strlen(re->names[i]) == n && memcmp(re->names[i], s, n) == 0) return i;
    return -1;
}

bool Iron_regexnative_is_match(int64_t handle, Iron_View_uint8_t text) {
    return iron_regex_search(RX(handle), text.ptr, text.len, 0, NULL, 0);
}

bool Iron_regexnative_find(int64_t handle, Iron_View_uint8_t text, int64_t from, int64_t *start, int64_t *end) {
    int64_t slots[2];
    if (!iron_regex_search(RX(handle), text.ptr, text.len, from, slots, 2)) return false;
    *start = slots[0];
    *end = slots[1];
    return true;
}

bool Iron_regexnative_find_after(int64_t handle, Iron_View_uint8_t text, int64_t *start, int64_t *end) {
    int64_t slots[2];
    if (!iron_regex_search_after(RX(handle), text.ptr, text.len, *start, *end, slots, 2)) return false;
    *start = slots[0];
    *end = slots[1];
    return true;
}

bool Iron_regexnative_captures(int64_t handle, Iron_View_uint8_t text, bool after, int64_t start, int64_t end,
                               Iron_List_int64_t *out) {
    iron_regex *re = RX(handle);
    int nslots = 2 * (re->groups + 1);
    int64_t few[32];
    int64_t *slots = nslots <= 32 ? few : rx_alloc((size_t)nslots * sizeof *slots);
    bool found = after ? iron_regex_search_after(re, text.ptr, text.len, start, end, slots, nslots)
                       : iron_regex_search(re, text.ptr, text.len, start, slots, nslots);
    if (found) for (int i = 0; i < nslots; i++) Iron_List_int64_t_push(out, slots[i]);
    if (slots != few) free(slots);
    return found;
}
