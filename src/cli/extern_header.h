#ifndef IRON_CLI_EXTERN_HEADER_H
#define IRON_CLI_EXTERN_HEADER_H

#include <stdbool.h>
#include <stdio.h>

#include "parser/ast.h"
#include "util/arena.h"

/* `check --extern-header=FILE`: a C header for the program's own
 * `extern func` declarations (#2448).
 *
 * The header holds the prototype of every `extern func` the program
 * declares (the standard library's are not the program's), and for every
 * object their signatures hand to C a struct of the layout the generated
 * code gives the object, with `_Static_assert`s that the C type of the
 * same name has that size, that alignment, and each field at that offset,
 * of that size and of that kind (signed, unsigned, floating, Bool). The C
 * file that defines the functions includes it after the foreign library's
 * header: a declaration or a record that does not match is then an error
 * of the C compiler.
 *
 * What has no C declaration (a list, an interface value, an enum...) is
 * written as a comment that says why, never as a guess; `unchecked`
 * counts those.
 *
 * `user_start_line` is the first line of the program in a source the
 * library was prepended to without file markers (0 when unknown). The
 * text is written to `out`. */
typedef struct {
    int funcs;      /* prototypes written */
    int records;    /* objects with layout assertions */
    int unchecked;  /* functions and objects written as a comment only */
} IronExternHeaderStats;

void iron_extern_header_emit(const Iron_Program *program, int user_start_line,
                             const char *source_name, const char *guard_name,
                             Iron_Arena *arena, FILE *out,
                             IronExternHeaderStats *stats);

/* Writes the header to `path`, leaving the file untouched when it already
 * holds the same text (a build that depends on it is not rerun). False,
 * with the cause on standard error, when the file cannot be written. */
bool iron_extern_header_write(const Iron_Program *program, int user_start_line,
                              const char *source_path, const char *path,
                              Iron_Arena *arena, IronExternHeaderStats *stats);

#endif /* IRON_CLI_EXTERN_HEADER_H */
