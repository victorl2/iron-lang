/* Document highlights share the resolved names used by references and rename. */
#include "lsp/facade/edit/highlight.h"

#include "lsp/facade/compile.h"
#include "lsp/facade/nav/nav_common.h"
#include "lsp/facade/span.h"
#include "lsp/store/document.h"
#include "lsp/server/server.h"
#include "parser/ast.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* LSP DocumentHighlightKind constants. */
#define HIGHLIGHT_READ  2
#define HIGHLIGHT_WRITE 3

/* Emit one highlight row into a caller-maintained growing array. */
static bool emit_highlight(IronLsp_DocumentHighlight **arr,
                             size_t                     *n,
                             size_t                     *cap,
                             Iron_Arena                 *arena,
                             Iron_Span                   span,
                             const IronLsp_Document     *doc,
                             IronLsp_PositionEncoding    enc,
                             int                         kind) {
    if (*n == *cap) {
        size_t new_cap = (*cap == 0) ? 8 : (*cap * 2);
        IronLsp_DocumentHighlight *next = (IronLsp_DocumentHighlight *)
            iron_arena_alloc(arena,
                              new_cap * sizeof(**arr),
                              _Alignof(IronLsp_DocumentHighlight));
        if (!next) return false;
        if (*arr && *n > 0) memcpy(next, *arr, (*n) * sizeof(**arr));
        *arr = next;
        *cap = new_cap;
    }
    IronLsp_Range r = ilsp_span_to_lsp_range(span, doc, enc);
    (*arr)[*n].range_start_line = r.start.line;
    (*arr)[*n].range_start_char = r.start.character;
    (*arr)[*n].range_end_line   = r.end.line;
    (*arr)[*n].range_end_char   = r.end.character;
    (*arr)[*n].kind             = kind;
    (*n)++;
    return true;
}

void ilsp_facade_document_highlight(struct IronLsp_Server      *server,
                                      struct IronLsp_Document    *doc,
                                      IronLsp_Position            pos,
                                      _Atomic bool               *cancel,
                                      Iron_Arena                 *arena,
                                      IronLsp_DocumentHighlight **out,
                                      size_t                     *out_n) {
    if (out)   *out   = NULL;
    if (out_n) *out_n = 0;
    if (!server || !doc || !arena || !out || !out_n) return;

    IronLsp_PositionEncoding enc = server->position_encoding;

    /* Step 1: analyze current doc via the nav seam. */
    Iron_Arena    walk_arena = iron_arena_create(64 * 1024);
    Iron_DiagList walk_diags = iron_diaglist_create();
    IronLsp_CompileRequest req = { .server = server, .version = doc->version,
                                    .cancel_flag = cancel };
    Iron_Program *program = ilsp_facade_compile_for_nav(
        doc, &req, &walk_arena, &walk_diags);
    if (!program) goto cleanup;
    if (cancel && atomic_load(cancel)) goto cleanup;

    size_t n = 0;
    IronLsp_NameOcc *occs = ilsp_nav_name_occurrences(doc, program, &walk_arena, &n);
    const IronLsp_NameOcc *target = ilsp_nav_occurrence_at(occs, n, doc, pos, enc);
    if (!target) goto cleanup;

    size_t cap = 0;
    for (size_t i = 0; i < n; i++) {
        if (!ilsp_nav_occ_same(&occs[i], target->decl, target->name)) continue;
        if (!emit_highlight(out, out_n, &cap, arena, occs[i].span, doc, enc,
                            occs[i].is_write ? HIGHLIGHT_WRITE : HIGHLIGHT_READ)) break;
    }

cleanup:
    iron_diaglist_free(&walk_diags);
    iron_arena_free(&walk_arena);
}
