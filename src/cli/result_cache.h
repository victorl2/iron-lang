/* result_cache.h: the kept results of whole commands (#3515).
 *
 * `iron check`, `iron build` and `iron test` in a package run `ironc` on
 * the package packed into one file. When nothing that run was made from has
 * changed, running it again gives the same result: `check` prints the same
 * diagnostics, `build` has its program already, `test` its test program.
 * The results are kept in target/.iron-cache/results, which `iron` names
 * with `--result-cache-dir`.
 *
 * What makes it safe to use one again:
 *
 *   - The entry is named by a digest of the command: this compiler (its
 *     file's path, size, times and inode), every argument in order, the
 *     working directory, the umask, and the whole environment except `_`,
 *     `SHLVL` and `OLDPWD`. A variable nobody thought of is a different
 *     entry, not a wrong one.
 *   - The entry lists what the run learned from outside, by the calls that
 *     learned it (util/io_record.h) and, for the C compiler and the linker,
 *     by their own dependency output: each file read, with the digest of
 *     its content; each path asked for, with whether it was there; each
 *     directory listed, with its names; each program run, by its identity;
 *     and the commands the C compiler's driver makes of its arguments,
 *     asked again. Every line is checked before the entry is used. One
 *     that differs, or cannot be checked, and the command runs in full.
 *   - What was read is the content that was recorded: a file is identified
 *     before it is read and has to be the same file, with the same change
 *     time, when the run ends. A run whose inputs moved under it keeps
 *     nothing.
 *   - The program an entry stands for is verified by content before the
 *     entry is used, so another build of the same output, or a file edited
 *     by hand, is built again.
 *   - What the recorder cannot describe keeps nothing: any program started
 *     other than the C compiler and linker of a native build, any flag not
 *     on the list in result_cache.c (a flag added later is not cached until
 *     someone puts it there), and a command that fails.
 *
 * Off with `--no-cache` or IRON_NO_CACHE=1, which also turn off the borrow
 * results and the C object cache, and with each one's own switch. Not on
 * Windows; on macOS only for `check`, since its linker's inputs are not
 * recorded yet. */
#ifndef IRON_CLI_RESULT_CACHE_H
#define IRON_CLI_RESULT_CACHE_H

#include "cli/cc_cache.h"

#include <stdbool.h>

/* First thing in main: looks for a kept result of this command. True when
 * there is one and it was used (the text is printed and `*status` set);
 * false when the command has to run, and then what it reads is recorded if
 * its result can be kept. A test command always goes on: see below. */
bool iron_result_cache_begin(int argc, char **argv, int *status);

/* Last thing in main: keeps the result of a command that succeeded. */
void iron_result_cache_end(int status);

/* Whether this run is recorded, for the steps that then have to say what
 * their child processes read. */
bool iron_result_cache_recording(void);

/* `output` has been linked by `clang` with `argv`, from `units` through the
 * object cache; `depfile` is the linker's list of what it read. `output` is
 * a name no other process writes: the caller renames it into place after. */
void iron_result_cache_linked(const char *clang, const char *const *argv, int argc,
                              const char *output, const IronCcUnit *units, int n,
                              const char *depfile);

/* `iron test`: the kept test program, under a name of this process's own
 * that the caller removes, or NULL when it has to be built. */
const char *iron_result_cache_test_program(void);

/* Keeps the test program just built at `path` (which stays there). The
 * tests run after this, and nothing they do is recorded. */
void iron_result_cache_keep_test_program(const char *path);

#endif /* IRON_CLI_RESULT_CACHE_H */
