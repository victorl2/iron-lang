#ifndef IRON_STDLIB_PREPEND_H
#define IRON_STDLIB_PREPEND_H

#include <stdbool.h>

/* The directory holding stdlib/ (from IRON_LIB_DIR, next to the binary, or
 * the source tree in a dev build); malloc'd, NULL with a message when there
 * is none. */
char *iron_stdlib_lib_dir(void);

/* Prepend to *source_io (malloc'd, replaced) the stdlib prelude for the
 * source at source_path: a line marker for the user's file, then every
 * stdlib file it needs under `-- @file:` markers. Returns the number of
 * lines added; the user's first line is that number + 1. */
int iron_stdlib_prepend(char **source_io, const char *source_path, const char *base_dir);

/* The same, for a source that is several files packed under file markers
 * (each giving its length with `@lines:`, see diagnostics/diagnostics.h)
 * when `packed`: the marker for the user's file then says `@packed`, and
 * the lexer honors the markers between those files. iron_stdlib_prepend
 * passes what --packed-source set. Prunes the ml operators as
 * iron_stdlib_prepend does. */
int iron_stdlib_prepend_packed(char **source_io, const char *source_path,
                               const char *base_dir, bool packed);

/* As iron_stdlib_prepend_packed. `import ml` brings the generated
 * operators the program can reach (analyzer/ml_prune.h), or all of them
 * when whole_ml. Every caller prunes now, the language server too
 * (#1284). */
int iron_stdlib_prepend_mode(char **source_io, const char *source_path,
                             const char *base_dir, bool packed, bool whole_ml);

/* Forget the prelude of this thread's last iron_stdlib_prepend*: the
 * registered stdlib files, the file markers and stub versions the lexer
 * recorded (hir/stdlib_origin.h) and the list of pruned ml operators. Call
 * it when nothing reads the compile any more (after lowering and code
 * generation, and after the last query on the analysis); the next prepend
 * does the same before it registers its own. */
void iron_stdlib_prelude_release(void);

#endif /* IRON_STDLIB_PREPEND_H */
