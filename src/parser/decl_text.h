/* decl_text.h: what the text of each top-level declaration says, noted while
 * it is parsed (Iron_Parser.want_text).
 *
 * `ironc check` keeps which functions the passes after type checking had
 * nothing to say about (analyzer/check_reuse.h). Whether a function is still
 * one of them is answered from the text alone: its own, and that of every
 * declaration its text can lead to. This is the part of the answer the
 * parser has at hand. */
#ifndef IRON_DECL_TEXT_H
#define IRON_DECL_TEXT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 128 bits: an equal value is taken for an equal text. */
typedef struct { uint64_t a, b; } Iron_Digest;

Iron_Digest iron_digest_start(uint64_t seed);
void iron_digest_word(Iron_Digest *d, uint64_t w);
void iron_digest_bytes(Iron_Digest *d, const void *p, size_t n);
void iron_digest_str(Iron_Digest *d, const char *s);   /* NULL is not "" */
Iron_Digest iron_digest_end(Iron_Digest d);
/* The digest of a set: the same whatever the order it is added in. */
void iron_digest_add(Iron_Digest *sum, Iron_Digest member);

uint64_t iron_name_hash(const char *s, size_t n);
/* The names of every word of a text, comments and strings included: more
 * than the text uses, never fewer. An stb_ds array, sorted, each once. */
uint64_t *iron_text_words(const char *s, size_t n);

/* A function, method, signature or object of a text: where a line about it can
 * be put, and where its body is cut out of the source. */
typedef struct {
    struct Iron_Node *decl;
    uint32_t at;          /* its first token, `pub` and the like included */
    uint32_t body, end;   /* after the `{`, and at the `}`; 0, 0 without one */
    uint32_t keep;        /* after a `//key:value` on the line of the `{`; or `body` */
} Iron_DeclCut;

/* One top-level declaration, from the end of the one before it to its own
 * end: an object with the methods written in it is one. */
typedef struct Iron_DeclText {
    struct Iron_DeclText *next;
    const char     *file;
    /* Of the tokens: kinds, values, `//key:value` comments, and the line and
     * column of each counted from the first. Other comments are left out. */
    Iron_Digest     own;
    /* Hashes of the names it declares (functions, types, globals), of its
     * methods, signatures and variants, of the types it adds to (a patch, a
     * method, an `impl`), and of every word it uses, those of an
     * interpolated string included. */
    const uint64_t *declares, *members, *adds_to, *uses;
    int             declare_count, member_count, adds_to_count, use_count;
    bool            has_block;    /* a `drop` or `copy` block */
    bool            has_task;     /* spawn, parallel, await, threadsafe, send */
    bool            has_comptime; /* a `comptime` expression or statement */
    bool            is_import;
    bool            is_extension; /* a method of every list, `func []T.f` */
    bool            is_instance;  /* of a generic declaration, */
    uint64_t        of;           /* whose name hashes to this */
    int             index;        /* for check_reuse.c */
    /* Where it is in the buffer that was lexed, and the line and column its
     * first token has (check_ifaces.c cuts bodies out of it). Not for an
     * instance, whose buffer is gone. */
    uint32_t        from, to, line, col;
    /* The declaration, and with an object the methods written in it. */
    struct Iron_Node *const *decls;
    int             decl_count;
    const Iron_DeclCut *cuts;     /* in the order of the text */
    int             cut_count;
    bool            uncut;        /* one of its bodies was not found */
} Iron_DeclText;

#endif /* IRON_DECL_TEXT_H */
