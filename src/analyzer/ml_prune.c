/* ml_prune.c -- the generated ml operators a program can reach (#1250).
 * See ml_prune.h. */
#include "analyzer/ml_prune.h"

#include "diagnostics/diagnostics.h"
#include "lexer/lexer.h"
#include "util/arena.h"
#include "vendor/stb_ds.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *key;
    int   value;
} NameSet;

/* One generated declaration: a top-level object, or a member of a
 * `patch object` block. Its text is ops[start, end): from the end of the
 * declaration before it (its leading comments included) to its closing
 * brace. */
typedef struct {
    size_t      start, end;
    const char *owner;      /* the patched type; NULL for an object */
    const char *name;       /* NULL: not prunable (kept) */
    uint32_t    line;
    int         first_tok, last_tok;
    bool        kept;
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

static void add_name(NameSet **set, const char *s, size_t n) {
    char buf[256];
    if (n == 0 || n >= sizeof(buf)) return;
    memcpy(buf, s, n);
    buf[n] = '\0';
    if (shgeti(*set, buf) < 0) shput(*set, buf, 1);
}

/* Every word of a string literal: an interpolation `{x.add(y)}` names
 * what it calls inside the token's text. */
static void add_words(NameSet **set, const char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        if (isalpha((unsigned char)s[i]) || s[i] == '_') {
            size_t b = i;
            while (i < n && (isalnum((unsigned char)s[i]) || s[i] == '_')) i++;
            add_name(set, s + b, i - b);
        } else {
            i++;
        }
    }
}

static void add_token_names(NameSet **set, const Iron_Token *t) {
    if (!t->value) return;
    if (t->kind == IRON_TOK_IDENTIFIER) {
        add_name(set, t->value, strlen(t->value));
    } else if (t->kind == IRON_TOK_STRING || t->kind == IRON_TOK_INTERP_STRING) {
        add_words(set, t->value, t->value_len ? t->value_len : strlen(t->value));
    }
}

static Iron_Token *lex(const char *text, size_t len, Iron_Arena *arena) {
    char *copy = (char *)iron_arena_alloc(arena, len + 1, 1);
    if (!copy) return NULL;
    memcpy(copy, text, len);
    copy[len] = '\0';
    Iron_DiagList diags = iron_diaglist_create();
    Iron_Lexer lexer = iron_lexer_create(copy, "<ml-prune>", arena, &diags);
    Iron_Token *toks = iron_lex_all(&lexer);
    iron_diaglist_free(&diags);
    return toks;
}

/* The index of the brace closing the one at toks[open], or -1. */
static int matching_brace(const Iron_Token *toks, int n, int open) {
    int depth = 0;
    for (int i = open; i < n; i++) {
        if (toks[i].kind == IRON_TOK_LBRACE) depth++;
        else if (toks[i].kind == IRON_TOK_RBRACE && --depth == 0) return i;
    }
    return -1;
}

static int next_kind(const Iron_Token *toks, int n, int from, Iron_TokenKind kind) {
    for (int i = from; i < n; i++) {
        if (toks[i].kind == kind) return i;
        if (toks[i].kind == IRON_TOK_EOF) break;
    }
    return -1;
}

/* Split the file into items. Returns false when the file does not have
 * the generated shape (it is then kept whole). */
static bool split_items(const Iron_Token *toks, int n, Item **items) {
    size_t prev_end = 0;
    int i = 0;
    while (i < n && toks[i].kind != IRON_TOK_EOF) {
        const Iron_Token *t = &toks[i];
        if (t->kind == IRON_TOK_NEWLINE) { i++; continue; }
        /* A top-level object (nocopy or threadsafe too), enum or
         * interface: one item named after the type. */
        int kw = i;
        while (kw < n && (toks[kw].kind == IRON_TOK_NOCOPY || toks[kw].kind == IRON_TOK_THREADSAFE))
            kw++;
        if (kw + 1 < n &&
            (toks[kw].kind == IRON_TOK_OBJECT || toks[kw].kind == IRON_TOK_ENUM ||
             toks[kw].kind == IRON_TOK_INTERFACE) &&
            toks[kw + 1].kind == IRON_TOK_IDENTIFIER) {
            int open = next_kind(toks, n, kw, IRON_TOK_LBRACE);
            int close = open >= 0 ? matching_brace(toks, n, open) : -1;
            if (close < 0) return false;
            Item it = { prev_end, toks[close].offset + 1, NULL, toks[kw + 1].value,
                        t->line, i, close, false };
            arrput(*items, it);
            prev_end = it.end;
            i = close + 1;
            continue;
        }
        if (t->kind == IRON_TOK_PATCH && i + 2 < n && toks[i + 1].kind == IRON_TOK_OBJECT &&
            toks[i + 2].kind == IRON_TOK_IDENTIFIER) {
            const char *owner = toks[i + 2].value;
            int open = next_kind(toks, n, i, IRON_TOK_LBRACE);
            int close = open >= 0 ? matching_brace(toks, n, open) : -1;
            if (close < 0) return false;
            /* The header stays. */
            Item head = { prev_end, toks[open].offset + 1, NULL, NULL, t->line, i, open, true };
            arrput(*items, head);
            prev_end = head.end;
            int j = open + 1;
            while (j < close) {
                if (toks[j].kind == IRON_TOK_NEWLINE) { j++; continue; }
                /* A member: up to the brace closing its body. */
                int mopen = next_kind(toks, n, j, IRON_TOK_LBRACE);
                if (mopen < 0 || mopen > close) return false;
                int mclose = matching_brace(toks, n, mopen);
                if (mclose < 0 || mclose >= close) return false;
                const char *name = NULL;
                for (int k = j; k < mopen; k++)
                    if (toks[k].kind == IRON_TOK_FUNC && k + 1 < mopen &&
                        toks[k + 1].kind == IRON_TOK_IDENTIFIER) {
                        name = toks[k + 1].value;
                        break;
                    }
                Item m = { prev_end, toks[mclose].offset + 1, owner, name, toks[j].line,
                           j, mclose, name == NULL };
                arrput(*items, m);
                prev_end = m.end;
                j = mclose + 1;
            }
            Item tail = { prev_end, toks[close].offset + 1, NULL, NULL, toks[close].line,
                          close, close, true };
            arrput(*items, tail);
            prev_end = tail.end;
            i = close + 1;
            continue;
        }
        return false;   /* not the generated shape */
    }
    return true;
}

/* One file being pruned. */
typedef struct {
    const char *text;
    size_t      len;
    const char *path;
    Iron_Token *toks;
    int         ntoks;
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
    for (int r = 0; r < nroots; r++) {
        if (!roots[r]) continue;
        Iron_Token *rt = lex(roots[r], root_lens[r], &arena);
        for (ptrdiff_t i = 0; rt && i < arrlen(rt); i++) add_token_names(&names, &rt[i]);
        arrfree(rt);
    }

    /* A file without the declaration shape is kept whole, and what it
     * names counts as a root. */
    PruneFile *files = (PruneFile *)calloc((size_t)(nfiles > 0 ? nfiles : 1), sizeof(PruneFile));
    for (int f = 0; files && f < nfiles; f++) {
        PruneFile *pf = &files[f];
        pf->text = texts[f];
        pf->len = lens[f];
        pf->path = paths[f];
        pf->toks = lex(texts[f], lens[f], &arena);
        pf->ntoks = (int)arrlen(pf->toks);
        if (!pf->toks || !split_items(pf->toks, pf->ntoks, &pf->items)) {
            arrfree(pf->items);
            pf->items = NULL;
            pf->whole = true;
            for (int t = 0; pf->toks && t < pf->ntoks; t++) add_token_names(&names, &pf->toks[t]);
        }
    }

    /* Keep what the roots name, then what the kept declarations of any
     * file name. */
    bool changed = true;
    while (files && changed) {
        changed = false;
        for (int f = 0; f < nfiles; f++) {
            PruneFile *pf = &files[f];
            for (ptrdiff_t k = 0; !pf->whole && k < arrlen(pf->items); k++) {
                Item *it = &pf->items[k];
                if (it->kept || shgeti(names, it->name) < 0) continue;
                it->kept = true;
                changed = true;
                for (int t = it->first_tok; t <= it->last_tok; t++)
                    add_token_names(&names, &pf->toks[t]);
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
            while (r < it->start) out[w++] = ops[r++];
            for (; r < it->end; r++)
                if (ops[r] == '\n') out[w++] = '\n';
            Iron_PrunedDecl d = { dup_str(it->owner), dup_str(it->name), dup_str(pf->path),
                                  it->line };
            arrput(g_pruned, d);
        }
        while (r < pf->len) out[w++] = ops[r++];
        out[w] = '\0';
        if (out_lens) out_lens[f] = w;
    }

    for (int f = 0; files && f < nfiles; f++) {
        arrfree(files[f].items);
        arrfree(files[f].toks);
    }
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
};

int iron_ml_pruned_file_rank(const char *path) {
    if (!path) return -1;
    for (ptrdiff_t i = 0; i < arrlen(g_pruned_files); i++)
        if (g_pruned_files[i] && strcmp(g_pruned_files[i], path) == 0) return (int)i;
    return -1;
}
