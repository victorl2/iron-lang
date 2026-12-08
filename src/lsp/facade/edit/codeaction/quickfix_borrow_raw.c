/* Quick fix for IRON_ERR_BORROW_RAW (E0374): raw memory or a direct
 * `extern` call in a borrow-checked function.
 *
 *   title         = "Mark the function `//iron:noborrow`"
 *   kind          = "quickfix"
 *   is_preferred  = false (it is a decision: the author vouches for the
 *                  function; the other fix is to move the raw code out)
 *   edit          = insert a `//iron:noborrow` line above the enclosing
 *                  function or method, at its indentation
 *
 * No action when the function already carries `//iron:borrow`: the two
 * hints on one declaration are E0373, and the author asked for the check.
 *
 * Consumer-only handler: it reads the program of the single analysis the
 * facade runs and emits no diagnostics of its own. */

#include "lsp/facade/edit/codeaction/registry.h"
#include "lsp/facade/compile.h"
#include "lsp/store/document.h"
#include "lsp/store/line_index.h"
#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "util/arena.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static const char HINT[] = "//iron:noborrow\n";

static bool same_file(const char *a, const char *b) {
    return !a || !b || strcmp(a, b) == 0;
}

void ilsp_quickfix_borrow_raw(const Iron_Diagnostic           *diag,
                               struct IronLsp_Document         *doc,
                               struct IronLsp_WorkspaceIndex   *wi,
                               Iron_Arena                      *arena,
                               IronLsp_CodeAction              *out_arr,
                               size_t                           out_cap,
                               size_t                          *out_n)
{
    (void)wi;
    if (!out_arr || !out_n) return;
    *out_n = 0;
    if (out_cap == 0) return;
    memset(&out_arr[0], 0, sizeof(out_arr[0]));
    if (!diag || !doc || !arena || diag->span.line == 0) return;

    Iron_Arena    walk_arena = iron_arena_create(64 * 1024);
    Iron_DiagList walk_diags = iron_diaglist_create();
    IronLsp_CompileRequest req = { .version = doc->version, .cancel_flag = NULL };
    Iron_Program *program = ilsp_facade_compile_for_nav(doc, &req, &walk_arena, &walk_diags);

    /* The innermost function or method of this document around the
     * diagnostic: the one that starts last. */
    const Iron_Node *owner = NULL;
    uint8_t hints = 0;
    for (int i = 0; program && i < program->decl_count; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d) continue;
        uint8_t h;
        if (d->kind == IRON_NODE_FUNC_DECL) {
            if (((const Iron_FuncDecl *)d)->is_extern) continue;
            h = ((const Iron_FuncDecl *)d)->hints;
        } else if (d->kind == IRON_NODE_METHOD_DECL) h = ((const Iron_MethodDecl *)d)->hints;
        else continue;
        if (!same_file(d->span.filename, doc->uri)) continue;
        if (d->span.line == 0 || d->span.line > diag->span.line ||
            d->span.end_line < diag->span.line)
            continue;
        if (!owner || d->span.line > owner->span.line) { owner = d; hints = h; }
    }

    if (owner && !(hints & (IRON_HINT_BORROW | IRON_HINT_NOBORROW))) {
        uint32_t line_0 = (uint32_t)(owner->span.line - 1);
        size_t line_start = ilsp_byte_of_line(&doc->line_idx, line_0);
        size_t indent = 0;
        while (line_start + indent < doc->text_len &&
               (doc->text[line_start + indent] == ' ' || doc->text[line_start + indent] == '\t'))
            indent++;
        char *text = (char *)iron_arena_alloc(arena, indent + sizeof(HINT), 1);
        if (text && line_start <= doc->text_len) {
            memcpy(text, doc->text + line_start, indent);
            memcpy(text + indent, HINT, sizeof(HINT));
            out_arr[0].title            = "Mark the function `//iron:noborrow`";
            out_arr[0].kind             = "quickfix";
            out_arr[0].originating_diag = diag;
            out_arr[0].is_preferred     = false;
            out_arr[0].edit_start_line  = line_0;
            out_arr[0].edit_start_char  = 0;
            out_arr[0].edit_end_line    = line_0;
            out_arr[0].edit_end_char    = 0;
            out_arr[0].edit_new_text    = text;
            *out_n = 1;
        }
    }

    iron_diaglist_free(&walk_diags);
    iron_arena_free(&walk_arena);
}
