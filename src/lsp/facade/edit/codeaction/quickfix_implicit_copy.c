/* Quick fix for IRON_ERR_LIST_IMPLICIT_COPY (E0328): a list, an interface
 * value, or a value holding one, given a second owner from a place
 * (#1376).
 *
 *   title        = "Copy with .copy()"
 *   edit         = `.copy()` inserted after the expression the message
 *                  names
 *   isPreferred  = false (moving the value or lending it may be what the
 *                  program means)
 *
 * The diagnostic's span starts at the expression but does not always end
 * with it, so the expression is taken from the message (`'xs[0]' is a
 * value of interface type Show and cannot be copied implicitly`) and must
 * be the text at the span's start. No action is offered for the other forms of the
 * error (a capture, a destructuring, an optional list), where `.copy()`
 * at that place is not the fix. */

#include "lsp/facade/edit/codeaction/registry.h"
#include "lsp/facade/span.h"
#include "lsp/store/document.h"
#include "lsp/store/line_index.h"

#include <string.h>

void ilsp_quickfix_implicit_copy(const Iron_Diagnostic           *diag,
                                 struct IronLsp_Document         *doc,
                                 struct IronLsp_WorkspaceIndex   *wi,
                                 Iron_Arena                      *arena,
                                 IronLsp_CodeAction              *out_arr,
                                 size_t                           out_cap,
                                 size_t                          *out_n) {
    (void)wi;
    if (!out_arr || !out_n) return;
    *out_n = 0;
    if (out_cap == 0) return;
    memset(&out_arr[0], 0, sizeof(out_arr[0]));
    if (!diag || !doc || !arena || !diag->message || !doc->text) return;
    if (diag->span.line == 0 || diag->span.col == 0) return;

    const char *msg = diag->message;
    if (!strstr(msg, "cannot be copied implicitly") &&
        !strstr(msg, "cannot be duplicated implicitly"))
        return;
    if (strncmp(msg, "nullable", 8) == 0) return;
    const char *open = strchr(msg, '\'');
    const char *close = open ? strchr(open + 1, '\'') : NULL;
    if (!close || close == open + 1) return;
    size_t len = (size_t)(close - open - 1);

    /* The expression as the source has it, at the span's start. */
    size_t at = ilsp_byte_of_line(&doc->line_idx, diag->span.line - 1) + (diag->span.col - 1);
    if (at + len > doc->text_len || memcmp(doc->text + at, open + 1, len) != 0) return;

    Iron_Span end = diag->span;
    end.col += (uint32_t)len;
    end.end_line = end.line;
    end.end_col = end.col;
    IronLsp_Range r = ilsp_span_to_lsp_range(end, doc, ILSP_ENC_UTF8);

    out_arr[0].title            = "Copy with .copy()";
    out_arr[0].kind             = "quickfix";
    out_arr[0].originating_diag = diag;
    out_arr[0].is_preferred     = false;
    out_arr[0].edit_start_line  = r.start.line;
    out_arr[0].edit_start_char  = r.start.character;
    out_arr[0].edit_end_line    = r.start.line;
    out_arr[0].edit_end_char    = r.start.character;
    out_arr[0].edit_new_text    = ".copy()";
    *out_n = 1;
}
