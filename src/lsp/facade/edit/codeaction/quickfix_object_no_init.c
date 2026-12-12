/* E0264: generate the field assignments suggested by the type checker. */

#include "lsp/facade/edit/codeaction/registry.h"
#include "lsp/facade/edit/codeaction/codeaction_indent.h"
#include "lsp/facade/compile.h"
#include "lsp/store/document.h"
#include "parser/printer.h"
#include "analyzer/list_ownership.h"
#include "util/arena.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Find the Iron_ObjectDecl whose 1-indexed span line range covers
 * `diag->span.line`. The diagnostic emit at parser.c:4011 fires on the
 * object's name token, so line containment is sufficient. Returns NULL
 * when no enclosing object decl exists. */
static const Iron_ObjectDecl *find_object_for_diag(const Iron_Program  *program,
                                                      const Iron_Diagnostic *diag) {
    if (!program || !diag) return NULL;
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
        if (diag->span.line >= od->span.line &&
            diag->span.line <= od->span.end_line) {
            return od;
        }
    }
    return NULL;
}

void ilsp_quickfix_object_no_init(const Iron_Diagnostic           *diag,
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
    if (!diag || !doc || !arena) return;

    /* Re-analyze the document to obtain a fresh Iron_Program. The
     * compile facade owns its own per-call arena + diaglist; the
     * caller's arena is reserved for the action's output strings. */
    Iron_Arena    walk_arena = iron_arena_create(64 * 1024);
    Iron_DiagList diags      = iron_diaglist_create();
    IronLsp_CompileRequest req = { .version = doc->version,
                                    .cancel_flag = NULL };
    Iron_Program *program = ilsp_facade_compile_for_nav(
        doc, &req, &walk_arena, &diags);
    if (!program) {
        iron_diaglist_free(&diags);
        iron_arena_free(&walk_arena);
        return;
    }

    const Iron_ObjectDecl *od = find_object_for_diag(program, diag);
    if (!od || od->field_count <= 0 || !od->fields) {
        iron_diaglist_free(&diags);
        iron_arena_free(&walk_arena);
        return;
    }

    /* Indent derivation: outer = body content's indent (one nesting level
     * deep below the object header); body_indent = outer + 4 (one more
     * level). span.line is 1-indexed; derive_body_indent expects 0-indexed
     * line numbers. */
    uint32_t outer_indent = ilsp_codeaction_derive_body_indent(
        doc,
        (uint32_t)(od->span.line),                /* line right after `{` */
        (uint32_t)(od->span.end_line - 1));       /* up to (not incl) `}` */
    if (outer_indent == 0 || outer_indent > 64) outer_indent = 4;
    uint32_t body_indent = outer_indent + 4;

    /* Build params + body via bounded snprintf into arena buffers.
     * cap = 1024 keeps QF-02 work bounded (T-12-02-04 mitigation). */
    const size_t cap = 1024;
    char *params = (char *)iron_arena_alloc(arena, cap, 1);
    char *body   = (char *)iron_arena_alloc(arena, cap, 1);
    if (!params || !body) {
        iron_diaglist_free(&diags);
        iron_arena_free(&walk_arena);
        return;
    }
    params[0] = '\0';
    body[0]   = '\0';

    size_t pn = 0, bn = 0;
    bool first = true;
    for (int j = 0; j < od->field_count; j++) {
        const Iron_Node *fnode = od->fields[j];
        if (!fnode || fnode->kind != IRON_NODE_FIELD) continue;
        const Iron_Field *f = (const Iron_Field *)fnode;
        if (!f->name || !f->type_ann) {  /* parser recovery state */
            iron_diaglist_free(&diags);
            iron_arena_free(&walk_arena);
            return;
        }
        const char *type_text = iron_print_ast(f->type_ann, NULL, arena);
        const char *suffix = iron_init_copy_suffix(f);
        if (!type_text || !suffix) {
            iron_diaglist_free(&diags);
            iron_arena_free(&walk_arena);
            return;
        }
        int written = snprintf(params + pn, cap - pn,
            "%s%s: %s", first ? "" : ", ", f->name, type_text);
        if (written < 0 || (size_t)written >= cap - pn) {
            iron_diaglist_free(&diags);
            iron_arena_free(&walk_arena);
            return;
        }
        pn += (size_t)written;
        written = snprintf(body + bn, cap - bn,
            "%*sself.%s = %s%s\n",
            (int)body_indent, "", f->name, f->name, suffix);
        if (written < 0 || (size_t)written >= cap - bn) {
            iron_diaglist_free(&diags);
            iron_arena_free(&walk_arena);
            return;
        }
        bn += (size_t)written;
        first = false;
    }
    if (first) {
        /* No `var` fields — defensive (E0264 only fires when var_field_count
         * > 0; reaching here means the AST is in an inconsistent state). */
        iron_diaglist_free(&diags);
        iron_arena_free(&walk_arena);
        return;
    }

    /* Assemble the full insertion text:
     *   "<outer_indent>init(<params>) {\n
     *    <body><outer_indent>}\n" */
    size_t need = pn + bn + (size_t)outer_indent * 2 + 64;
    char *new_text = (char *)iron_arena_alloc(arena, need, 1);
    if (!new_text) {
        iron_diaglist_free(&diags);
        iron_arena_free(&walk_arena);
        return;
    }
    uint32_t close_line = od->span.end_line - 1;
    uint32_t close_col = od->span.end_col - 1;
    size_t line_start = ilsp_byte_of_line(&doc->line_idx, close_line);
    if (line_start + close_col >= doc->text_len || doc->text[line_start + close_col] != '}') {
        iron_diaglist_free(&diags);
        iron_arena_free(&walk_arena);
        return;
    }
    bool inline_close = close_col > strspn(doc->text + line_start, " \t");
    int total = snprintf(new_text, need,
        "%s%*sinit(%s) {\n%s%*s}\n", inline_close ? "\n" : "",
        (int)outer_indent, "",
        params,
        body,
        (int)outer_indent, "");
    if (total < 0 || (size_t)total >= need) {
        iron_diaglist_free(&diags);
        iron_arena_free(&walk_arena);
        return;
    }

    /* Insert before the closing brace, including on a one-line object. */
    out_arr[0].title             = "Synthesize default init(...)";
    out_arr[0].kind              = "quickfix";
    out_arr[0].originating_diag  = diag;
    out_arr[0].is_preferred      = true;
    out_arr[0].edit_start_line = out_arr[0].edit_end_line = close_line;
    if (inline_close) {
        out_arr[0].edit_start_char = out_arr[0].edit_end_char = close_col;
        out_arr[0].insert_after = iron_span_make(NULL, close_line + 1, close_col,
                                                 close_line + 1, close_col);
    }
    out_arr[0].edit_new_text     = new_text;
    *out_n = 1;

    iron_diaglist_free(&diags);
    iron_arena_free(&walk_arena);
}
