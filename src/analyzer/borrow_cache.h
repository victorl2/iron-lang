/* borrow_cache.h — the borrow checker's per-function result cache (#959).
 *
 * The checker analyzes every function on every build. A function's result
 * depends only on what its key covers, so a result found under the same
 * key is replayed without analyzing the body again:
 *
 *   - the function's own tokens (Iron_FuncDecl.token_hash: comments and
 *     layout left out) and its `//key:value` directives;
 *   - the resolved type of every name, call, field and element in it, and
 *     for each object or enum type the facts a rule reads: its fields and
 *     their types, `nocopy`, whether it has a `drop` block;
 *   - the signature and the summary, declared or inferred, of every
 *     function it names (inference runs on every build, before the keys
 *     are made), and for one that takes a function whether it only calls
 *     it, which B3 reads from its body;
 *   - for a function that starts a task, every write of a global by any
 *     function of the program, which the thread rule reads;
 *   - the `drop` blocks each of its assignments may run, and the end of each
 *     of its locals, by the type of the place: for an interface, those of the
 *     objects that implement it;
 *   - the stamp of every function it calls. Functions are processed
 *     callees first, a group of mutually recursive ones together, so an
 *     edit that leaves a function's stamp and summary as they were changes
 *     no caller's key: nothing else is analyzed again;
 *   - IRON_BORROW_RULES_VERSION.
 *
 * Enforcement is not in the key. What is cached is the list of violations
 * the rules found; whether one is an error is decided when it is replayed.
 *
 * Where the results are kept:
 *   - a package build or check: one table file in the directory `iron`
 *     names with `--borrow-cache-dir` (target/.iron-cache/borrow/), read
 *     once, and written to a temporary file and renamed when it changed.
 *     A program of fewer than IRON_BORROW_CACHE_MIN_FUNCS functions keeps
 *     none: there the table costs more than it saves;
 *   - one file given to `ironc`: nowhere, every function is analyzed;
 *   - the language server: a table in memory, shared by its analysis
 *     threads. It never reads or writes a file.
 * The cache is an optimization only: a table that is missing, unreadable,
 * damaged or of another version is an empty one. */
#ifndef IRON_BORROW_CACHE_H
#define IRON_BORROW_CACHE_H

#include "analyzer/borrow.h"

#include <stdbool.h>
#include <stdint.h>

/* Bump whenever a rule, a summary or the key changes what an entry means:
 * every earlier entry then misses. */
#define IRON_BORROW_RULES_VERSION 376u

/* The version in force: IRON_BORROW_RULES_VERSION unless a test set
 * another (0 restores it). */
uint32_t iron_borrow_cache_rules_version(void);
void iron_borrow_cache_set_rules_version(uint32_t version);

/* ── Configuration of one compile (per thread, as borrow_config.h) ───────── */

/* Back to the default: no directory, cache allowed. */
void iron_borrow_cache_config_reset(void);

/* `--borrow-cache-dir=<dir>`: where a package keeps its table. NULL or ""
 * for none. */
void iron_borrow_cache_config_set_dir(const char *dir);

/* `--no-borrow-cache`: nothing is read or written, on disk or in memory. */
void iron_borrow_cache_config_disable(void);
/* The directory, or NULL: none given, or the cache is off. */
const char *iron_borrow_cache_config_dir(void);
void iron_borrow_cache_make_dir(const char *dir);

/* A program with fewer functions than this keeps no table on disk. Making
 * the keys costs about a quarter of running the rules, and reading and
 * writing the file a fixed tenth of a millisecond, so below a few dozen
 * functions the table cannot pay for itself (docs/dev/BORROW-CHECK.md,
 * "Cost"). The results are the same either way. */
#define IRON_BORROW_CACHE_MIN_FUNCS 64

/* The number in force: the one set here, else the environment variable
 * IRON_BORROW_CACHE_MIN_FUNCS (the tests of the cache set 0), else the
 * default. A negative `n` goes back to that. */
int iron_borrow_cache_min_funcs(void);
void iron_borrow_cache_config_set_min_funcs(int n);

typedef struct Iron_BorrowKeys Iron_BorrowKeys;

/* ── One run of the pass ─────────────────────────────────────────────────── */

typedef struct Iron_BorrowCache Iron_BorrowCache;

/* The cache this run uses, or NULL when it uses none. `in_memory`: the
 * language server's table; the directory is then ignored. `funcs`: how
 * many functions with a body the program has; with fewer than
 * iron_borrow_cache_min_funcs() no table on disk is used. */
Iron_BorrowCache *iron_borrow_cache_open(bool in_memory, int funcs);

/* The violations stored under `key` (the key of unit `u` of `keys`), copied
 * into `arena` with their positions moved to where `fn` is now. False on a
 * miss, and also when the entry has violations and the function is laid
 * out differently from when it was stored (iron_borrow_key_layout): the
 * positions would be wrong, so the function is analyzed again. */
bool iron_borrow_cache_lookup(Iron_BorrowCache *cache, const Iron_BorrowKeys *keys, int u,
                              uint64_t key, const Iron_BorrowFunc *fn, Iron_Arena *arena,
                              Iron_BorrowViolation **violations, int *count);

/* Keeps the result of analyzing `fn`. `layout` is iron_borrow_key_layout's
 * when there are violations and is not read otherwise. A result with a
 * position outside the function's own file is not kept. */
void iron_borrow_cache_store(Iron_BorrowCache *cache, uint64_t key, uint64_t layout,
                             const Iron_BorrowFunc *fn,
                             const Iron_BorrowViolation *violations, int count);

/* Ends the run: writes the table if it changed and releases it. */
void iron_borrow_cache_close(Iron_BorrowCache *cache);

/* Empties the language server's table (tests). */
void iron_borrow_cache_memory_clear(void);

/* ── Keys ────────────────────────────────────────────────────────────────── */

/* Prepares the keys of `funcs[0 .. count)`, the units of one program in
 * declaration order: reads each body once and orders the units callees
 * first. NULL when memory ran out. Release with iron_borrow_keys_free. */
Iron_BorrowKeys *iron_borrow_keys_build(Iron_Program *program, Iron_BorrowFunc *funcs,
                                        int count,
                                        const struct Iron_BorrowSummaries *summaries,
                                        Iron_Arena *arena);
void iron_borrow_keys_free(Iron_BorrowKeys *keys);

/* The units grouped so that every group comes after the groups it calls
 * into: group `g` is members[0 .. *n). A group of more than one unit is a
 * set of mutually recursive functions. */
int iron_borrow_keys_group_count(const Iron_BorrowKeys *keys);
const int *iron_borrow_keys_group(const Iron_BorrowKeys *keys, int g, int *n);

/* Can unit `u` be cached at all? Not a global initializer, and not a
 * function the parser recorded no token hash for. */
bool iron_borrow_keys_cacheable(const Iron_BorrowKeys *keys, int u);

/* The key of unit `u`. Valid once every group before its own is final:
 * it reads the stamps in `funcs` of the functions `u` calls. */
uint64_t iron_borrow_key(const Iron_BorrowKeys *keys, int u);

/* A hash of where everything in unit `u` is, relative to its first line.
 * Reads the body: asked for only when a result has violations. */
uint64_t iron_borrow_key_layout(const Iron_BorrowKeys *keys, int u);

#endif /* IRON_BORROW_CACHE_H */
