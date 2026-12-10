/* borrow_fix.c — verified fixes for borrow-check errors (#1126), and the
 * JSON form of a diagnostic. See borrow_fix.h. */
#include "analyzer/borrow_fix.h"
#include "analyzer/borrow_alloc.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

/* ── The text of the file ────────────────────────────────────────────────── */

typedef struct {
    const char *text;
    size_t      len;
    size_t     *starts;   /* offset of each line; starts[0] = 0 */
    int         lines;
} Src;

static bool src_init(Src *s, const char *text, size_t len, Iron_Arena *arena) {
    s->text = text;
    s->len = len;
    int lines = 1;
    for (size_t i = 0; i < len; i++)
        if (text[i] == '\n') lines++;
    s->starts = (size_t *)iron_arena_alloc(arena, sizeof(size_t) * (size_t)(lines + 1),
                                           _Alignof(size_t));
    if (!s->starts) return false;
    int at = 0;
    s->starts[at++] = 0;
    for (size_t i = 0; i < len; i++)
        if (text[i] == '\n') s->starts[at++] = i + 1;
    s->starts[at] = len;   /* one past the last line */
    s->lines = lines;
    return true;
}

/* Offset of (line, col), both 1-based; col may be one past the line. */
static bool src_off(const Src *s, uint32_t line, uint32_t col, size_t *out) {
    if (line == 0 || (int)line > s->lines || col == 0) return false;
    size_t off = s->starts[line - 1] + (col - 1);
    if (off > s->len) return false;
    *out = off;
    return true;
}

/* Offset of the start of `line` and of the line after it. */
static size_t line_start(const Src *s, uint32_t line) {
    return s->starts[line - 1];
}
static size_t line_next(const Src *s, uint32_t line) {
    return (int)line < s->lines ? s->starts[line] : s->len;
}

static void pos_of(const Src *s, size_t off, uint32_t *line, uint32_t *col) {
    int lo = 0, hi = s->lines - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (s->starts[mid] <= off) lo = mid;
        else hi = mid - 1;
    }
    *line = (uint32_t)lo + 1;
    *col = (uint32_t)(off - s->starts[lo]) + 1;
}

/* The leading blanks of `line`. */
static size_t indent_of(const Src *s, uint32_t line) {
    size_t a = line_start(s, line), n = 0;
    while (a + n < s->len && (s->text[a + n] == ' ' || s->text[a + n] == '\t')) n++;
    return n;
}

/* Only blanks on `line` before column `col`. */
static bool blank_before(const Src *s, uint32_t line, uint32_t col) {
    size_t a = line_start(s, line);
    for (size_t i = a; i < a + (col - 1) && i < s->len; i++)
        if (s->text[i] != ' ' && s->text[i] != '\t') return false;
    return true;
}

/* Only blanks, or a line comment, on `line` after column `col` (the last
 * byte of something). */
static bool blank_after(const Src *s, uint32_t line, uint32_t col) {
    size_t i = line_start(s, line) + col, end = line_next(s, line);
    for (; i < end && i < s->len; i++) {
        char c = s->text[i];
        if (c == '\n' || c == '\r') return true;
        if (c == '/' && i + 1 < end && s->text[i + 1] == '/') return true;
        if (c != ' ' && c != '\t') return false;
    }
    return true;
}

static char *dup_range(Iron_Arena *arena, const char *p, size_t n) {
    return iron_arena_strdup(arena, p, n);
}

static const char *fmt(Iron_Arena *arena, const char *f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    vsnprintf(buf, sizeof(buf), f, ap);
    va_end(ap);
    return iron_arena_strdup(arena, buf, strlen(buf));
}

/* The text of a node on one line, trimmed, for a title ("free buf"). */
static const char *node_text(const Src *s, const Iron_Node *n, Iron_Arena *arena) {
    size_t a, b;
    if (!src_off(s, n->span.line, n->span.col, &a)) return "?";
    uint32_t el = n->span.end_line ? n->span.end_line : n->span.line;
    uint32_t ec = n->span.end_line ? n->span.end_col : n->span.col;
    if (!src_off(s, el, ec + 1, &b) || b < a) return "?";
    for (size_t i = a; i < b; i++)
        if (s->text[i] == '\n') { b = i; break; }
    while (b > a && isspace((unsigned char)s->text[b - 1])) b--;
    if (b - a > 60) b = a + 60;
    return dup_range(arena, s->text + a, b - a);
}

/* ── The tree ────────────────────────────────────────────────────────────── */

static bool same_file(const char *a, const char *b) {
    return !a || !b || a == b || strcmp(a, b) == 0;
}

static uint32_t end_line_of(Iron_Span s) { return s.end_line ? s.end_line : s.line; }
static uint32_t end_col_of(Iron_Span s) { return s.end_line ? s.end_col : s.col; }

/* Does `outer` contain `inner`? */
static bool contains(Iron_Span outer, Iron_Span inner) {
    if (outer.line == 0 || inner.line == 0 || !same_file(outer.filename, inner.filename))
        return false;
    if (inner.line < outer.line || (inner.line == outer.line && inner.col < outer.col))
        return false;
    uint32_t oel = end_line_of(outer), oec = end_col_of(outer);
    uint32_t iel = end_line_of(inner), iec = end_col_of(inner);
    if (iel > oel || (iel == oel && iec > oec)) return false;
    return true;
}

static uint64_t span_size(Iron_Span s) {
    return ((uint64_t)(end_line_of(s) - s.line) << 20) + (uint64_t)end_col_of(s) -
           (uint64_t)(s.line == end_line_of(s) ? s.col : 0);
}

typedef struct {
    Iron_Block **blocks;     /* stb-style: grown by hand */
    int          count, cap;
    Iron_Node  **owners;     /* the statement whose body the block is, NULL for a bare one */
    Iron_Node  **fors;       /* every `for`, for B3 */
    int          for_count, for_cap;
    Iron_Node  **loops;      /* every loop statement */
    int          loop_count, loop_cap;
    Iron_Arena  *arena;
    Iron_Node   *current_owner;
} Tree;

static void push_node(Iron_Node ***arr, int *count, int *cap, Iron_Node *n, Iron_Arena *arena) {
    if (*count == *cap) {
        int ncap = *cap ? *cap * 2 : 16;
        Iron_Node **grown = (Iron_Node **)iron_arena_alloc(arena, sizeof(Iron_Node *) * (size_t)ncap,
                                                           _Alignof(Iron_Node *));
        if (!grown) return;
        if (*count) memcpy(grown, *arr, sizeof(Iron_Node *) * (size_t)*count);
        *arr = grown;
        *cap = ncap;
    }
    (*arr)[(*count)++] = n;
}

static Iron_Node *body_owner_of(Iron_Node *n, Iron_Node *block) {
    switch ((int)n->kind) {
        case IRON_NODE_IF: {
            Iron_IfStmt *x = (Iron_IfStmt *)n;
            if (x->body == block || x->else_body == block) return n;
            for (int i = 0; i < x->elif_count; i++)
                if (x->elif_bodies[i] == block) return n;
            return NULL;
        }
        case IRON_NODE_WHILE: return ((Iron_WhileStmt *)n)->body == block ? n : NULL;
        case IRON_NODE_FOR: return ((Iron_ForStmt *)n)->body == block ? n : NULL;
        case IRON_NODE_IN_ARENA: return ((Iron_InArenaBlock *)n)->body == block ? n : NULL;
        default: return NULL;
    }
}

static bool tree_visit(Iron_Visitor *v, Iron_Node *n) {
    Tree *t = (Tree *)v->ctx;
    if (n->kind == IRON_NODE_BLOCK) {
        if (t->count == t->cap) {
            int ncap = t->cap ? t->cap * 2 : 16;
            Iron_Block **b = (Iron_Block **)iron_arena_alloc(t->arena, sizeof(*b) * (size_t)ncap,
                                                             _Alignof(Iron_Block *));
            Iron_Node **o = (Iron_Node **)iron_arena_alloc(t->arena, sizeof(*o) * (size_t)ncap,
                                                           _Alignof(Iron_Node *));
            if (!b || !o) return true;
            if (t->count) {
                memcpy(b, t->blocks, sizeof(*b) * (size_t)t->count);
                memcpy(o, t->owners, sizeof(*o) * (size_t)t->count);
            }
            t->blocks = b;
            t->owners = o;
            t->cap = ncap;
        }
        t->blocks[t->count] = (Iron_Block *)n;
        t->owners[t->count] = NULL;
        t->count++;
    }
    if (n->kind == IRON_NODE_FOR) push_node(&t->fors, &t->for_count, &t->for_cap, n, t->arena);
    if (n->kind == IRON_NODE_FOR || n->kind == IRON_NODE_WHILE)
        push_node(&t->loops, &t->loop_count, &t->loop_cap, n, t->arena);
    return true;
}

static void tree_build(Tree *t, Iron_Node *root, Iron_Arena *arena) {
    memset(t, 0, sizeof(*t));
    t->arena = arena;
    Iron_Visitor v = { t, tree_visit, NULL };
    iron_ast_walk(root, &v);
    /* Which statement each block is the body of. */
    for (int i = 0; i < t->count; i++) {
        for (int j = 0; j < t->count && !t->owners[i]; j++) {
            Iron_Block *p = t->blocks[j];
            for (int k = 0; k < p->stmt_count && !t->owners[i]; k++)
                if (p->stmts[k]) t->owners[i] = body_owner_of(p->stmts[k], (Iron_Node *)t->blocks[i]);
        }
    }
}

/* A statement and where it sits. */
typedef struct {
    Iron_Node  *stmt;
    Iron_Block *block;
    int         index;
} Place;

/* The innermost statement of a block that contains `span`. */
static bool stmt_at(const Tree *t, Iron_Span span, Place *out) {
    bool found = false;
    uint64_t best = UINT64_MAX;
    for (int i = 0; i < t->count; i++) {
        Iron_Block *b = t->blocks[i];
        for (int k = 0; k < b->stmt_count; k++) {
            Iron_Node *s = b->stmts[k];
            if (!s || !contains(s->span, span)) continue;
            uint64_t size = span_size(s->span);
            if (size <= best) {
                best = size;
                *out = (Place){ s, b, k };
                found = true;
            }
        }
    }
    return found;
}

/* The statement of `block` that contains `span`. */
static int index_in(const Iron_Block *block, Iron_Span span) {
    for (int k = 0; k < block->stmt_count; k++)
        if (block->stmts[k] && contains(block->stmts[k]->span, span)) return k;
    return -1;
}

/* The block whose statements include `stmt` (as a direct child). */
static bool parent_of(const Tree *t, const Iron_Node *stmt, Place *out) {
    for (int i = 0; i < t->count; i++) {
        Iron_Block *b = t->blocks[i];
        for (int k = 0; k < b->stmt_count; k++)
            if (b->stmts[k] == stmt) { *out = (Place){ (Iron_Node *)stmt, b, k }; return true; }
    }
    return false;
}

/* How many loops enclose `n` within the function. */
static int loop_depth(const Tree *t, const Iron_Node *n) {
    int d = 0;
    for (int i = 0; i < t->loop_count; i++)
        if (t->loops[i] != n && contains(t->loops[i]->span, n->span)) d++;
    return d;
}

/* The function or method of `program` whose declaration holds `span`. */
static Iron_Node *unit_at(Iron_Program *program, Iron_Span span) {
    Iron_Node *best = NULL;
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    for (int i = 0; i < total; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || (d->kind != IRON_NODE_FUNC_DECL && d->kind != IRON_NODE_METHOD_DECL)) continue;
        if (!contains(d->span, span)) continue;
        if (!best || span_size(d->span) < span_size(best->span)) best = d;
    }
    return best;
}

static const Iron_DiagStep *step_of(const Iron_Diagnostic *d, const char *role) {
    for (int i = 0; i < d->step_count; i++)
        if (strcmp(d->steps[i].role, role) == 0) return &d->steps[i];
    return NULL;
}

/* ── Candidates ──────────────────────────────────────────────────────────── */

typedef struct {
    Iron_BorrowFix fix;
    int            group;   /* candidates of one group are alternatives: the first that
                               passes is offered, the others are not tried */
} Candidate;

typedef struct {
    Candidate   *items;
    int          count, cap;
    Iron_Arena  *arena;
    const Src   *src;
    const char  *file;
    int          next_group;
} Cands;

static Iron_FixEdit edit_at(const Cands *c, size_t start, size_t end, const char *text) {
    Iron_FixEdit e;
    memset(&e, 0, sizeof(e));
    e.file = c->file;
    e.start = start;
    e.end = end;
    e.new_text = text;
    pos_of(c->src, start, &e.line, &e.col);
    pos_of(c->src, end, &e.end_line, &e.end_col);
    return e;
}

static void add(Cands *c, const char *kind, const char *title, const char *effect, int cost,
                const Iron_FixEdit *edits, int n, int group) {
    if (c->count == c->cap) {
        int ncap = c->cap ? c->cap * 2 : 8;
        Candidate *grown = (Candidate *)iron_arena_alloc(c->arena, sizeof(Candidate) * (size_t)ncap,
                                                         _Alignof(Candidate));
        if (!grown) return;
        if (c->count) memcpy(grown, c->items, sizeof(Candidate) * (size_t)c->count);
        c->items = grown;
        c->cap = ncap;
    }
    Iron_FixEdit *copy = (Iron_FixEdit *)iron_arena_alloc(c->arena, sizeof(Iron_FixEdit) * (size_t)n,
                                                          _Alignof(Iron_FixEdit));
    if (!copy) return;
    memcpy(copy, edits, sizeof(Iron_FixEdit) * (size_t)n);
    Candidate *x = &c->items[c->count++];
    x->fix = (Iron_BorrowFix){ kind, title, effect, cost, copy, n };
    x->group = group;
}

/* A statement alone on its lines: from the start of its first line to the
 * start of the line after its last. */
static bool whole_lines(const Src *s, const Iron_Node *n, size_t *a, size_t *b) {
    uint32_t el = end_line_of(n->span), ec = end_col_of(n->span);
    if (!blank_before(s, n->span.line, n->span.col) || !blank_after(s, el, ec)) return false;
    *a = line_start(s, n->span.line);
    *b = line_next(s, el);
    return *b > *a;
}

/* The text of lines [a, b), ending in a line break. */
static const char *lines_text(const Cands *c, size_t a, size_t b) {
    size_t n = b - a;
    bool nl = n > 0 && c->src->text[b - 1] == '\n';
    char *t = (char *)iron_arena_alloc(c->arena, n + 2, 1);
    if (!t) return NULL;
    memcpy(t, c->src->text + a, n);
    if (!nl) t[n++] = '\n';
    t[n] = '\0';
    return t;
}

/* Moving `from` after `after`, both statements of one block, `from` first. */
static void move_after(Cands *c, const Iron_Node *from, const Iron_Node *after, const char *kind,
                       const char *title, const char *effect, int group) {
    size_t a, b, x, y;
    if (!whole_lines(c->src, from, &a, &b) || !whole_lines(c->src, after, &x, &y) || y <= b) return;
    const char *moved = lines_text(c, a, b);
    if (!moved) return;
    Iron_FixEdit e[2] = { edit_at(c, a, b, ""), edit_at(c, y, y, moved) };
    add(c, kind, title, effect, 0, e, 2, group);
}

/* Moving `from` before `before`, `before` first in the text. */
static void move_before(Cands *c, const Iron_Node *from, const Iron_Node *before, const char *kind,
                        const char *title, const char *effect, int group) {
    size_t a, b, x, y;
    if (!whole_lines(c->src, from, &a, &b) || !whole_lines(c->src, before, &x, &y) || x >= a) return;
    /* At the indentation of the statement it goes before. */
    size_t from_indent = indent_of(c->src, from->span.line);
    size_t to_indent = indent_of(c->src, before->span.line);
    if (from_indent < to_indent) return;
    size_t cut = from_indent - to_indent;
    size_t n = b - a;
    char *t = (char *)iron_arena_alloc(c->arena, n + 2, 1);
    if (!t) return;
    size_t o = 0;
    for (size_t i = a; i < b;) {
        size_t skip = 0;
        while (skip < cut && i + skip < b && (c->src->text[i + skip] == ' ' || c->src->text[i + skip] == '\t'))
            skip++;
        i += skip;
        while (i < b && c->src->text[i] != '\n') t[o++] = c->src->text[i++];
        if (i < b) t[o++] = c->src->text[i++];
    }
    if (o == 0 || t[o - 1] != '\n') t[o++] = '\n';
    t[o] = '\0';
    Iron_FixEdit e[2] = { edit_at(c, x, x, t), edit_at(c, a, b, "") };
    add(c, kind, title, effect, 0, e, 2, group);
}

/* A statement that only ends something: `free x`, `leak x`, or a call
 * made for its effect (`a.reset()`, `a.restore(m)`, `unload(img)`). */
static bool ending_stmt(const Iron_Node *s) {
    return s && (s->kind == IRON_NODE_FREE || s->kind == IRON_NODE_LEAK ||
                 s->kind == IRON_NODE_METHOD_CALL || s->kind == IRON_NODE_CALL);
}

static bool ending_block(const Iron_Node *b) {
    if (!b) return true;
    if (b->kind != IRON_NODE_BLOCK) return false;
    const Iron_Block *blk = (const Iron_Block *)b;
    for (int i = 0; i < blk->stmt_count; i++)
        if (!ending_stmt(blk->stmts[i])) return false;
    return true;
}

/* What may be moved past later statements: an ending statement, an `if`
 * whose branches hold nothing else, or the assignment of a local that
 * the statements it is moved past do not mention. */
static bool movable(const Src *s, const Iron_Block *b, int from, int to, const char **name) {
    const Iron_Node *n = b->stmts[from];
    *name = NULL;
    if (ending_stmt(n)) return true;
    if (n->kind == IRON_NODE_IF) {
        const Iron_IfStmt *x = (const Iron_IfStmt *)n;
        if (!ending_block(x->body) || !ending_block(x->else_body)) return false;
        for (int i = 0; i < x->elif_count; i++)
            if (!ending_block(x->elif_bodies[i])) return false;
        return true;
    }
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_AssignStmt *a = (const Iron_AssignStmt *)n;
        if (!a->target || a->target->kind != IRON_NODE_IDENT) return false;
        const char *id = ((const Iron_Ident *)a->target)->name;
        if (!id) return false;
        size_t k = strlen(id);
        for (int i = from + 1; i <= to; i++) {
            const Iron_Node *m = b->stmts[i];
            size_t x, y;
            if (!src_off(s, m->span.line, 1, &x)) return false;
            y = line_next(s, end_line_of(m->span));
            for (size_t p = x; p + k <= y; p++) {
                if (memcmp(s->text + p, id, k) != 0) continue;
                bool left = p == 0 || !(isalnum((unsigned char)s->text[p - 1]) || s->text[p - 1] == '_');
                bool right = p + k >= s->len ||
                             !(isalnum((unsigned char)s->text[p + k]) || s->text[p + k] == '_');
                if (left && right) return false;
            }
        }
        *name = id;
        return true;
    }
    return false;
}

/* B1, B2: the storage ends before a use that comes later in the same
 * block. Move what ends it after that use, or to the end of the block. */
static void gen_move_end(Cands *c, const Tree *t, const Iron_Diagnostic *d) {
    const Iron_DiagStep *end = step_of(d, "end"), *use = step_of(d, "use");
    if (!end || !use) return;
    /* The statement of the use's block that holds the end. */
    Place pu;
    if (!stmt_at(t, use->span, &pu)) return;
    Place pe = { NULL, NULL, -1 };
    for (int i = 0; i < t->count && pe.index < 0; i++) {
        Iron_Block *b = t->blocks[i];
        int ei = index_in(b, end->span), ui = index_in(b, use->span);
        if (ei >= 0 && ui > ei) pe = (Place){ b->stmts[ei], b, ei };
    }
    if (pe.index < 0) return;
    int ui = index_in(pe.block, use->span);
    const char *assigned = NULL;
    if (!movable(c->src, pe.block, pe.index, ui, &assigned)) return;
    const Iron_Node *after = pe.block->stmts[ui];
    const char *what = node_text(c->src, pe.stmt, c->arena);
    move_after(c, pe.stmt, after, "move", fmt(c->arena, "Move `%s` after line %u", what,
                                             (unsigned)end_line_of(after->span)),
               fmt(c->arena, "`%s` runs after the use on line %u instead of before it", what,
                   (unsigned)use->span.line), c->next_group++);
    /* After the last statement of the block, or before a final `return`. */
    int last = pe.block->stmt_count - 1;
    while (last > ui && !pe.block->stmts[last]) last--;
    const Iron_Node *tail = pe.block->stmts[last];
    const char *ignored;
    if (last > ui && tail->kind != IRON_NODE_RETURN && movable(c->src, pe.block, pe.index, last, &ignored))
        move_after(c, pe.stmt, tail, "move",
                   fmt(c->arena, "Move `%s` to the end of the block", what),
                   fmt(c->arena, "`%s` runs when the block's other statements are done", what),
                   c->next_group++);
}

/* B2: the same binding freed twice. Remove the second `free`. */
static void gen_drop_second(Cands *c, const Tree *t, const Iron_Diagnostic *d) {
    const Iron_DiagStep *use = step_of(d, "use");
    if (!use || !d->message || !strstr(d->message, "freed twice")) return;
    Place p;
    if (!stmt_at(t, use->span, &p) || p.stmt->kind != IRON_NODE_FREE) return;
    size_t a, b;
    if (!whole_lines(c->src, p.stmt, &a, &b)) return;
    const char *what = node_text(c->src, p.stmt, c->arena);
    Iron_FixEdit e = edit_at(c, a, b, "");
    add(c, "remove", fmt(c->arena, "Remove the second `%s` on line %u", what,
                         (unsigned)p.stmt->span.line),
        "the value is freed once, where it was freed first", 0, &e, 1, c->next_group++);
}

/* B1: a value with a `drop` block borrows a local declared after it, so
 * the local ends first. Declare the local first. */
static void gen_declare_first(Cands *c, const Tree *t, const Iron_Diagnostic *d) {
    const Iron_DiagStep *made = step_of(d, "creation"), *origin = step_of(d, "origin");
    if (!made || !origin) return;
    Place pm, po;
    if (!stmt_at(t, made->span, &pm) || !stmt_at(t, origin->span, &po) || pm.block != po.block ||
        po.index <= pm.index)
        return;
    if (po.stmt->kind != IRON_NODE_VAL_DECL && po.stmt->kind != IRON_NODE_VAR_DECL) return;
    const char *name = po.stmt->kind == IRON_NODE_VAL_DECL ? ((Iron_ValDecl *)po.stmt)->name
                                                           : ((Iron_VarDecl *)po.stmt)->name;
    move_before(c, po.stmt, pm.stmt, "move",
                fmt(c->arena, "Declare `%s` before line %u", name ? name : "?",
                    (unsigned)pm.stmt->span.line),
                fmt(c->arena, "`%s` is destroyed after what borrows from it: locals end in "
                              "reverse order of declaration", name ? name : "?"),
                c->next_group++);
}

/* B7: a task and the code that started it use the same value. Await the
 * task before that code runs. */
static const Iron_Node *awaited(const Iron_Node *s) {
    if (!s) return NULL;
    if (s->kind == IRON_NODE_AWAIT) return s;
    if (s->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)s)->init &&
        ((const Iron_ValDecl *)s)->init->kind == IRON_NODE_AWAIT)
        return ((const Iron_ValDecl *)s)->init;
    if (s->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)s)->init &&
        ((const Iron_VarDecl *)s)->init->kind == IRON_NODE_AWAIT)
        return ((const Iron_VarDecl *)s)->init;
    return NULL;
}

static bool starts_task(const Iron_Node *s) {
    if (s->kind == IRON_NODE_SPAWN) return true;
    const Iron_Node *init = s->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)s)->init
                          : s->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)s)->init : NULL;
    return init && init->kind == IRON_NODE_SPAWN;
}

static void gen_await_first(Cands *c, const Tree *t, const Iron_Diagnostic *d) {
    for (int i = 0; i < t->count; i++) {
        Iron_Block *b = t->blocks[i];
        for (int k = 0; k < b->stmt_count; k++) {
            const Iron_Node *aw = awaited(b->stmts[k]);
            if (!aw) continue;
            int first = -1;
            for (int s = 0; s < d->step_count; s++) {
                int j = index_in(b, d->steps[s].span);
                if (j < 0 || j >= k || starts_task(b->stmts[j])) continue;
                if (first < 0 || j < first) first = j;
            }
            if (first < 0) continue;
            const char *what = node_text(c->src, aw, c->arena);
            int before = c->count;
            move_before(c, b->stmts[k], b->stmts[first], "await",
                        fmt(c->arena, "Move `%s` before line %u", what,
                            (unsigned)b->stmts[first]->span.line),
                        fmt(c->arena, "the task is finished before line %u uses what it shares; "
                                      "it no longer runs alongside that code",
                            (unsigned)b->stmts[first]->span.line),
                        c->next_group++);
            /* The task no longer runs alongside the code it was moved past. */
            if (c->count > before) c->items[c->count - 1].fix.cost = 1;
        }
    }
}

/* B1: a local ends with its block while something still borrows it.
 * Lift the block's statements into the enclosing one (a bare block), or
 * declare the local before the statement whose body the block is. */
static void gen_scope(Cands *c, const Tree *t, const Iron_Diagnostic *d) {
    const Iron_DiagStep *end = step_of(d, "end");
    if (!end) return;
    for (int i = 0; i < t->count; i++) {
        Iron_Block *b = t->blocks[i];
        Iron_Span s = b->span;
        if (end_line_of(s) != end->span.line || end_col_of(s) != end->span.col ||
            !same_file(s.filename, end->span.filename))
            continue;
        Iron_Node *owner = t->owners[i];
        Place parent;
        if (!owner && parent_of(t, (Iron_Node *)b, &parent)) {
            /* `{` and `}` alone on their lines. */
            uint32_t ol = b->span.line, cl = end_line_of(s);
            if (ol == cl || !blank_before(c->src, ol, b->span.col) ||
                !blank_after(c->src, ol, b->span.col) || !blank_before(c->src, cl, end_col_of(s)) ||
                !blank_after(c->src, cl, end_col_of(s)))
                continue;
            size_t outer = indent_of(c->src, ol);
            /* The block's lines, one level less indented. */
            size_t inner = outer;
            for (uint32_t l = ol + 1; l < cl; l++) {
                size_t a = line_start(c->src, l), e = line_next(c->src, l);
                size_t n = indent_of(c->src, l);
                if (a + n < e && c->src->text[a + n] != '\n') { inner = n; break; }
            }
            size_t cut = inner > outer ? inner - outer : 0;
            int ne = 0;
            Iron_FixEdit e[512];
            e[ne++] = edit_at(c, line_start(c->src, ol), line_next(c->src, ol), "");
            for (uint32_t l = ol + 1; l < cl && ne < 510; l++) {
                size_t a = line_start(c->src, l);
                size_t n = indent_of(c->src, l);
                size_t k = n < cut ? n : cut;
                if (k) e[ne++] = edit_at(c, a, a + k, "");
            }
            e[ne++] = edit_at(c, line_start(c->src, cl), line_next(c->src, cl), "");
            add(c, "scope",
                fmt(c->arena, "Remove the block of lines %u-%u", (unsigned)ol, (unsigned)cl),
                "its locals live until the end of the enclosing block, past the later use",
                0, e, ne, c->next_group++);
            continue;
        }
        /* The body of an `if`, an `in` arena block: declare the local the
         * value borrows from before that statement. A loop body is left
         * alone: one local for every iteration is not one for all. */
        const Iron_DiagStep *origin = step_of(d, "origin");
        if (!owner || !origin || owner->kind == IRON_NODE_FOR || owner->kind == IRON_NODE_WHILE)
            continue;
        int oi = index_in(b, origin->span);
        if (oi < 0) continue;
        Iron_Node *decl = b->stmts[oi];
        if (decl->kind != IRON_NODE_VAL_DECL && decl->kind != IRON_NODE_VAR_DECL) continue;
        Place op;
        if (!parent_of(t, owner, &op)) continue;
        const char *name = decl->kind == IRON_NODE_VAL_DECL ? ((Iron_ValDecl *)decl)->name
                                                            : ((Iron_VarDecl *)decl)->name;
        move_before(c, decl, owner, "scope",
                    fmt(c->arena, "Declare `%s` before line %u", name ? name : "?",
                        (unsigned)owner->span.line),
                    fmt(c->arena, "`%s` lives until the end of the enclosing block, past the "
                                  "later use", name ? name : "?"),
                    c->next_group++);
    }
}

/* B3: a `for` loop over a list that changes while it runs. Iterate a
 * copy. */
static void gen_copy(Cands *c, const Tree *t, const Iron_Diagnostic *d) {
    const Iron_DiagStep *made = step_of(d, "creation");
    if (!made) return;
    for (int i = 0; i < t->for_count; i++) {
        Iron_ForStmt *f = (Iron_ForStmt *)t->fors[i];
        if (!f->iterable || !contains(f->iterable->span, made->span)) continue;
        /* The iterable ends where the body's `{` starts, less the blanks
         * before it (the span of a field access can reach the `{`). */
        size_t at, from;
        if (!f->body || !src_off(c->src, f->body->span.line, f->body->span.col, &at) ||
            !src_off(c->src, f->iterable->span.line, f->iterable->span.col, &from) || at <= from)
            continue;
        while (at > from && isspace((unsigned char)c->src->text[at - 1])) at--;
        const char *list = dup_range(c->arena, c->src->text + from, at - from);
        Iron_FixEdit e = edit_at(c, at, at, ".copy()");
        int depth = loop_depth(t, (Iron_Node *)f);
        add(c, "copy", fmt(c->arena, "Loop over `%s.copy()`", list),
            depth ? fmt(c->arena, "copies `%s` each time the loop starts, inside another loop",
                        list)
                  : fmt(c->arena, "copies `%s` once each time the loop starts; changes to it in "
                                  "the loop are not seen by the loop", list),
            2 + depth, &e, 1, c->next_group++);
        return;
    }
    /* A list given to a callee that iterates it: give it a copy. */
    if (made->span.end_line != made->span.line) return;
    size_t a, b;
    if (!src_off(c->src, made->span.line, made->span.col, &a) ||
        !src_off(c->src, made->span.line, made->span.end_col + 1, &b) || b <= a)
        return;
    const char *list = dup_range(c->arena, c->src->text + a, b - a);
    Iron_FixEdit e = edit_at(c, b, b, ".copy()");
    Place p;
    int depth = stmt_at(t, made->span, &p) ? loop_depth(t, p.stmt) : 0;
    add(c, "copy", fmt(c->arena, "Pass `%s.copy()`", list),
        fmt(c->arena, "copies `%s` for the call; changes made to it during the call are not "
                      "seen by the iteration", list), 2 + depth, &e, 1, c->next_group++);
}

static bool ident_char(char ch) {
    return isalnum((unsigned char)ch) || ch == '_';
}

/* Is `name` a word of the text? */
static bool word_in(const Src *s, const char *name) {
    size_t n = strlen(name);
    for (const char *p = s->text; (p = strstr(p, name)) != NULL; p += n) {
        bool left = p == s->text || !ident_char(p[-1]);
        bool right = (size_t)(p - s->text) + n >= s->len || !ident_char(p[n]);
        if (left && right) return true;
    }
    return false;
}

/* B3: an element of a list lent to a call that changes the list. Take the
 * element into a local before the call and pass that. */
static void gen_bind(Cands *c, const Tree *t, const Iron_Diagnostic *d) {
    const Iron_DiagStep *made = step_of(d, "creation");
    if (!made || made->span.end_line != made->span.line) return;
    Place p;
    if (!stmt_at(t, made->span, &p)) return;
    size_t a, b, x, y;
    if (!whole_lines(c->src, p.stmt, &x, &y)) return;
    if (!src_off(c->src, made->span.line, made->span.col, &a) ||
        !src_off(c->src, made->span.line, made->span.end_col + 1, &b) || b <= a)
        return;
    const char *expr = dup_range(c->arena, c->src->text + a, b - a);
    char name[64];
    snprintf(name, sizeof(name), "item");
    for (int k = 2; word_in(c->src, name) && k < 100; k++) snprintf(name, sizeof(name), "item%d", k);
    size_t ind = indent_of(c->src, p.stmt->span.line);
    int group = c->next_group++;
    static const char *const kw[] = { "val", "var" };
    for (int k = 0; k < 2; k++) {
        size_t n = ind + strlen(kw[k]) + strlen(name) + strlen(expr) + 8;
        char *line = (char *)iron_arena_alloc(c->arena, n, 1);
        if (!line) return;
        memcpy(line, c->src->text + x, ind);
        snprintf(line + ind, n - ind, "%s %s = %s\n", kw[k], name, expr);
        Iron_FixEdit e[2] = { edit_at(c, x, x, line),
                              edit_at(c, a, b, iron_arena_strdup(c->arena, name, strlen(name))) };
        add(c, "bind", fmt(c->arena, "Pass a copy of `%s` taken before the call", expr),
            fmt(c->arena, "copies one element; the call no longer holds an element of the list "
                          "while it changes it"), 1, e, 2, group);
    }
}

/* B5: raw memory belongs in a vouched function. */
static void gen_vouch(Cands *c, Iron_Node *unit) {
    uint8_t hints = unit->kind == IRON_NODE_FUNC_DECL ? ((Iron_FuncDecl *)unit)->hints
                                                      : ((Iron_MethodDecl *)unit)->hints;
    if (hints & (IRON_HINT_BORROW | IRON_HINT_NOBORROW)) return;
    size_t a = line_start(c->src, unit->span.line);
    size_t ind = indent_of(c->src, unit->span.line);
    char *t = (char *)iron_arena_alloc(c->arena, ind + 20, 1);
    if (!t) return;
    memcpy(t, c->src->text + a, ind);
    strcpy(t + ind, "//iron:noborrow\n");
    Iron_FixEdit e = edit_at(c, a, a, t);
    add(c, "vouch", "Mark the function `//iron:noborrow`",
        "the checker no longer checks the function: its author answers for the raw memory in "
        "it; keep such functions small", 10, &e, 1, c->next_group++);
}

/* ── Checking a candidate ────────────────────────────────────────────────── */

char *iron_borrow_fix_apply(const Iron_BorrowFix *fix, const char *text, size_t len,
                            size_t *out_len) {
    /* Edits in order of position, none overlapping. */
    int n = fix->edit_count;
    int *order = (int *)malloc(sizeof(int) * (size_t)(n ? n : 1));
    if (!order) return NULL;
    for (int i = 0; i < n; i++) order[i] = i;
    for (int i = 1; i < n; i++) {
        int x = order[i], j = i - 1;
        while (j >= 0 && fix->edits[order[j]].start > fix->edits[x].start) {
            order[j + 1] = order[j];
            j--;
        }
        order[j + 1] = x;
    }
    size_t grow = 0;
    for (int i = 0; i < n; i++) {
        const Iron_FixEdit *e = &fix->edits[order[i]];
        if (e->end < e->start || e->end > len || (i && e->start < fix->edits[order[i - 1]].end)) {
            free(order);
            return NULL;
        }
        grow += strlen(e->new_text);
    }
    char *out = (char *)malloc(len + grow + 1);
    if (!out) { free(order); return NULL; }
    size_t o = 0, at = 0;
    for (int i = 0; i < n; i++) {
        const Iron_FixEdit *e = &fix->edits[order[i]];
        memcpy(out + o, text + at, e->start - at);
        o += e->start - at;
        size_t k = strlen(e->new_text);
        memcpy(out + o, e->new_text, k);
        o += k;
        at = e->end;
    }
    memcpy(out + o, text + at, len - at);
    o += len - at;
    out[o] = '\0';
    *out_len = o;
    free(order);
    return out;
}

static bool same_diag(const Iron_Diagnostic *a, const Iron_Diagnostic *b) {
    return a->code == b->code && a->level == b->level &&
           strcmp(a->message ? a->message : "", b->message ? b->message : "") == 0;
}

static bool unit_unverified(const Iron_BorrowResult *r, const char *name, const char *file) {
    for (int i = 0; r && i < r->count; i++)
        if (strcmp(r->funcs[i].name, name) == 0 && same_file(r->funcs[i].file, file))
            return r->funcs[i].stamp == IRON_BORROW_STAMP_UNVERIFIED;
    return false;
}

/* Does the edited program pass: the error gone, no new error, no function
 * that was verified now unverified? */
static bool passes(const Iron_Diagnostic *target, const Iron_DiagList *before,
                   const Iron_BorrowResult *before_borrow, const Iron_DiagList *after,
                   const Iron_BorrowResult *after_borrow) {
    int nb = before->count;
    bool *used = (bool *)calloc((size_t)(nb ? nb : 1), sizeof(bool));
    if (!used) return false;
    bool ok = true;
    int target_before = 0, target_after = 0;
    for (int i = 0; i < nb; i++)
        if (before->items[i].level == IRON_DIAG_ERROR && same_diag(&before->items[i], target))
            target_before++;
    for (int i = 0; i < after->count && ok; i++) {
        const Iron_Diagnostic *a = &after->items[i];
        if (a->level != IRON_DIAG_ERROR) continue;
        if (same_diag(a, target)) target_after++;
        bool matched = false;
        for (int j = 0; j < nb && !matched; j++) {
            if (used[j] || before->items[j].level != IRON_DIAG_ERROR) continue;
            if (same_diag(&before->items[j], a)) { used[j] = true; matched = true; }
        }
        if (!matched) ok = false;
    }
    free(used);
    if (!ok || target_after >= target_before) return false;
    for (int i = 0; after_borrow && i < after_borrow->count; i++) {
        const Iron_BorrowFunc *f = &after_borrow->funcs[i];
        if (f->stamp != IRON_BORROW_STAMP_UNVERIFIED || f->group != IRON_BORROW_GROUP_PACKAGE)
            continue;
        if (!unit_unverified(before_borrow, f->name, f->file)) {
            /* It was verified, or did not exist (a fix adds no function). */
            return false;
        }
    }
    return true;
}

static bool verify(const Iron_BorrowFix *fix, const Iron_Diagnostic *target,
                   const Iron_DiagList *all, const Iron_BorrowResult *borrow, const char *file,
                   const char *text, size_t len, Iron_BorrowRecheck recheck, void *ctx) {
    size_t n = 0;
    char *edited = iron_borrow_fix_apply(fix, text, len, &n);
    if (!edited) return false;
    Iron_Arena arena = iron_arena_create(256 * 1024);
    Iron_DiagList diags = iron_diaglist_create();
    Iron_BorrowResult *after = NULL;
    bool ok = recheck(ctx, file, edited, n, &arena, &diags, &after) &&
              passes(target, all, borrow, &diags, after);
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
    free(edited);
    return ok;
}

int iron_borrow_fixes(const Iron_Diagnostic *target, const Iron_DiagList *all,
                      Iron_Program *program, const Iron_BorrowResult *borrow,
                      const char *text, size_t len, Iron_BorrowRecheck recheck, void *ctx,
                      Iron_Arena *arena, Iron_BorrowFix **out, Iron_BorrowFixStats *stats) {
    *out = NULL;
    if (!target || !iron_borrow_rule_of_code(target->code) || target->level != IRON_DIAG_ERROR ||
        !program || !text || !recheck)
        return 0;
    Iron_Node *unit = unit_at(program, target->span);
    if (!unit) return 0;
    Src src;
    if (!src_init(&src, text, len, arena)) return 0;
    Tree tree;
    tree_build(&tree, unit, arena);
    Cands c = { NULL, 0, 0, arena, &src, target->span.filename, 0 };
    switch (target->code) {
        case IRON_ERR_BORROW_RAW_MEMORY:
            gen_vouch(&c, unit);
            break;
        case IRON_ERR_BORROW_CONSUMED:
            gen_drop_second(&c, &tree, target);
            gen_move_end(&c, &tree, target);
            break;
        case IRON_ERR_BORROW_OUTLIVES:
            gen_move_end(&c, &tree, target);
            gen_declare_first(&c, &tree, target);
            gen_scope(&c, &tree, target);
            break;
        case IRON_ERR_BORROW_NOT_SENDABLE:
        case IRON_ERR_BORROW_GLOBAL_RACE:
            gen_await_first(&c, &tree, target);
            break;
        case IRON_ERR_BORROW_STRUCTURAL: {
            const Iron_DiagStep *made = step_of(target, "creation");
            if (made && made->label && strstr(made->label, "iterated")) gen_copy(&c, &tree, target);
            else if (made) gen_bind(&c, &tree, target);
            break;
        }
        default:
            break;
    }
    if (c.count == 0) return 0;
    Iron_BorrowFix *fixes = (Iron_BorrowFix *)iron_arena_alloc(
        arena, sizeof(Iron_BorrowFix) * (size_t)c.count, _Alignof(Iron_BorrowFix));
    if (!fixes) return 0;
    int n = 0;
    int done_group = -1;
    for (int i = 0; i < c.count; i++) {
        if (c.items[i].group == done_group) continue;
        if (stats) stats->tried++;
        if (!verify(&c.items[i].fix, target, all, borrow, target->span.filename, text, len, recheck,
                    ctx))
            continue;
        if (stats) stats->verified++;
        fixes[n++] = c.items[i].fix;
        done_group = c.items[i].group;
    }
    /* Cheapest first, then fewest edits; stable. */
    for (int i = 1; i < n; i++) {
        Iron_BorrowFix x = fixes[i];
        int j = i - 1;
        while (j >= 0 && (fixes[j].cost > x.cost ||
                          (fixes[j].cost == x.cost && fixes[j].edit_count > x.edit_count))) {
            fixes[j + 1] = fixes[j];
            j--;
        }
        fixes[j + 1] = x;
    }
    *out = fixes;
    return n;
}

/* ── Packed sources ──────────────────────────────────────────────────────── */

typedef struct {
    size_t marker, marker_end;   /* the marker line, with its line break */
    size_t start, count;         /* the file's text */
    Iron_FileMarker m;
} Section;

static bool find_section(const char *buf, size_t len, const char *file, Section *out) {
    size_t at = 0;
    size_t flen = strlen(file);
    while (at < len) {
        size_t eol = at;
        while (eol < len && buf[eol] != '\n') eol++;
        size_t next = eol < len ? eol + 1 : len;
        size_t intro = iron_comment_intro_len(buf + at, eol - at);
        Iron_FileMarker m;
        if (intro && iron_file_marker_parse(buf + at + intro, eol - at - intro, &m)) {
            size_t end = next;
            if (m.has_lines) {
                for (uint32_t k = 0; k < m.lines && end < len; k++) {
                    while (end < len && buf[end] != '\n') end++;
                    if (end < len) end++;
                }
            } else {
                end = len;
            }
            if (m.name_len == flen && memcmp(m.name, file, flen) == 0) {
                out->marker = at;
                out->marker_end = next;
                out->start = next;
                out->count = end - next;
                out->m = m;
                return true;
            }
            at = end;
            continue;
        }
        at = next;
    }
    return false;
}

bool iron_packed_file_range(const char *buf, size_t len, const char *file, size_t *start,
                            size_t *count) {
    Section s;
    if (!buf || !file || !find_section(buf, len, file, &s)) return false;
    *start = s.start;
    *count = s.count;
    return true;
}

char *iron_packed_replace_file(const char *buf, size_t len, const char *file, const char *text,
                               size_t text_len, size_t *out_len) {
    Section s;
    if (!buf || !file || !find_section(buf, len, file, &s)) return NULL;
    /* The marker again, with the new length. */
    char marker[4200];
    int mlen;
    bool nl = text_len > 0 && text[text_len - 1] == '\n';
    if (s.m.has_lines) {
        unsigned long lines = 0;
        for (size_t i = 0; i < text_len; i++)
            if (text[i] == '\n') lines++;
        if (!nl) lines++;
        mlen = snprintf(marker, sizeof(marker), IRON_FILE_MARKER_OPEN "%.*s\" @line: %u @lines: %lu%s\n",
                        (int)s.m.name_len, s.m.name, s.m.line_reset ? s.m.line_reset : 1u, lines,
                        s.m.packed ? " @packed" : "");
    } else {
        mlen = (int)(s.marker_end - s.marker);
        if ((size_t)mlen >= sizeof(marker)) return NULL;
        memcpy(marker, buf + s.marker, (size_t)mlen);
    }
    if (mlen < 0 || (size_t)mlen >= sizeof(marker)) return NULL;
    size_t tail = len - (s.start + s.count);
    size_t n = s.marker + (size_t)mlen + text_len + 1 + tail;
    char *out = (char *)malloc(n + 1);
    if (!out) return NULL;
    size_t o = 0;
    memcpy(out, buf, s.marker);
    o += s.marker;
    memcpy(out + o, marker, (size_t)mlen);
    o += (size_t)mlen;
    memcpy(out + o, text, text_len);
    o += text_len;
    if (s.m.has_lines && !nl) out[o++] = '\n';
    memcpy(out + o, buf + s.start + s.count, tail);
    o += tail;
    out[o] = '\0';
    *out_len = o;
    return out;
}

/* ── JSON ────────────────────────────────────────────────────────────────── */

void iron_json_string(FILE *out, const char *s) {
    if (!s) { fputs("null", out); return; }
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\') fprintf(out, "\\%c", *p);
        else if (*p == '\n') fputs("\\n", out);
        else if (*p == '\t') fputs("\\t", out);
        else if (*p == '\r') fputs("\\r", out);
        else if (*p < 0x20) fprintf(out, "\\u%04x", *p);
        else fputc(*p, out);
    }
    fputc('"', out);
}

void iron_json_span(FILE *out, Iron_Span s) {
    fputs("{\"file\": ", out);
    iron_json_string(out, s.filename ? s.filename : "");
    fprintf(out, ", \"line\": %u, \"col\": %u, \"end_line\": %u, \"end_col\": %u}",
            (unsigned)s.line, (unsigned)s.col, (unsigned)end_line_of(s),
            (unsigned)end_col_of(s) + 1);
}

const char *iron_borrow_unit_at(const Iron_BorrowResult *borrow, Iron_Span span) {
    const Iron_BorrowFunc *best = NULL;
    for (int i = 0; borrow && i < borrow->count; i++) {
        const Iron_BorrowFunc *f = &borrow->funcs[i];
        if (!f->decl || !contains(f->decl->span, span)) continue;
        if (!best || span_size(f->decl->span) < span_size(best->decl->span)) best = f;
    }
    return best ? best->name : NULL;
}

void iron_borrow_fix_json(FILE *out, const Iron_BorrowFix *fix) {
    fputs("{\"kind\": ", out);
    iron_json_string(out, fix->kind);
    fputs(", \"title\": ", out);
    iron_json_string(out, fix->title);
    fputs(", \"effect\": ", out);
    iron_json_string(out, fix->effect);
    fprintf(out, ", \"cost\": %d, \"edits\": [", fix->cost);
    for (int i = 0; i < fix->edit_count; i++) {
        const Iron_FixEdit *e = &fix->edits[i];
        fputs(i ? ", {\"file\": " : "{\"file\": ", out);
        iron_json_string(out, e->file ? e->file : "");
        fprintf(out, ", \"line\": %u, \"col\": %u, \"end_line\": %u, \"end_col\": %u, \"new_text\": ",
                (unsigned)e->line, (unsigned)e->col, (unsigned)e->end_line, (unsigned)e->end_col);
        iron_json_string(out, e->new_text);
        fputc('}', out);
    }
    fputs("]}", out);
}

void iron_diag_json_open(FILE *out, const Iron_Diagnostic *d, const Iron_BorrowResult *borrow,
                         const Iron_BorrowFix *fixes, int fix_count) {
    const char *severity = d->level == IRON_DIAG_ERROR ? "error"
                         : d->level == IRON_DIAG_WARNING ? "warning" : "note";
    char code[16];
    snprintf(code, sizeof(code), "%c%04d", d->level == IRON_DIAG_WARNING ? 'W' : 'E', d->code);
    const char *rule = iron_borrow_rule_of_code(d->code);
    fputs("{\"severity\": ", out);
    iron_json_string(out, severity);
    fputs(", \"code\": ", out);
    iron_json_string(out, code);
    fputs(", \"rule\": ", out);
    iron_json_string(out, rule);
    fputs(", \"function\": ", out);
    iron_json_string(out, rule ? iron_borrow_unit_at(borrow, d->span) : NULL);
    fputs(", \"message\": ", out);
    iron_json_string(out, d->message);
    fputs(", \"span\": ", out);
    iron_json_span(out, d->span);
    fputs(", \"label\": ", out);
    iron_json_string(out, d->label);
    fputs(", \"related\": ", out);
    if (d->related_span.line) {
        fputs("{\"span\": ", out);
        iron_json_span(out, d->related_span);
        fputs(", \"label\": ", out);
        iron_json_string(out, d->related_label);
        fputc('}', out);
    } else {
        fputs("null", out);
    }
    fputs(", \"note\": ", out);
    iron_json_string(out, d->note);
    fputs(", \"help\": ", out);
    iron_json_string(out, d->suggestion);
    fputs(", \"path\": [", out);
    for (int i = 0; i < d->step_count; i++) {
        fputs(i ? ", {\"role\": " : "{\"role\": ", out);
        iron_json_string(out, d->steps[i].role);
        fputs(", \"span\": ", out);
        iron_json_span(out, d->steps[i].span);
        fputs(", \"label\": ", out);
        iron_json_string(out, d->steps[i].label);
        fputc('}', out);
    }
    fputc(']', out);
    if (fix_count >= 0) {
        fputs(", \"fixes\": [", out);
        for (int i = 0; i < fix_count; i++) {
            if (i) fputs(", ", out);
            iron_borrow_fix_json(out, &fixes[i]);
        }
        fputc(']', out);
    }
}

void iron_diag_json(FILE *out, const Iron_Diagnostic *d, const Iron_BorrowResult *borrow,
                    const Iron_BorrowFix *fixes, int fix_count) {
    iron_diag_json_open(out, d, borrow, fixes, fix_count);
    fputc('}', out);
}
