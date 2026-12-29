/* cc_cache.h: the C object cache of native builds.
 *
 * A native build compiles the generated C of the program together with the
 * runtime and the standard library C sources. The runtime and stdlib
 * objects only change when their sources, the compiler or the flags
 * change, so they are compiled once and kept under the Iron home
 * (~/.iron/cache/c, or $IRON_CACHE_DIR/c); the program's own object is kept
 * the same way, keyed on its generated C, so building an unchanged program
 * again only links.
 *
 * An entry's key covers the pinned clang (path, version, and the binary's
 * size, modification time and inode), the host, every compiler flag in
 * order, the environment variables clang reads (SDKROOT, CPATH, ...), the
 * source's path (the program's generated C: its content), and the content
 * of every file the compilation read, as clang's dependency output lists
 * them (the source, the Iron headers and the system headers). Entries are
 * written to temporary files and renamed into place, so parallel builds
 * share the cache safely; misses are compiled in parallel, and builds that
 * miss the same runtime objects wait for one another instead of compiling
 * them twice. Entries unused for three days are removed.
 *
 * Opt out with IRON_NO_C_CACHE=1 or --no-c-cache. When the cache directory
 * cannot be created or written, or a compilation through the cache fails,
 * the build compiles every source as it would without the cache (so a
 * failure is reported exactly as before). Not used on Windows. */
#ifndef IRON_CLI_CC_CACHE_H
#define IRON_CLI_CC_CACHE_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    const char *src;      /* the C file */
    bool program;         /* the generated program C: keyed on its content
                             (plus its path when key_path), compiled without
                             waiting on other builds, and its own path is not
                             a dependency */
    const char *whole;    /* program only: the C file this is a unit of
                             (c_units.h), or NULL; the build key then has the
                             content of every unit */
    bool key_path;        /* program only: the path is part of the key (it is
                             not a fresh temporary name) */
    char obj[4400];       /* out: the object to link */
    char err[4400];       /* out: the compiler's messages for this source, or "" */
    bool temporary;       /* out: obj / err are this build's own files */
} IronCcUnit;

/* --no-c-cache. */
void iron_cc_cache_disable(void);

/* False after iron_cc_cache_disable, with IRON_NO_C_CACHE or IRON_NO_CACHE
 * set to anything but "" or "0", and on Windows. */
bool iron_cc_cache_enabled(void);

/* Resolves every unit to an object compiled with `clang flags... -c src`,
 * from the cache or compiled into it, and replays each unit's compiler
 * messages to stderr in unit order. Returns 0 on success; nonzero when the
 * cache is unavailable or a compilation failed (nothing is printed then:
 * the caller compiles from source). */
int iron_cc_cache_objects(const char *clang, const char *const *flags, int nflags,
                          IronCcUnit *units, int n, bool verbose);

/* After the link: removes the units' temporary files. */
void iron_cc_cache_done(IronCcUnit *units, int n);

/* The time now, for iron_cc_unchanged_since. */
long long iron_cc_now_ns(void);

/* Whether the file at `path` is as it was at `since`: a program that ran
 * from then on read what is there now. False when that cannot be told. */
bool iron_cc_unchanged_since(const char *path, long long since);

/* Before iron_cc_cache_done: calls `each` for every file the compilations
 * of `units` read (the program's generated C left out). False when that is
 * not known, or a file is no longer what its object was compiled from. */
bool iron_cc_cache_inputs(const IronCcUnit *units, int n, void (*each)(const char *path));

/* ── Build key ──────────────────────────────────────────────────────────
 *
 * The key of a native build names everything its binary is made from: the
 * compiler (as in the object cache, without Iron's own version), the host,
 * the environment clang and the linker read, every argument of the command
 * in order (the output's name left out, the program's generated C by
 * content), every file the command names, alone or inside a flag, every
 * `-l` library found in a `-L` directory of the command (a library of the
 * system is in the key by name only: the runners add the host), and every
 * file the compilations read
 * (their sources and headers, system headers included). Two builds with
 * the same key link the same binary, whichever commit of the compiler ran
 * them. Files over 32 MB are taken by size and modification time.
 *
 * The files the compilations read are only known after compiling, so a
 * build records them in <key_dir>/<command>.deps, and a later build of the
 * same command finds its key from that list before compiling anything.
 * The test runners use this to skip a test that passed with the same key
 * (tests/support/result_cache.sh, docs/dev/test-result-cache.md): they
 * leave <key_dir>/<key>.pass, and a build that finds it stops there.
 *
 * `argv` is the single clang command (sources, not cached objects) and
 * `units` the sources handed to the object cache. Both return false when
 * no key can be given (a file is unreadable, or the directory is). */

/* Before compiling: the key, when this command was recorded in key_dir. */
bool iron_cc_build_key_known(const char *key_dir, const char *clang, const char *const *argv,
                             int argc, const char *output, const IronCcUnit *units, int n,
                             char key[33]);

/* After iron_cc_cache_objects succeeded on `units`: records what the
 * compilations read under key_dir and gives the key. */
bool iron_cc_build_key_record(const char *key_dir, const char *clang, const char *const *argv,
                              int argc, const char *output, const IronCcUnit *units, int n,
                              char key[33]);

/* True when key_dir holds <key>.pass. */
bool iron_cc_build_key_passed(const char *key_dir, const char *key);

#endif /* IRON_CLI_CC_CACHE_H */
