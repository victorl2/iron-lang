#ifndef ILSP_CODEACTION_QUICKFIX_H
#define ILSP_CODEACTION_QUICKFIX_H

/* Quick fixes: the fixes the compiler knows for a diagnostic, as code
 * actions. They come from iron_diag_fixes (analyzer/diag_fix.h), the
 * function `--format=json` prints them from, so the editor and the command
 * line offer the same edits. This file only turns them into LSP ranges.
 *
 * The first codeAction answer carries no edit; codeAction/resolve computes
 * it from data_file_version, data_code, data_diagnostic_idx and
 * data_variant_idx, which codeaction.c stamps on each action: resolve.c
 * makes the actions of that diagnostic again and picks the variant. */

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#include "analyzer/diag_fix.h"
#include "lsp/facade/span.h"

struct IronLsp_Document;

#ifdef __cplusplus
extern "C" {
#endif

/* At most this many actions for one diagnostic. */
#define ILSP_QUICKFIX_MAX_VARIANTS IRON_DIAG_FIX_MAX

/* One edit of an action with several; an empty new_text deletes the range. */
typedef struct IronLsp_TextEdit {
    uint32_t    start_line;
    uint32_t    start_char;
    uint32_t    end_line;
    uint32_t    end_char;
    const char *new_text;  /* arena-owned; "" means deletion. */
} IronLsp_TextEdit;

/* Server-side CodeAction value. handlers_edit.c serializes this to LSP
 * wire format; consumers outside the code-action subtree should not need
 * to look inside.
 *
 * Shape rules (Phase 12 D-14 / D-15 / D-27):
 *   Exactly one of the following branches is populated per action; the
 *   wire serializer picks the matching JSON envelope. All branches are
 *   mutually exclusive — when a handler populates command_id it leaves
 *   edit_text_edits[] and the legacy edit_* fields zero/NULL, etc.
 *
 *     A. command-style (D-14): command_id != NULL → wire emits
 *        `command: { title, command, arguments[] }`; no `edit` field.
 *     B. multi-edit (D-27): edit_text_edits_n > 0 → wire emits an
 *        N-entry edits[] array inside documentChanges/changes.
 *     C. legacy single-edit: edit_new_text != NULL → wire emits a
 *        single TextEdit inside documentChanges/changes (preserved
 *        verbatim for the 5 existing handlers + organizeImports).
 *     D. refusal: all three branches empty (handler set *out_n = 0
 *        before returning, so the caller already dropped this slot;
 *        an all-empty action that survives is treated as no-edit). */
typedef struct IronLsp_CodeAction {
    const char             *title;              /* arena-owned, non-NULL on success */
    const char             *kind;               /* always "quickfix" for P1 codes */
    const Iron_Diagnostic  *originating_diag;   /* for CodeAction.diagnostics */
    bool                    is_preferred;

    /* Legacy single-file single-edit shape (Phase 4 D-06). All four
     * endpoints are LSP-encoding-aware (0-indexed line, 0-indexed
     * character in the negotiated encoding). The handler calls
     * ilsp_span_to_lsp_range to fill them. */
    uint32_t                edit_start_line;
    uint32_t                edit_start_char;
    uint32_t                edit_end_line;
    uint32_t                edit_end_char;
    const char             *edit_new_text;      /* arena-owned; NULL => not legacy single-edit */

    /* Opaque data round-trip (set by codeaction.c before serialization). */
    int                     data_file_version;
    int                     data_code;
    int                     data_diagnostic_idx;

    /* Phase 12 Plan 12-01 (D-27) — multi-edit fast path.
     * When edit_text_edits_n > 0 the wire serializer emits an N-entry
     * edits[] array; the legacy edit_start_line/.../edit_new_text
     * fields stay zero for these actions. Mutually exclusive with
     * command_id and the legacy single-edit fields. */
    const IronLsp_TextEdit *edit_text_edits;
    size_t                  edit_text_edits_n;

    /* Phase 12 Plan 12-01 (D-14) — command-style action (QF-01 in Plan
     * 12-03). When command_id != NULL the wire serializer emits a
     * `command: {title, command, arguments[]}` envelope and OMITS the
     * `edit` field. Mutually exclusive with edit_text_edits[] and the
     * legacy edit_* fields. */
    const char             *command_title;      /* arena-owned, may be NULL (falls back to title) */
    const char             *command_id;         /* arena-owned command id for command-style actions */
    const char *const      *command_args;       /* arena-owned arg strings */
    size_t                  command_args_n;

    /* Phase 12 Plan 12-01 (D-31) — variant disambiguation for multi-action
     * handlers (QF-04/QF-05). Default 0 for single-action handlers and
     * legacy clients without the data.variant_idx wire key. */
    int                     data_variant_idx;
} IronLsp_CodeAction;

/* One analysis of the document: what ilsp_facade_compile_for_nav returned
 * and filled in. */
typedef struct {
    Iron_Program            *program;
    const Iron_DiagList     *diags;
    const Iron_BorrowResult *borrow;
} IronLsp_QuickfixAnalysis;

/* The quick fixes of `diag`, best first: how many were written to
 * out_arr[0..out_cap), with their edits in `enc` columns and every string
 * in `arena`. `an` is the analysis the diagnostic is from; NULL analyzes
 * the document here. An action of one edit has it in the edit_* fields, one
 * of several in edit_text_edits. */
size_t ilsp_quickfix_actions(const Iron_Diagnostic *diag, struct IronLsp_Document *doc,
                             const IronLsp_QuickfixAnalysis *an, IronLsp_PositionEncoding enc,
                             Iron_Arena *arena, IronLsp_CodeAction *out_arr, size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif /* ILSP_CODEACTION_QUICKFIX_H */
