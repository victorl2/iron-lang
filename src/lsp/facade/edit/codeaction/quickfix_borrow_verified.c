/* Quick fixes for the borrow checker's errors (B1 to B4, B7): the fixes of
 * analyzer/borrow_fix.h, each applied to the document in memory and
 * analyzed again before it is offered, so the editor offers exactly what
 * `iron check --format=json` lists.
 *
 *   kind          = "quickfix"
 *   title         = the fix's title and what it does to the program's
 *                   behaviour: [keeps-behaviour], [changes-effect-order:
 *                   the effects whose order changes] or [vouch]
 *   is_preferred  = the first fix, when it keeps the behaviour
 *   edit          = the fix's text edits (multi-edit form)
 *
 * The analysis of an edited document goes through the facade
 * (ilsp_facade_compile_for_nav), the single analysis call site of the
 * server (CORE-22). */

#include "lsp/facade/edit/codeaction/registry.h"
#include "lsp/facade/compile.h"
#include "lsp/facade/span.h"
#include "lsp/store/document.h"
#include "analyzer/borrow.h"
#include "analyzer/borrow_fix.h"
#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "util/arena.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    const IronLsp_Document *doc;
} Recheck;

static bool recheck(void *ctx, const char *file, const char *text, size_t len,
                    Iron_Arena *arena, Iron_DiagList *diags, Iron_BorrowResult **borrow) {
    const Recheck *r = (const Recheck *)ctx;
    (void)file;   /* the document is the only file edited */
    IronLsp_Document *tmp = ilsp_document_create(r->doc->uri, text, len, r->doc->version);
    if (!tmp) return false;
    *borrow = NULL;
    IronLsp_CompileRequest req = { .version = tmp->version, .cancel_flag = NULL,
                                   .borrow_out = borrow };
    Iron_Program *program = ilsp_facade_compile_for_nav(tmp, &req, arena, diags);
    ilsp_document_destroy(tmp);
    return program != NULL;
}

/* The verified fixes of one diagnostic, as code actions. */
size_t ilsp_borrow_fix_actions(const Iron_Diagnostic *diag, struct IronLsp_Document *doc,
                               Iron_Arena *arena, IronLsp_CodeAction *out_arr, size_t out_cap) {
    if (!diag || !doc || !arena || !out_arr || out_cap == 0 || diag->span.line == 0) return 0;
    Iron_Arena    walk_arena = iron_arena_create(64 * 1024);
    Iron_DiagList walk_diags = iron_diaglist_create();
    Iron_BorrowResult *borrow = NULL;
    IronLsp_CompileRequest req = { .version = doc->version, .cancel_flag = NULL,
                                   .borrow_out = &borrow };
    Iron_Program *program = ilsp_facade_compile_for_nav(doc, &req, &walk_arena, &walk_diags);
    size_t n = 0;
    /* The diagnostic of this analysis at the same place: it carries the
     * loan path the fixes are made from. */
    const Iron_Diagnostic *target = NULL;
    for (int i = 0; i < walk_diags.count && !target; i++) {
        const Iron_Diagnostic *d = &walk_diags.items[i];
        if (d->code == diag->code && d->span.line == diag->span.line &&
            d->span.col == diag->span.col)
            target = d;
    }
    Iron_BorrowFix *fixes = NULL;
    Recheck ctx = { doc };
    int count = target ? iron_borrow_fixes(target, &walk_diags, program, borrow, doc->text,
                                           doc->text_len, recheck, &ctx, &walk_arena, &fixes, NULL)
                       : 0;
    for (int i = 0; i < count && n < out_cap; i++) {
        const Iron_BorrowFix *f = &fixes[i];
        IronLsp_TextEdit *edits = (IronLsp_TextEdit *)iron_arena_alloc(
            arena, sizeof(IronLsp_TextEdit) * (size_t)(f->edit_count ? f->edit_count : 1),
            _Alignof(IronLsp_TextEdit));
        if (!edits) break;
        for (int k = 0; k < f->edit_count; k++) {
            const Iron_FixEdit *e = &f->edits[k];
            /* The fix's end is exclusive; a span's end column is the last
             * byte, which the conversion makes exclusive again. */
            Iron_Span s = iron_span_make(NULL, e->line, e->col, e->end_line,
                                         e->end_col > 0 ? e->end_col - 1 : 0);
            IronLsp_Range r = ilsp_span_to_lsp_range(s, doc, ILSP_ENC_UTF16);
            edits[k].start_line = r.start.line;
            edits[k].start_char = r.start.character;
            edits[k].end_line = r.end.line;
            edits[k].end_char = r.end.character;
            edits[k].new_text = iron_arena_strdup(arena, e->new_text, strlen(e->new_text));
        }
        IronLsp_CodeAction *a = &out_arr[n++];
        memset(a, 0, sizeof(*a));
        const char *label = f->behaviour ? f->behaviour : IRON_FIX_CHANGES_ORDER;
        bool keeps = strcmp(label, IRON_FIX_KEEPS_BEHAVIOUR) == 0;
        size_t tl = strlen(f->title) + strlen(label) + (f->order ? strlen(f->order) : 0) + 8;
        char *title = (char *)iron_arena_alloc(arena, tl, 1);
        if (!title) title = (char *)f->title;
        else if (f->order) snprintf(title, tl, "%s [%s: %s]", f->title, label, f->order);
        else snprintf(title, tl, "%s [%s]", f->title, label);
        a->title = title == f->title ? iron_arena_strdup(arena, f->title, strlen(f->title)) : title;
        a->kind = "quickfix";
        a->originating_diag = diag;
        a->is_preferred = i == 0 && keeps;
        a->edit_text_edits = edits;
        a->edit_text_edits_n = (size_t)f->edit_count;
    }
    iron_diaglist_free(&walk_diags);
    iron_arena_free(&walk_arena);
    return n;
}

void ilsp_quickfix_borrow_verified(const Iron_Diagnostic           *diag,
                                    struct IronLsp_Document         *doc,
                                    struct IronLsp_WorkspaceIndex   *wi,
                                    Iron_Arena                      *arena,
                                    IronLsp_CodeAction              *out_arr,
                                    size_t                           out_cap,
                                    size_t                          *out_n) {
    (void)wi;
    if (!out_n) return;
    *out_n = ilsp_borrow_fix_actions(diag, doc, arena, out_arr, out_cap);
}
