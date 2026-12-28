/* diag_fix.h: the fixes the compiler knows for a diagnostic (#3249).
 *
 * One function gives them to everything that shows one: the quick fixes of
 * the language server and the `fix` field of `--format=json`. A
 * borrow-check error gets the verified fixes of borrow_fix.h; the other
 * codes get one or two text edits each, made from the diagnostic, the text
 * of its file and the program's tree. */
#ifndef IRON_DIAG_FIX_H
#define IRON_DIAG_FIX_H

#include "analyzer/borrow_fix.h"

/* At most this many fixes for one diagnostic. */
#define IRON_DIAG_FIX_MAX 4

/* What a fix is made from: one analysis, and the text of the file the
 * diagnostic is in. */
typedef struct {
    const char              *text;
    size_t                   len;
    Iron_Program            *program;   /* NULL: only the fixes that need no tree */
    const Iron_DiagList     *diags;
    const Iron_BorrowResult *borrow;
    Iron_BorrowRecheck       recheck;   /* NULL: no fix for borrow-check errors */
    void                    *ctx;
} Iron_FixSource;

/* Whether any fix is known for diagnostics with this code. */
bool iron_diag_fix_known(int code);

/* The fixes of `d`, best first: how many were written to `*out`, all of it
 * in `arena`. 0 when none is known, or none is safe to offer here. `stats`
 * (may be NULL) counts the borrow checker's candidates. */
int iron_diag_fixes(const Iron_Diagnostic *d, const Iron_FixSource *src, Iron_Arena *arena,
                    Iron_DiagFix **out, Iron_BorrowFixStats *stats);

#endif /* IRON_DIAG_FIX_H */
