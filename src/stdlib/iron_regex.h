/* iron_regex.h: the regular expression engine behind src/stdlib/regex.iron
 * (#3291). Compiled only into a program that imports regex.
 *
 * The upper half is the engine as plain C, which the fuzzer and the unit
 * test call; the lower half is what regex.iron declares without a body
 * (RegexNative).
 *
 * The syntax and the meaning of a match are in the manual, section 9.18. */
#ifndef IRON_REGEX_H
#define IRON_REGEX_H

#include "runtime/iron_runtime.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct iron_regex iron_regex;

/* Why a pattern was refused: the variants of RegexError. */
#define IRON_REGEX_OK          0
#define IRON_REGEX_INVALID     1
#define IRON_REGEX_UNSUPPORTED 2
#define IRON_REGEX_TOO_LARGE   3

typedef struct {
    int     kind;
    int64_t at;          /* byte offset in the pattern */
    char    text[128];
} iron_regex_error;

/* The compiled pattern, or NULL with *err filled. `bytes` is bytes mode. */
iron_regex *iron_regex_new(const uint8_t *pattern, size_t len, bool bytes, iron_regex_error *err);
void        iron_regex_free(iron_regex *re);

/* Capturing groups, group 0 (the whole match) not counted. */
int iron_regex_groups(const iron_regex *re);

/* The size of the compiled pattern: the time of a search is at most
 * proportional to this times the length of the text. */
int iron_regex_size(const iron_regex *re);

/* The leftmost match of `re` in text[from .. len), with text[0 .. from)
 * seen by the anchors and the word boundaries. slots[2*g] and
 * slots[2*g + 1] are the start and the end of group g, -1 for a group that
 * took no part. nslots is 0 (only whether there is a match), 2, or
 * 2 * (groups + 1). Any number of threads may search with one `re`. */
bool iron_regex_search(iron_regex *re, const uint8_t *text, int64_t len, int64_t from,
                       int64_t *slots, int nslots);

/* The same by one engine, for the tests that compare them. */
#define IRON_REGEX_BEST       0
#define IRON_REGEX_SIMULATION 1
bool iron_regex_search_by(iron_regex *re, int engine, const uint8_t *text, int64_t len, int64_t from,
                          int64_t *slots, int nslots);

/* The match that follows the match [start, end) in an iteration: an empty
 * match at `end` is passed over. */
bool iron_regex_search_after(iron_regex *re, const uint8_t *text, int64_t len,
                             int64_t start, int64_t end, int64_t *slots, int nslots);

/* ── For regex.iron ─────────────────────────────────────────────────────── */

/* A handle, or 0 with the reason recorded on the calling thread. */
int64_t     Iron_regexnative_compile(Iron_String pattern, bool bytes);
int64_t     Iron_regexnative_error_kind(void);
int64_t     Iron_regexnative_error_at(void);
Iron_String Iron_regexnative_error_text(void);
void        Iron_regexnative_free(int64_t handle);
int64_t     Iron_regexnative_group_count(int64_t handle);
int64_t     Iron_regexnative_group_index(int64_t handle, Iron_String name);
bool        Iron_regexnative_is_match(int64_t handle, Iron_View_uint8_t text);
bool        Iron_regexnative_find(int64_t handle, Iron_View_uint8_t text, int64_t from,
                                  int64_t *start, int64_t *end);
bool        Iron_regexnative_find_after(int64_t handle, Iron_View_uint8_t text,
                                        int64_t *start, int64_t *end);
/* Appends 2 * (groups + 1) positions to `slots`, after the match
 * [start, end) when `after`, else from `start` on. */
bool        Iron_regexnative_captures(int64_t handle, Iron_View_uint8_t text, bool after,
                                      int64_t start, int64_t end, Iron_List_int64_t *slots);

#endif /* IRON_REGEX_H */
