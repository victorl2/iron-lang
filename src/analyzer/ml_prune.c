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
        if (t->kind == IRON_TOK_OBJECT && i + 1 < n && toks[i + 1].kind == IRON_TOK_IDENTIFIER) {
            int open = next_kind(toks, n, i, IRON_TOK_LBRACE);
            int close = open >= 0 ? matching_brace(toks, n, open) : -1;
            if (close < 0) return false;
            Item it = { prev_end, toks[close].offset + 1, NULL, toks[i + 1].value,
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

char *iron_ml_ops_prune(const char *ops, size_t len, const char *ops_path,
                        const char *const *roots, const size_t *root_lens, int nroots,
                        size_t *out_len) {
    char *out = (char *)malloc(len + 1);
    if (!out) return NULL;
    memcpy(out, ops, len);
    out[len] = '\0';
    if (out_len) *out_len = len;
    if (!iron_ml_prune_enabled()) return out;

    Iron_Arena arena = iron_arena_create(1024 * 1024);
    NameSet *names = NULL;
    sh_new_strdup(names);
    for (int r = 0; r < nroots; r++) {
        if (!roots[r]) continue;
        Iron_Token *rt = lex(roots[r], root_lens[r], &arena);
        for (ptrdiff_t i = 0; rt && i < arrlen(rt); i++) add_token_names(&names, &rt[i]);
        arrfree(rt);
    }

    Iron_Token *toks = lex(ops, len, &arena);
    int n = (int)arrlen(toks);
    Item *items = NULL;
    if (!toks || !split_items(toks, n, &items)) {
        arrfree(items);
        arrfree(toks);
        shfree(names);
        iron_arena_free(&arena);
        return out;
    }

    /* Keep what the roots name, then what the kept declarations name. */
    bool changed = true;
    while (changed) {
        changed = false;
        for (ptrdiff_t k = 0; k < arrlen(items); k++) {
            Item *it = &items[k];
            if (it->kept || shgeti(names, it->name) < 0) continue;
            it->kept = true;
            changed = true;
            for (int t = it->first_tok; t <= it->last_tok; t++) add_token_names(&names, &toks[t]);
        }
    }

    /* Blank the rest, line breaks kept. */
    size_t w = 0, r = 0;
    for (ptrdiff_t k = 0; k < arrlen(items); k++) {
        Item *it = &items[k];
        if (it->kept) continue;
        while (r < it->start) out[w++] = ops[r++];
        for (; r < it->end; r++)
            if (ops[r] == '\n') out[w++] = '\n';
        Iron_PrunedDecl d = { dup_str(it->owner), dup_str(it->name), dup_str(ops_path),
                              it->line };
        arrput(g_pruned, d);
    }
    while (r < len) out[w++] = ops[r++];
    out[w] = '\0';
    if (out_len) *out_len = w;

    arrfree(items);
    arrfree(toks);
    shfree(names);
    iron_arena_free(&arena);
    return out;
}
