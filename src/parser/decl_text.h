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
    bool            is_import;
    bool            is_extension; /* a method of every list, `func []T.f` */
    bool            is_instance;  /* of a generic declaration, */
    uint64_t        of;           /* whose name hashes to this */
    int             index;        /* for check_reuse.c */
} Iron_DeclText;

#endif /* IRON_DECL_TEXT_H */
