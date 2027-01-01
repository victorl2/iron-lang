/* diag_fix.c: the fixes of a diagnostic. See diag_fix.h. */
#include "analyzer/diag_fix.h"

#include "analyzer/list_ownership.h"
#include "analyzer/source_text.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
#include "parser/printer.h"
#include "vendor/stb_ds.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    const Iron_Diagnostic *d;
    const Iron_FixSource  *in;
    Src                    src;
    Iron_Arena            *arena;
    Iron_DiagFix          *out;   /* IRON_DIAG_FIX_MAX of them */
    int                    count;
} Ctx;

/* ── Text ────────────────────────────────────────────────────────────────── */

static bool ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static bool blank(char c) { return c == ' ' || c == '\t'; }

static const char *format(Iron_Arena *arena, const char *f, ...) {
    va_list ap, again;
    va_start(ap, f);
    va_copy(again, ap);
    int n = vsnprintf(NULL, 0, f, ap);
    va_end(ap);
    char *s = n < 0 ? NULL : (char *)iron_arena_alloc(arena, (size_t)n + 1, 1);
    if (s) vsnprintf(s, (size_t)n + 1, f, again);
    va_end(again);
    return s;
}

/* The end of `line` without its line break. */
static size_t line_end(const Src *s, uint32_t line) {
    size_t a = line_start(s, line), e = line_next(s, line);
    if (e > a && s->text[e - 1] == '\n') e--;
    if (e > a && s->text[e - 1] == '\r') e--;
    return e;
}

static bool has_line(const Src *s, uint32_t line) { return line > 0 && line <= (uint32_t)s->lines; }

/* Where the span starts. False outside the text. */
static bool span_start(const Src *s, Iron_Span sp, size_t *at) {
    return has_line(s, sp.line) && src_off(s, sp.line, sp.col, at) && *at <= line_end(s, sp.line);
}

/* The bytes of a span, [*a, *b), the end kept on its line. False for a
 * span without an end, or outside the text. */
static bool span_range(const Src *s, Iron_Span sp, size_t *a, size_t *b) {
    if (!span_start(s, sp, a) || !has_line(s, sp.end_line)) return false;
    *b = line_start(s, sp.end_line) + sp.end_col;   /* end_col is the last byte, 1-based */
    size_t e = line_end(s, sp.end_line);
    if (*b > e) *b = e;
    return *b > *a;
}

/* The indentation of the first line of [from, to) that is not blank, or 4. */
static size_t body_indent(const Src *s, uint32_t from, uint32_t to) {
    for (uint32_t l = from; l < to && has_line(s, l); l++) {
        size_t n = indent_of(s, l);
        if (line_start(s, l) + n < line_end(s, l)) return n;
    }
    return 4;
}

/* ── A fix ───────────────────────────────────────────────────────────────── */

static Iron_FixEdit edit(const Ctx *c, size_t start, size_t end, const char *text) {
    Iron_FixEdit e;
    memset(&e, 0, sizeof(e));
    e.file = c->d->span.filename;
    e.start = start;
    e.end = end;
    e.new_text = text;
    pos_of(&c->src, start, &e.line, &e.col);
    pos_of(&c->src, end, &e.end_line, &e.end_col);
    return e;
}

static void add_edits(Ctx *c, const char *title, bool preferred, const char *kind,
                      const Iron_FixEdit *edits, int n) {
    if (!title || c->count == IRON_DIAG_FIX_MAX) return;
    Iron_FixEdit *copy = (Iron_FixEdit *)iron_arena_alloc(
        c->arena, sizeof(Iron_FixEdit) * (size_t)n, _Alignof(Iron_FixEdit));
    if (!copy) return;
    for (int i = 0; i < n; i++) {
        if (!edits[i].new_text) return;
        copy[i] = edits[i];
    }
    Iron_DiagFix *f = &c->out[c->count++];
    memset(f, 0, sizeof(*f));
    f->kind = kind;
    f->title = title;
    f->edits = copy;
    f->edit_count = n;
    f->preferred = preferred;
}

/* A fix of one edit. */
static void add(Ctx *c, const char *title, bool preferred, size_t start, size_t end,
                const char *text) {
    if (!text) return;
    Iron_FixEdit e = edit(c, start, end, text);
    add_edits(c, title, preferred, start == end ? "insert" : *text ? "replace" : "remove", &e, 1);
}

/* ── The tree ────────────────────────────────────────────────────────────── */

static bool same_file(const char *a, const char *b) {
    return !a || !b || a == b || strcmp(a, b) == 0;
}

/* Does the declaration hold the line of the diagnostic? */
static bool holds(const Iron_Node *n, const Iron_Diagnostic *d) {
    return same_file(n->span.filename, d->span.filename) && d->span.line >= n->span.line &&
           d->span.line <= n->span.end_line;
}

/* The object the diagnostic is in. */
static const Iron_ObjectDecl *object_at(const Ctx *c) {
    const Iron_Program *p = c->in->program;
    for (int i = 0; p && i < p->decl_count; i++) {
        const Iron_Node *n = p->decls[i];
        if (n && n->kind == IRON_NODE_OBJECT_DECL && holds(n, c->d) &&
            has_line(&c->src, n->span.end_line))
            return (const Iron_ObjectDecl *)n;
    }
    return NULL;
}

/* The function or method the diagnostic is in, and its body. */
static const Iron_Node *function_at(const Ctx *c, const Iron_Node **body) {
    const Iron_Program *p = c->in->program;
    for (int i = 0; p && i < p->decl_count; i++) {
        const Iron_Node *n = p->decls[i];
        if (!n || (n->kind != IRON_NODE_METHOD_DECL && n->kind != IRON_NODE_FUNC_DECL) ||
            !holds(n, c->d))
            continue;
        *body = n->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)n)->body
                                                 : ((const Iron_FuncDecl *)n)->body;
        return n;
    }
    return NULL;
}

/* The tokens of the lines [from, to]; stb_ds, NULL when there are none. A
 * token's place in the file is token_at(). */
static Iron_Token *tokens_of(const Ctx *c, uint32_t from, uint32_t to) {
    if (!has_line(&c->src, from)) return NULL;
    if (!has_line(&c->src, to)) to = (uint32_t)c->src.lines;
    size_t a = line_start(&c->src, from), b = line_next(&c->src, to);
    char *slice = iron_arena_strdup(c->arena, c->src.text + a, b - a);
    if (!slice) return NULL;
    Iron_DiagList diags = iron_diaglist_create();
    Iron_Lexer lexer = iron_lexer_create(slice, "<fix>", c->arena, &diags);
    Iron_Token *tokens = iron_lex_all(&lexer);
    iron_diaglist_free(&diags);
    return tokens;
}

static bool token_at(const Ctx *c, uint32_t from, const Iron_Token *t, size_t *at) {
    return src_off(&c->src, from + t->line - 1, t->col, at);
}

/* The last line of a signature that starts at `n`. */
static uint32_t signature_end(const Iron_Node *n, const Iron_Node *body) {
    return body && body->span.line ? body->span.line : n->span.line + 4;
}

/* Take `readonly` out of the signature of the function around the
 * diagnostic. */
static bool drop_readonly(Ctx *c, const char *title) {
    const Iron_Node *body = NULL, *fn = function_at(c, &body);
    if (!fn) return false;
    Iron_Token *t = tokens_of(c, fn->span.line, signature_end(fn, body));
    bool found = false;
    for (ptrdiff_t i = 0; i < arrlen(t) && !found; i++) {
        size_t a;
        if (t[i].kind != IRON_TOK_READONLY || !token_at(c, fn->span.line, &t[i], &a)) continue;
        size_t b = a + t[i].len;
        while (b < c->src.len && blank(c->src.text[b])) b++;
        add(c, title, false, a, b, "");
        found = true;
    }
    arrfree(t);
    return found;
}

/* ── One function for each code ──────────────────────────────────────────── */

/* E0176: `x = 10` with no binding `x`. */
static void missing_val_var(Ctx *c) {
    size_t at;
    if (span_start(&c->src, c->d->span, &at)) add(c, "Add 'val'", true, at, at, "val ");
}

/* E0177: the span ends on the last token of the signature. A type after it
 * (`func(Int) Int`) is the result without its arrow, not a missing one. */
static void function_type_return(Ctx *c) {
    size_t a, b;
    if (!span_range(&c->src, c->d->span, &a, &b)) return;
    size_t next = b;
    while (next < c->src.len && blank(c->src.text[next])) next++;
    if (next < c->src.len && (ident_char(c->src.text[next]) || strchr("[*(", c->src.text[next])))
        return;
    add(c, "Insert ' -> Void'", true, b, b, " -> Void");
}

/* E0200: the help reads "did you mean 'name'?"; the replacement is the
 * quoted name. A bare identifier is taken too, any other help is advice. */
static void undefined_var(Ctx *c) {
    static const char prefix[] = "did you mean '";
    const char *name = c->d->suggestion;
    if (!name || !*name) return;
    size_t n = strlen(name);
    if (strncmp(name, prefix, sizeof(prefix) - 1) == 0) {
        name += sizeof(prefix) - 1;
        const char *q = strchr(name, '\'');
        if (!q || q == name) return;
        n = (size_t)(q - name);
    } else {
        for (size_t i = 0; i < n; i++)
            if (!ident_char(name[i])) return;
    }
    size_t a, b;
    if (!span_range(&c->src, c->d->span, &a, &b)) return;
    name = iron_arena_strdup(c->arena, name, n);
    add(c, format(c->arena, "Replace with '%s'", name ? name : ""), true, a, b, name);
}

/* E0238: a readonly method writes to self. */
static void readonly_write_self(Ctx *c) {
    size_t a, b;
    if (drop_readonly(c, "Remove 'readonly' modifier") && span_range(&c->src, c->d->span, &a, &b))
        add(c, "Remove offending write", false, a, b, "");
}

/* E0239: a readonly method calls a method that is not. The callee can be
 * marked when it is written in the same file and not marked already. */
static void readonly_calls_mutating(Ctx *c) {
    if (!drop_readonly(c, "Drop 'readonly' from caller")) return;
    /* The name before the first `(` from the line of the call on. */
    uint32_t last = c->d->span.end_line ? c->d->span.end_line : c->d->span.line;
    Iron_Token *t = tokens_of(c, c->d->span.line, last + 1);
    const char *callee = NULL;
    for (ptrdiff_t i = 1; i < arrlen(t) && !callee; i++)
        if (t[i].kind == IRON_TOK_LPAREN && t[i - 1].kind == IRON_TOK_IDENTIFIER)
            callee = t[i - 1].value;
    arrfree(t);
    const Iron_MethodDecl *m = NULL;
    const Iron_Program *p = c->in->program;
    for (int i = 0; callee && i < p->decl_count && !m; i++) {
        const Iron_Node *n = p->decls[i];
        if (n && n->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)n)->method_name &&
            strcmp(((const Iron_MethodDecl *)n)->method_name, callee) == 0)
            m = (const Iron_MethodDecl *)n;
    }
    const char *file = m ? m->span.filename : NULL;
    if (!file || !same_file(file, c->d->span.filename) || strncmp(file, "stdlib://", 9) == 0 ||
        iron_stdlib_origin_classify(file) == 1)
        return;
    t = tokens_of(c, m->span.line, signature_end((const Iron_Node *)m, m->body));
    for (ptrdiff_t i = 0; i < arrlen(t); i++) {
        size_t at;
        if (t[i].kind != IRON_TOK_FUNC) continue;
        if ((i == 0 || t[i - 1].kind != IRON_TOK_READONLY) &&
            token_at(c, m->span.line, &t[i], &at))
            add(c, "Mark callee as 'readonly'", false, at, at, "readonly ");
        break;
    }
    arrfree(t);
}

/* The `init` written in the object. */
static const Iron_MethodDecl *init_of(const Ctx *c, const Iron_ObjectDecl *od) {
    const Iron_Program *p = c->in->program;
    for (int i = 0; i < p->decl_count; i++) {
        const Iron_MethodDecl *m = (const Iron_MethodDecl *)p->decls[i];
        if (m && m->kind == IRON_NODE_METHOD_DECL && m->is_init && m->type_name && od->name &&
            strcmp(m->type_name, od->name) == 0 &&
            same_file(m->span.filename, od->span.filename) && m->span.line >= od->span.line &&
            m->span.end_line <= od->span.end_line)
            return m;
    }
    return NULL;
}

/* The indentation of the declarations in an object. */
static size_t member_indent(const Ctx *c, const Iron_ObjectDecl *od) {
    size_t n = body_indent(&c->src, od->span.line + 1, od->span.end_line);
    return n == 0 || n > 64 ? 4 : n;
}

/* E0262: `var x: T = expr` in an object. The default goes, and the
 * assignment moves to the end of `init`, or to a new one. */
static void inline_default(Ctx *c) {
    const Iron_ObjectDecl *od = object_at(c);
    const Iron_Field *f = NULL;
    for (int i = 0; od && i < od->field_count && !f; i++) {
        const Iron_Field *x = (const Iron_Field *)od->fields[i];
        if (!x || x->kind != IRON_NODE_FIELD) continue;
        /* The span of the field ends at its type; the `=` the diagnostic
         * points at may be on the line after. */
        uint32_t last = x->span.end_line ? x->span.end_line + 1 : x->span.line;
        if (c->d->span.line >= x->span.line && c->d->span.line <= last) f = x;
    }
    if (!f || !f->name || !f->type_ann) return;
    uint32_t last = (f->span.end_line ? f->span.end_line : f->span.line) + 4;
    Iron_Token *t = tokens_of(c, f->span.line, last);
    size_t eq = 0;
    uint32_t eq_line = 0;
    for (ptrdiff_t i = 0; i < arrlen(t) && !eq_line; i++)
        if (t[i].kind == IRON_TOK_ASSIGN && token_at(c, f->span.line, &t[i], &eq))
            eq_line = f->span.line + t[i].line - 1;
    arrfree(t);
    /* The expression is taken to the end of its line, so nothing of the
     * object may follow it there. */
    if (!eq_line || eq_line >= od->span.end_line) return;
    const char *text = c->src.text;
    size_t start = eq, end = line_end(&c->src, eq_line), rhs = eq + 1, rhs_end = end;
    while (start > line_start(&c->src, eq_line) && blank(text[start - 1])) start--;
    while (rhs < rhs_end && blank(text[rhs])) rhs++;
    while (rhs_end > rhs && blank(text[rhs_end - 1])) rhs_end--;
    if (rhs == rhs_end) return;

    int outer = (int)member_indent(c, od), inner = outer + 4, n = (int)(rhs_end - rhs);
    Iron_FixEdit e[2];
    e[0] = edit(c, start, end, "");
    const Iron_MethodDecl *init = init_of(c, od);
    if (init && init->body) {
        uint32_t close = init->body->span.end_line;
        if (!has_line(&c->src, close) || close == init->body->span.line) return;
        size_t at = line_start(&c->src, close);
        e[1] = edit(c, at, at, format(c->arena, "%*sself.%s = %.*s\n", inner, "", f->name, n,
                                      text + rhs));
    } else {
        const char *type = iron_print_ast(f->type_ann, NULL, c->arena);
        if (!type) return;
        size_t at = line_start(&c->src, od->span.line + 1);
        e[1] = edit(c, at, at, format(c->arena, "%*sinit(%s: %s) {\n%*sself.%s = %.*s\n%*s}\n",
                                      outer, "", f->name, type, inner, "", f->name, n, text + rhs,
                                      outer, ""));
    }
    add_edits(c, "Move default into init(...)", true, "move", e, 2);
}

/* E0264: an object whose fields nothing initializes. */
static void object_no_init(Ctx *c) {
    const Iron_ObjectDecl *od = object_at(c);
    if (!od) return;
    int outer = (int)member_indent(c, od);
    const char *params = "", *body = "";
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (!f || f->kind != IRON_NODE_FIELD) continue;
        if (!f->name || !f->type_ann) return;   /* the parser recovered from an error */
        const char *type = iron_print_ast(f->type_ann, NULL, c->arena);
        const char *suffix = iron_init_copy_suffix(f);
        if (!type || !suffix) return;
        params = format(c->arena, "%s%s%s: %s", params, *params ? ", " : "", f->name, type);
        if (!params) return;
        body = format(c->arena, "%s%*sself.%s = %s%s\n", body, outer + 4, "", f->name, f->name,
                      suffix);
        if (!body) return;
    }
    /* Before the closing brace, which may share its line with a field. */
    size_t close;
    if (!*params || !src_off(&c->src, od->span.end_line, od->span.end_col, &close) ||
        close >= c->src.len || c->src.text[close] != '}')
        return;
    size_t start = line_start(&c->src, od->span.end_line);
    bool shares = close > start + indent_of(&c->src, od->span.end_line);
    size_t at = shares ? close : start;
    add(c, "Synthesize default init(...)", true, at, at,
        format(c->arena, "%s%*sinit(%s) {\n%s%*s}\n", shares ? "\n" : "", outer, "", params, body,
               outer, ""));
}

/* A number, a quoted string, true or false. */
static bool is_literal(const char *t) {
    size_t n = strlen(t);
    if ((n >= 2 && t[0] == '"' && t[n - 1] == '"') || !strcmp(t, "true") || !strcmp(t, "false"))
        return true;
    for (size_t i = 0; i < n; i++)
        if (!((t[i] >= '0' && t[i] <= '9') || t[i] == '.' || t[i] == '_' ||
              (i == 0 && t[i] == '-')))
            return false;
    return n > 0;
}

/* E0292: a literal of another type. The help is the literal to write, or
 * advice on how to convert, which is no replacement. */
static void literal_type(Ctx *c) {
    size_t a, b;
    if (c->d->suggestion && is_literal(c->d->suggestion) &&
        span_range(&c->src, c->d->span, &a, &b))
        add(c, format(c->arena, "Change literal to '%s'", c->d->suggestion), false, a, b,
            c->d->suggestion);
}

/* E0293: the help is the `return` to write when the type has a zero, and
 * otherwise a pattern or advice. The span is the body. */
static void missing_return(Ctx *c) {
    const char *s = c->d->suggestion;
    const Iron_Span sp = c->d->span;
    if (!s || strncmp(s, "return ", 7) != 0 || !is_literal(s + 7)) return;
    if (!has_line(&c->src, sp.line) || !has_line(&c->src, sp.end_line) || sp.end_line == sp.line)
        return;
    size_t at = line_start(&c->src, sp.end_line);
    int indent = (int)body_indent(&c->src, sp.line + 1, sp.end_line);
    add(c, format(c->arena, "Insert '%s'", s), false, at, at,
        format(c->arena, "%*s%s\n", indent, "", s));
}

/* E0328: an implicit copy. The message quotes the expression; the copy goes
 * after it when the text of the span starts with it. A capture has no
 * expression to copy, and an optional value has no `copy`. */
static void implicit_copy(Ctx *c) {
    const char *m = c->d->message;
    if (!m || strncmp(m, "nullable", 8) == 0 ||
        (!strstr(m, "cannot be copied implicitly") && !strstr(m, "cannot be duplicated implicitly")))
        return;
    const char *open = strchr(m, '\''), *close = open ? strchr(open + 1, '\'') : NULL;
    size_t at;
    if (!close || close == open + 1 || !span_start(&c->src, c->d->span, &at)) return;
    size_t n = (size_t)(close - open - 1);
    if (n > c->src.len - at || memcmp(c->src.text + at, open + 1, n) != 0) return;
    add(c, "Copy with .copy()", false, at + n, at + n, ".copy()");
}

/* W0606: the span is the heap expression; the binding it initializes is the
 * last `val` or `var` before it on the line. */
static void forgotten_free(Ctx *c) {
    size_t a, b;
    if (!span_range(&c->src, c->d->span, &a, &b)) return;
    const char *text = c->src.text;
    size_t line = line_start(&c->src, c->d->span.line), name = 0, name_end = 0;
    for (size_t i = line; i + 4 <= a; i++) {
        if ((i > line && ident_char(text[i - 1])) ||
            (strncmp(text + i, "val ", 4) != 0 && strncmp(text + i, "var ", 4) != 0))
            continue;
        size_t j = i + 4;
        while (j < a && text[j] == ' ') j++;
        size_t k = j;
        while (k < a && ident_char(text[k])) k++;
        if (k > j) { name = j; name_end = k; }
    }
    uint32_t last = c->d->span.end_line;
    if (name_end == name || !has_line(&c->src, last + 1)) return;
    /* The statement must end with its line for another to follow on the
     * next. */
    for (size_t i = b; i < line_end(&c->src, last); i++) {
        if (text[i] == '/' && text[i + 1] == '/') break;
        if (!blank(text[i])) return;
    }
    int n = (int)(name_end - name), indent = (int)indent_of(&c->src, c->d->span.line);
    size_t at = line_start(&c->src, last + 1);
    add(c, format(c->arena, "Insert 'defer free %.*s'", n, text + name), true, at, at,
        format(c->arena, "%.*sdefer free %.*s\n", indent, text + line, n, text + name));
}

/* W0611: the line goes, and the blank line after it, which separated the
 * imports from the rest. */
static void unused_import(Ctx *c) {
    uint32_t l = c->d->span.line;
    if (!has_line(&c->src, l)) return;
    /* A declaration can share its line with another one. */
    size_t a, b;
    if (!span_range(&c->src, c->d->span, &a, &b)) return;
    size_t after = b;
    while (after < line_end(&c->src, c->d->span.end_line) && blank(c->src.text[after])) after++;
    if (a != line_start(&c->src, l) + indent_of(&c->src, l) ||
        after < line_end(&c->src, c->d->span.end_line) || c->d->span.end_line != l) {
        add(c, "Remove unused import", false, a, after, "");
        return;
    }
    size_t end = line_next(&c->src, l);
    if (has_line(&c->src, l + 1) && line_next(&c->src, l + 1) > end) {
        size_t i = end;
        while (i < line_end(&c->src, l + 1) && blank(c->src.text[i])) i++;
        if (i == line_end(&c->src, l + 1)) end = line_next(&c->src, l + 1);
    }
    add(c, "Remove unused import", false, line_start(&c->src, l), end, "");
}

/* W0612: the help is the text of the value the cast is around. */
static void redundant_cast(Ctx *c) {
    size_t a, b;
    if (c->d->suggestion && span_range(&c->src, c->d->span, &a, &b))
        add(c, "Remove redundant cast", false, a, b, c->d->suggestion);
}

/* W0613: the span starts at the `var`. */
static void unused_var(Ctx *c) {
    size_t at;
    if (!span_start(&c->src, c->d->span, &at) || c->src.len - at < 4 ||
        memcmp(c->src.text + at, "var", 3) != 0 || ident_char(c->src.text[at + 3]))
        return;
    add(c, "Drop 'var' modifier", true, at, at + 3, "val");
}

/* E0820: memory reached through a readonly parameter is changed. */
static void readonly_memory(Ctx *c) {
    const Iron_Node *body = NULL, *fn = function_at(c, &body);
    if (!fn || !body || !drop_readonly(c, "Remove 'readonly'")) return;
    /* The body becomes a call of a helper the author writes. */
    if (body->span.end_line < body->span.line + 2 || !has_line(&c->src, body->span.end_line))
        return;
    bool method = fn->kind == IRON_NODE_METHOD_DECL;
    const char *name = method ? ((const Iron_MethodDecl *)fn)->method_name
                              : ((const Iron_FuncDecl *)fn)->name;
    int count = method ? ((const Iron_MethodDecl *)fn)->param_count
                       : ((const Iron_FuncDecl *)fn)->param_count;
    Iron_Node **params = method ? ((const Iron_MethodDecl *)fn)->params
                                : ((const Iron_FuncDecl *)fn)->params;
    const char *param = count > 0 && params[0] && params[0]->kind == IRON_NODE_PARAM
                            ? ((const Iron_Param *)params[0])->name : NULL;
    if (!name) return;
    add(c, "Extract mutating block into helper", false, line_start(&c->src, body->span.line + 1),
        line_end(&c->src, body->span.end_line - 1),
        format(c->arena, "    return %s_impl(%s)", name, param ? param : ""));
}

/* ── The table ───────────────────────────────────────────────────────────── */

static const struct {
    int code;
    void (*fix)(Ctx *c);
} FIXES[] = {
    { IRON_ERR_MISSING_VAL_VAR, missing_val_var },
    { IRON_ERR_FUNC_TYPE_RETURN, function_type_return },
    { IRON_ERR_UNDEFINED_VAR, undefined_var },
    { IRON_ERR_READONLY_WRITE_SELF, readonly_write_self },
    { IRON_ERR_READONLY_CALLS_MUTATING, readonly_calls_mutating },
    { IRON_ERR_V3_INLINE_DEFAULT, inline_default },
    { IRON_ERR_V3_NO_INIT, object_no_init },
    { IRON_ERR_TYPE_MISMATCH_LITERAL, literal_type },
    { IRON_ERR_MISSING_RETURN, missing_return },
    { IRON_ERR_LIST_IMPLICIT_COPY, implicit_copy },
    { IRON_WARN_FORGOTTEN_FREE, forgotten_free },
    { IRON_WARN_UNUSED_IMPORT, unused_import },
    { IRON_WARN_REDUNDANT_CAST, redundant_cast },
    { IRON_WARN_UNUSED_VAR, unused_var },
    { IRON_ERR_READONLY_MEMORY, readonly_memory },
};

bool iron_diag_fix_known(int code) {
    if (iron_borrow_rule_of_code(code)) return true;
    for (size_t i = 0; i < sizeof(FIXES) / sizeof(FIXES[0]); i++)
        if (FIXES[i].code == code) return true;
    return false;
}

int iron_diag_fixes(const Iron_Diagnostic *d, const Iron_FixSource *src, Iron_Arena *arena,
                    Iron_DiagFix **out, Iron_BorrowFixStats *stats) {
    if (!out) return 0;
    *out = NULL;
    if (!d || !src || !src->text || !arena || !iron_diag_fix_known(d->code) || !d->span.line)
        return 0;
    if (iron_borrow_rule_of_code(d->code)) {
        int n = iron_borrow_fixes(d, src->diags, src->program, src->borrow, src->text, src->len,
                                  src->recheck, src->ctx, arena, out, stats);
        /* The rest are ranked after the first, or change something the
         * author has to agree to. */
        if (n > 0)
            (*out)[0].preferred = strcmp((*out)[0].behaviour, IRON_FIX_KEEPS_BEHAVIOUR) == 0;
        return n;
    }
    Ctx c = { d, src, { 0 }, arena, NULL, 0 };
    c.out = (Iron_DiagFix *)iron_arena_alloc(arena, sizeof(Iron_DiagFix) * IRON_DIAG_FIX_MAX,
                                             _Alignof(Iron_DiagFix));
    if (!c.out || !src_init(&c.src, src->text, src->len, arena)) return 0;
    for (size_t i = 0; i < sizeof(FIXES) / sizeof(FIXES[0]); i++)
        if (FIXES[i].code == d->code) FIXES[i].fix(&c);
    *out = c.out;
    return c.count;
}
