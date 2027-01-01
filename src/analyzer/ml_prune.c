/* ml_prune.c -- the generated ml operators a program can reach (#1250).
 * See ml_prune.h. */
#include "analyzer/ml_prune.h"

#include "util/arena.h"
#include "util/pthread_compat.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "util/io_record.h"   /* last: what is read here is recorded */

typedef struct {
    char *key;
    int   value;
} NameSet;

/* One generated declaration: a top-level object, or a member of a
 * `patch object` block (or a top-level enum or interface). Its text is ops[start, end): from the end of the
 * declaration before it (its leading comments included) to its closing
 * brace. Its own text, whose names it keeps when it is kept, is
 * ops[from, to). An object's `impl` list is ops[impl_from, impl_to)
 * (empty when it implements nothing). */
typedef struct {
    size_t      start, end;
    const char *owner;      /* the patched type; NULL for an object */
    const char *name;       /* NULL: not prunable (kept) */
    uint32_t    line;
    size_t      from, to;
    bool        kept;
    size_t      impl_from, impl_to;
} Item;

static _Thread_local Iron_PrunedDecl *g_pruned;   /* stb_ds */
static _Thread_local char **g_pruned_files;        /* stb_ds, prelude order */

bool iron_ml_prune_enabled(void) {
    const char *e = getenv("IRON_ML_NO_PRUNE");
    return !(e && e[0] && strcmp(e, "0") != 0);
}

void iron_ml_pruned_reset(void) {
    for (ptrdiff_t i = 0; i < arrlen(g_pruned); i++) {
        free((char *)g_pruned[i].owner);
        free((char *)g_pruned[i].name);
        free((char *)g_pruned[i].file);
    }
    arrfree(g_pruned);
    g_pruned = NULL;
    for (ptrdiff_t i = 0; i < arrlen(g_pruned_files); i++) free(g_pruned_files[i]);
    arrfree(g_pruned_files);
    g_pruned_files = NULL;
}

const Iron_PrunedDecl *iron_ml_pruned(int *count) {
    if (count) *count = (int)arrlen(g_pruned);
    return g_pruned;
}

static char *dup_str(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *d = (char *)malloc(n + 1);
    if (d) memcpy(d, s, n + 1);
    return d;
}

/* The file is scanned, not lexed: the lexer makes and interns a token of
 * everything, which for 31,000 lines cost far more than checking what is
 * left (#1288). The scan follows what the split needs: comments (`//`,
 * `--`), string literals (escapes, interpolations and their own strings,
 * triple quotes), braces, identifiers and line breaks. Text it cannot
 * follow makes the file "not the generated shape", and it is kept whole. */

/* 1: starts an identifier, 2: continues one (a table: this runs on every
 * byte of the file). */
static const unsigned char k_ident[256] = {
    ['_'] = 3,
    ['a'] = 3, ['b'] = 3, ['c'] = 3, ['d'] = 3, ['e'] = 3, ['f'] = 3, ['g'] = 3, ['h'] = 3,
    ['i'] = 3, ['j'] = 3, ['k'] = 3, ['l'] = 3, ['m'] = 3, ['n'] = 3, ['o'] = 3, ['p'] = 3,
    ['q'] = 3, ['r'] = 3, ['s'] = 3, ['t'] = 3, ['u'] = 3, ['v'] = 3, ['w'] = 3, ['x'] = 3,
    ['y'] = 3, ['z'] = 3,
    ['A'] = 3, ['B'] = 3, ['C'] = 3, ['D'] = 3, ['E'] = 3, ['F'] = 3, ['G'] = 3, ['H'] = 3,
    ['I'] = 3, ['J'] = 3, ['K'] = 3, ['L'] = 3, ['M'] = 3, ['N'] = 3, ['O'] = 3, ['P'] = 3,
    ['Q'] = 3, ['R'] = 3, ['S'] = 3, ['T'] = 3, ['U'] = 3, ['V'] = 3, ['W'] = 3, ['X'] = 3,
    ['Y'] = 3, ['Z'] = 3,
    ['0'] = 2, ['1'] = 2, ['2'] = 2, ['3'] = 2, ['4'] = 2, ['5'] = 2, ['6'] = 2, ['7'] = 2,
    ['8'] = 2, ['9'] = 2,
};
#define IDENT_START(c) (k_ident[(unsigned char)(c)] & 1)
#define IDENT_CHAR(c)  (k_ident[(unsigned char)(c)] & 2)

typedef struct {
    const char *s;
    size_t      n;
    size_t      i;
    uint32_t    line;
    bool        bad;     /* text the scan cannot follow */
} Scan;

/* The scan runs on the NUL-terminated copy. Skip ordinary text up to a
 * string, line break, possible comment or brace. An embedded NUL stops
 * strcspn too, and the caller consumes it as an ordinary byte. */
static void skip_ordinary(Scan *c) {
    c->i += strcspn(c->s + c->i, "\"\n/-{}");
}

static void skip_comment(Scan *c) {
    const char *nl = memchr(c->s + c->i, '\n', c->n - c->i);
    c->i = nl ? (size_t)(nl - c->s) : c->n;
}

#define IS_COMMENT(c) ((c)->i + 1 < (c)->n && ((c)->s[(c)->i] == '/' || (c)->s[(c)->i] == '-') && \
                        (c)->s[(c)->i + 1] == (c)->s[(c)->i])

/* Past the string literal whose opening quote is at c->i. */
static void skip_string(Scan *c) {
    const char *s = c->s;
    size_t n = c->n;
    bool triple = c->i + 2 < n && s[c->i + 1] == '"' && s[c->i + 2] == '"';
    c->i += triple ? 3 : 1;
    int depth = 0;
    while (c->i < n) {
        char ch = s[c->i];
        if (ch == '\\') { c->i += 2; continue; }
        if (ch == '\n') {
            if (!triple && depth == 0) { c->bad = true; return; }
            c->line++;
        } else if (depth > 0 && ch == '"') {
            skip_string(c);
            if (c->bad) return;
            continue;
        } else if (ch == '{') {
            depth++;
        } else if (ch == '}' && depth > 0) {
            depth--;
        } else if (ch == '"' && depth == 0) {
            if (!triple) { c->i++; return; }
            if (c->i + 2 < n && s[c->i + 1] == '"' && s[c->i + 2] == '"') { c->i += 3; return; }
        }
        c->i++;
    }
    c->bad = true;
}

/* Past blanks, line breaks and comments. */
static void skip_space(Scan *c) {
    while (c->i < c->n) {
        char ch = c->s[c->i];
        if (ch == '\n') { c->line++; c->i++; }
        else if (ch == ' ' || ch == '\t' || ch == '\r') c->i++;
        else if (IS_COMMENT(c)) skip_comment(c);
        else break;
    }
}

/* The length of the identifier at c->i (0: none). */
static size_t ident_len(const Scan *c) {
    if (c->i >= c->n || !IDENT_START(c->s[c->i])) return 0;
    size_t k = c->i + 1;
    while (k < c->n && IDENT_CHAR(c->s[k])) k++;
    return k - c->i;
}

static bool word_is(const Scan *c, const char *w, size_t len) {
    return ident_len(c) == len && memcmp(c->s + c->i, w, len) == 0;
}

/* From c->i to the next `{` outside strings and comments (c->i on it). The
 * identifier after the first `func` on the way goes to *func_name. False at
 * a `}` or the end first. */
static bool to_open_brace(Scan *c, const char **func_name, size_t *func_len) {
    bool after_func = false;
    while (c->i < c->n && !c->bad) {
        if (!func_name || *func_name) {   /* nothing left to find on the way */
            skip_ordinary(c);
            if (c->i >= c->n) break;
        }
        char ch = c->s[c->i];
        if (ch == '{') return true;
        if (ch == '}') return false;
        if (ch == '"') { skip_string(c); continue; }
        if (ch == '\n') { c->line++; c->i++; continue; }
        if (IS_COMMENT(c)) { skip_comment(c); continue; }
        size_t len = ident_len(c);
        if (len) {
            if (after_func && func_name && !*func_name) {
                *func_name = c->s + c->i;
                *func_len = len;
            }
            after_func = len == 4 && memcmp(c->s + c->i, "func", 4) == 0;
            c->i += len;
            continue;
        }
        if (IDENT_CHAR(ch)) {   /* a number */
            while (c->i < c->n && (IDENT_CHAR(c->s[c->i]) || c->s[c->i] == '.')) c->i++;
            after_func = false;
            continue;
        }
        if (ch != ' ' && ch != '\t' && ch != '\r') after_func = false;
        c->i++;
    }
    return false;
}

/* From the `{` at c->i past the brace that closes it (c->i after it). */
static bool past_block(Scan *c) {
    int depth = 0;
    const char *s = c->s;
    while (c->i < c->n && !c->bad) {
        skip_ordinary(c);
        if (c->i >= c->n) break;
        char ch = s[c->i];
        if (ch == '"') { skip_string(c); continue; }
        if (ch == '\n') { c->line++; c->i++; continue; }
        if (IS_COMMENT(c)) { skip_comment(c); continue; }
        c->i++;
        if (ch == '{') depth++;
        else if (ch == '}' && --depth == 0) return true;
    }
    return false;
}

/* Every identifier of s[from, to) and every word of its string literals
 * (an interpolation `{x.add(y)}` names what it calls), comments left out. */
static void add_names(NameSet **set, const char *s, size_t from, size_t to) {
    char buf[256];
    size_t i = from;
    bool in_string = false;
    while (i < to) {
        char ch = s[i];
        if (!in_string && i + 1 < to &&
            ((ch == '/' && s[i + 1] == '/') || (ch == '-' && s[i + 1] == '-'))) {
            while (i < to && s[i] != '\n') i++;
            continue;
        }
        if (ch == '\\' && in_string) { i += 2; continue; }
        if (ch == '"') { in_string = !in_string; i++; continue; }
        if (IDENT_START(ch)) {
            size_t b = i;
            while (i < to && IDENT_CHAR(s[i])) i++;
            size_t len = i - b;
            if (len < sizeof(buf)) {
                memcpy(buf, s + b, len);
                buf[len] = '\0';
                if (shgeti(*set, buf) < 0) shput(*set, buf, 1);
            }
            continue;
        }
        if (IDENT_CHAR(ch)) {   /* a number: its letters are no name */
            while (i < to && IDENT_CHAR(s[i])) i++;
            continue;
        }
        i++;
    }
}

/* Whether s[from, to) names something in the set. */
static bool names_any(NameSet *set, const char *s, size_t from, size_t to) {
    char buf[256];
    size_t i = from;
    while (i < to) {
        if (!IDENT_START(s[i])) { i++; continue; }
        size_t b = i;
        while (i < to && IDENT_CHAR(s[i])) i++;
        if (i - b < sizeof(buf)) {
            memcpy(buf, s + b, i - b);
            buf[i - b] = '\0';
            if (shgeti(set, buf) >= 0) return true;
        }
    }
    return false;
}

static const char *intern(Iron_Arena *arena, const char *s, size_t len) {
    return iron_arena_strdup(arena, s, len);
}

/* Split the file into items. Returns false when the file does not have
 * the generated shape (it is then kept whole). */
static bool split_items(const char *ops, size_t len, Item **items, Iron_Arena *arena) {
    Scan c = { ops, len, 0, 1, false };
    size_t prev_end = 0;
    for (;;) {
        skip_space(&c);
        if (c.bad) return false;
        if (c.i >= c.n) return true;
        size_t at = c.i;
        uint32_t line = c.line;
        /* A top-level object (nocopy or threadsafe too), enum or
         * interface: one item named after the type. */
        for (;;) {
            if (word_is(&c, "nocopy", 6)) c.i += 6;
            else if (word_is(&c, "threadsafe", 10)) c.i += 10;
            else break;
            skip_space(&c);
        }
        size_t kw = word_is(&c, "object", 6) ? 6 : word_is(&c, "enum", 4) ? 4
                  : word_is(&c, "interface", 9) ? 9 : 0;
        if (kw == 0 && c.i != at) return false;   /* a modifier on something else */
        if (kw) {
            c.i += kw;
            skip_space(&c);
            size_t nl = ident_len(&c);
            if (!nl) return false;
            const char *name = intern(arena, ops + c.i, nl);
            size_t head = c.i + nl;
            if (!to_open_brace(&c, NULL, NULL)) return false;
            size_t brace = c.i, impl_from = 0, impl_to = 0;
            for (size_t k = head; kw == 6 && k + 4 <= brace; k++) {
                if (memcmp(ops + k, "impl", 4) == 0 && !IDENT_CHAR(ops[k - 1]) &&
                    (k + 4 == brace || !IDENT_CHAR(ops[k + 4]))) {
                    impl_from = k + 4;
                    impl_to = brace;
                    break;
                }
            }
            if (!past_block(&c)) return false;
            Item it = { prev_end, c.i, NULL, name, line, at, c.i, false, impl_from, impl_to };
            arrput(*items, it);
            prev_end = c.i;
            continue;
        }
        if (!word_is(&c, "patch", 5)) return false;
        c.i += 5;
        skip_space(&c);
        if (!word_is(&c, "object", 6)) return false;
        c.i += 6;
        skip_space(&c);
        size_t ol = ident_len(&c);
        if (!ol) return false;
        const char *owner = intern(arena, ops + c.i, ol);
        if (!to_open_brace(&c, NULL, NULL)) return false;
        c.i++;   /* the header, through its `{`, stays */
        Item head = { prev_end, c.i, NULL, NULL, line, at, c.i, true, 0, 0 };
        arrput(*items, head);
        prev_end = c.i;
        for (;;) {
            skip_space(&c);
            if (c.bad || c.i >= c.n) return false;
            if (c.s[c.i] == '}') break;
            size_t mat = c.i;
            uint32_t mline = c.line;
            const char *fname = NULL;
            size_t flen = 0;
            if (!to_open_brace(&c, &fname, &flen) || !past_block(&c)) return false;
            const char *name = fname ? intern(arena, fname, flen) : NULL;
            Item m = { prev_end, c.i, owner, name, mline, mat, c.i, name == NULL, 0, 0 };
            arrput(*items, m);
            prev_end = c.i;
        }
        uint32_t tline = c.line;
        size_t tat = c.i;
        c.i++;
        Item tail = { prev_end, c.i, NULL, NULL, tline, tat, c.i, true, 0, 0 };
        arrput(*items, tail);
        prev_end = c.i;
    }
}

/* One file being pruned. */
typedef struct {
    const char *text;
    size_t      len;
    const char *path;
    Item       *items;   /* NULL when the file is kept whole */
    bool        whole;
} PruneFile;

bool iron_ml_prune_files(const char *const *texts, const size_t *lens,
                         const char *const *paths, int nfiles,
                         const char *const *roots, const size_t *root_lens, int nroots,
                         char **outs, size_t *out_lens) {
    for (int f = 0; f < nfiles; f++) {
        outs[f] = (char *)malloc(lens[f] + 1);
        if (!outs[f]) {
            for (int g = 0; g < f; g++) { free(outs[g]); outs[g] = NULL; }
            return false;
        }
        memcpy(outs[f], texts[f], lens[f]);
        outs[f][lens[f]] = '\0';
        if (out_lens) out_lens[f] = lens[f];
    }
    if (!iron_ml_prune_enabled()) return true;

    Iron_Arena arena = iron_arena_create(1024 * 1024);
    NameSet *names = NULL;
    sh_new_strdup(names);
    for (int r = 0; r < nroots; r++)
        if (roots[r]) add_names(&names, roots[r], 0, root_lens[r]);

    /* A file without the declaration shape is kept whole, and what it
     * names counts as a root. */
    PruneFile *files = (PruneFile *)calloc((size_t)(nfiles > 0 ? nfiles : 1), sizeof(PruneFile));
    for (int f = 0; files && f < nfiles; f++) {
        PruneFile *pf = &files[f];
        pf->text = texts[f];
        pf->len = lens[f];
        pf->path = paths[f];
        if (!split_items(outs[f], lens[f], &pf->items, &arena)) {
            arrfree(pf->items);
            pf->items = NULL;
            pf->whole = true;
            add_names(&names, texts[f], 0, lens[f]);
        }
    }

    /* Keep what the roots name, then what the kept declarations of any
     * file name. An object implementing a kept interface is kept: the C of
     * a list of the interface takes in every implementor, so leaving one
     * out would change the program's C (test_ml_prune_parity). */
    bool changed = true;
    while (files && changed) {
        changed = false;
        for (int f = 0; f < nfiles; f++) {
            PruneFile *pf = &files[f];
            for (ptrdiff_t k = 0; !pf->whole && k < arrlen(pf->items); k++) {
                Item *it = &pf->items[k];
                if (it->kept) continue;
                if (shgeti(names, it->name) < 0 &&
                    !(it->impl_to > it->impl_from &&
                      names_any(names, pf->text, it->impl_from, it->impl_to)))
                    continue;
                it->kept = true;
                changed = true;
                add_names(&names, pf->text, it->from, it->to);
            }
        }
    }

    /* Blank the rest, line breaks kept. */
    for (int f = 0; files && f < nfiles; f++) {
        PruneFile *pf = &files[f];
        arrput(g_pruned_files, dup_str(pf->path));
        if (pf->whole) continue;
        char *out = outs[f];
        const char *ops = pf->text;
        size_t w = 0, r = 0;
        for (ptrdiff_t k = 0; k < arrlen(pf->items); k++) {
            Item *it = &pf->items[k];
            if (it->kept) continue;
            memmove(out + w, ops + r, it->start - r);
            w += it->start - r;
            r = it->start;
            const char *nl;
            while ((nl = memchr(ops + r, '\n', it->end - r)) != NULL) {
                out[w++] = '\n';
                r = (size_t)(nl - ops) + 1;
            }
            r = it->end;
            Iron_PrunedDecl d = { dup_str(it->owner), dup_str(it->name), dup_str(pf->path),
                                  it->line };
            arrput(g_pruned, d);
        }
        memmove(out + w, ops + r, pf->len - r);
        w += pf->len - r;
        out[w] = '\0';
        if (out_lens) out_lens[f] = w;
    }

    for (int f = 0; files && f < nfiles; f++) arrfree(files[f].items);
    free(files);
    shfree(names);
    iron_arena_free(&arena);
    return true;
}

char *iron_ml_ops_prune(const char *ops, size_t len, const char *ops_path,
                        const char *const *roots, const size_t *root_lens, int nroots,
                        size_t *out_len) {
    char *out = NULL;
    if (!iron_ml_prune_files(&ops, &len, &ops_path, 1, roots, root_lens, nroots, &out, out_len))
        return NULL;
    return out;
}

const char *const IRON_ML_PRUNED_FILES[IRON_ML_PRUNED_FILE_COUNT] = {
    "stdlib/ml_ops.iron",
    "stdlib/ml_serialize.iron",
    "stdlib/ml_autograd.iron",
    "stdlib/ml_nn.iron",
    "stdlib/ml_optim.iron",
    "stdlib/ml_data.iron",
    "stdlib/ml_cuda.iron",
    "stdlib/ml_jit.iron",
};

int iron_ml_pruned_file_rank(const char *path) {
    if (!path) return -1;
    for (ptrdiff_t i = 0; i < arrlen(g_pruned_files); i++)
        if (g_pruned_files[i] && strcmp(g_pruned_files[i], path) == 0) return (int)i;
    return -1;
}

/* The operator file, read once for iron_ml_pruned_signature: its path,
 * text and the offset of each line. */
static pthread_mutex_t g_sig_lock = PTHREAD_MUTEX_INITIALIZER;
static char   *g_sig_path;
static char   *g_sig_text;
static size_t *g_sig_lines;   /* stb_ds: offset of line i + 1 */

static bool sig_load(const char *path) {
    if (g_sig_path && strcmp(g_sig_path, path) == 0) return g_sig_text != NULL;
    free(g_sig_path);
    free(g_sig_text);
    arrfree(g_sig_lines);
    g_sig_path = dup_str(path);
    g_sig_text = NULL;
    g_sig_lines = NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t cap = 1 << 16, len = 0;
    char *text = (char *)malloc(cap);
    size_t got;
    while (text && (got = fread(text + len, 1, cap - len, f)) > 0) {
        len += got;
        if (len == cap) {
            char *grown = (char *)realloc(text, cap * 2);
            if (!grown) { free(text); text = NULL; break; }
            text = grown;
            cap *= 2;
        }
    }
    fclose(f);
    if (!text) return false;
    text[len < cap ? len : cap - 1] = '\0';
    arrput(g_sig_lines, 0);
    for (size_t i = 0; i < len; i++)
        if (text[i] == '\n') arrput(g_sig_lines, i + 1);
    g_sig_text = text;
    return true;
}

bool iron_ml_pruned_signature(const Iron_PrunedDecl *d, char *buf, size_t n) {
    if (!d || !d->file || !buf || n == 0) return false;
    pthread_mutex_lock(&g_sig_lock);
    bool ok = sig_load(d->file) && d->line >= 1 && (ptrdiff_t)d->line <= arrlen(g_sig_lines);
    if (ok) {
        const char *s = g_sig_text + g_sig_lines[d->line - 1];
        while (*s == ' ' || *s == '\t') s++;
        size_t len = 0;
        while (s[len] && s[len] != '\n') len++;
        while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '{' || s[len - 1] == '\r')) len--;
        if (len >= n) len = n - 1;
        memcpy(buf, s, len);
        buf[len] = '\0';
    }
    pthread_mutex_unlock(&g_sig_lock);
    return ok;
}
