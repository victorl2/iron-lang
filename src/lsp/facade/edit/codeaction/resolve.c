/* Phase 4 Plan 04-04 Task 02 (EDIT-08) — codeAction/resolve lazy edit
 * compute (D-07).
 *
 * Contract:
 *   - If data.file_version != doc->version: stale. Zero-fill out.
 *   - Else re-analyze via ilsp_facade_compile_for_nav to get the fresh
 *     Iron_DiagList; verify that diagnostics[data.diagnostic_idx]
 *     exists AND its code matches data.code. If not: stale. Zero-fill.
 *   - Else make the actions of that diagnostic again
 *     (ilsp_quickfix_actions) and return the variant the data names.
 *
 * NEVER RPC-errors — every failure path writes out->edit_new_text=NULL
 * and returns; handlers_edit.c emits `edit: null` on the wire so the
 * client drops it gracefully.
 *
 * Threat mitigation (T-4-3 untrusted data payload):
 *   - data.code is validated (iron_diag_fix_known); unknown code => NULL
 *     edit.
 *   - data.diagnostic_idx is bounds-checked against the CURRENT diag
 *     list (not the client's cached one).
 *   - data.file_version drives the staleness check; missing/mismatched
 *     versions => NULL edit.
 */

#include "lsp/facade/edit/codeaction/codeaction.h"
#include "lsp/facade/edit/codeaction/quickfix.h"
#include "lsp/facade/edit/codeaction/organize_imports.h"
#include "lsp/facade/edit/codeaction/rewrite_try.h"
#include "lsp/facade/compile.h"
#include "lsp/facade/span.h"
#include "lsp/store/document.h"
#include "lsp/server/server.h"
#include "lsp/server/notifications.h"
#include "util/arena.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

void ilsp_facade_code_action_resolve(struct IronLsp_Server   *server,
                                        struct IronLsp_Document *doc,
                                        int                      data_file_version,
                                        int                      data_code,
                                        int                      data_diagnostic_idx,
                                        int                      data_variant_idx,
                                        _Atomic bool            *cancel,
                                        Iron_Arena              *arena,
                                        IronLsp_CodeAction      *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!server || !doc || !arena) return;

    /* Stale-version check FIRST (cheap; avoids re-analyze). */
    if (doc->version != data_file_version) return;

    if (cancel && atomic_load(cancel)) return;

    /* Phase 4 Plan 04-05 (D-08): organize-imports dispatch takes the
     * ILSP_ORGANIZE_IMPORTS_SENTINEL code. Routed to the facade which
     * re-runs the classify/sort/dedup/unused-gate algorithm against
     * the fresh AST and produces the authoritative edit. */
    if (data_code == ILSP_ORGANIZE_IMPORTS_SENTINEL) {
        Iron_Arena    walk_arena = iron_arena_create(64 * 1024);
        Iron_DiagList walk_diags = iron_diaglist_create();
        IronLsp_CompileRequest req = { .version = doc->version,
                                         .cancel_flag = cancel };
        Iron_Program *program = ilsp_facade_compile_for_nav(
            doc, &req, &walk_arena, &walk_diags);

        if (cancel && atomic_load(cancel)) {
            iron_diaglist_free(&walk_diags);
            iron_arena_free(&walk_arena);
            return;
        }

        IronLsp_OrganizeImportsResult r = {0};
        ilsp_organize_imports(program, doc, &walk_diags,
                                server->workspace_index, cancel, arena, &r);

        if (r.new_text) {
            out->title               = "Organize Imports";
            out->kind                = "source.organizeImports";
            out->originating_diag    = NULL;
            out->is_preferred        = false;
            out->edit_start_line     = r.range_start_line;
            out->edit_start_char     = r.range_start_char;
            out->edit_end_line       = r.range_end_line;
            out->edit_end_char       = r.range_end_char;
            out->edit_new_text       = r.new_text;
            out->data_file_version   = doc->version;
            out->data_code           = ILSP_ORGANIZE_IMPORTS_SENTINEL;
            out->data_diagnostic_idx = 0;
        }

        if (r.cold_workspace_warning) {
            ilsp_send_window_showmessage(server, doc->uri,
                ILSP_MESSAGE_TYPE_INFO,
                "organizeImports: full unused-removal pending "
                "workspace analysis. Invoke Find References first, "
                "or re-run organizeImports later.");
        }

        iron_diaglist_free(&walk_diags);
        iron_arena_free(&walk_arena);
        return;
    }

    /* "Rewrite with 'try'" (#2037): the data names the match by the line
     * and column it starts at. The match is looked for again in the fresh
     * analysis and must still pass every condition; otherwise no edit. */
    if (data_code == ILSP_REWRITE_TRY_SENTINEL) {
        if (data_diagnostic_idx < 1 || data_variant_idx < 1) return;
        Iron_Arena    walk_arena = iron_arena_create(64 * 1024);
        Iron_DiagList walk_diags = iron_diaglist_create();
        IronLsp_CompileRequest req = { .version = doc->version,
                                         .cancel_flag = cancel };
        Iron_Program *program = ilsp_facade_compile_for_nav(
            doc, &req, &walk_arena, &walk_diags);
        if (program && !(cancel && atomic_load(cancel))) {
            IronLsp_TryRewrite found[ILSP_QUICKFIX_MAX_VARIANTS];
            size_t found_n = ilsp_try_rewrites(program, doc, &walk_diags,
                                               (uint32_t)data_diagnostic_idx,
                                               (uint32_t)data_diagnostic_idx,
                                               arena, found, ILSP_QUICKFIX_MAX_VARIANTS);
            for (size_t t = 0; t < found_n; t++) {
                if (found[t].span.line != (uint32_t)data_diagnostic_idx ||
                    found[t].span.col != (uint32_t)data_variant_idx)
                    continue;
                Iron_Span sp = found[t].span;
                sp.filename = NULL;
                IronLsp_Range r = ilsp_span_to_lsp_range(sp, doc, server->position_encoding);
                out->title               = ILSP_REWRITE_TRY_TITLE;
                out->kind                = ILSP_REWRITE_TRY_KIND;
                out->edit_start_line     = r.start.line;
                out->edit_start_char     = r.start.character;
                out->edit_end_line       = r.end.line;
                out->edit_end_char       = r.end.character;
                out->edit_new_text       = found[t].new_text;
                out->data_file_version   = data_file_version;
                out->data_code           = ILSP_REWRITE_TRY_SENTINEL;
                out->data_diagnostic_idx = data_diagnostic_idx;
                out->data_variant_idx    = data_variant_idx;
                break;
            }
        }
        iron_diaglist_free(&walk_diags);
        iron_arena_free(&walk_arena);
        return;
    }

    /* No fix is known for the code. */
    if (!iron_diag_fix_known(data_code)) return;

    /* Bounds check. */
    if (data_diagnostic_idx < 0) return;

    /* Re-analyze to get the fresh diag list (the CURRENT list is the
     * authoritative source per T-4-3 mitigation). */
    Iron_Arena    walk_arena = iron_arena_create(64 * 1024);
    Iron_DiagList walk_diags = iron_diaglist_create();
    Iron_BorrowResult *walk_borrow = NULL;
    IronLsp_CompileRequest req = { .version = doc->version,
                                     .cancel_flag = cancel,
                                     .borrow_out = &walk_borrow };
    Iron_Program *program = ilsp_facade_compile_for_nav(doc, &req,
                                                           &walk_arena, &walk_diags);

    if (cancel && atomic_load(cancel)) goto done;

    /* Validate idx + code. */
    if (data_diagnostic_idx >= walk_diags.count) goto done;
    const Iron_Diagnostic *d = &walk_diags.items[data_diagnostic_idx];
    if (d->code != data_code) goto done;

    /* The variant the client picked; none when there are fewer now. */
    IronLsp_CodeAction variants[ILSP_QUICKFIX_MAX_VARIANTS];
    IronLsp_QuickfixAnalysis an = { program, &walk_diags, walk_borrow };
    size_t variant_n = ilsp_quickfix_actions(d, doc, &an, server->position_encoding, arena,
                                             variants, ILSP_QUICKFIX_MAX_VARIANTS);
    if (data_variant_idx < 0 || (size_t)data_variant_idx >= variant_n) goto done;
    *out = variants[data_variant_idx];
    /* Re-stamp data_* on the returned slot for symmetry with the
     * initial codeAction response (codeaction.c does the same on
     * each emit). */
    out->data_file_version   = data_file_version;
    out->data_code           = data_code;
    out->data_diagnostic_idx = data_diagnostic_idx;
    out->data_variant_idx    = data_variant_idx;

done:
    iron_diaglist_free(&walk_diags);
    iron_arena_free(&walk_arena);
}
