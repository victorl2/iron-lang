#ifndef IRON_INT_CONVERT_H
#define IRON_INT_CONVERT_H

/* int_convert.h -- the checked conversions between integer types (#2160).
 *
 * Every integer type has `to_<type>() -> Result[<Type>, RangeError]` and
 * `to_<type>_or(default) -> <Type>` for each of the ten integer types:
 * `n.to_int32()`, `n.to_uint8_or(0)`. No integer type declares them; the
 * checker turns the method call into a call of a function of
 * stdlib/int.iron (`__int_to_int32`, or `__uint_to_int32` for a UInt or
 * UInt64 receiver).
 *
 * Those forty functions cost every program about a third of the analysis
 * of an empty one, so the prelude keeps only the ones a program can call:
 * iron_int_convert_prune removes each function whose method is written
 * nowhere in the roots (the program's sources and the other library files
 * of the prelude). A method counts when its name follows a `.`, wherever
 * that is (code, an interpolation, a comment), so a function a call needs
 * is never removed. A removed function leaves its line breaks, so every
 * line and span stays where it was.
 *
 * `ironc check` (stdlib_prepend.c), `ironc build` (cli/build.c) and the
 * language server go through it. IRON_STDLIB_WHOLE=1 keeps every function
 * (the tests of the library itself use it, as for stdlib_reach.h).
 */

#include <stdbool.h>
#include <stddef.h>

#define IRON_INT_CONVERT_TARGET_COUNT 10

/* The integer types by the name a method spells (`int32`) and by their
 * own (`Int32`). */
extern const struct Iron_IntConvertTarget {
    const char *name;
    const char *type;
} IRON_INT_CONVERT_TARGETS[IRON_INT_CONVERT_TARGET_COUNT];

/* The index of the target of the method `to_int32` or `to_int32_or`
 * (name_len bytes of name) in IRON_INT_CONVERT_TARGETS, with
 * *with_default set for the second form; -1 for any other name. */
int iron_int_convert_method(const char *name, size_t name_len, bool *with_default);

/* Remove, in place, each conversion function of text[0..len) (the text of
 * stdlib/int.iron) whose method no root writes, leaving its line breaks.
 * roots[i] is root_lens[i] bytes and none of them overlaps the text.
 * Returns the new length (at most len); the bytes past it are not
 * changed. */
size_t iron_int_convert_prune(char *text, size_t len,
                              const char *const *roots, const size_t *root_lens, int nroots);

/* The same for text[0..len), the text of stdlib/float_text.iron (#3395),
 * whose table of powers of five costs an empty program as much as all the
 * rest of the prelude. When no root has the word `to_float` or
 * `to_float_or`, other than as the name of a declared function (one in a
 * comment counts: the texts of the prelude avoid it), the two methods stay
 * declared (completion, hover and the hints for a misspelled name need
 * them), without a body, and everything after them is removed. Line breaks
 * stay. */
size_t iron_float_text_prune(char *text, size_t len,
                             const char *const *roots, const size_t *root_lens, int nroots);

#endif
