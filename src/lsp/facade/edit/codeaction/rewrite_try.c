/* "Rewrite with 'try'" (#2037): see rewrite_try.h for the shapes and the
 * conditions. Every test here refuses on doubt: an action that turns a
 * program into a different program is worse than no action.
 *
 * The analysis of the edited document goes through the facade
 * (ilsp_facade_compile_for_nav), the single analysis call site of the
 * server (CORE-22). */

#include "lsp/facade/edit/codeaction/rewrite_try.h"

#include "lsp/facade/compile.h"
#include "lsp/facade/nav/nav_common.h"
#include "lsp/store/document.h"
#include "lsp/store/line_index.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
#include "parser/ast.h"
#include "util/arena.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Deeper nesting than this is not looked at. */
#define TRY_STACK_MAX 256

typedef struct {
    IronLsp_Document    *doc;
    const Iron_DiagList *diags;
    uint32_t             first_line, last_line;
    Iron_Arena          *arena;
    IronLsp_TryRewrite  *out;
    size_t               cap, n;
    Iron_Node           *stack[TRY_STACK_MAX];
    int                  depth;
} Finder;

/* ── Source text ──────────────────────────────────────────────────── */

/* Byte offset of a 1-based (line, byte column), or SIZE_MAX. */
static size_t offset_of(const IronLsp_Document *doc, uint32_t line, uint32_t col) {
    if (line == 0 || col == 0) return SIZE_MAX;
    size_t off = ilsp_byte_of_line(&doc->line_idx, line - 1) + (col - 1);
    return off <= doc->text_len ? off : SIZE_MAX;
}

static bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static bool is_ident_byte(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

/* Does text[0 .. len) hold a comment opener? Tested on the bytes, so a
 * string that spells one refuses as well. */
static bool has_comment(const char *text, size_t len) {
    for (size_t i = 0; i + 1 < len; i++) {
        if ((text[i] == '-' && text[i + 1] == '-') ||
            (text[i] == '/' && (text[i + 1] == '/' || text[i + 1] == '*')))
            return true;
    }
    return false;
}

/* ── Types ────────────────────────────────────────────────────────── */

/* Is `t` the prelude's Result[T, E]? A program cannot declare another
 * type of that name (E0201). */
static bool is_prelude_result(const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_ENUM || !t->enu.decl || !t->enu.decl->name) return false;
    if (strcmp(t->enu.decl->name, "Result") != 0) return false;
    if (t->enu.decl->generic_param_count != 2 || t->enu.type_arg_count != 2) return false;
    if (!t->enu.type_args || !t->enu.type_args[0] || !t->enu.type_args[1]) return false;
    return iron_stdlib_origin_classify(t->enu.decl->span.filename) != 0;
}

/* ── The shape ────────────────────────────────────────────────────── */

/* The one statement of an arm body written with or without braces; NULL
 * for an empty block (*empty set) and for a block of several statements. */
static Iron_Node *arm_statement(Iron_Node *body, bool *empty) {
    *empty = false;
    if (!body) return NULL;
    if (body->kind != IRON_NODE_BLOCK) return body;
    Iron_Block *b = (Iron_Block *)body;
    if (b->stmt_count == 0) { *empty = true; return NULL; }
    return b->stmt_count == 1 ? b->stmts[0] : NULL;
}

static bool ident_named(const Iron_Node *n, const char *name) {
    return n && n->kind == IRON_NODE_IDENT && name && ((const Iron_Ident *)n)->name &&
           strcmp(((const Iron_Ident *)n)->name, name) == 0;
}

/* The Result pattern of a case with the given variant, else NULL. */
static Iron_Pattern *result_pattern(Iron_Node *case_node, const char *variant) {
    if (!case_node || case_node->kind != IRON_NODE_MATCH_CASE) return NULL;
    Iron_Node *p = ((Iron_MatchCase *)case_node)->pattern;
    if (!p || p->kind != IRON_NODE_PATTERN) return NULL;
    Iron_Pattern *pat = (Iron_Pattern *)p;
    if (!pat->enum_name || strcmp(pat->enum_name, "Result") != 0) return NULL;
    if (!pat->variant_name || strcmp(pat->variant_name, variant) != 0) return NULL;
    return pat;
}

/* The name a pattern binds as its one payload; NULL for any other pattern
 * (no payload, a wildcard, a nested pattern). */
static const char *single_binding(const Iron_Pattern *pat) {
    if (pat->binding_count != 1 || !pat->binding_names) return NULL;
    if (pat->nested_patterns && pat->nested_patterns[0]) return NULL;
    return pat->binding_names[0];
}

/* A pattern that binds nothing: `Result.Ok()` or `Result.Ok(_)`. */
static bool binds_nothing(const Iron_Pattern *pat) {
    if (pat->binding_count == 0) return true;
    if (pat->binding_count != 1) return false;
    if (pat->nested_patterns && pat->nested_patterns[0]) return false;
    return !pat->binding_names || !pat->binding_names[0];
}

/* `return Result.Err(<name>)` and nothing else. */
static bool is_err_return(Iron_Node *body, const char *name) {
    bool empty = false;
    Iron_Node *s = arm_statement(body, &empty);
    if (!s || s->kind != IRON_NODE_RETURN) return false;
    Iron_Node *v = ((Iron_ReturnStmt *)s)->value;
    if (!v || v->kind != IRON_NODE_ENUM_CONSTRUCT) return false;
    Iron_EnumConstruct *ec = (Iron_EnumConstruct *)v;
    if (!ec->enum_name || strcmp(ec->enum_name, "Result") != 0) return false;
    if (!ec->variant_name || strcmp(ec->variant_name, "Err") != 0) return false;
    return ec->arg_count == 1 && ec->args && ident_named(ec->args[0], name);
}

/* The place of `<place> = <name>` as source text, when the place runs no
 * code: a binding, or a field of a binding. The binding of the pattern
 * itself is not a place the rewrite can name. NULL otherwise. */
static const char *assigned_place(Iron_Node *body, const char *name, Iron_Arena *arena) {
    bool empty = false;
    Iron_Node *s = arm_statement(body, &empty);
    if (!s || s->kind != IRON_NODE_ASSIGN) return NULL;
    Iron_AssignStmt *as = (Iron_AssignStmt *)s;
    if ((int)as->op != (int)IRON_TOK_ASSIGN || !ident_named(as->value, name)) return NULL;
    Iron_Node *t = as->target;
    if (!t) return NULL;
    if (t->kind == IRON_NODE_IDENT) {
        const char *tn = ((Iron_Ident *)t)->name;
        if (!tn || strcmp(tn, name) == 0) return NULL;
        return iron_arena_strdup(arena, tn, strlen(tn));
    }
    if (t->kind == IRON_NODE_FIELD_ACCESS) {
        Iron_FieldAccess *fa = (Iron_FieldAccess *)t;
        if (!fa->field || fa->reflected_field) return NULL;
        if (!fa->object || fa->object->kind != IRON_NODE_IDENT) return NULL;
        const char *on = ((Iron_Ident *)fa->object)->name;
        if (!on || strcmp(on, name) == 0) return NULL;
        size_t len = strlen(on) + 1 + strlen(fa->field) + 1;
        char *buf = (char *)iron_arena_alloc(arena, len, 1);
        if (!buf) return NULL;
        memcpy(buf, on, strlen(on));
        buf[strlen(on)] = '.';
        memcpy(buf + strlen(on) + 1, fa->field, strlen(fa->field) + 1);
        return buf;
    }
    return NULL;
}

/* ── Where the match is ───────────────────────────────────────────── */

/* The error type the innermost function around the match (the top of the
 * stack) returns in a Result, or NULL when a `try` there is not certainly
 * the same as the `return`: no such function, main, an init or a drop, a
 * defer, spawn or parallel for body, a body the reflection expander
 * selects or repeats. */
static const Iron_Type *enclosing_error_type(const Finder *f) {
    const Iron_Type *ret = NULL;
    bool found = false;
    for (int i = f->depth - 2; i >= 0; i--) {
        const Iron_Node *n = f->stack[i];
        switch ((int)n->kind) {
            case IRON_NODE_DEFER:
            case IRON_NODE_SPAWN:
                return NULL;
            case IRON_NODE_FOR:
                if (((const Iron_ForStmt *)n)->is_parallel ||
                    ((const Iron_ForStmt *)n)->is_comptime) return NULL;
                break;
            case IRON_NODE_IF:
                if (((const Iron_IfStmt *)n)->is_comptime) return NULL;
                break;
            case IRON_NODE_MATCH:
                if (((const Iron_MatchStmt *)n)->is_comptime) return NULL;
                break;
            case IRON_NODE_LAMBDA: {
                if (found) break;
                const Iron_Type *lt = ((const Iron_LambdaExpr *)n)->resolved_type;
                if (!lt || lt->kind != IRON_TYPE_FUNC) return NULL;
                ret = lt->func.return_type;
                found = true;
                break;
            }
            case IRON_NODE_FUNC_DECL: {
                const Iron_FuncDecl *fd = (const Iron_FuncDecl *)n;
                if (found) break;
                if (!fd->name || strcmp(fd->name, "main") == 0 || fd->is_test) return NULL;
                ret = fd->resolved_return_type;
                found = true;
                break;
            }
            case IRON_NODE_METHOD_DECL: {
                const Iron_MethodDecl *md = (const Iron_MethodDecl *)n;
                if (found) break;
                if (md->is_init || md->is_drop) return NULL;
                ret = md->resolved_return_type;
                found = true;
                break;
            }
            default:
                break;
        }
    }
    if (!found || !is_prelude_result(ret)) return NULL;
    return ret->enu.type_args[1];
}

/* ── The edited document, analyzed again ──────────────────────────── */

static int error_count(const Iron_DiagList *diags) {
    int n = 0;
    for (int i = 0; diags && i < diags->count; i++) {
        if (diags->items[i].level == IRON_DIAG_ERROR) n++;
    }
    return n;
}

typedef struct {
    uint32_t      line, col;
    Iron_NodeKind operand_kind;
    bool          found;
} TryAt;

static bool try_at_visit(Iron_Visitor *v, Iron_Node *n) {
    TryAt *t = (TryAt *)v->ctx;
    if (n->kind == IRON_NODE_UNARY && (int)((Iron_UnaryExpr *)n)->op == (int)IRON_TOK_TRY &&
        n->span.line == t->line && n->span.col == t->col) {
        Iron_UnaryExpr *ue = (Iron_UnaryExpr *)n;
        const Iron_Type *rt = ue->resolved_type;
        if (ue->operand && ue->operand->kind == t->operand_kind &&
            rt && rt->kind != IRON_TYPE_ERROR)
            t->found = true;
    }
    return !t->found;
}

/* Replaces doc's bytes [start, end) by `text` and analyzes the result:
 * true when it has no more errors than the document had and a checked
 * `try` on an operand of `operand_kind` starts at (line, col). */
static bool edited_document_checks(const Finder *f, size_t start, size_t end,
                                   const char *text, uint32_t line, uint32_t col,
                                   Iron_NodeKind operand_kind) {
    const IronLsp_Document *doc = f->doc;
    size_t tl = strlen(text);
    size_t len = start + tl + (doc->text_len - end);
    char *buf = (char *)malloc(len + 1);
    if (!buf) return false;
    memcpy(buf, doc->text, start);
    memcpy(buf + start, text, tl);
    memcpy(buf + start + tl, doc->text + end, doc->text_len - end);
    buf[len] = '\0';
    IronLsp_Document *tmp = ilsp_document_create(doc->uri, buf, len, doc->version);
    free(buf);
    if (!tmp) return false;

    Iron_Arena    arena = iron_arena_create(64 * 1024);
    Iron_DiagList diags = iron_diaglist_create();
    IronLsp_CompileRequest req = { .version = tmp->version, .cancel_flag = NULL };
    Iron_Program *program = ilsp_facade_compile_for_nav(tmp, &req, &arena, &diags);
    bool ok = program && error_count(&diags) <= error_count(f->diags);
    if (ok) {
        TryAt t = { line, col, operand_kind, false };
        Iron_Visitor v = { .ctx = &t, .visit_node = try_at_visit, .post_visit = NULL };
        for (int i = 0; i < program->decl_count && !t.found; i++) {
            if (program->decls[i]) iron_ast_walk_source(program->decls[i], &v);
        }
        ok = t.found;
    }
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
    ilsp_document_destroy(tmp);
    return ok;
}

/* ── One match ────────────────────────────────────────────────────── */

/* Does a `try` in front of this expression's own text take all of it? A
 * name, a call, a member or an element chain and an await do (`try` binds
 * like the prefix operators); anything else is put in parentheses. */
static bool binds_as_operand(const Iron_Node *e) {
    switch ((int)e->kind) {
        case IRON_NODE_IDENT:
        case IRON_NODE_CALL:
        case IRON_NODE_METHOD_CALL:
        case IRON_NODE_FIELD_ACCESS:
        case IRON_NODE_INDEX:
        case IRON_NODE_AWAIT:
            return true;
        default:
            return false;
    }
}

static void consider(Finder *f, Iron_MatchStmt *m) {
    if (f->n >= f->cap || f->depth > TRY_STACK_MAX || f->depth < 2) return;
    if (m->is_comptime || m->else_body || m->case_count != 2 || !m->subject) return;
    /* A statement of a block, not the value of something. */
    if (f->stack[f->depth - 2]->kind != IRON_NODE_BLOCK) return;

    Iron_Pattern *ok_pat = result_pattern(m->cases[0], "Ok");
    Iron_Pattern *err_pat = result_pattern(m->cases[1], "Err");
    Iron_MatchCase *ok_case = (Iron_MatchCase *)m->cases[0];
    Iron_MatchCase *err_case = (Iron_MatchCase *)m->cases[1];
    if (!ok_pat || !err_pat) {
        ok_pat = result_pattern(m->cases[1], "Ok");
        err_pat = result_pattern(m->cases[0], "Err");
        ok_case = (Iron_MatchCase *)m->cases[1];
        err_case = (Iron_MatchCase *)m->cases[0];
    }
    if (!ok_pat || !err_pat) return;

    const char *err_name = single_binding(err_pat);
    if (!err_name || !is_err_return(err_case->body, err_name)) return;

    /* The types: a Result on both sides, with one error type. */
    const Iron_Type *st = ((Iron_ExprNode *)m->subject)->resolved_type;
    if (!is_prelude_result(st)) return;
    const Iron_Type *T = st->enu.type_args[0];
    const Iron_Type *E = st->enu.type_args[1];
    const Iron_Type *RE = enclosing_error_type(f);
    if (!RE || T->kind == IRON_TYPE_ERROR || E->kind == IRON_TYPE_ERROR ||
        RE->kind == IRON_TYPE_ERROR || !iron_type_equals(E, RE))
        return;

    /* The Ok arm: `<place> = <binding>`, or nothing for a Void. */
    const char *place = NULL;
    const char *ok_name = single_binding(ok_pat);
    if (ok_name) {
        if (T->kind == IRON_TYPE_VOID || strcmp(ok_name, err_name) == 0) return;
        place = assigned_place(ok_case->body, ok_name, f->arena);
        if (!place) return;
    } else {
        bool empty = false;
        if (T->kind != IRON_TYPE_VOID || !binds_nothing(ok_pat)) return;
        (void)arm_statement(ok_case->body, &empty);
        if (!empty) return;
    }

    /* The text: `match <subject> {` up to the first arm, and the closing
     * brace at the end of the statement. */
    const IronLsp_Document *doc = f->doc;
    size_t start = offset_of(doc, m->span.line, m->span.col);
    size_t last = offset_of(doc, m->span.end_line, m->span.end_col);
    size_t arm = offset_of(doc, m->cases[0]->span.line, m->cases[0]->span.col);
    if (start == SIZE_MAX || last == SIZE_MAX || arm == SIZE_MAX) return;
    if (last >= doc->text_len || start + 5 >= arm || arm >= last) return;
    if (memcmp(doc->text + start, "match", 5) != 0 || is_ident_byte(doc->text[start + 5])) return;
    if (doc->text[last] != '}') return;
    if (has_comment(doc->text + start, last + 1 - start)) return;

    size_t sb = start + 5, se = arm;
    while (se > sb && is_space(doc->text[se - 1])) se--;
    if (se == sb || doc->text[se - 1] != '{') return;
    se--;
    while (se > sb && is_space(doc->text[se - 1])) se--;
    while (sb < se && is_space(doc->text[sb])) sb++;
    if (se == sb || memchr(doc->text + sb, '\n', se - sb)) return;

    bool bare = binds_as_operand(m->subject);
    size_t pl = place ? strlen(place) : 0;
    size_t cap = pl + (se - sb) + 16;
    char *text = (char *)iron_arena_alloc(f->arena, cap, 1);
    if (!text) return;
    size_t o = 0;
    if (place) {
        memcpy(text, place, pl);
        o = pl;
        memcpy(text + o, " = ", 3);
        o += 3;
    }
    size_t try_at = o;
    memcpy(text + o, "try ", 4);
    o += 4;
    if (!bare) text[o++] = '(';
    memcpy(text + o, doc->text + sb, se - sb);
    o += se - sb;
    if (!bare) text[o++] = ')';
    text[o] = '\0';

    if (!edited_document_checks(f, start, last + 1, text, m->span.line,
                                m->span.col + (uint32_t)try_at, m->subject->kind))
        return;

    f->out[f->n].span = m->span;
    f->out[f->n].new_text = text;
    f->n++;
}

/* ── The walk ─────────────────────────────────────────────────────── */

static bool find_visit(Iron_Visitor *v, Iron_Node *n) {
    Finder *f = (Finder *)v->ctx;
    if (f->depth < TRY_STACK_MAX) f->stack[f->depth] = n;
    f->depth++;
    if (n->kind == IRON_NODE_MATCH && n->span.line != 0 &&
        n->span.end_line >= f->first_line && n->span.line <= f->last_line) {
        consider(f, (Iron_MatchStmt *)n);
    }
    return true;
}

static void find_leave(Iron_Visitor *v, Iron_Node *n) {
    (void)n;
    ((Finder *)v->ctx)->depth--;
}

size_t ilsp_try_rewrites(const Iron_Program      *program,
                         struct IronLsp_Document *doc,
                         const Iron_DiagList     *diags,
                         uint32_t                 first_line,
                         uint32_t                 last_line,
                         Iron_Arena              *arena,
                         IronLsp_TryRewrite      *out,
                         size_t                   cap) {
    if (!program || !doc || !doc->text || !arena || !out || cap == 0) return 0;
    Finder *f = (Finder *)calloc(1, sizeof(*f));
    if (!f) return 0;
    f->doc = doc;
    f->diags = diags;
    f->first_line = first_line;
    f->last_line = last_line;
    f->arena = arena;
    f->out = out;
    f->cap = cap;
    Iron_Visitor v = { .ctx = f, .visit_node = find_visit, .post_visit = find_leave };
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->span.line == 0) continue;
        /* The document's own declarations; an instance of a generic
         * repeats its template's spans and is found there. */
        if (d->span.end_line < first_line || d->span.line > last_line) continue;
        if (d->span.filename && doc->uri &&
            !ilsp_nav_same_file(d->span.filename, doc->uri, arena))
            continue;
        f->depth = 0;
        iron_ast_walk_source(d, &v);
    }
    size_t n = f->n;
    free(f);
    /* One action per match: a declaration walked twice gives it twice. */
    size_t kept = 0;
    for (size_t i = 0; i < n; i++) {
        bool dup = false;
        for (size_t k = 0; k < kept && !dup; k++) {
            dup = out[k].span.line == out[i].span.line && out[k].span.col == out[i].span.col;
        }
        if (!dup) out[kept++] = out[i];
    }
    return kept;
}

const char *ilsp_try_rewrite_kind(const char *const *only_kinds, size_t only_n) {
    if (!only_kinds || only_n == 0) return ILSP_REWRITE_TRY_KIND;
    bool quickfix = false;
    for (size_t i = 0; i < only_n; i++) {
        const char *k = only_kinds[i];
        if (!k) continue;
        if (strcmp(k, "refactor") == 0 || strcmp(k, ILSP_REWRITE_TRY_KIND) == 0)
            return ILSP_REWRITE_TRY_KIND;
        if (strcmp(k, "quickfix") == 0) quickfix = true;
    }
    return quickfix ? "quickfix" : NULL;
}
