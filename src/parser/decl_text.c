/* decl_text.c: see decl_text.h. */
#include "parser/decl_text.h"
#include "parser/decl_text_note.h"

#include "vendor/stb_ds.h"

#include <string.h>

/* Two multiply-and-fold lanes with constants of their own (the mixing step
 * of wyhash). */
static inline uint64_t fold(uint64_t x, uint64_t y) {
#ifdef __SIZEOF_INT128__
    __extension__ typedef unsigned __int128 Wide;
    Wide w = (Wide)x * y;
    return (uint64_t)w ^ (uint64_t)(w >> 64);
#else
    uint64_t xl = (uint32_t)x, xh = x >> 32, yl = (uint32_t)y, yh = y >> 32;
    uint64_t ll = xl * yl, lh = xl * yh, hl = xh * yl, hh = xh * yh;
    uint64_t mid = (ll >> 32) + (uint32_t)lh + (uint32_t)hl;
    return (hh + (lh >> 32) + (hl >> 32) + (mid >> 32)) ^ ((mid << 32) | (uint32_t)ll);
#endif
}

Iron_Digest iron_digest_start(uint64_t seed) {
    Iron_Digest d = { 0xa0761d6478bd642full ^ seed, 0xe7037ed1a0b428dbull + seed };
    return d;
}

static inline void add_word(Iron_Digest *d, uint64_t w) {
    d->a = fold(d->a ^ w, 0x8ebc6af09c88c6e3ull) + 0x589965cc75374cc3ull;
    d->b = fold(d->b + w, 0x1d8e4e27c47d124full) ^ (d->a >> 29) ^ w;
}

void iron_digest_word(Iron_Digest *d, uint64_t w) { add_word(d, w); }

void iron_digest_bytes(Iron_Digest *d, const void *p, size_t n) {
    const unsigned char *s = (const unsigned char *)p;
    add_word(d, n);
    /* A long text goes through lanes that do not wait for each other: files
     * of megabytes are digested whole. Every two words go into two of them,
     * with other constants and the other way round, which keeps 128 bits of
     * whatever part of the text differs. */
    if (n >= 256) {
        static const uint64_t k[8] = {
            0x8ebc6af09c88c6e3ull, 0x1d8e4e27c47d124full, 0x4b33a62ed433d4a3ull, 0x4d5a2da51de1aa47ull,
            0xa0761d6478bd642full, 0xe7037ed1a0b428dbull, 0x589965cc75374cc3ull, 0x2d358dccaa6c78a5ull,
        };
        uint64_t lane[8];
        for (int i = 0; i < 8; i++) lane[i] = fold(d->a ^ k[i], d->b + k[7 - i]);
        for (; n >= 64; s += 64, n -= 64) {
            uint64_t w[8];
            memcpy(w, s, 64);
            for (int i = 0; i < 4; i++) {
                uint64_t x = w[2 * i], y = w[2 * i + 1];
                /* A word is added again, so that a factor of zero loses nothing. */
                lane[i] = fold(lane[i] ^ x, y ^ k[i]) + x;
                lane[i + 4] = fold(lane[i + 4] ^ y, x ^ k[i + 4]) + y;
            }
        }
        for (int i = 0; i < 8; i++) add_word(d, lane[i]);
    }
    for (; n >= 8; s += 8, n -= 8) {
        uint64_t w;
        memcpy(&w, s, 8);
        add_word(d, w);
    }
    if (n) {
        uint64_t w = 0;
        memcpy(&w, s, n);
        add_word(d, w);
    }
}

void iron_digest_str(Iron_Digest *d, const char *s) {
    if (s) iron_digest_bytes(d, s, strlen(s));
    else add_word(d, UINT64_MAX);
}

Iron_Digest iron_digest_end(Iron_Digest d) {
    add_word(&d, 0x656e64);
    add_word(&d, d.b);
    return d;
}

void iron_digest_add(Iron_Digest *sum, Iron_Digest m) {
    Iron_Digest d = iron_digest_start(0x736574);
    add_word(&d, m.a);
    add_word(&d, m.b);
    d = iron_digest_end(d);
    sum->a += d.a;
    sum->b += d.b;
}

uint64_t iron_name_hash(const char *s, size_t n) {
    uint64_t h = 0x9e3779b97f4a7c15ull ^ n;
    for (; n >= 8; s += 8, n -= 8) {
        uint64_t w;
        memcpy(&w, s, 8);
        h = fold(h ^ w, 0xe7037ed1a0b428dbull);
    }
    uint64_t w = 0;
    if (n) memcpy(&w, s, n);
    h = fold(h ^ w, 0x8ebc6af09c88c6e3ull);
    return h ? h : 1;
}

/* ── Noting one declaration ──────────────────────────────────────────────── */

enum { RECENT = 512 };   /* a power of two */

typedef struct {
    uint64_t *uses;             /* stb_ds */
    uint64_t  recent[RECENT];   /* words already in `uses`, by their low bits */
} Uses;

static void use(Uses *u, const char *s, size_t n) {
    uint64_t h = iron_name_hash(s, n);
    if (u->recent[h & (RECENT - 1)] == h) return;
    u->recent[h & (RECENT - 1)] = h;
    arrput(u->uses, h);
}

static bool word_byte(unsigned char c) {
    return c == '_' || c >= 0x80 || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z');
}

/* Every word of a text: more than the names it uses, never fewer. */
static void use_words(Uses *u, const char *s, size_t n) {
    for (size_t i = 0; i < n;) {
        size_t from = i;
        while (i < n && word_byte((unsigned char)s[i])) i++;
        if (i > from) use(u, s + from, i - from);
        else i++;
    }
}

static void name(uint64_t **list, const char *s) {
    if (s) arrput(*list, iron_name_hash(s, strlen(s)));
}

static void names_of(const Iron_Node *d, Iron_DeclText *t, uint64_t **declares, uint64_t **members,
                     uint64_t **adds) {
    switch ((int)d->kind) {
        case IRON_NODE_IMPORT_DECL:
            t->is_import = true;
            break;
        case IRON_NODE_FUNC_DECL:
            name(declares, ((const Iron_FuncDecl *)d)->name);
            break;
        case IRON_NODE_METHOD_DECL: {
            const Iron_MethodDecl *m = (const Iron_MethodDecl *)d;
            name(members, m->method_name);
            name(adds, m->type_name);
            if (m->is_drop || m->is_copy) t->has_block = true;
            if (m->is_array_extension) t->is_extension = true;
            break;
        }
        case IRON_NODE_OBJECT_DECL: {
            const Iron_ObjectDecl *o = (const Iron_ObjectDecl *)d;
            if (o->is_patch) name(adds, o->target_type_name ? o->target_type_name : o->name);
            else name(declares, o->name);
            name(adds, o->extends_name);
            for (int i = 0; o->implements_names && i < o->implements_count; i++)
                name(adds, o->implements_names[i]);
            break;
        }
        case IRON_NODE_INTERFACE_DECL: {
            const Iron_InterfaceDecl *id = (const Iron_InterfaceDecl *)d;
            name(declares, id->name);
            for (int i = 0; i < id->method_count; i++)
                if (id->method_sigs[i] && id->method_sigs[i]->kind == IRON_NODE_FUNC_DECL)
                    name(members, ((const Iron_FuncDecl *)id->method_sigs[i])->name);
            break;
        }
        case IRON_NODE_ENUM_DECL: {
            const Iron_EnumDecl *e = (const Iron_EnumDecl *)d;
            name(declares, e->name);
            for (int i = 0; i < e->variant_count; i++)
                if (e->variants[i]) name(members, ((const Iron_EnumVariant *)e->variants[i])->name);
            break;
        }
        case IRON_NODE_VAL_DECL: {
            const Iron_ValDecl *v = (const Iron_ValDecl *)d;
            name(declares, v->name);
            for (int i = 0; i < v->binding_count; i++) name(declares, v->binding_names[i]);
            break;
        }
        case IRON_NODE_VAR_DECL:
            name(declares, ((const Iron_VarDecl *)d)->name);
            break;
        default:
            break;
    }
}

static const uint64_t *keep(Iron_Arena *arena, uint64_t *list, int *count) {
    *count = (int)arrlen(list);
    uint64_t *out = NULL;
    if (*count > 0) {
        out = (uint64_t *)iron_arena_alloc(arena, sizeof(uint64_t) * (size_t)*count,
                                           _Alignof(uint64_t));
        if (!out) iron_oom_abort("decl_text.c:keep");
        memcpy(out, list, sizeof(uint64_t) * (size_t)*count);
    }
    arrfree(list);
    return out;
}

Iron_DeclText *iron_decl_text_note(Iron_Arena *arena, const Iron_Token *tokens, int count,
                                   const char *file, bool is_instance, Iron_Node **decls,
                                   int decl_count) {
    Iron_DeclText *t = (Iron_DeclText *)iron_arena_alloc(arena, sizeof(*t), _Alignof(Iron_DeclText));
    if (!t) iron_oom_abort("decl_text.c:note");
    memset(t, 0, sizeof(*t));
    t->file = decl_count > 0 && decls[0] && decls[0]->span.filename ? decls[0]->span.filename : file;
    t->is_instance = is_instance;

    Uses u;
    memset(&u, 0, sizeof(u));
    Iron_Digest own = iron_digest_start(1);
    iron_digest_str(&own, t->file);
    uint32_t first = 0;
    bool started = false;
    for (int i = 0; i < count; i++) {
        const Iron_Token *k = &tokens[i];
        if (k->kind == IRON_TOK_DOC_COMMENT) continue;
        if (k->kind == IRON_TOK_NEWLINE) {
            if (!(k->comment & IRON_COMMENT_DIRECTIVE) || !k->value) continue;
            use_words(&u, k->value, strlen(k->value));
        }
        /* (A marker between two files starts its lines again: what follows
         * it is counted from the wrapped difference, the same each time.) */
        if (!started) { first = k->line; started = true; }
        /* The kind and where the token is, in one word when they fit. */
        uint32_t line = k->line - first;
        if ((uint32_t)k->kind < (1u << 9) && k->col < (1u << 15) && line < (1u << 24) &&
            k->len < (1u << 15)) {
            add_word(&own, ((uint64_t)k->kind << 54) | ((uint64_t)k->col << 39) |
                               ((uint64_t)line << 15) | k->len);
        } else {
            add_word(&own, (1ull << 63) | (uint32_t)k->kind);
            add_word(&own, ((uint64_t)line << 32) | k->col);
            add_word(&own, k->len);
        }
        if (k->value) {
            size_t n = k->value_len ? k->value_len : strlen(k->value);
            iron_digest_bytes(&own, k->value, n);
            if (k->kind == IRON_TOK_IDENTIFIER) {
                use(&u, k->value, n);
                if (n == 4 && memcmp(k->value, "send", 4) == 0) t->has_task = true;
            } else if (k->kind == IRON_TOK_INTERP_STRING) {
                use_words(&u, k->value, n);
                /* What is written in a string is not looked at closer. */
                if (strstr(k->value, "send") || strstr(k->value, "await") ||
                    strstr(k->value, "spawn"))
                    t->has_task = true;
            }
        }
        if (k->kind == IRON_TOK_SPAWN || k->kind == IRON_TOK_PARALLEL ||
            k->kind == IRON_TOK_AWAIT || k->kind == IRON_TOK_THREADSAFE)
            t->has_task = true;
    }
    t->own = iron_digest_end(own);

    uint64_t *declares = NULL, *members = NULL, *adds = NULL;
    for (int i = 0; i < decl_count; i++)
        if (decls[i]) names_of(decls[i], t, &declares, &members, &adds);
    t->declares = keep(arena, declares, &t->declare_count);
    t->members = keep(arena, members, &t->member_count);
    t->adds_to = keep(arena, adds, &t->adds_to_count);
    t->uses = keep(arena, u.uses, &t->use_count);
    for (int i = 0; i < decl_count; i++) {
        if (!decls[i]) continue;
        if (decls[i]->kind == IRON_NODE_FUNC_DECL) {
            ((Iron_FuncDecl *)decls[i])->text = t;
            ((Iron_FuncDecl *)decls[i])->text_part = i;
        } else if (decls[i]->kind == IRON_NODE_METHOD_DECL) {
            ((Iron_MethodDecl *)decls[i])->text = t;
            ((Iron_MethodDecl *)decls[i])->text_part = i;
        }
    }
    return t;
}
