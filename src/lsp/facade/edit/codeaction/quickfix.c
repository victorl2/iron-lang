/* Quick fixes: the compiler's fixes as code actions. See quickfix.h. */

#include "lsp/facade/edit/codeaction/quickfix.h"

#include "lsp/facade/compile.h"
#include "lsp/store/document.h"

#include <stdio.h>
#include <string.h>

/* Analyze the document with `text` in place of its own: the document is the
 * only file a quick fix edits. */
static bool recheck(void *ctx, const char *file, const char *text, size_t len,
                    Iron_Arena *arena, Iron_DiagList *diags, Iron_BorrowResult **borrow) {
    const IronLsp_Document *doc = (const IronLsp_Document *)ctx;
    (void)file;
    IronLsp_Document *tmp = ilsp_document_create(doc->uri, text, len, doc->version);
    if (!tmp) return false;
    *borrow = NULL;
    IronLsp_CompileRequest req = { .version = tmp->version, .borrow_out = borrow };
    Iron_Program *program = ilsp_facade_compile_for_nav(tmp, &req, arena, diags);
    ilsp_document_destroy(tmp);
    return program != NULL;
}

static IronLsp_TextEdit text_edit(const Iron_FixEdit *e, const IronLsp_Document *doc,
                                  IronLsp_PositionEncoding enc, Iron_Arena *arena) {
    /* The edit's end is exclusive. A span's end column is its last byte,
     * which the conversion makes exclusive again. */
    Iron_Span s = iron_span_make(NULL, e->line, e->col, e->end_line, e->end_col - 1);
    IronLsp_Range r = ilsp_span_to_lsp_range(s, doc, enc);
    return (IronLsp_TextEdit){ r.start.line, r.start.character, r.end.line, r.end.character,
                               iron_arena_strdup(arena, e->new_text, strlen(e->new_text)) };
}

/* The title says what a borrow-check fix does to the program's behaviour. */
static const char *title_of(const Iron_DiagFix *f, Iron_Arena *arena) {
    if (!f->behaviour) return iron_arena_strdup(arena, f->title, strlen(f->title));
    const char *order = f->order ? f->order : "";
    size_t n = strlen(f->title) + strlen(f->behaviour) + strlen(order) + 8;
    char *title = (char *)iron_arena_alloc(arena, n, 1);
    if (title) snprintf(title, n, "%s [%s%s%s]", f->title, f->behaviour, *order ? ": " : "", order);
    return title;
}

static bool action_of(const Iron_DiagFix *f, const Iron_Diagnostic *diag,
                      const IronLsp_Document *doc, IronLsp_PositionEncoding enc,
                      Iron_Arena *arena, IronLsp_CodeAction *a) {
    memset(a, 0, sizeof(*a));
    a->title = title_of(f, arena);
    a->kind = "quickfix";
    a->originating_diag = diag;
    a->is_preferred = f->preferred;
    if (!a->title || f->edit_count < 1) return false;
    if (f->edit_count == 1) {
        IronLsp_TextEdit e = text_edit(&f->edits[0], doc, enc, arena);
        a->edit_start_line = e.start_line;
        a->edit_start_char = e.start_char;
        a->edit_end_line = e.end_line;
        a->edit_end_char = e.end_char;
        a->edit_new_text = e.new_text;
        return e.new_text != NULL;
    }
    IronLsp_TextEdit *edits = (IronLsp_TextEdit *)iron_arena_alloc(
        arena, sizeof(*edits) * (size_t)f->edit_count, _Alignof(IronLsp_TextEdit));
    if (!edits) return false;
    for (int i = 0; i < f->edit_count; i++) {
        edits[i] = text_edit(&f->edits[i], doc, enc, arena);
        if (!edits[i].new_text) return false;
    }
    a->edit_text_edits = edits;
    a->edit_text_edits_n = (size_t)f->edit_count;
    return true;
}

size_t ilsp_quickfix_actions(const Iron_Diagnostic *diag, struct IronLsp_Document *doc,
                             const IronLsp_QuickfixAnalysis *an, IronLsp_PositionEncoding enc,
                             Iron_Arena *arena, IronLsp_CodeAction *out_arr, size_t out_cap) {
    if (!diag || !doc || !doc->text || !arena || !out_arr || !iron_diag_fix_known(diag->code))
        return 0;
    Iron_Arena    walk_arena = iron_arena_create(64 * 1024);
    Iron_DiagList walk_diags = iron_diaglist_create();
    IronLsp_QuickfixAnalysis own;
    if (!an) {
        Iron_BorrowResult *borrow = NULL;
        IronLsp_CompileRequest req = { .version = doc->version, .borrow_out = &borrow };
        own.program = ilsp_facade_compile_for_nav(doc, &req, &walk_arena, &walk_diags);
        own.diags = &walk_diags;
        own.borrow = borrow;
        an = &own;
    }
    /* The same diagnostic in the analysis: it carries the loan path. A diagnostic made by hand is taken as one of the document. */
    Iron_Diagnostic of_doc = *diag;
    of_doc.span.filename = doc->uri;
    const Iron_Diagnostic *target = &of_doc;
    for (int i = 0; i < an->diags->count; i++) {
        const Iron_Diagnostic *d = &an->diags->items[i];
        if (d->code == diag->code && d->span.line == diag->span.line &&
            d->span.col == diag->span.col && d->message && diag->message &&
            strcmp(d->message, diag->message) == 0) {
            target = d;
            break;
        }
    }
    Iron_FixSource src = { doc->text, doc->text_len, an->program, an->diags, an->borrow,
                           recheck, doc };
    Iron_DiagFix *fixes = NULL;
    int count = iron_diag_fixes(target, &src, &walk_arena, &fixes, NULL);
    size_t n = 0;
    for (int i = 0; i < count && n < out_cap; i++)
        if (action_of(&fixes[i], diag, doc, enc, arena, &out_arr[n])) n++;
    iron_diaglist_free(&walk_diags);
    iron_arena_free(&walk_arena);
    return n;
}
