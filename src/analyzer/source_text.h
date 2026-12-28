/* source_text.h — the text of one file by line, for the fixes of a
 * diagnostic (borrow_fix.c, diag_fix.c): byte offsets from the 1-based
 * lines and byte columns of a span, and back. */
#ifndef IRON_SOURCE_TEXT_H
#define IRON_SOURCE_TEXT_H

#include "util/arena.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct Tree;

typedef struct {
    const char *text;
    size_t      len;
    size_t     *starts;   /* offset of each line; starts[0] = 0 */
    int         lines;
    const struct Tree *tree;   /* borrow_fix.c: the function's blocks */
} Src;

static inline bool src_init(Src *s, const char *text, size_t len, Iron_Arena *arena) {
    s->text = text;
    s->len = len;
    s->tree = NULL;
    int lines = 1;
    for (size_t i = 0; i < len; i++)
        if (text[i] == '\n') lines++;
    s->starts = (size_t *)iron_arena_alloc(arena, sizeof(size_t) * (size_t)(lines + 1),
                                           _Alignof(size_t));
    if (!s->starts) return false;
    int at = 0;
    s->starts[at++] = 0;
    for (size_t i = 0; i < len; i++)
        if (text[i] == '\n') s->starts[at++] = i + 1;
    s->starts[at] = len;   /* one past the last line */
    s->lines = lines;
    return true;
}

/* Offset of (line, col), both 1-based; col may be one past the line. */
static inline bool src_off(const Src *s, uint32_t line, uint32_t col, size_t *out) {
    if (line == 0 || (int)line > s->lines || col == 0) return false;
    size_t off = s->starts[line - 1] + (col - 1);
    if (off > s->len) return false;
    *out = off;
    return true;
}

/* Offset of the start of `line` and of the line after it. */
static inline size_t line_start(const Src *s, uint32_t line) {
    return s->starts[line - 1];
}
static inline size_t line_next(const Src *s, uint32_t line) {
    return (int)line < s->lines ? s->starts[line] : s->len;
}

static inline void pos_of(const Src *s, size_t off, uint32_t *line, uint32_t *col) {
    int lo = 0, hi = s->lines - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (s->starts[mid] <= off) lo = mid;
        else hi = mid - 1;
    }
    *line = (uint32_t)lo + 1;
    *col = (uint32_t)(off - s->starts[lo]) + 1;
}

/* The leading blanks of `line`. */
static inline size_t indent_of(const Src *s, uint32_t line) {
    size_t a = line_start(s, line), n = 0;
    while (a + n < s->len && (s->text[a + n] == ' ' || s->text[a + n] == '\t')) n++;
    return n;
}

#endif /* IRON_SOURCE_TEXT_H */
