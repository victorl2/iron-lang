/* check_ifaces.h: `ironc check` of the files that changed, against what the
 * others say of themselves (#3515).
 *
 * A check of a package that finds nothing keeps, for each file, the
 * interface of every declaration in it: what the `.iron-stub` of a library
 * would say of it. That is its own text with the body of each function taken
 * out and the compiler's hint lines put above (capabilities, summary, what
 * it changes and what may not be held meanwhile; analyzer/borrow_stub.h). A
 * type, an interface or a generic keeps its whole text, bodies too: those are
 * checked for each use, in a slice as in the program.
 *
 * The next check compares the files. When some changed, it analyzes a
 * smaller program, a slice: the changed files in full, and of the others
 * only the interfaces the changed files lead to by name, each file's under
 * its own name with `.iron-stub` after it. The caller of a library's function
 * is checked from the stub as it is from the source (tests/integration/
 * borrow_stub_*), so a changed file is too. Then the interfaces of the
 * changed files are made again. One that differs may matter to whoever uses
 * it: the files that name it, or name something whose interface names it, and
 * so on, are added to the slice, and it is analyzed again until nothing more
 * differs.
 *
 * An import that no file uses (W0611) is a question about every file. What is
 * kept of a file says which modules of the library it uses, so a slice knows
 * without the others, and ends in the check of the whole program only when
 * there is an import to report.
 *
 * Two answers are taken from a slice: that there is nothing to report, and
 * errors of the type checker in the changed files (reports_hold), after which
 * nothing is kept. A slice with any other diagnostic, and everything below
 * that a slice cannot answer for, ends in the check of the whole program:
 *   - the program had something to report, or its text or a flag or the
 *     compiler is not the one of the kept interfaces;
 *   - anything that starts a task or evaluates at compile time: the thread
 *     rule asks what every function does, an evaluation runs bodies;
 *   - a changed file with something in it, now or before, that applies
 *     without being named: a `drop` or `copy` block, a method of every list,
 *     something added to a library type, a library's name;
 *   - a file that is gone, which another may import;
 *   - a changed file that the initializer of a global runs, or one with an
 *     initializer that runs something of another file (E0345).
 *
 * Off with what turns check_reuse.h off, and with IRON_CHECK_IFACES=off.
 * IRON_CHECK_IFACES=verify checks the whole program after a slice and fails
 * when it has something to report, or when it gives a changed file another
 * interface (one that says more, `all unlisted`, will do). IRON_CHECK_IFACES_TRACE=1 says what was done and why. */
#ifndef IRON_CHECK_IFACES_H
#define IRON_CHECK_IFACES_H

#include "analyzer/borrow.h"
#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "util/arena.h"

#include <stdbool.h>
#include <stddef.h>

/* Before the library is put in front of the source: a check follows. */
void iron_check_ifaces_expect(void);

/* The modules that a source packed by `iron`, from `skip` on, imports, added
 * to *names (stb_ds, the names in `arena`; each once): from what is kept of
 * the files that did not change, and the text of the others. False, and
 * nothing added, when the whole text has to be read for them. */
bool iron_check_ifaces_imports(const char *source, size_t skip, Iron_Arena *arena,
                               const char ***names);

/* A check of source[0 .. len), whose library text is source[0 ..
 * library_len) and whose rest was packed by `iron`. After
 * iron_check_reuse_open. False: check the whole program (and give it to
 * iron_check_ifaces_whole). */
bool iron_check_ifaces_begin(const char *source, size_t len, size_t library_len);

/* The text to analyze next, library first, until the next call. */
const char *iron_check_ifaces_slice(size_t *len);

typedef enum {
    IRON_IFACES_CLEAN,      /* the program has nothing more to report than the slice */
    IRON_IFACES_AGAIN,      /* a slice with more files */
    IRON_IFACES_WHOLE       /* check the whole program */
} IronIfacesNext;
IronIfacesNext iron_check_ifaces_next(Iron_Program *program, const Iron_BorrowResult *borrow,
                                      const Iron_DiagList *diags);

/* After the check of the whole program: keeps its interfaces when it had
 * nothing to report. */
void iron_check_ifaces_whole(Iron_Program *program, const Iron_BorrowResult *borrow,
                             const Iron_DiagList *diags);

/* The end of the check. False when a verifying one found a slice wrong. */
bool iron_check_ifaces_end(void);
/* IRON_CHECK_IFACES=verify: check the whole program after CLEAN too. */
bool iron_check_ifaces_verifying(void);

#endif /* IRON_CHECK_IFACES_H */
