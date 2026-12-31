#ifndef IRON_ML_PRUNE_H
#define IRON_ML_PRUNE_H

/* ml_prune.h -- the generated ml operators a program can reach (#1250).
 *
 * `import ml` brings in stdlib/ml_ops.iron, 31,000 generated lines: an
 * options object per operator overload and its methods in `patch object
 * Tensor`, `Ml`, `MlNative` and `MlSupport`. Checking them all made the
 * analysis of any ml program about 25 times that of a program without it.
 *
 * A program can only reach an operator by its name. iron_ml_ops_prune
 * keeps each generated declaration whose name is an identifier somewhere
 * in the roots (the program's sources and the stdlib files above them),
 * and what the kept declarations name in turn, and blanks the rest. A
 * method name counts for every type with a method of that name. Removed
 * text keeps its line breaks, so every line, span and site stays where
 * it was. The names removed are kept (iron_ml_pruned) so that a
 * misspelled operator gets the same "did you mean" help as with the whole
 * file.
 *
 * `ironc check` (stdlib_prepend.c), `ironc build` (cli/build.c) and the
 * language server call it. A name the document writes is never removed,
 * so hover and go to definition find what they did; completion offers
 * the removed operators too, from iron_ml_pruned and
 * iron_ml_pruned_signature (#1284). IRON_ML_NO_PRUNE=1 keeps the whole file
 * everywhere: the equivalence test (tests/integration/ml/prune_parity.sh)
 * compares against it, and the stdlib borrow gate checks every function.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A generated declaration that was removed: a method or static function
 * of `owner`, or a top-level object when owner is NULL. `file` is the
 * path the declarations of the file carry as their span filename, `line`
 * the line of the declaration's first token. */
typedef struct {
    const char *owner;
    const char *name;
    const char *file;
    uint32_t    line;
} Iron_PrunedDecl;

/* Is pruning on (IRON_ML_NO_PRUNE unset or 0)? */
bool iron_ml_prune_enabled(void);

/* ops[0..len) pruned against the identifier tokens of roots[0..nroots)
 * (root_lens[i] bytes each). ops_path is the file's marker path. Returns a
 * malloc'd, NUL-terminated text of the same number of lines (*out_len
 * bytes), and records what it removed on this thread. NULL on
 * allocation failure. */
char *iron_ml_ops_prune(const char *ops, size_t len, const char *ops_path,
                        const char *const *roots, const size_t *root_lens, int nroots,
                        size_t *out_len);

/* The ml files pruned with ml_ops.iron, relative to the stdlib's parent
 * directory, in the order they stand in the prelude (first = earliest;
 * ml.iron follows them): the generated operators and the hand-written
 * frontend (#1100). They are pruned together, so a declaration of one that
 * a kept declaration of another names is kept. */
#define IRON_ML_PRUNED_FILE_COUNT 7
extern const char *const IRON_ML_PRUNED_FILES[IRON_ML_PRUNED_FILE_COUNT];

/* As iron_ml_ops_prune for nfiles files at once: outs[f] (out_lens[f]
 * bytes) is texts[f] pruned. A file without the declaration shape is kept
 * whole. Records the files, in the order given, for
 * iron_ml_pruned_file_rank. false on allocation failure. */
bool iron_ml_prune_files(const char *const *texts, const size_t *lens,
                         const char *const *paths, int nfiles,
                         const char *const *roots, const size_t *root_lens, int nroots,
                         char **outs, size_t *out_lens);

/* The position of a pruned file (its marker path) among the files pruned
 * on this thread, or -1 for any other file. */
int iron_ml_pruned_file_rank(const char *path);

/* Forget the declarations recorded on this thread (start of a prelude). */
void iron_ml_pruned_reset(void);

/* The declarations removed on this thread, in file order. */
const Iron_PrunedDecl *iron_ml_pruned(int *count);

/* The line declaring `d` as written ("static func abs_out(self_arg: Tensor,
 * out: Tensor) -> Result[Tensor, MlError]"), without its indentation and opening
 * brace, into buf. The file is read once per process. False when it cannot
 * be read. */
bool iron_ml_pruned_signature(const Iron_PrunedDecl *d, char *buf, size_t n);

#endif /* IRON_ML_PRUNE_H */
