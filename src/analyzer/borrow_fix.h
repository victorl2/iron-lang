/* borrow_fix.h — fixes for borrow-check errors that are known to pass the
 * checker (#1126).
 *
 * For an error of the borrow checker, a few candidate edits are made from
 * the error's loan path (Iron_Diagnostic.steps) and the function's tree:
 * move a `free`, `reset` or `restore` after the use, keep a block's locals
 * alive by lifting them out of it, iterate a copy of a list, pass a copy of
 * an element instead of the element, and for raw memory vouch for the
 * function. Beyond those shapes, any two events of the path that sit in
 * different statements of one block give candidates that change the order
 * the statements run in: the earlier after the later, the later before the
 * earlier, an ending statement at the end of the block, or the call or
 * `await` that makes the use computed into a local before the event that
 * ends the loan; and a task the path runs through is awaited before the
 * code that races with it (or, never awaited, at the end of its block). Each candidate is applied to the file in memory and the whole
 * program is analyzed again through the caller's `recheck` (type checking
 * and the borrow pass, so every caller that reads the function's summary
 * is checked again too). A candidate is offered only when
 *
 *   - the error is gone,
 *   - no error appears that the program did not have before, and
 *   - no function that was verified becomes unverified.
 *
 * The offered fixes are ranked by cost: an edit that adds no copy first,
 * then a copy of one element, then a copy of a list (more when the copy is
 * made inside a loop), and a vouch last; of the same cost, one that keeps
 * the program's behaviour comes before one that changes the order of its
 * effects (Iron_BorrowFix.behaviour).
 *
 * Both `iron check --format=json` and the language server's quick fixes
 * use this module, so they offer the same fixes. */
#ifndef IRON_BORROW_FIX_H
#define IRON_BORROW_FIX_H

#include "analyzer/borrow.h"
#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "util/arena.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

/* One text edit, in the file the error is in. Lines and columns are
 * 1-based, columns count bytes, and the end is exclusive: an insertion has
 * end == start. `start` and `end` are the same positions as byte offsets
 * into the file's text. */
typedef struct {
    const char *file;
    uint32_t    line, col, end_line, end_col;
    size_t      start, end;
    const char *new_text;
} Iron_FixEdit;

/* What a fix does to the program's observable behaviour (manual 7.5.1,
 * 6.9.14), from the capabilities (effects.c) of the code it moves and the
 * code that code crosses:
 *   IRON_FIX_KEEPS_BEHAVIOUR  provably the same output, stops and
 *                             synchronization, in the same order, apart from
 *                             the run-time check the error is about;
 *   IRON_FIX_CHANGES_ORDER    effects may run in another order: `order` says
 *                             which;
 *   IRON_FIX_VOUCH            the function is no longer checked. */
#define IRON_FIX_KEEPS_BEHAVIOUR "keeps-behaviour"
#define IRON_FIX_CHANGES_ORDER   "changes-effect-order"
#define IRON_FIX_VOUCH           "vouch"

typedef struct {
    const char   *kind;     /* "move", "remove", "scope", "copy", "bind", "await", "vouch" */
    const char   *title;    /* what the edit does, in a few words */
    const char   *effect;   /* what it changes about the program */
    int           cost;     /* 0: no copy; higher: more copying, vouch last */
    Iron_FixEdit *edits;
    int           edit_count;
    const char   *behaviour;   /* IRON_FIX_KEEPS_BEHAVIOUR, _CHANGES_ORDER or _VOUCH */
    const char   *order;       /* for IRON_FIX_CHANGES_ORDER, the effects that change
                                  order ("`println(x)` (io) runs after awaiting `t`");
                                  NULL otherwise */
} Iron_BorrowFix;

/* Analyze the program again with `file` holding `text` instead of what it
 * holds now. Fills `diags` (errors and warnings of the whole program) and
 * `*borrow` (the borrow pass's result, NULL when it did not run), all from
 * `arena`. False when the program could not be analyzed at all. */
typedef bool (*Iron_BorrowRecheck)(void *ctx, const char *file, const char *text, size_t len,
                                   Iron_Arena *arena, Iron_DiagList *diags,
                                   Iron_BorrowResult **borrow);

/* At most this many candidates are checked for one error, the cheapest
 * first: each check analyzes the whole program again. Checking stops when
 * IRON_BORROW_FIX_MAX_OFFERED have passed. */
#define IRON_BORROW_FIX_MAX_TRIED 8
#define IRON_BORROW_FIX_MAX_OFFERED 3

/* How many candidates were tried and how many passed, over every call, and
 * how many of the fixes offered keep the program's behaviour. */
typedef struct {
    int tried;
    int verified;
    int keeps_behaviour;
} Iron_BorrowFixStats;

/* The verified fixes of `target`, a diagnostic of `all` (the diagnostics of
 * the program as it is), best first. `program` and `borrow` are the
 * program and the borrow result of that analysis; `text` is the content of
 * the file `target` is in. Returns how many fixes were written to `*out`
 * (arena-owned); 0 for a diagnostic that is not a borrow-check error. */
int iron_borrow_fixes(const Iron_Diagnostic *target, const Iron_DiagList *all,
                      Iron_Program *program, const Iron_BorrowResult *borrow,
                      const char *text, size_t len, Iron_BorrowRecheck recheck, void *ctx,
                      Iron_Arena *arena, Iron_BorrowFix **out, Iron_BorrowFixStats *stats);

/* `text` with the fix's edits applied (malloc'd, NUL-terminated; *out_len
 * receives its length). NULL when an edit lies outside the text. */
char *iron_borrow_fix_apply(const Iron_BorrowFix *fix, const char *text, size_t len,
                            size_t *out_len);

/* ── Packed sources ──────────────────────────────────────────────────────
 * `iron` checks a package as one source packed from its files, each under
 * a file marker (diagnostics.h). */

/* Where the text of `file` lies in the packed source `buf`: its offset and
 * length. False when no marker names it. */
bool iron_packed_file_range(const char *buf, size_t len, const char *file, size_t *start,
                            size_t *count);

/* `buf` with the text of `file` replaced by `text`, and the length its
 * marker states updated (malloc'd, NUL-terminated). NULL when no marker
 * names the file. */
char *iron_packed_replace_file(const char *buf, size_t len, const char *file, const char *text,
                               size_t text_len, size_t *out_len);

/* ── JSON ────────────────────────────────────────────────────────────────
 * The structured diagnostic of `iron check --format=json`, shared with
 * `--why` and the witnesses. */

void iron_json_string(FILE *out, const char *s);
/* `{"file": .., "line": .., "col": .., "end_line": .., "end_col": ..}`,
 * the end exclusive. */
void iron_json_span(FILE *out, Iron_Span span);
/* The name of the borrow-checked unit (`f`, `T.m`) whose declaration holds
 * `span`, the innermost one; NULL when there is none. */
const char *iron_borrow_unit_at(const Iron_BorrowResult *borrow, Iron_Span span);
/* One fix as JSON. */
void iron_borrow_fix_json(FILE *out, const Iron_BorrowFix *fix);
/* One diagnostic as JSON: severity, code, rule, function, message, span,
 * label, related, note, help, path, and `fixes` (pass fix_count -1 to
 * leave the key out). */
void iron_diag_json(FILE *out, const Iron_Diagnostic *d, const Iron_BorrowResult *borrow,
                    const Iron_BorrowFix *fixes, int fix_count);
/* The same without the closing brace, for a caller that adds fields. */
void iron_diag_json_open(FILE *out, const Iron_Diagnostic *d, const Iron_BorrowResult *borrow,
                         const Iron_BorrowFix *fixes, int fix_count);

#endif /* IRON_BORROW_FIX_H */
