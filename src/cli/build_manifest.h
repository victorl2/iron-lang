/* build_manifest.h: the record of what a program was built from (#3272).
 *
 * `ironc build --build-manifest[=FILE]` writes it beside the program, as
 * <output>.manifest.json, or to FILE. It is JSON of two levels, sections of
 * named strings, with one entry on each line, the sections in the order of
 * k_sections (build_manifest.c) and the names of a section sorted by byte:
 * two builds of the same inputs give the same bytes, and `diff` of two
 * manifests prints the entries that differ. Each fact is in one entry, so
 * one changed input changes one entry.
 *
 * The manifest names no path of the machine, no time, no user and no host:
 * files are named from the package, and an absolute path inside a flag is
 * written <path>.
 *
 * `--check-build-manifest=FILE` makes the record of the build its other
 * arguments describe, compares it with FILE and builds nothing. */
#ifndef IRON_CLI_BUILD_MANIFEST_H
#define IRON_CLI_BUILD_MANIFEST_H

#include <stdbool.h>
#include "cli/build.h"
#include "cli/ml_backend.h"
#include "cli/rtbundle.h"

/* --build-manifest-value=NAME=VALUE: a fact the compiler cannot know (the
 * seeds, the number of workers, the version of a calendar), written to the
 * section `supplied`. False when `arg` is not NAME=VALUE with a NAME of
 * letters, digits, `_`, `-` and `.`, or when NAME was given before. */
bool iron_build_manifest_add_value(const char *arg);
int  iron_build_manifest_value_count(void);

/* Starts the record of one build with the program's own source as it was
 * read, before the standard library is put in front of it. `packed`: the
 * source is a package packed into one file (ironc --packed-source). From
 * here on the files that `comptime read_file` reads are recorded. */
void iron_build_manifest_begin(const char *source, const char *source_path, bool packed);

/* Adds everything else: the compiler, the toolchain, the runtime under
 * lib_dir, the target, the flags and the libraries. `rt` is the runtime
 * bundle the build links against and `ml` the backend package, or NULL.
 * False after printing why. */
bool iron_build_manifest_collect(const IronBuildOpts *opts, const char *lib_dir,
                                 const IronRtBundle *rt, const IronMlBackend *ml);

/* Compares the record with the manifest in `file`: 0 when they are equal
 * (`supplied` is not compared), else 1 after printing the entries that
 * differ or why `file` cannot be read. */
int iron_build_manifest_check(const char *file);

/* Removes the manifest of an earlier build at `file`. A file that is not a
 * build manifest is left alone: false, after a message when `report`. */
bool iron_build_manifest_remove(const char *file, bool report);

/* Writes the record to `file`, through a temporary file beside it. False
 * after printing why. */
bool iron_build_manifest_write(const char *file);

#endif /* IRON_CLI_BUILD_MANIFEST_H */
