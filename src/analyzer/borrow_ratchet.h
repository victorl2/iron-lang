/* borrow_ratchet.h — verified code that only grows (#1128, manual 6.9.18).
 *
 * Three settings of a package's `[borrow]` table in iron.toml, which `iron`
 * hands to ironc:
 *
 * - `vouch_reasons = true`: every `//iron:noborrow` of the package's own
 *   code says why, `//iron:noborrow: <reason>`; `"issue"` asks the reason
 *   to name an issue (`#123` or a link). A vouch without one is E0393,
 *   whichever command runs.
 * - `min_verified = N` and `min_fully_verified = N`, the ratchet: under
 *   `iron check` fewer verified (or fully verified) functions in the
 *   package's own code than that is E0392, more is a note offering
 *   `iron check --update-ratchet`, which raises the numbers in iron.toml
 *   (it never lowers them). Under the ratchet a vouch the checker finds
 *   nothing to cover in is E0394.
 *
 * Whatever the settings, each vouched function's reason and whether its
 * vouch is needed are recorded on its Iron_BorrowFunc for
 * `--report-borrow`; with changed lines loaded (borrow_config.h) a vouch
 * written on one of them is new, and `iron check` says so in a note.
 * Per thread, like borrow_config.h. */
#ifndef IRON_BORROW_RATCHET_H
#define IRON_BORROW_RATCHET_H

#include "analyzer/borrow.h"
#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "util/arena.h"

#include <stdbool.h>

typedef enum {
    IRON_VOUCH_REASON_OPTIONAL = 0,
    IRON_VOUCH_REASON_REQUIRED,
    IRON_VOUCH_REASON_ISSUE        /* the reason names an issue */
} Iron_VouchReasons;

void iron_borrow_ratchet_config_reset(void);
void iron_borrow_ratchet_config_set_reasons(Iron_VouchReasons reasons);
/* "required" or "issue". */
bool iron_borrow_ratchet_config_set_reasons_arg(const char *arg);
/* The package's iron.toml, where the ratchet's numbers are read (and, when
 * updating, written). Set by `iron check` only. */
bool iron_borrow_ratchet_config_set_file(const char *path);
void iron_borrow_ratchet_config_set_update(bool update);
bool iron_borrow_ratchet_config_file_set(void);
/* `iron check` with changed lines loaded: report new vouches. */
void iron_borrow_ratchet_config_set_report_new(bool report);

/* Does the check below compare or write the ratchet's numbers, which count
 * what the reach pass finds? */
bool iron_borrow_ratchet_counts(void);

/* After the rules and the reach pass. `clean`: the program had no error
 * before the borrow pass, so its counts mean something. */
void iron_borrow_ratchet_check(const Iron_Program *program, Iron_BorrowResult *result,
                               Iron_Arena *arena, Iron_DiagList *diags, bool clean);

#endif /* IRON_BORROW_RATCHET_H */
