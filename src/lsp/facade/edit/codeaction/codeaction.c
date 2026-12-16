/* Phase 4 Plan 04-04 Task 02 (EDIT-07) — textDocument/codeAction
 * orchestrator (D-06, D-07).
 *
 * Flow:
 *   1. Re-analyze doc via ilsp_facade_compile_for_nav — server-side
 *      diagnostic list is the authoritative source (T-4-3 mitigation;
 *      client-supplied params.context.diagnostics is used only to
 *      select which codes to consider, never to compute edits).
 *   2. For each diag in the current list whose span intersects `range`:
 *        - Look up the quickfix handler via ilsp_quickfix_lookup.
 *        - Filter by context.only (accept "quickfix" kinds).
 *        - Invoke the handler to produce an IronLsp_CodeAction.
 *        - Stamp data = {file_version, code, diagnostic_idx}.
 *   3. Return the array; handlers_edit.c serializes each entry with
 *      NO edit field (lazy fill via codeAction/resolve).
 *
 * Cancel polling: once at entry, once after analyze, and between
 * diagnostic iterations (D-17 per-iteration boundary).
 */

#include "lsp/facade/edit/codeaction/codeaction.h"
#include "lsp/facade/edit/codeaction/registry.h"
#include "lsp/facade/edit/codeaction/organize_imports.h"
#include "lsp/facade/edit/codeaction/rewrite_try.h"
#include "lsp/facade/compile.h"
#include "lsp/store/document.h"
#include "lsp/server/server.h"
#include "lsp/server/notifications.h"
#include "util/arena.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* Test whether kind "quickfix" is accepted by the only-filter. Per LSP
 * 3.17, a filter entry matches if it is equal to the kind or is a
 * prefix delimited by '.'. So "quickfix" matches "quickfix",
 * "quickfix.name", etc. Empty/NULL only => accept. */
static bool only_allows_quickfix(const IronLsp_CodeActionOnly *only) {
    if (!only || !only->kinds || only->kind_n == 0) return true;
    for (size_t i = 0; i < only->kind_n; i++) {
        const char *k = only->kinds[i];
        if (!k) continue;
        if (strcmp(k, "quickfix") == 0) return true;
        /* Accept "quickfix.<anything>" as prefix of our kind? We emit
         * plain "quickfix"; prefix match by LSP spec means the filter
         * "quickfix.*" would require our kind to start with "quickfix."
         * — it doesn't (we emit bare "quickfix"). But if filter is
         * strictly "quickfix" it matches; any broader filter string
         * like "source.organizeImports" does NOT match "quickfix". */
    }
    return false;
}

/* Phase 4 Plan 04-05 (D-08) -- organizeImports is EXPLICIT-trigger only.
 * The action surfaces ONLY when `only` explicitly contains
 * "source.organizeImports" (or a prefix match per LSP 3.17). An absent
 * or unrelated filter returns false so plain codeAction requests at a
 * random cursor position don't leak the source-action into the quickfix
 * dropdown. This matches VSCode's Source Actions right-click path and
 * the editor.codeActionsOnSave:{"source.organizeImports":true} hook. */
static bool only_explicitly_requests_organize_imports(
        const IronLsp_CodeActionOnly *only) {
    if (!only || !only->kinds || only->kind_n == 0) return false;
    for (size_t i = 0; i < only->kind_n; i++) {
        const char *k = only->kinds[i];
        if (!k) continue;
        if (strcmp(k, "source.organizeImports") == 0) return true;
        /* Broader filters like "source" also match organizeImports per
         * LSP CodeActionKind prefix semantics. Our emitted kind is the
         * full "source.organizeImports" string; the filter matches when
         * the filter is a prefix delimited by '.'. */
        if (strcmp(k, "source") == 0) return true;
    }
    return false;
}

/* Is Iron_Span within `range`? Conservative: accept if the span's
 * start line is within the range's line bounds, OR if the range spans
 * >= 1 line. We use whole-line granularity because LSP code-action
 * requests typically carry the selection span which may be a zero-
 * width cursor — a strict per-column intersection test would miss
 * diagnostics that sit at the cursor's line. */
static bool span_intersects(Iron_Span span, IronLsp_Range range) {
    if (span.line == 0) return false;  /* unset span */
    uint32_t sline = span.line - 1;
    uint32_t eline = (span.end_line == 0) ? sline : span.end_line - 1;
    /* Intersection of [sline..eline] with [range.start.line..range.end.line]. */
    if (eline < range.start.line) return false;
    if (sline > range.end.line)   return false;
    return true;
}

void ilsp_facade_code_action(struct IronLsp_Server         *server,
                                struct IronLsp_Document       *doc,
                                IronLsp_Range                  range,
                                const IronLsp_CodeActionOnly  *only,
                                _Atomic bool                  *cancel,
                                Iron_Arena                    *arena,
                                IronLsp_CodeAction           **out_actions,
                                size_t                        *out_n) {
    if (out_actions) *out_actions = NULL;
    if (out_n)       *out_n       = 0;
    if (!server || !doc || !arena || !out_actions || !out_n) return;

    bool emit_quickfixes     = only_allows_quickfix(only);
    bool emit_organize       = only_explicitly_requests_organize_imports(only);
    /* "Rewrite with 'try'" (#2037) has no diagnostic: it is offered on a
     * match the range touches, as a refactoring, and as a quick fix to a
     * client that asks for quick fixes only. */
    const char *try_kind     = ilsp_try_rewrite_kind(only ? only->kinds : NULL,
                                                     only ? only->kind_n : 0);

    /* Nothing to compute when every path is filtered out. */
    if (!emit_quickfixes && !emit_organize && !try_kind) return;

    if (cancel && atomic_load(cancel)) return;

    Iron_Arena    walk_arena = iron_arena_create(64 * 1024);
    Iron_DiagList walk_diags = iron_diaglist_create();
    IronLsp_CompileRequest req = { .version = doc->version,
                                     .cancel_flag = cancel };
    Iron_Program *program = ilsp_facade_compile_for_nav(doc, &req,
                                                           &walk_arena, &walk_diags);

    /* Declared before any goto done so the cleanup block below always
     * sees initialized values, including on the early-cancel path. */
    IronLsp_CodeAction *arr = NULL;
    size_t n = 0;

    if (cancel && atomic_load(cancel)) goto done;

    /* Upper bound (Phase 12 D-13): ILSP_QUICKFIX_MAX_VARIANTS variants
     * per diagnostic + one organize slot. The orchestrator stamps
     * data_variant_idx on each emission so resolve.c can dispatch to
     * the correct slot of the handler's multi-action output. */
    size_t cap = (size_t)(walk_diags.count > 0 ? walk_diags.count : 0)
                 * ILSP_QUICKFIX_MAX_VARIANTS + 1 + ILSP_QUICKFIX_MAX_VARIANTS;
    arr = (IronLsp_CodeAction *)iron_arena_alloc(
        arena, cap * sizeof(IronLsp_CodeAction),
        _Alignof(IronLsp_CodeAction));
    if (!arr) goto done;

    /* Quickfix path: iterate diagnostics in [range], dispatch to the
     * registered quickfix handler, stamp data for lazy-resolve.
     * Phase 12 D-13: handlers emit up to ILSP_QUICKFIX_MAX_VARIANTS
     * actions per diagnostic; refusal is *out_n == 0 (Pitfall 2). */
    if (emit_quickfixes && walk_diags.count > 0) {
        for (int i = 0; i < walk_diags.count; i++) {
            if (cancel && atomic_load(cancel)) break;
            const Iron_Diagnostic *d = &walk_diags.items[i];
            if (!span_intersects(d->span, range)) continue;
            IronLsp_QuickfixFn handler = ilsp_quickfix_lookup(d->code);
            if (!handler) continue;

            IronLsp_CodeAction variants[ILSP_QUICKFIX_MAX_VARIANTS];
            size_t variant_n = 0;
            handler(d, doc, server->workspace_index, arena,
                    variants, ILSP_QUICKFIX_MAX_VARIANTS, &variant_n);
            /* Refusal: handler emitted no actions (Phase 12 D-13). */
            if (variant_n == 0) continue;
            if (variant_n > ILSP_QUICKFIX_MAX_VARIANTS)
                variant_n = ILSP_QUICKFIX_MAX_VARIANTS;

            for (size_t v = 0; v < variant_n; v++) {
                variants[v].data_file_version   = doc->version;
                variants[v].data_code           = d->code;
                variants[v].data_diagnostic_idx = i;
                variants[v].data_variant_idx    = (int)v;
                if (n < cap) arr[n++] = variants[v];
            }
        }
    }

    /* Rewrite-with-try path: one lightweight action per hand-written
     * propagation the range touches. The edit is computed again by
     * codeAction/resolve, which finds the match by where it starts. */
    if (try_kind && !(cancel && atomic_load(cancel)) && program) {
        IronLsp_TryRewrite found[ILSP_QUICKFIX_MAX_VARIANTS];
        size_t found_n = ilsp_try_rewrites(program, doc, &walk_diags,
                                           range.start.line + 1, range.end.line + 1,
                                           arena, found, ILSP_QUICKFIX_MAX_VARIANTS);
        for (size_t t = 0; t < found_n && n < cap; t++) {
            IronLsp_CodeAction act;
            memset(&act, 0, sizeof(act));
            act.title               = ILSP_REWRITE_TRY_TITLE;
            act.kind                = try_kind;
            /* Non-NULL so the action is not taken for a refusal; the
             * edit itself goes out on resolve only. */
            act.edit_new_text       = "";
            act.data_file_version   = doc->version;
            act.data_code           = ILSP_REWRITE_TRY_SENTINEL;
            act.data_diagnostic_idx = (int)found[t].span.line;
            act.data_variant_idx    = (int)found[t].span.col;
            arr[n++] = act;
        }
    }

    /* Organize-imports path: emit a single lightweight CodeAction
     * (no edit field -- the edit is computed lazily via
     * codeAction/resolve, per D-07). Pre-flight a facade call so we
     * don't surface the action on documents with zero imports; this
     * keeps the action list uncluttered on code that has nothing to
     * organize. */
    if (emit_organize && !(cancel && atomic_load(cancel)) && program) {
        IronLsp_OrganizeImportsResult pre = {0};
        Iron_Arena pre_arena = iron_arena_create(8 * 1024);
        ilsp_organize_imports(program, doc, &walk_diags,
                                server->workspace_index,
                                cancel, &pre_arena, &pre);
        bool has_imports = (pre.new_text != NULL);
        bool cold_flagged = pre.cold_workspace_warning;
        iron_arena_free(&pre_arena);

        if (has_imports) {
            IronLsp_CodeAction org;
            memset(&org, 0, sizeof(org));
            org.title               = "Organize Imports";
            org.kind                = "source.organizeImports";
            org.originating_diag    = NULL;
            org.is_preferred        = false;
            /* Placeholder edit_new_text: non-NULL so downstream
             * filtering doesn't drop the action. handlers_edit.c's
             * serializer only includes the edit field on resolve
             * (include_edit=false for the initial codeAction reply),
             * so this string never reaches the wire. */
            org.edit_new_text       = "";
            org.edit_start_line     = 0;
            org.edit_start_char     = 0;
            org.edit_end_line       = 0;
            org.edit_end_char       = 0;
            org.data_file_version   = doc->version;
            org.data_code           = ILSP_ORGANIZE_IMPORTS_SENTINEL;
            org.data_diagnostic_idx = 0;
            arr[n++] = org;

            /* Cold-workspace heads-up: emit Info showMessage once here
             * so users see the explanation even if they cancel the
             * resolve round-trip. The resolve path re-emits the same
             * message on the final edit compute (D-08). */
            if (cold_flagged) {
                ilsp_send_window_showmessage(server, doc->uri,
                    ILSP_MESSAGE_TYPE_INFO,
                    "organizeImports: full unused-removal pending "
                    "workspace analysis. Invoke Find References first, "
                    "or re-run organizeImports later.");
            }
        }
    }

    if (n > 0) {
        *out_actions = arr;
        *out_n       = n;
    }

done:
    /* Providers set originating_diag to entries inside walk_diags, which is
     * freed below while the caller still serializes the actions (the
     * code_action_to_json reader hit this as a heap-use-after-free under
     * ASan). Deep-copy each referenced diagnostic into the caller's arena:
     * the serializer reads span/level/code by value plus the message
     * string, so the struct copy + one strdup re-homes everything. */
    if (arr) {
        for (size_t ai = 0; ai < n; ai++) {
            const Iron_Diagnostic *od = arr[ai].originating_diag;
            if (!od) continue;
            Iron_Diagnostic *dc = (Iron_Diagnostic *)iron_arena_alloc(
                arena, sizeof(*dc), _Alignof(Iron_Diagnostic));
            if (!dc) { arr[ai].originating_diag = NULL; continue; }
            *dc = *od;
            dc->message = od->message
                ? iron_arena_strdup(arena, od->message, strlen(od->message))
                : NULL;
            dc->suggestion = NULL;    /* not read post-facade; don't carry */
            dc->label = NULL;         /* nor the labeled form's strings */
            dc->related_label = NULL;
            dc->note = NULL;
            dc->steps = NULL;         /* the loan path lives in walk_arena */
            dc->step_count = 0;
            dc->related_span.filename = NULL;
            dc->span.filename = NULL; /* dangling pointers past the free */
            arr[ai].originating_diag = dc;
        }
    }
    iron_diaglist_free(&walk_diags);
    iron_arena_free(&walk_arena);
}
