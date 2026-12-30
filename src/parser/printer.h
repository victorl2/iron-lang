#ifndef IRON_PRINTER_H
#define IRON_PRINTER_H

#include "parser/ast.h"
#include "util/arena.h"
#include "fmt/options.h"
#include <stdio.h>

/* ── AST pretty-printer ──────────────────────────────────────────────────── */

/* Phase 5 Plan 05-01 (D-01, FMT-01): iron_print_ast gains
 * `const IronFmtOptions *opts`. opts == NULL is interpreted as
 * iron_fmt_options_default() (indent_width=2, use_tabs=false), which
 * is byte-identical to the pre-Phase-5 behavior (hardcoded "  " indent). */

/* Pretty-print the AST rooted at `root` and return an arena-allocated string
 * of readable Iron source code.
 * The returned pointer is valid for the lifetime of `arena`.
 * Never returns NULL — returns an empty string on empty input. */
char *iron_print_ast(Iron_Node *root, const IronFmtOptions *opts, Iron_Arena *arena);

/* Pretty-print the AST rooted at `root` to the given file handle.
 * Useful for debugging; use stdout or stderr as `out`. */
void iron_print_ast_to_file(Iron_Node *root, const IronFmtOptions *opts, FILE *out);

/* Phase 94 LIB-02: emit a synthetic .iron-stub source containing every top-level
 * pub decl from `prog` with empty bodies. Skips is_patch decls. Methods are
 * regrouped under their owning ObjectDecl by method->type_name. Entries are
 * sorted alphabetically by name for diff-stable output. The first line is a
 * generated header comment naming the source package and version. After the
 * public declarations come, without `pub`, the private objects, enums and
 * interfaces that what was printed names, transitively (#1430).
 *
 * Returns the number of pub decls emitted (excluding the header and the
 * private types). Caller can
 * use a return of 0 to drive the empty-pub-surface warning. */
int iron_print_pub_stubs(Iron_Program *prog, FILE *out,
                         const char *pkg_name, const char *pkg_version);

/* What the borrow checker found for the library's functions, for the stub
 * to carry (analyzer/borrow_stub.h supplies one). `emit` writes the hint
 * lines of one function, method or object, each starting with `indent`
 * and ending in a newline; it writes nothing for a declaration it knows nothing of. */
typedef struct Iron_StubBorrow {
    int   version;   /* written as `-- iron-stub-borrow: <version>` */
    void *ctx;
    void (*emit)(void *ctx, const Iron_Node *decl, const char *indent, FILE *out);
    /* Before the first declaration: what the hints need declared in the
     * stub, written where the private types it names are still looked for.
     * May be NULL. */
    void (*begin)(void *ctx, FILE *out, const char *pkg_name);
    /* Once every declaration is chosen: lines that may name any type of the
     * library. A private type that only they name is declared under a name of
     * the stub's own (IRON_STUB_OWN), which no program's type can clash with.
     * May be NULL. */
    void (*late)(void *ctx, FILE *out, const char *pkg_name);
    /* After the last declaration: what the hints need declared at the end
     * of the stub, and the end of the writer. May be NULL. */
    void (*finish)(void *ctx, FILE *out, const char *pkg_name);
} Iron_StubBorrow;

/* One global (Iron_ValDecl or Iron_VarDecl) as a stub declares it: its type,
 * and its value when that is a whole number. False, and nothing is written,
 * when its type is not known. */
bool iron_print_stub_global(FILE *out, Iron_Node *global, bool is_pub);

/* The same, with the stamp and summary of every function above its
 * signature and the format version on the second line. NULL `borrow` is
 * iron_print_pub_stubs. */
int iron_print_pub_stubs_borrow(Iron_Program *prog, FILE *out,
                                const char *pkg_name, const char *pkg_version,
                                const Iron_StubBorrow *borrow);

/* Prepare the text before lowering so the archive knows which private
 * bindings to export for the generic bodies in it. Zero-initialize the
 * result and arrfree its private_globals after lowering. */
typedef struct {
    const char  *text;
    size_t       len;
    int          public_count;
    const char **private_globals;
} Iron_LibraryStub;

bool iron_prepare_library_stub(Iron_Program *prog, Iron_Arena *arena, Iron_LibraryStub *stub,
                               const char *package, const char *version, const Iron_StubBorrow *borrow);

#endif /* IRON_PRINTER_H */
