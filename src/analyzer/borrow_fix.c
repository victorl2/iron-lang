/* borrow_fix.c — verified fixes for borrow-check errors (#1126), and the
 * JSON form of a diagnostic. See borrow_fix.h. */
#include "analyzer/borrow_fix.h"
#include "analyzer/borrow_alloc.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/caps.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

/* ── The text of the file ────────────────────────────────────────────────── */

struct Tree;

typedef struct {
    const char *text;
    size_t      len;
    size_t     *starts;   /* offset of each line; starts[0] = 0 */
    int         lines;
    const struct Tree *tree;   /* the function's blocks, once built */
} Src;

static bool src_init(Src *s, const char *text, size_t len, Iron_Arena *arena) {
    s->text = text;
    s->len = len;
    s->tree = NULL;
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

typedef struct Tree {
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

/* The statement of `block` that holds the point `at`: the last one whose
 * span holds it, as a span can run into the next statement. */
static int index_at(const Iron_Block *block, Iron_Span at) {
    int found = -1;
    for (int k = 0; k < block->stmt_count; k++)
        if (block->stmts[k] && contains(block->stmts[k]->span, at)) found = k;
    return found;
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

/* The span of a statement, its end kept before the next statement of its
 * block (or the block's `}`): the span of a declaration whose value ends
 * in a field access or an `await` can run into the next line. */
static Iron_Span stmt_span(const Src *s, const Iron_Node *n) {
    Iron_Span sp = n->span;
    Place p;
    if (!s->tree || !parent_of(s->tree, n, &p)) return sp;
    uint32_t limit_line = 0, limit_col = 0;
    const Iron_Node *next = NULL;
    for (int k = p.index + 1; k < p.block->stmt_count && !next; k++) next = p.block->stmts[k];
    if (next) {
        limit_line = next->span.line;
        limit_col = next->span.col;
    } else {
        limit_line = end_line_of(p.block->span);
        limit_col = end_col_of(p.block->span);
    }
    uint32_t el = end_line_of(sp), ec = end_col_of(sp);
    if (el < limit_line || (el == limit_line && ec < limit_col)) return sp;
    if (limit_line <= sp.line) return sp;
    /* The end of the line before the limit, less its line break. */
    uint32_t l = limit_line - 1;
    size_t a = line_start(s, l), e = line_next(s, l);
    while (e > a && (s->text[e - 1] == '\n' || s->text[e - 1] == '\r')) e--;
    sp.end_line = l;
    sp.end_col = (uint32_t)(e - a ? e - a : 1);
    return sp;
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

/* Where a span starts, as a span. The span of an expression can run past
 * its end (into the next line for an `await` of a field), so a step is
 * placed by its start. */
static Iron_Span point_of(Iron_Span s) {
    s.end_line = s.line;
    s.end_col = s.col;
    return s;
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
    /* For the effect order of a fix (#1163). */
    const Tree               *tree;
    const Iron_Diagnostic    *diag;
    const Iron_BorrowSummaries *calls;
    /* The label of the next candidate added: set just before add(), which
     * takes it and clears it. */
    const char  *behaviour;
    const char  *order;
    /* What the body of each function called so far may do (eff_body). */
    struct BodyEff *bodies;
    int          body_count, body_cap;
    /* The capabilities of the blocks of the program: of every object
     * (read_program_blocks) and of what its closures capture
     * (closure_blocks_caps). */
    const Iron_Program *program;
    uint8_t      any_caps, closure_caps;
    bool         blocks_read, closures_read;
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
    x->fix = (Iron_BorrowFix){ kind, title, effect, cost, copy, n,
                               c->behaviour ? c->behaviour : IRON_FIX_CHANGES_ORDER,
                               c->behaviour ? c->order : "its effects may run in another order" };
    x->group = group;
    c->behaviour = NULL;
    c->order = NULL;
}

/* ── The order of effects (#1163) ────────────────────────────────────────
 *
 * Each candidate is labelled with what it does to the program's
 * observable behaviour (manual 7.5.1): it keeps it, it changes the order of
 * the program's effects, or it is a vouch. Code that runs in another order
 * than before, the *moved* code, and the code it is moved past, the
 * *crossed* code, are summarized each by what they may do: the
 * capabilities of what they call (effects.c), whether they synchronize
 * with another thread, whether a run-time check in them (other than the
 * borrow rules' own, which the fix is about) may stop the program, whether
 * they call code whose effects are not known, whether they may not finish,
 * and whether they touch state that other code reaches (a global, or
 * through a pointer, a `shared` handle or a `heap` value). A fix keeps the
 * behaviour when neither side synchronizes, they do not write what the
 * other reads, and one of them does nothing observable: then which runs
 * first cannot be seen. */

static Iron_Node *const *collect_all(Iron_Node *root, int *count, Iron_Arena *arena);
static int written_by(const Iron_Node *stmt, const char **out, int max, bool calls,
                      Iron_Arena *arena);
static bool stmt_mentions(const Src *s, const Iron_Node *n, const char *id);
static const char *root_name(const Iron_Node *n);

typedef struct {
    uint8_t     caps;       /* IRON_CAP_* */
    bool        sync;       /* await, spawn, a channel, a lock, an atomic */
    bool        stops;      /* a run-time check, or a call that may make one */
    bool        unknown;    /* calls code whose effects are not known */
    bool        loops;      /* a `while` loop: may not finish */
    /* State that other code reaches too: a global, or memory reached
     * through a pointer, a `shared` or `weak` handle or a `heap` value. A
     * call into Iron code may write any of it. */
    bool        reads;
    bool        writes;
    /* Uses a pointer or a view, and overwrites a value in place (an
     * assignment that is not of a handle, a change to a list): a pointer
     * may point into what is overwritten, and no run-time check sees it.
     * `overwrites_param`: through a parameter or `self`, for the summary of
     * a callee's body. */
    bool        derefs;
    bool        overwrites;
    bool        overwrites_param;
    const char *sync_what;  /* the first synchronizing operation, in words */
} Eff;

static bool eff_observable(const Eff *e) {
    return e->caps || e->sync || e->stops || e->unknown || e->loops;
}

static bool eff_inert(const Eff *e) {
    return !eff_observable(e) && !e->writes;
}

static void eff_join(Eff *a, const Eff *b) {
    a->caps |= b->caps;
    if (b->sync && !a->sync) a->sync_what = b->sync_what;
    a->sync |= b->sync;
    a->stops |= b->stops;
    a->unknown |= b->unknown;
    a->loops |= b->loops;
    a->reads |= b->reads;
    a->writes |= b->writes;
    a->derefs |= b->derefs;
    a->overwrites |= b->overwrites;
    a->overwrites_param |= b->overwrites_param;
}

static uint8_t type_blocks_caps(Cands *c, const Iron_Type *first);

/* The capabilities of every block of the program (`known`), and whether a
 * library is linked: its stub does not declare every type it has, so a
 * value whose type does not name what it holds may run a block nothing
 * here describes. */
static void read_program_blocks(Cands *c) {
    if (c->blocks_read) return;
    c->blocks_read = true;
    if (!c->program) {
        c->any_caps = IRON_CAP_ALL;
        return;
    }
    int total = c->program->decl_count + c->program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = c->program->decls[i];
        if (!d) continue;
        if (iron_origin_is_library_stub(d->span.filename)) c->any_caps = IRON_CAP_ALL;
        if (d->kind != IRON_NODE_OBJECT_DECL) continue;
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
        c->any_caps |= od->block_caps_known ? od->block_caps : IRON_CAP_ALL;
    }
}

/* A value of a type parameter may be of any type: every block. */
static uint8_t any_block_caps(Cands *c) {
    read_program_blocks(c);
    return c->any_caps;
}

static bool implements(const Iron_ObjectDecl *od, const char *iface) {
    for (int i = 0; i < od->implements_count; i++)
        if (od->implements_names[i] && strcmp(od->implements_names[i], iface) == 0) return true;
    for (int i = 0; i < od->patch_implements_count; i++)
        if (od->implements_names[i] && strcmp(od->implements_names[i], iface) == 0) return true;
    return false;
}

/* A value of interface `id` holds an object that implements it: the
 * blocks of those (by name, so of a `patch object` and of its target
 * alike). With a library linked, one of its types may. */
static uint8_t interface_blocks_caps(Cands *c, const Iron_InterfaceDecl *id) {
    read_program_blocks(c);
    if (!id || !id->name || !c->program || c->any_caps == IRON_CAP_ALL) return c->any_caps;
    uint8_t caps = 0;
    int total = c->program->decl_count + c->program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = c->program->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
        if (!od->name || !implements(od, id->name)) continue;
        for (int k = 0; k < total; k++) {
            const Iron_Node *o = c->program->decls[k];
            if (!o || o->kind != IRON_NODE_OBJECT_DECL) continue;
            const Iron_ObjectDecl *same = (const Iron_ObjectDecl *)o;
            if (same->name && strcmp(same->name, od->name) == 0)
                caps |= same->block_caps_known ? same->block_caps : IRON_CAP_ALL;
        }
    }
    return caps;
}

/* The blocks of what the closure written at `lam` holds: a copy of each
 * value it captured, or the cell of a `var`, which end with it. A capture
 * it only borrows stays with its owner. */
static uint8_t lambda_blocks_caps(Cands *c, const Iron_LambdaExpr *lam) {
    uint8_t caps = 0;
    for (int i = 0; lam->captures && i < lam->capture_count; i++) {
        if (lam->captures[i].is_borrowed) continue;
        caps |= type_blocks_caps(c, lam->captures[i].type);
    }
    return caps;
}

static bool closure_visit(Iron_Visitor *v, Iron_Node *n) {
    Cands *c = (Cands *)v->ctx;
    if (n->kind == IRON_NODE_LAMBDA)
        c->closure_caps |= lambda_blocks_caps(c, (const Iron_LambdaExpr *)n);
    return true;
}

/* A function value may be a closure, which holds what it captured and ends
 * it when the last copy of the closure ends: the blocks of what the
 * closures written in the program capture. A closure that captures a
 * function value is covered by the closures that one may be, which are
 * counted too. With a library linked, a closure may come from it. */
static uint8_t closure_blocks_caps(Cands *c) {
    read_program_blocks(c);
    if (!c->program || c->any_caps == IRON_CAP_ALL) return c->any_caps;
    if (c->closures_read) return c->closure_caps;
    c->closures_read = true;
    Iron_Visitor v = { c, closure_visit, NULL };
    int total = c->program->decl_count + c->program->prelude_decl_count;
    for (int i = 0; i < total; i++)
        if (c->program->decls[i]) iron_ast_walk(c->program->decls[i], &v);
    return c->closure_caps;
}

/* The capabilities of the blocks the compiler runs for a value of type `t`
 * (`drop`, `copy`, of it and of what it holds), as the effects pass
 * inferred them for the program's objects (`block_caps`, which counts the
 * blocks the types of its fields name). The same kinds of
 * type as the capability check follows (type_blocks in effects.c): through
 * elements, handles, the payloads and type arguments of an enum. A list of
 * types still to look at and a set of those met, with no limit on how deep
 * a type is nested: a block left out is a fix labelled `keeps-behaviour`
 * that changes what the program prints (#1622). What a value of an
 * interface, a function or a type parameter holds is not in its type: see
 * interface_blocks_caps, closure_blocks_caps and any_block_caps. An object
 * the effects pass did not see has every capability. */
static uint8_t type_blocks_caps(Cands *c, const Iron_Type *first) {
    enum { STEP = 32 };
    const Iron_Type *todo_buf[STEP], *met_buf[STEP];
    const Iron_Type **todo = todo_buf, **met = met_buf;
    int ntodo = 0, todo_cap = STEP, nmet = 0, met_cap = STEP;
    uint8_t caps = 0;
    #define HELD(x) do {                                                                  \
        const Iron_Type *x_ = (x);                                                        \
        if (!x_) break;                                                                   \
        if (ntodo == todo_cap) {                                                          \
            const Iron_Type **g_ = (const Iron_Type **)iron_arena_alloc(                  \
                c->arena, sizeof(*g_) * (size_t)todo_cap * 2, _Alignof(const Iron_Type *)); \
            if (!g_) { caps = IRON_CAP_ALL; break; }                                      \
            memcpy(g_, todo, sizeof(*g_) * (size_t)ntodo);                                \
            todo = g_;                                                                    \
            todo_cap *= 2;                                                                \
        }                                                                                 \
        todo[ntodo++] = x_;                                                               \
    } while (0)
    HELD(first);
    while (ntodo > 0) {
        const Iron_Type *t = todo[--ntodo];
        bool again = false;
        for (int i = 0; !again && i < nmet; i++) again = met[i] == t;
        if (again) continue;
        if (nmet == met_cap) {
            const Iron_Type **g = (const Iron_Type **)iron_arena_alloc(
                c->arena, sizeof(*g) * (size_t)met_cap * 2, _Alignof(const Iron_Type *));
            if (!g) return IRON_CAP_ALL;
            memcpy(g, met, sizeof(*g) * (size_t)nmet);
            met = g;
            met_cap *= 2;
        }
        met[nmet++] = t;
        switch ((int)t->kind) {
            case IRON_TYPE_NULLABLE: HELD(t->nullable.inner); break;
            case IRON_TYPE_RC:       HELD(t->rc.inner); break;
            case IRON_TYPE_WEAK_RC:  HELD(t->weak_rc.inner); break;
            case IRON_TYPE_ARRAY:    HELD(t->array.elem); break;
            case IRON_TYPE_TUPLE:
                for (int i = 0; i < t->tuple.elem_count; i++) HELD(t->tuple.elem_types[i]);
                break;
            case IRON_TYPE_ENUM:
                for (int i = 0; i < t->enu.type_arg_count; i++) HELD(t->enu.type_args[i]);
                if (t->enu.decl && t->enu.variant_payload_types) {
                    for (int i = 0; i < t->enu.decl->variant_count; i++) {
                        const Iron_EnumVariant *ev =
                            (const Iron_EnumVariant *)t->enu.decl->variants[i];
                        for (int k = 0;
                             ev && t->enu.variant_payload_types[i] && k < ev->payload_count; k++)
                            HELD(t->enu.variant_payload_types[i][k]);
                    }
                }
                break;
            case IRON_TYPE_OBJECT: {
                const Iron_ObjectDecl *od = t->object.decl;
                if (od) caps |= od->block_caps_known ? od->block_caps : IRON_CAP_ALL;
                HELD(t->object.elem);
                HELD(t->object.elem2);
                /* `block_caps` counts the blocks the types of the fields
                 * name, and not what a field of an interface, a function
                 * or a type parameter holds: the fields are followed for
                 * those. */
                for (int i = 0; od && i < od->field_count; i++) {
                    const Iron_Field *fd = (const Iron_Field *)od->fields[i];
                    if (!fd || fd->kind != IRON_NODE_FIELD) continue;
                    HELD(fd->resolved_type ? fd->resolved_type : fd->field_type_cached);
                }
                break;
            }
            case IRON_TYPE_INTERFACE:
                caps |= interface_blocks_caps(c, t->interface.decl);
                break;
            case IRON_TYPE_FUNC:
                caps |= closure_blocks_caps(c);
                break;
            case IRON_TYPE_GENERIC_PARAM: case IRON_TYPE_ERROR:
                caps |= any_block_caps(c);
                break;
            default: break;
        }
    }
    #undef HELD
    return caps;
}

static const Iron_Type *expr_type(const Iron_Node *n) {
    return n && n->kind >= IRON_NODE_INT_LIT && n->kind <= IRON_NODE_AWAIT
               ? ((const Iron_ExprNode *)n)->resolved_type : NULL;
}

/* A type whose values reach memory that other code can reach too. */
static bool type_reaches(const Iron_Type *t) {
    if (!t) return false;
    if (t->kind == IRON_TYPE_NULLABLE) return type_reaches(t->nullable.inner);
    return t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC || t->kind == IRON_TYPE_PTR ||
           t->kind == IRON_TYPE_VIEW;
}

/* The binding `n` names, when it is a global or holds a `heap` value. */
static bool ident_reaches(const Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_IDENT) return false;
    const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d) return false;
    if (d->kind == IRON_NODE_VAL_DECL) {
        const Iron_ValDecl *v = (const Iron_ValDecl *)d;
        return v->is_global || (v->init && v->init->kind == IRON_NODE_HEAP);
    }
    if (d->kind == IRON_NODE_VAR_DECL) {
        const Iron_VarDecl *v = (const Iron_VarDecl *)d;
        return v->is_global || (v->init && v->init->kind == IRON_NODE_HEAP);
    }
    return false;
}

/* The name of the object type of an expression (a receiver), or NULL. */
static const char *type_name_of(const Iron_Node *n) {
    const Iron_Type *t = expr_type(n);
    while (t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_PTR))
        t = t->kind == IRON_TYPE_RC ? t->rc.inner
          : t->kind == IRON_TYPE_NULLABLE ? t->nullable.inner : t->ptr.pointee;
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl ? t->object.decl->name : NULL;
}

static bool name_in(const char *name, const char *const *list) {
    for (int i = 0; name && list[i]; i++)
        if (strcmp(name, list[i]) == 0) return true;
    return false;
}

/* The types whose methods synchronize threads (manual 7.5.2). */
static bool sync_type(const char *name) {
    static const char *const k[] = { "Channel", "Mutex", "MutexGuard", "RWLock", "RWReadGuard",
                                     "RWWriteGuard", "AtomicInt", "AtomicBool", "Pool",
                                     "IronTaskHandle", "Task", NULL };
    return name_in(name, k);
}

/* A lock's guard: its `drop` releases the lock. */
static bool guard_type(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    static const char *const k[] = { "MutexGuard", "RWReadGuard", "RWWriteGuard", NULL };
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && name_in(t->object.decl->name, k);
}

static bool type_is_pointer(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_VIEW);
}

static bool type_is_handle(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC);
}

/* The binding a place is in: `a` of `a.b[i].c`. */
static const Iron_Node *place_root(const Iron_Node *t) {
    while (t && (t->kind == IRON_NODE_FIELD_ACCESS || t->kind == IRON_NODE_INDEX))
        t = t->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)t)->object
                                              : ((const Iron_IndexExpr *)t)->object;
    return t;
}

static bool is_param_or_self(const Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_IDENT) return false;
    const Iron_Ident *id = (const Iron_Ident *)n;
    if (id->name && strcmp(id->name, "self") == 0) return true;
    return id->resolved_sym && id->resolved_sym->sym_kind == IRON_SYM_PARAM;
}

/* Methods of the runtime that stop at no check of their own (the borrow
 * rules' checks aside). */
static bool runtime_never_stops(const char *method) {
    static const char *const k[] = { "len", "is_empty", "push", "copy", "contains", "is_null",
                                     "free", "take", "save", "reset", "restore", "used",
                                     "capacity", "to_string", NULL };
    return name_in(method, k);
}

typedef struct BodyEff {
    const Iron_Node *decl;
    Eff              eff;
    int              depth;  /* how many bodies deep it is summarized */
    bool             done;   /* false while its body is being summarized */
} BodyEff;

static void eff_node(Cands *c, const Iron_Node *n, Eff *e);

/* What a call of the Iron-bodied function or method `decl` may do, from
 * its body: a run-time check in it or in what it calls, and the state
 * other code reaches that it reads or writes (its capabilities come from
 * the effects pass). A recursive call, or a body too deep, may do
 * anything. */
static Eff eff_body(Cands *c, const Iron_Node *decl, int depth) {
    Eff all;
    memset(&all, 0, sizeof(all));
    all.stops = all.reads = all.writes = true;
    for (int i = 0; i < c->body_count; i++)
        if (c->bodies[i].decl == decl) return c->bodies[i].done ? c->bodies[i].eff : all;
    const Iron_Node *body = decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->body
                                                              : ((const Iron_MethodDecl *)decl)->body;
    if (!body || depth > 6) return all;
    if (c->body_count == c->body_cap) {
        int ncap = c->body_cap ? c->body_cap * 2 : 16;
        BodyEff *grown = (BodyEff *)iron_arena_alloc(c->arena, sizeof(BodyEff) * (size_t)ncap,
                                                     _Alignof(BodyEff));
        if (!grown) return all;
        if (c->body_count) memcpy(grown, c->bodies, sizeof(BodyEff) * (size_t)c->body_count);
        c->bodies = grown;
        c->body_cap = ncap;
    }
    int at = c->body_count++;
    c->bodies[at] = (BodyEff){ decl, all, depth, false };
    Eff e;
    memset(&e, 0, sizeof(e));
    int n = 0;
    Iron_Node *const *nodes = collect_all((Iron_Node *)body, &n, c->arena);
    for (int i = 0; i < n; i++) eff_node(c, nodes[i], &e);
    /* Its own locals are not the caller's, and an `init` fills in an
     * object no one else holds yet. */
    bool init = decl->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)decl)->is_init;
    e.overwrites = (e.overwrites_param && !init) || e.writes;
    e.overwrites_param = false;
    c->bodies[at].eff = e;
    c->bodies[at].done = true;
    return e;
}

/* The depth eff_node summarizes a callee's body at: one more than the
 * body being summarized, if any. */
static int body_depth(const Cands *c) {
    int d = 0;
    for (int i = 0; i < c->body_count; i++)
        if (!c->bodies[i].done && c->bodies[i].depth + 1 > d) d = c->bodies[i].depth + 1;
    return d;
}

/* What one node does itself (not its children). */
static void eff_node(Cands *c, const Iron_Node *n, Eff *e) {
    switch ((int)n->kind) {
        case IRON_NODE_SPAWN:
            e->caps |= IRON_CAP_SPAWN;
            if (!e->sync) e->sync_what = "starts a task";
            e->sync = true;
            break;
        case IRON_NODE_FOR:
            if (((const Iron_ForStmt *)n)->is_parallel) {
                e->caps |= IRON_CAP_SPAWN;
                if (!e->sync) e->sync_what = "runs a parallel loop";
                e->sync = true;
            }
            break;
        case IRON_NODE_WHILE:
            e->loops = true;
            break;
        case IRON_NODE_AWAIT: {
            const Iron_Node *h = ((const Iron_AwaitExpr *)n)->handle;
            if (!e->sync)
                e->sync_what = h && h->kind == IRON_NODE_IDENT
                                   ? fmt(c->arena, "awaits `%s`", ((const Iron_Ident *)h)->name)
                                   : "awaits a task";
            e->sync = true;
            break;
        }
        case IRON_NODE_INDEX:
            e->stops = true;
            if (type_reaches(expr_type(((const Iron_IndexExpr *)n)->object))) e->reads = true;
            break;
        case IRON_NODE_BINARY: {
            /* An integer division, modulo or shift by anything but a
             * literal that is not zero may stop the program. */
            const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)n;
            if (b->op == IRON_TOK_SLASH || b->op == IRON_TOK_PERCENT || b->op == IRON_TOK_SHL ||
                b->op == IRON_TOK_SHR) {
                bool literal = b->right && b->right->kind == IRON_NODE_INT_LIT &&
                               ((const Iron_IntLit *)b->right)->value &&
                               strcmp(((const Iron_IntLit *)b->right)->value, "0") != 0;
                if (!literal && iron_type_is_integer(expr_type(n))) e->stops = true;
            }
            break;
        }
        case IRON_NODE_FIELD_ACCESS: {
            const Iron_Node *obj = ((const Iron_FieldAccess *)n)->object;
            if (type_reaches(expr_type(obj)) || ident_reaches(obj)) e->reads = true;
            break;
        }
        case IRON_NODE_IDENT: {
            if (type_is_pointer(expr_type(n))) e->derefs = true;
            const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
            const Iron_Node *d = sym ? sym->decl_node : NULL;
            if (d && ((d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global) ||
                      (d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global)))
                e->reads = true;
            break;
        }
        case IRON_NODE_ASSIGN: {
            const Iron_Node *t = ((const Iron_AssignStmt *)n)->target;
            /* The value replaced is dropped. */
            e->caps |= type_blocks_caps(c, expr_type(t));
            if (!type_is_handle(expr_type(t))) {
                e->overwrites = true;
                if (is_param_or_self(place_root(t))) e->overwrites_param = true;
            }
            while (t && (t->kind == IRON_NODE_FIELD_ACCESS || t->kind == IRON_NODE_INDEX)) {
                const Iron_Node *o = t->kind == IRON_NODE_FIELD_ACCESS
                                         ? ((const Iron_FieldAccess *)t)->object
                                         : ((const Iron_IndexExpr *)t)->object;
                if (type_reaches(expr_type(o))) e->writes = true;
                t = o;
            }
            if (ident_reaches(t)) e->writes = true;
            break;
        }
        case IRON_NODE_FREE:
        case IRON_NODE_LEAK:
            /* Ends the binding (the event the error is about) and runs its
             * `drop`. */
            e->caps |= type_blocks_caps(c, expr_type(((const Iron_FreeStmt *)n)->expr));
            break;
        case IRON_NODE_VAL_DECL:
        case IRON_NODE_VAR_DECL: {
            /* Its `drop` runs when its block ends, in reverse order of
             * declaration. */
            const Iron_Type *t = n->kind == IRON_NODE_VAL_DECL
                                     ? ((const Iron_ValDecl *)n)->declared_type
                                     : ((const Iron_VarDecl *)n)->declared_type;
            const Iron_Node *init = n->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)n)->init
                                                                  : ((const Iron_VarDecl *)n)->init;
            if (!t) t = expr_type(init);
            if (n->kind == IRON_NODE_VAL_DECL && init && init->kind == IRON_NODE_LAMBDA) {
                /* A closure written here, never replaced: what ends with
                 * it is what it captured. */
                e->caps |= lambda_blocks_caps(c, (const Iron_LambdaExpr *)init);
            } else {
                e->caps |= type_blocks_caps(c, t);
            }
            if (guard_type(t)) {
                if (!e->sync) e->sync_what = "holds a lock until its block ends";
                e->sync = true;
            }
            break;
        }
        case IRON_NODE_CALL:
        case IRON_NODE_METHOD_CALL:
        case IRON_NODE_CONSTRUCT: {
            const Iron_Node *target = c->calls ? iron_borrow_call_target(c->calls, n) : NULL;
            const char *method = n->kind == IRON_NODE_METHOD_CALL
                                     ? ((const Iron_MethodCallExpr *)n)->method : NULL;
            const char *recv = n->kind == IRON_NODE_METHOD_CALL
                                   ? type_name_of(((const Iron_MethodCallExpr *)n)->object) : NULL;
            if (recv && sync_type(recv) && method && strcmp(method, "len") != 0) {
                if (!e->sync) e->sync_what = fmt(c->arena, "calls `%s.%s`", recv, method);
                e->sync = true;
            }
            /* A method called through a handle, a pointer, a `heap` value or
             * on a global may change what it reaches. */
            if (n->kind == IRON_NODE_METHOD_CALL) {
                const Iron_Node *obj = ((const Iron_MethodCallExpr *)n)->object;
                const Iron_Node *root = obj;
                while (root && (root->kind == IRON_NODE_FIELD_ACCESS || root->kind == IRON_NODE_INDEX))
                    root = root->kind == IRON_NODE_FIELD_ACCESS
                               ? ((const Iron_FieldAccess *)root)->object
                               : ((const Iron_IndexExpr *)root)->object;
                if (type_reaches(expr_type(obj)) || ident_reaches(root)) e->writes = true;
            }
            if (target && (target->kind == IRON_NODE_FUNC_DECL || target->kind == IRON_NODE_METHOD_DECL)) {
                bool known = target->kind == IRON_NODE_FUNC_DECL
                                 ? ((const Iron_FuncDecl *)target)->caps_known
                                 : ((const Iron_MethodDecl *)target)->caps_known;
                uint8_t caps = target->kind == IRON_NODE_FUNC_DECL
                                   ? ((const Iron_FuncDecl *)target)->caps
                                   : ((const Iron_MethodDecl *)target)->caps;
                if (!known) e->unknown = true;
                e->caps |= caps;
                if (iron_borrow_decl_is_foreign(target)) {
                    if (!runtime_never_stops(method)) e->stops = true;
                } else {
                    /* What its body may do. */
                    Eff b = eff_body(c, target, body_depth(c));
                    uint8_t keep = e->caps;
                    const char *what = e->sync_what;
                    bool sync = e->sync;
                    eff_join(e, &b);
                    e->caps = (uint8_t)(keep | caps);
                    e->sync = sync || b.sync;
                    const char *callee = target->kind == IRON_NODE_FUNC_DECL
                                             ? ((const Iron_FuncDecl *)target)->name
                                             : ((const Iron_MethodDecl *)target)->method_name;
                    if (!sync && b.sync)
                        e->sync_what = fmt(c->arena, "calls `%s`, which synchronizes",
                                           callee ? callee : "?");
                    else
                        e->sync_what = what;
                }
            } else if (target) {
                e->unknown = true;   /* through an interface */
                e->reads = e->writes = true;
            } else if (n->kind == IRON_NODE_CALL) {
                const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
                const Iron_Symbol *sym = ce->callee && ce->callee->kind == IRON_NODE_IDENT
                                             ? ((const Iron_Ident *)ce->callee)->resolved_sym : NULL;
                static const char *const none[] = { "len", "min", "max", "clamp", "abs", "range",
                                                    NULL };
                if (ce->is_primitive_cast || ce->desugared) {
                    e->stops = true;
                } else if (sym && sym->sym_kind == IRON_SYM_TYPE) {
                    /* An object made without an `init`: its fields set. */
                } else if (sym && sym->sym_kind == IRON_SYM_FUNCTION && !sym->decl_node) {
                    if (!strcmp(sym->name, "println") || !strcmp(sym->name, "print") ||
                        !strcmp(sym->name, "readline"))
                        e->caps |= IRON_CAP_IO;
                    else if (!strncmp(sym->name, "assert", 6))
                        e->caps |= IRON_CAP_PANIC;
                    else if (!name_in(sym->name, none))
                        e->unknown = e->reads = e->writes = true;
                } else {
                    e->unknown = true;   /* a function value */
                    e->reads = e->writes = true;
                }
            } else if (n->kind == IRON_NODE_METHOD_CALL) {
                /* A method of a built-in type (a list, a map): it changes
                 * only its receiver, and may stop at a check. */
                if (!runtime_never_stops(method)) e->stops = true;
                static const char *const mut[] = { "push", "pop", "set", "insert", "remove",
                                                   "clear", "reverse", "sort", "put", NULL };
                if (name_in(method, mut)) {
                    e->overwrites = true;
                    if (is_param_or_self(place_root(((const Iron_MethodCallExpr *)n)->object)))
                        e->overwrites_param = true;
                }
            }
            break;
        }
        default:
            break;
    }
}

/* What the code under `root` may do, the nodes inside `skip` left out
 * (and, with `before`, only the nodes that run before `skip` does: those
 * that end before it starts). */
static Eff eff_of(Cands *c, const Iron_Node *root, const Iron_Node *skip, bool before) {
    Eff e;
    memset(&e, 0, sizeof(e));
    if (!root) return e;
    int n = 0;
    Iron_Node *const *all = collect_all((Iron_Node *)root, &n, c->arena);
    for (int i = 0; i < n; i++) {
        const Iron_Node *x = all[i];
        if (skip) {
            if (x == skip || contains(skip->span, x->span)) continue;
            if (before) {
                if (contains(x->span, skip->span)) continue;   /* runs after its operands */
                if (end_line_of(x->span) > skip->span.line ||
                    (end_line_of(x->span) == skip->span.line && end_col_of(x->span) >= skip->span.col))
                    continue;
            }
        }
        eff_node(c, x, &e);
    }
    return e;
}

/* Words for what code may do: "io and a run-time check". */
static const char *eff_words(const Cands *c, const Eff *e) {
    char buf[256];
    buf[0] = '\0';
    size_t len = 0;
    int parts = 0;
#define WORD(w)                                                                 \
    do {                                                                        \
        len += (size_t)snprintf(buf + len, sizeof(buf) - len, "%s%s",          \
                                parts ? ", " : "", (w));                        \
        if (len >= sizeof(buf)) len = sizeof(buf) - 1;                          \
        parts++;                                                                \
    } while (0)
    for (int i = 0; i < IRON_CAP_COUNT; i++)
        if (e->caps & (1u << i) && (1u << i) != IRON_CAP_SPAWN) WORD(iron_cap_name(i));
    if (e->sync) WORD(e->sync_what ? e->sync_what : "synchronizes with another thread");
    if (e->stops) WORD("a run-time check");
    if (e->unknown) WORD("calls code whose effects are not known");
    if (e->loops) WORD("a loop that may not end");
    if (!parts && e->writes) WORD("writes shared state");
    else if (!parts && e->reads) WORD("reads shared state");
    if (!parts) WORD("nothing observable");
#undef WORD
    return iron_arena_strdup(c->arena, buf, strlen(buf));
}

/* Is statement `s` (of the block) one of the events of the error's loan
 * path? The fix changes the order of those on purpose. */
static bool on_path(const Cands *c, const Iron_Node *s) {
    for (int i = 0; c->diag && i < c->diag->step_count; i++)
        if (contains(s->span, point_of(c->diag->steps[i].span))) return true;
    return false;
}

/* Is the end of the error's loan path a call that assigns the field which
 * held the only handle to a `shared` object (borrow_loans.c, end_handle)?
 * Such a call does more than end something: the field holds another object
 * afterwards, so a statement that reads the field gives another result on
 * the other side of it. */
static bool end_assigns(const Cands *c) {
    for (int i = 0; c->diag && i < c->diag->step_count; i++) {
        const char *label = c->diag->steps[i].label;
        if (label && strstr(label, "may be assigned by")) return true;
    }
    return false;
}

/* Is the error about a `match` arm that reads its payload in place after
 * the subject was replaced (borrow_operands.c, view_emit)? No run-time
 * check stops that program: it reads freed memory, and a fix that puts
 * the read first changes what it prints. */
static bool reads_freed_payload(const Cands *c) {
    for (int i = 0; c->diag && i < c->diag->step_count; i++) {
        const char *label = c->diag->steps[i].label;
        if (label && strstr(label, "view the payload of this subject")) return true;
    }
    return false;
}

/* Does `m` write a binding `t` reads, or the other way around? Against an
 * event of the path only what is declared or assigned counts, as in
 * `independent`, unless the path ends by a call that assigns a handle
 * (end_assigns): then what a call is given counts there too. */
static bool conflicts(const Cands *c, const Iron_Node *m, const Iron_Node *t) {
    bool calls = !on_path(c, t) || !on_path(c, m) || end_assigns(c);
    const char *w[64];
    int n = written_by(m, w, 64, calls, c->arena);
    if (n < 0) return true;
    for (int k = 0; k < n; k++)
        if (stmt_mentions(c->src, t, w[k])) return true;
    n = written_by(t, w, 64, calls, c->arena);
    if (n < 0) return true;
    for (int k = 0; k < n; k++)
        if (stmt_mentions(c->src, m, w[k])) return true;
    return false;
}

/* Label the next candidate: `moved` (its effects `em`) now runs on the
 * other side of the statements `crossed[0..n)` (and of `extra`, the part
 * of a statement that runs before an expression computed earlier);
 * `after` says on which side. */
static void label_order(Cands *c, const Iron_Node *moved, const Eff *em,
                        const Iron_Node *const *crossed, int n, const Eff *extra, bool after) {
    Eff ec;
    memset(&ec, 0, sizeof(ec));
    const Iron_Node *first = NULL;   /* the first crossed statement that does something */
    const Iron_Node *conflict_with = NULL;
    for (int i = 0; i < n; i++) {
        if (!crossed[i]) continue;
        Eff one = eff_of(c, crossed[i], NULL, false);
        if (!first && eff_observable(&one)) first = crossed[i];
        eff_join(&ec, &one);
        /* Two events of the loan path are what the fix puts in another
         * order: what differs is the check the error is about. Not when
         * the end is a call that assigns a handle: a pointer taken after
         * it points into another object than one taken before it. */
        bool events = moved && on_path(c, moved) && on_path(c, crossed[i]) && !end_assigns(c);
        if (!conflict_with && moved && !events && conflicts(c, moved, crossed[i]))
            conflict_with = crossed[i];
    }
    if (extra) eff_join(&ec, extra);
    /* Code whose effects are not known (a closure) may read any binding
     * it captured: what the other side writes. */
    if (!conflict_with && moved) {
        const char *w[64];
        if (ec.unknown && written_by(moved, w, 64, true, c->arena) != 0) {
            for (int i = 0; i < n && !conflict_with; i++)
                if (crossed[i] && !(on_path(c, moved) && on_path(c, crossed[i]))) {
                    Eff one = eff_of(c, crossed[i], NULL, false);
                    if (one.unknown) conflict_with = crossed[i];
                }
        }
        for (int i = 0; em->unknown && i < n && !conflict_with; i++)
            if (crossed[i] && !(on_path(c, moved) && on_path(c, crossed[i])) &&
                written_by(crossed[i], w, 64, true, c->arena) != 0)
                conflict_with = crossed[i];
    }
    /* A pointer may point into what the other side overwrites. */
    bool aliased = (em->derefs && ec.overwrites) || (ec.derefs && em->overwrites);
    const char *what = moved ? node_text(c->src, moved, c->arena) : "it";
    const char *side = after ? "after" : "before";
    const char *other = first ? fmt(c->arena, "`%s`", node_text(c->src, first, c->arena))
                              : "the code it is moved past";
    c->behaviour = IRON_FIX_CHANGES_ORDER;
    if (reads_freed_payload(c)) {
        c->order = fmt(c->arena, "`%s` now runs %s %s: the payload is read before the change "
                                 "frees it, not after", what, side, other);
        return;
    }
    if (em->sync) {
        c->order = fmt(c->arena, "`%s` (%s) now runs %s %s", what,
                       em->sync_what ? em->sync_what : "synchronizes", side, other);
        return;
    }
    if (ec.sync) {
        c->order = fmt(c->arena, "`%s` (%s) now runs %s code that %s", what, eff_words(c, em),
                       side, ec.sync_what ? ec.sync_what : "synchronizes with another thread");
        return;
    }
    if (conflict_with) {
        c->order = fmt(c->arena, "`%s` now runs %s `%s`, which uses what it changes", what, side,
                       node_text(c->src, conflict_with, c->arena));
        return;
    }
    if (aliased) {
        c->order = fmt(c->arena, "`%s` now runs %s %s, and a pointer one of them uses may point "
                                 "into what the other overwrites", what, side, other);
        return;
    }
    /* One side does nothing observable and writes nothing the other reads. */
    if ((eff_inert(em) && !(em->reads && ec.writes)) ||
        (eff_inert(&ec) && !(ec.reads && em->writes))) {
        c->behaviour = IRON_FIX_KEEPS_BEHAVIOUR;
        c->order = NULL;
        return;
    }
    c->order = fmt(c->arena, "`%s` (%s) now runs %s %s (%s)", what, eff_words(c, em), side, other,
                   eff_words(c, &ec));
}

/* Label a statement of block `b` moved: from index `from` past the
 * statements lo..hi of the same block. */
static void label_move(Cands *c, const Iron_Block *b, int from, int lo, int hi) {
    const Iron_Node *crossed[256];
    int n = 0;
    for (int i = lo; i <= hi && n < 256; i++)
        if (i != from) crossed[n++] = b->stmts[i];
    Eff em = eff_of(c, b->stmts[from], NULL, false);
    label_order(c, b->stmts[from], &em, crossed, n, NULL, from < lo);
}

/* A statement moved out of the statement `owner` (an `if`, an `in`
 * block) to before it: it now runs before the rest of `owner`, and runs
 * even when `owner` would not have run it. */
static void label_lift(Cands *c, const Iron_Node *stmt, const Iron_Node *owner) {
    Eff em = eff_of(c, stmt, NULL, false);
    Eff rest = eff_of(c, owner, stmt, false);
    if (!eff_inert(&em)) {
        c->behaviour = IRON_FIX_CHANGES_ORDER;
        c->order = fmt(c->arena, "`%s` (%s) now runs before line %u, and also when that "
                                 "statement would not have run it",
                       node_text(c->src, stmt, c->arena), eff_words(c, &em),
                       (unsigned)owner->span.line);
        return;
    }
    label_order(c, stmt, &em, NULL, 0, &rest, false);
}

/* The statements of a bare block lifted into the enclosing block: its
 * deferred statements and the `drop` of its locals now run when the
 * enclosing block ends. */
static void label_unblock(Cands *c, const Iron_Block *b) {
    for (int i = 0; i < b->stmt_count; i++) {
        const Iron_Node *s = b->stmts[i];
        if (!s) continue;
        Eff e;
        memset(&e, 0, sizeof(e));
        if (s->kind == IRON_NODE_DEFER) e = eff_of(c, s, NULL, false);
        else if (s->kind == IRON_NODE_VAL_DECL || s->kind == IRON_NODE_VAR_DECL) eff_node(c, s, &e);
        else continue;
        if (eff_observable(&e) || e.writes) {
            c->behaviour = IRON_FIX_CHANGES_ORDER;
            c->order = fmt(c->arena, "%s `%s` (%s) now runs when the enclosing block ends",
                           s->kind == IRON_NODE_DEFER ? "the deferred" : "the `drop` of",
                           node_text(c->src, s, c->arena), eff_words(c, &e));
            return;
        }
    }
    c->behaviour = IRON_FIX_KEEPS_BEHAVIOUR;
    c->order = NULL;
}

/* A copy of a value of type `t`: it is not observable unless the `copy`
 * blocks of what it holds have an effect. */
static void label_copy(Cands *c, const Iron_Type *t, const char *what) {
    uint8_t caps = type_blocks_caps(c, t);
    if (!caps) {
        c->behaviour = IRON_FIX_KEEPS_BEHAVIOUR;
        c->order = NULL;
        return;
    }
    Eff e;
    memset(&e, 0, sizeof(e));
    e.caps = caps;
    c->behaviour = IRON_FIX_CHANGES_ORDER;
    c->order = fmt(c->arena, "copying `%s` runs the `copy` blocks of its elements (%s)", what,
                   eff_words(c, &e));
}

/* Can the call `expr` is given to change it: is it the receiver of a
 * method that is not `readonly` or `pure`, or given to a `var` parameter
 * (or to a callee not known)? Then a copy in its place is observable: the
 * call changes the copy, not the original. */
static bool changed_by_call(Cands *c, const Iron_Node *stmt, const Iron_Node *expr) {
    int n = 0;
    Iron_Node *const *all = collect_all((Iron_Node *)stmt, &n, c->arena);
    for (int i = 0; i < n; i++) {
        const Iron_Node *x = all[i];
        const Iron_Node *const *args = NULL;
        int argc = 0;
        bool receiver = false;
        if (x->kind == IRON_NODE_METHOD_CALL) {
            const Iron_MethodCallExpr *m = (const Iron_MethodCallExpr *)x;
            receiver = m->object == expr;
            args = (const Iron_Node *const *)m->args;
            argc = m->arg_count;
        } else if (x->kind == IRON_NODE_CALL) {
            args = (const Iron_Node *const *)((const Iron_CallExpr *)x)->args;
            argc = ((const Iron_CallExpr *)x)->arg_count;
        } else if (x->kind == IRON_NODE_CONSTRUCT) {
            args = (const Iron_Node *const *)((const Iron_ConstructExpr *)x)->args;
            argc = ((const Iron_ConstructExpr *)x)->arg_count;
        } else {
            continue;
        }
        bool given = receiver;
        for (int k = 0; k < argc && !given; k++) given = args[k] == expr;
        if (!given) continue;
        const Iron_Node *target = c->calls ? iron_borrow_call_target(c->calls, x) : NULL;
        if (target && target->kind == IRON_NODE_METHOD_DECL) {
            const Iron_MethodDecl *md = (const Iron_MethodDecl *)target;
            if (receiver) return !md->is_readonly && !md->is_pure;
            for (int k = 0; k < md->param_count; k++)
                if (md->params[k] && ((const Iron_Param *)md->params[k])->is_var) return true;
            return false;
        }
        if (target && target->kind == IRON_NODE_FUNC_DECL) {
            const Iron_FuncDecl *fd = (const Iron_FuncDecl *)target;
            for (int k = 0; k < fd->param_count; k++)
                if (fd->params[k] && ((const Iron_Param *)fd->params[k])->is_var) return true;
            return false;
        }
        return true;
    }
    return false;
}

/* `expr`, a part of statement `stmt`, computed into a local before the
 * statements b->stmts[i..j-1] (none when j < i) and before what `stmt`
 * evaluates ahead of it; with `copy`, the local is a copy of the value. */
static void label_hoist(Cands *c, const Iron_Block *b, int i, int j, const Iron_Node *stmt,
                        const Iron_Node *expr, bool copy) {
    const Iron_Node *crossed[256];
    int n = 0;
    for (int k = i; b && k < j && n < 256; k++) crossed[n++] = b->stmts[k];
    Eff em = eff_of(c, expr, NULL, false);
    if (copy) em.caps |= type_blocks_caps(c, expr_type(expr));
    Eff before = eff_of(c, stmt, expr, true);
    label_order(c, expr, &em, crossed, n, &before, false);
    if (copy && changed_by_call(c, stmt, expr)) {
        c->behaviour = IRON_FIX_CHANGES_ORDER;
        c->order = fmt(c->arena, "the call changes the copy of `%s`, not the original",
                       node_text(c->src, expr, c->arena));
    }
}

/* The innermost node under `root` whose span starts where `at` starts and
 * that has a type: the expression a step of the path points at. */
static const Iron_Node *expr_at(const Cands *c, const Iron_Node *root, Iron_Span at) {
    int n = 0;
    Iron_Node *const *all = collect_all((Iron_Node *)root, &n, c->arena);
    const Iron_Node *best = NULL;
    for (int i = 0; i < n; i++) {
        const Iron_Node *x = all[i];
        if (x->span.line != at.line || x->span.col != at.col || !expr_type(x)) continue;
        if (end_line_of(x->span) == end_line_of(at) && end_col_of(x->span) == end_col_of(at))
            return x;
        if (!best || span_size(x->span) < span_size(best->span)) best = x;
    }
    return best;
}

/* A statement alone on its lines: from the start of its first line to the
 * start of the line after its last. */
static bool whole_lines(const Src *s, const Iron_Node *n, size_t *a, size_t *b) {
    Iron_Span sp = stmt_span(s, n);
    uint32_t el = end_line_of(sp), ec = end_col_of(sp);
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
    Place pf, pa;
    if (!c->behaviour && c->tree && parent_of(c->tree, from, &pf) &&
        parent_of(c->tree, after, &pa) && pf.block == pa.block)
        label_move(c, pf.block, pf.index, pf.index + 1, pa.index);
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
    Place pf, pb;
    if (!c->behaviour && c->tree && parent_of(c->tree, from, &pf) &&
        parent_of(c->tree, before, &pb)) {
        if (pf.block == pb.block)
            label_move(c, pf.block, pf.index, pb.index, pf.index - 1);
        else
            label_lift(c, from, before);
    }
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
    c->behaviour = IRON_FIX_KEEPS_BEHAVIOUR;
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
    if (!stmt_at(t, point_of(made->span), &pm) || !stmt_at(t, point_of(origin->span), &po) ||
        pm.block != po.block || po.index <= pm.index)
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
            label_unblock(c, b);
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

/* The error is about an element replaced under the loop that reads it
 * (#1538; the label borrow_structural.c gives the loop). The program as
 * written reads the element after it was replaced, which is freed memory
 * or the new value; over a copy the loop reads every element as it was
 * when the loop started. No run-time check stood between the two, so the
 * fix is not one that keeps the behaviour. */
static void label_element_copy(Cands *c, const Iron_DiagStep *made, const char *list) {
    if (!made->label || !strstr(made->label, "the loop variable is the element")) return;
    c->behaviour = IRON_FIX_CHANGES_ORDER;
    c->order = fmt(c->arena, "the loop reads the elements of `%s` as they were when it started, "
                             "not as they are replaced while it runs", list);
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
        label_copy(c, expr_type(f->iterable), list);
        label_element_copy(c, made, list);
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
    Place p = { NULL, NULL, -1 };
    int depth = stmt_at(t, made->span, &p) ? loop_depth(t, p.stmt) : 0;
    const Iron_Node *xs = p.stmt ? expr_at(c, p.stmt, made->span) : NULL;
    if (xs) label_copy(c, expr_type(xs), list);
    if (xs && changed_by_call(c, p.stmt, xs)) {
        c->behaviour = IRON_FIX_CHANGES_ORDER;
        c->order = fmt(c->arena, "the call changes the copy of `%s`, not the original", list);
    }
    label_element_copy(c, made, list);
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

static bool balanced(const char *p, size_t n);
static const char *task_handle(const Iron_Node *s);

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
    /* An element, not a statement the path points at (an assignment). */
    if (!balanced(expr, b - a) || strstr(expr, " = ")) return;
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
        const Iron_Node *el = expr_at(c, p.stmt, made->span);
        if (el) label_hoist(c, NULL, 0, -1, p.stmt, el, true);
        if (made->label && (strstr(made->label, "in use until the operation") ||
                            strstr(made->label, "lent here until the call returns"))) {
            /* An operand in use (#1522): the program before the fix reads
             * what the later operand left or freed, the fixed one reads
             * the value as it was. No run can show the two alike. */
            c->behaviour = IRON_FIX_CHANGES_ORDER;
            c->order = fmt(c->arena, "the operation uses `%s` as it was before the later "
                                     "change, not what the change left", expr);
        }
        if (made->label && strstr(made->label, "the loop variable is the element")) {
            /* A loop over an array of fixed size whose element is replaced
             * under it (#1538): what is bound is the array. */
            label_element_copy(c, made, expr);
            add(c, "bind", fmt(c->arena, "Loop over a copy of `%s` taken before the loop", expr),
                fmt(c->arena, "copies `%s` once before the loop; changes to it in the loop are "
                              "not seen by the loop", expr), 1, e, 2, group);
            continue;
        }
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
    c->behaviour = IRON_FIX_VOUCH;
    add(c, "vouch", "Mark the function `//iron:noborrow`",
        "the checker no longer checks the function: its author answers for the raw memory in "
        "it; keep such functions small", 10, &e, 1, c->next_group++);
}

/* ── Candidates from the events of the loan path (#1153) ─────────────────
 *
 * The generators above match one shape each. Those below take the events
 * of the path (where the loan is made, where its storage ends, where it is
 * used, and the related event), find the statements that hold them, and
 * change the order in which those statements run: run the earlier one
 * later, the later one earlier, an ending statement at the end of its
 * block, or compute the expression that makes the use before the event that
 * ends the loan. A task gets awaited before the code that races with it.
 * None of them looks at the shape of a particular trap, and each candidate
 * still has to pass the checker before it is offered. */

typedef struct {
    Iron_Node **items;
    int         count, cap;
    Iron_Arena *arena;
} NodeList;

static bool collect_visit(Iron_Visitor *v, Iron_Node *n) {
    NodeList *l = (NodeList *)v->ctx;
    push_node(&l->items, &l->count, &l->cap, n, l->arena);
    return true;
}

/* Every node of the tree under `root`, `root` first. */
static void collect(Iron_Node *root, NodeList *out, Iron_Arena *arena) {
    memset(out, 0, sizeof(*out));
    out->arena = arena;
    if (!root) return;
    Iron_Visitor v = { out, collect_visit, NULL };
    iron_ast_walk(root, &v);
}

static Iron_Node *const *collect_all(Iron_Node *root, int *count, Iron_Arena *arena) {
    NodeList l;
    collect(root, &l, arena);
    *count = l.count;
    return l.items;
}

/* Does the text of `n`'s lines name `id` as a word? */
static bool stmt_mentions(const Src *s, const Iron_Node *n, const char *id) {
    size_t k = strlen(id), x, y;
    Iron_Span sp = stmt_span(s, n);
    if (!k || !src_off(s, sp.line, 1, &x)) return false;
    y = line_next(s, end_line_of(sp));
    for (size_t p = x; p + k <= y; p++) {
        if (memcmp(s->text + p, id, k) != 0) continue;
        bool left = p == 0 || !ident_char(s->text[p - 1]);
        bool right = p + k >= s->len || !ident_char(s->text[p + k]);
        if (left && right) return true;
    }
    return false;
}

/* The binding an expression is a place of: `x` for `x`, `x.f`, `x[i]`. */
static const char *root_name(const Iron_Node *n) {
    while (n) {
        switch ((int)n->kind) {
            case IRON_NODE_IDENT: return ((const Iron_Ident *)n)->name;
            case IRON_NODE_FIELD_ACCESS: n = ((const Iron_FieldAccess *)n)->object; break;
            case IRON_NODE_INDEX: n = ((const Iron_IndexExpr *)n)->object; break;
            default: return NULL;
        }
    }
    return NULL;
}

/* The bindings a statement may write: what it declares or assigns, and the
 * receiver and arguments of every call in it (a call can change what it is
 * given). At most `max`; returns how many, or -1 when there are more. */
static int written_by(const Iron_Node *stmt, const char **out, int max, bool calls,
                      Iron_Arena *arena) {
    int n = 0;
#define PUT(name)                                      \
    do {                                               \
        const char *nm_ = (name);                      \
        if (nm_) {                                     \
            if (n == max) return -1;                   \
            out[n++] = nm_;                            \
        }                                              \
    } while (0)
    if (stmt->kind == IRON_NODE_VAL_DECL) {
        const Iron_ValDecl *v = (const Iron_ValDecl *)stmt;
        PUT(v->name);
        for (int i = 0; i < v->binding_count; i++) PUT(v->binding_names[i]);
    } else if (stmt->kind == IRON_NODE_VAR_DECL) {
        PUT(((const Iron_VarDecl *)stmt)->name);
    } else if (stmt->kind == IRON_NODE_SPAWN) {
        PUT(((const Iron_SpawnStmt *)stmt)->handle_name);
    }
    NodeList all;
    collect((Iron_Node *)stmt, &all, arena);
    for (int i = 0; i < all.count; i++) {
        const Iron_Node *x = all.items[i];
        if (x->kind == IRON_NODE_ASSIGN) {
            PUT(root_name(((const Iron_AssignStmt *)x)->target));
        } else if (!calls) {
            continue;
        } else if (x->kind == IRON_NODE_CALL) {
            const Iron_CallExpr *c = (const Iron_CallExpr *)x;
            for (int k = 0; k < c->arg_count; k++) PUT(root_name(c->args[k]));
        } else if (x->kind == IRON_NODE_METHOD_CALL) {
            const Iron_MethodCallExpr *m = (const Iron_MethodCallExpr *)x;
            /* `xs.len()` of a list or map reads it. */
            if (!m->is_builtin_len) PUT(root_name(m->object));
            for (int k = 0; k < m->arg_count; k++) PUT(root_name(m->args[k]));
        } else if (x->kind == IRON_NODE_FREE || x->kind == IRON_NODE_LEAK) {
            PUT(root_name(((const Iron_FreeStmt *)x)->expr));
        } else if (x->kind == IRON_NODE_AWAIT) {
            PUT(root_name(((const Iron_AwaitExpr *)x)->handle));
        }
    }
#undef PUT
    return n;
}

/* Can statement `from` of `b` run on the other side of statements lo..hi
 * (which do not include it) without a binding it writes being read there
 * or one they write being read by it? A textual test: a name that occurs
 * at all counts as read. Against statement `event` (the other event of the
 * loan path, whose order with `from` is what the fix changes; -1 for none)
 * only what is declared or assigned counts, not what calls are given. */
static bool independent(const Src *s, const Iron_Block *b, int from, int lo, int hi, int event,
                        Iron_Arena *arena) {
    const char *w[64], *ws[64];
    int n = written_by(b->stmts[from], w, 64, true, arena);
    int ns = written_by(b->stmts[from], ws, 64, false, arena);
    if (n < 0 || ns < 0) return false;
    for (int i = lo; i <= hi; i++) {
        if (i == from || !b->stmts[i]) continue;
        bool calls = i != event;
        for (int k = 0; k < (calls ? n : ns); k++)
            if (stmt_mentions(s, b->stmts[i], calls ? w[k] : ws[k])) return false;
        const char *o[64];
        int m = written_by(b->stmts[i], o, 64, calls, arena);
        if (m < 0) return false;
        for (int k = 0; k < m; k++)
            if (stmt_mentions(s, b->stmts[from], o[k])) return false;
    }
    return true;
}

/* Does a statement lo..hi of `b` declare `name` or assign it (or a part
 * of it) anywhere inside? True for a NULL name. */
static bool rebinds(const Iron_Block *b, int lo, int hi, const char *name) {
    if (!name) return true;
    for (int i = lo; i <= hi; i++) {
        const Iron_Node *s = b->stmts[i];
        if (!s) continue;
        if (s->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)s)->name &&
            strcmp(((const Iron_ValDecl *)s)->name, name) == 0)
            return true;
        if (s->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)s)->name &&
            strcmp(((const Iron_VarDecl *)s)->name, name) == 0)
            return true;
        if (s->kind == IRON_NODE_ASSIGN) {
            const char *r = root_name(((const Iron_AssignStmt *)s)->target);
            if (r && strcmp(r, name) == 0) return true;
        }
    }
    return false;
}

/* A statement that changes where control goes, or what a block's exit
 * does: it stays where it is. */
static bool fixed_stmt(const Iron_Node *n) {
    return !n || n->kind == IRON_NODE_RETURN || n->kind == IRON_NODE_BREAK ||
           n->kind == IRON_NODE_CONTINUE || n->kind == IRON_NODE_DEFER;
}

static bool moved_try_visit(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_UNARY && (int)((const Iron_UnaryExpr *)n)->op == IRON_TOK_TRY)
        *(bool *)v->ctx = true;
    return !*(bool *)v->ctx;
}

/* A statement a fix may not move past another: a fixed one, and one that
 * holds a `try`, which may return from the function (#2037). */
static bool unmovable_stmt(const Iron_Node *n) {
    if (fixed_stmt(n)) return true;
    bool has_try = false;
    Iron_Visitor v = { .ctx = &has_try, .visit_node = moved_try_visit };
    iron_ast_walk((Iron_Node *)n, &v);
    return has_try;
}

/* Is the text balanced in its brackets and quotes? (A span that is a
 * little off, as the span of a field access can be, is left alone.) */
static bool balanced(const char *p, size_t n) {
    int depth = 0;
    bool quote = false;
    for (size_t i = 0; i < n; i++) {
        char ch = p[i];
        if (quote) {
            if (ch == '\\') i++;
            else if (ch == '"') quote = false;
            continue;
        }
        if (ch == '"') quote = true;
        else if (ch == '(' || ch == '[' || ch == '{') depth++;
        else if (ch == ')' || ch == ']' || ch == '}') {
            if (--depth < 0) return false;
        }
    }
    return depth == 0 && !quote;
}

/* A fresh local name: `base`, or `base2`, `base3`, ... */
static const char *fresh_name(Cands *c, const char *base) {
    char name[64];
    snprintf(name, sizeof(name), "%s", base);
    for (int k = 2; word_in(c->src, name) && k < 100; k++)
        snprintf(name, sizeof(name), "%s%d", base, k);
    return iron_arena_strdup(c->arena, name, strlen(name));
}

/* Two candidates that make the same edits are one. */
static bool same_edits(const Iron_BorrowFix *a, const Iron_FixEdit *e, int n) {
    if (a->edit_count != n) return false;
    for (int i = 0; i < n; i++)
        if (a->edits[i].start != e[i].start || a->edits[i].end != e[i].end ||
            strcmp(a->edits[i].new_text, e[i].new_text) != 0)
            return false;
    return true;
}

static void add_new(Cands *c, const char *kind, const char *title, const char *effect, int cost,
                    const Iron_FixEdit *edits, int n, int group) {
    for (int i = 0; i < c->count; i++) {
        if (same_edits(&c->items[i].fix, edits, n)) {
            c->behaviour = NULL;
            c->order = NULL;
            return;
        }
    }
    add(c, kind, title, effect, cost, edits, n, group);
}

/* Statement `from` moved to after statement `after` of one block (as
 * move_after), or before `before` (as move_before), without a duplicate. */
static void move_after_new(Cands *c, const Iron_Node *from, const Iron_Node *after,
                           const char *kind, const char *title, const char *effect, int cost) {
    int before = c->count;
    Cands probe = *c;
    move_after(&probe, from, after, kind, title, effect, c->next_group);
    if (probe.count == before) return;
    Candidate made = probe.items[probe.count - 1];
    c->items = probe.items;
    c->cap = probe.cap;
    c->behaviour = made.fix.behaviour;
    c->order = made.fix.order;
    add_new(c, kind, title, effect, cost, made.fix.edits, made.fix.edit_count, c->next_group++);
}

static void move_before_new(Cands *c, const Iron_Node *from, const Iron_Node *before_stmt,
                            const char *kind, const char *title, const char *effect, int cost) {
    int before = c->count;
    Cands probe = *c;
    move_before(&probe, from, before_stmt, kind, title, effect, c->next_group);
    if (probe.count == before) return;
    Candidate made = probe.items[probe.count - 1];
    c->items = probe.items;
    c->cap = probe.cap;
    c->behaviour = made.fix.behaviour;
    c->order = made.fix.order;
    add_new(c, kind, title, effect, cost, made.fix.edits, made.fix.edit_count, c->next_group++);
}

/* The last statement of `b` a statement can be moved after: the last one,
 * or the one before a final `return`, `break` or `continue`. -1 if none. */
static int last_movable_slot(const Iron_Block *b) {
    int last = b->stmt_count - 1;
    while (last >= 0 && !b->stmts[last]) last--;
    if (last >= 0 && fixed_stmt(b->stmts[last]) && b->stmts[last]->kind != IRON_NODE_DEFER) last--;
    return last;
}

/* Is `inner` inside a lambda, a task, a nested block or the right side of
 * `and`/`or` under `stmt`? Then it may not run, or not run where `stmt`
 * runs, and computing it earlier would change more than the order. */
static bool conditional_in(const NodeList *all, const Iron_Node *stmt, const Iron_Node *inner) {
    for (int i = 0; i < all->count; i++) {
        const Iron_Node *x = all->items[i];
        if (x == stmt || x == inner || !contains(x->span, inner->span)) continue;
        if (x->kind == IRON_NODE_LAMBDA || x->kind == IRON_NODE_SPAWN || x->kind == IRON_NODE_BLOCK)
            return true;
        if (x->kind == IRON_NODE_BINARY) {
            const Iron_BinaryExpr *bx = (const Iron_BinaryExpr *)x;
            if ((bx->op == IRON_TOK_AND || bx->op == IRON_TOK_OR) && bx->right &&
                contains(bx->right->span, inner->span))
                return true;
        }
    }
    return false;
}

/* Compute `expr` (a part of statement `j` of `b`) into a local before
 * statement `i`, and use the local where it was. */
static void hoist_as(Cands *c, const Iron_Block *b, int i, int j, const Iron_Node *expr,
                     const char *base, const char *kw, const char *kind, int cost,
                     const char *why, int group) {
    const Iron_Node *at = b->stmts[i];
    if (expr->span.line != end_line_of(expr->span)) return;
    size_t a, z, x, y;
    if (!src_off(c->src, expr->span.line, expr->span.col, &a) ||
        !src_off(c->src, expr->span.line, end_col_of(expr->span) + 1, &z) || z <= a)
        return;
    if (!balanced(c->src->text + a, z - a)) return;
    if (!whole_lines(c->src, at, &x, &y)) return;
    /* What the expression reads is not written between `i` and `j`. What
     * `i` does to the value is the event the expression is moved ahead of;
     * only what it declares counts. */
    const char *text = dup_range(c->arena, c->src->text + a, z - a);
    for (int k = i; k < j; k++) {
        const char *w[64];
        int n;
        if (k == i) {
            const Iron_Node *si = b->stmts[i];
            n = 0;
            if (si->kind == IRON_NODE_VAL_DECL || si->kind == IRON_NODE_VAR_DECL ||
                si->kind == IRON_NODE_SPAWN) {
                const char *nm = task_handle(si);
                if (nm) w[n++] = nm;
            }
        } else {
            n = written_by(b->stmts[k], w, 64, true, c->arena);
        }
        if (n < 0) return;
        for (int m = 0; m < n; m++) {
            size_t len = strlen(w[m]);
            for (const char *p = text; (p = strstr(p, w[m])) != NULL; p += len) {
                bool left = p == text || !ident_char(p[-1]);
                bool right = !ident_char(p[len]);
                if (left && right) return;
            }
        }
    }
    const char *name = fresh_name(c, base);
    size_t ind = indent_of(c->src, at->span.line);
    size_t len = ind + strlen(name) + (z - a) + 16;
    char *line = (char *)iron_arena_alloc(c->arena, len, 1);
    if (!line) return;
    memcpy(line, c->src->text + x, ind);
    snprintf(line + ind, len - ind, "%s %s = %s\n", kw, name, text);
    Iron_FixEdit e[2] = { edit_at(c, x, x, line), edit_at(c, a, z, name) };
    label_hoist(c, b, i, j, b->stmts[j], expr, strcmp(kind, "bind") == 0);
    add_new(c, kind,
            fmt(c->arena, "Compute `%s` before line %u", text, (unsigned)at->span.line),
            fmt(c->arena, "`%s` runs before line %u instead of on line %u%s", text,
                (unsigned)at->span.line, (unsigned)expr->span.line, why),
            cost, e, 2, group);
}

static void hoist(Cands *c, const Iron_Block *b, int i, int j, const Iron_Node *expr,
                  const char *base, const char *kind, int cost, const char *why) {
    hoist_as(c, b, i, j, expr, base, "val", kind, cost, why, c->next_group++);
}

/* The calls and awaits of statement `j` that hold `span`, innermost first,
 * that can be computed before the statement. */
static int hoistable(const NodeList *all, const Iron_Node *stmt, Iron_Span span,
                     const Iron_Node **out, int max) {
    int n = 0;
    const Iron_Node *init = NULL;
    if (stmt->kind == IRON_NODE_VAL_DECL) init = ((const Iron_ValDecl *)stmt)->init;
    if (stmt->kind == IRON_NODE_VAR_DECL) init = ((const Iron_VarDecl *)stmt)->init;
    for (int i = 0; i < all->count; i++) {
        const Iron_Node *x = all->items[i];
        if (x->kind != IRON_NODE_CALL && x->kind != IRON_NODE_METHOD_CALL &&
            x->kind != IRON_NODE_AWAIT)
            continue;
        if (x == stmt || x == init || !contains(x->span, span)) continue;
        if (x->span.line == stmt->span.line && x->span.col == stmt->span.col &&
            span_size(x->span) == span_size(stmt->span))
            continue;
        if (conditional_in(all, stmt, x)) continue;
        /* Kept innermost first: the smallest spans. */
        int k = n;
        if (n < max) n++;
        else if (span_size(out[max - 1]->span) <= span_size(x->span)) continue;
        else k = max - 1;
        out[k] = x;
        for (; k > 0 && span_size(out[k - 1]->span) > span_size(out[k]->span); k--) {
            const Iron_Node *tmp = out[k - 1];
            out[k - 1] = out[k];
            out[k] = tmp;
        }
    }
    return n;
}

/* Every two events of the path that sit in different statements of one
 * block: run the earlier statement after the later one, the later one
 * before the earlier one, an ending statement at the end of the block, or
 * compute the part of the later statement that makes the use first. */
static void gen_reorder(Cands *c, const Tree *t, const Iron_Diagnostic *d) {
    int seen[32][3];
    int nseen = 0;
    for (int p = 0; p < d->step_count; p++) {
        for (int q = 0; q < d->step_count; q++) {
            if (p == q) continue;
            Iron_Span sp = point_of(d->steps[p].span), sq = point_of(d->steps[q].span);
            for (int bi = 0; bi < t->count; bi++) {
                Iron_Block *b = t->blocks[bi];
                int i = index_at(b, sp), j = index_at(b, sq);
                if (i < 0 || j < 0 || i >= j) continue;
                bool dup = false;
                for (int k = 0; k < nseen; k++)
                    if (seen[k][0] == bi && seen[k][1] == i && seen[k][2] == j) dup = true;
                if (dup || nseen == 32) continue;
                seen[nseen][0] = bi;
                seen[nseen][1] = i;
                seen[nseen][2] = j;
                nseen++;
                Iron_Node *si = b->stmts[i], *sj = b->stmts[j];
                const char *ti = node_text(c->src, si, c->arena);
                const char *tj = node_text(c->src, sj, c->arena);
                /* The earlier statement after the later one. */
                if (!unmovable_stmt(si) && independent(c->src, b, i, i + 1, j, j, c->arena))
                    move_after_new(c, si, sj, "move",
                                   fmt(c->arena, "Move `%s` after line %u", ti,
                                       (unsigned)end_line_of(sj->span)),
                                   fmt(c->arena, "`%s` runs after line %u instead of before it",
                                       ti, (unsigned)sj->span.line), 0);
                /* The later statement before the earlier one. */
                if (!unmovable_stmt(sj) && independent(c->src, b, j, i, j - 1, i, c->arena))
                    move_before_new(c, sj, si, "move",
                                    fmt(c->arena, "Move `%s` before line %u", tj,
                                        (unsigned)si->span.line),
                                    fmt(c->arena, "`%s` runs before line %u instead of after it",
                                        tj, (unsigned)si->span.line), 0);
                /* An ending statement, or an assignment, at the end of
                 * the block. */
                int last = last_movable_slot(b);
                for (int k = 0; k < 2; k++) {
                    int e = k ? j : i;
                    Iron_Node *se = b->stmts[e];
                    if (last <= e || (!ending_stmt(se) && se->kind != IRON_NODE_ASSIGN)) continue;
                    /* A call moved past code that reads what it changes
                     * would change what that code sees. `free` and `leak`
                     * only end the binding: the code after may use it, but
                     * not give it another value. */
                    if (se->kind == IRON_NODE_FREE || se->kind == IRON_NODE_LEAK) {
                        if (rebinds(b, e + 1, last, root_name(((Iron_FreeStmt *)se)->expr)))
                            continue;
                    } else if (!independent(c->src, b, e, e + 1, last, -1, c->arena)) {
                        continue;
                    }
                    const char *te = node_text(c->src, se, c->arena);
                    move_after_new(c, se, b->stmts[last], "move",
                                   fmt(c->arena, "Move `%s` to the end of the block", te),
                                   fmt(c->arena, "`%s` runs when the block's other statements "
                                                 "are done", te), 0);
                }
                /* The part of the later statement that makes the use,
                 * computed before the earlier one. */
                NodeList all;
                collect(sj, &all, c->arena);
                const Iron_Node *ex[2] = { NULL, NULL };
                int nx = hoistable(&all, sj, sq, ex, 2);
                for (int k = 0; k < nx; k++)
                    hoist(c, b, i, j, ex[k], ex[k]->kind == IRON_NODE_AWAIT ? "done" : "early",
                          ex[k]->kind == IRON_NODE_AWAIT ? "await" : "move", 1, "");
            }
        }
    }
}

/* The handle of a statement that starts a task: `val h = spawn ...`, or
 * `spawn ... ` with no handle (NULL). */
static const char *task_handle(const Iron_Node *s) {
    if (s->kind == IRON_NODE_VAL_DECL) return ((const Iron_ValDecl *)s)->name;
    if (s->kind == IRON_NODE_VAR_DECL) return ((const Iron_VarDecl *)s)->name;
    if (s->kind == IRON_NODE_SPAWN) return ((const Iron_SpawnStmt *)s)->handle_name;
    return NULL;
}

/* The awaits of `name` under `root`. */
static int awaits_of(const NodeList *all, const char *name, const Iron_Node **out, int max) {
    int n = 0;
    for (int i = 0; i < all->count && n < max; i++) {
        const Iron_Node *x = all->items[i];
        if (x->kind != IRON_NODE_AWAIT) continue;
        const Iron_Node *h = ((const Iron_AwaitExpr *)x)->handle;
        if (h && h->kind == IRON_NODE_IDENT && ((const Iron_Ident *)h)->name &&
            strcmp(((const Iron_Ident *)h)->name, name) == 0)
            out[n++] = x;
    }
    return n;
}

/* B7, and B2 for a task that may still run: a task started in the
 * function and an event of the path after it. Await the task before that
 * event (move the `await`, or compute it into a local there), or, for a
 * task the function never awaits, await it at the end of its block. */
static void gen_task(Cands *c, const Tree *t, Iron_Node *unit, const Iron_Diagnostic *d) {
    NodeList fn;
    collect(unit, &fn, c->arena);
    for (int bi = 0; bi < t->count; bi++) {
        Iron_Block *b = t->blocks[bi];
        for (int k = 0; k < b->stmt_count; k++) {
            Iron_Node *s = b->stmts[k];
            if (!s || !starts_task(s)) continue;
            bool on_path = false;
            int first = -1;   /* the first event after the task starts */
            for (int p = 0; p < d->step_count; p++) {
                Iron_Span at = point_of(d->steps[p].span);
                if (contains(s->span, at) && index_at(b, at) == k) on_path = true;
                int j = index_at(b, at);
                if (j > k && (first < 0 || j < first)) first = j;
            }
            if (!on_path && first < 0) continue;
            const char *h = task_handle(s);
            const Iron_Node *aw[8];
            int na = h ? awaits_of(&fn, h, aw, 8) : 0;
            if (na > 0 && first > 0) {
                /* Await it before the first event after it starts. */
                for (int a = 0; a < na; a++) {
                    int w = index_at(b, point_of(aw[a]->span));
                    if (w < first) continue;
                    const Iron_Node *ws = b->stmts[w];
                    if (awaited(ws) == aw[a]) continue;   /* gen_await_first moves it */
                    NodeList all;
                    collect((Iron_Node *)ws, &all, c->arena);
                    if (conditional_in(&all, ws, aw[a])) continue;
                    hoist(c, b, first, w, aw[a], "done", "await", 1,
                          "; the task is finished before that line, and no longer runs alongside it");
                    break;
                }
            }
            if (na > 0 || !on_path) continue;
            /* Never awaited: await it when the block is done. */
            int last = b->stmt_count - 1;
            while (last >= 0 && !b->stmts[last]) last--;
            Iron_Node *tail = b->stmts[last];
            size_t ind = indent_of(c->src, s->span.line);
            size_t sa, sb;
            if (!whole_lines(c->src, s, &sa, &sb)) continue;
            const char *name = h;
            Iron_FixEdit e[2];
            int ne = 0;
            if (!name) {
                /* `spawn ...` becomes `val task = spawn ...`. */
                size_t at;
                if (s->kind != IRON_NODE_SPAWN || !src_off(c->src, s->span.line, s->span.col, &at))
                    continue;
                name = fresh_name(c, "task");
                e[ne++] = edit_at(c, at, at, fmt(c->arena, "val %s = ", name));
            }
            /* At the end of the block, or else before the first event
             * after the task starts: alternatives, the first that passes
             * is offered. */
            int group = c->next_group++;
            for (int where = 0; where < 2; where++) {
                size_t at, x, y;
                if (where == 0) {
                    if (fixed_stmt(tail) && tail->kind != IRON_NODE_DEFER) {
                        if (tail == s || !whole_lines(c->src, tail, &x, &y)) continue;
                        at = x;
                    } else {
                        if (!whole_lines(c->src, tail, &x, &y)) continue;
                        at = y;
                    }
                } else {
                    if (first <= k || !whole_lines(c->src, b->stmts[first], &x, &y)) continue;
                    at = x;
                }
                char *line = (char *)iron_arena_alloc(c->arena, ind + strlen(name) + 16, 1);
                if (!line) return;
                memcpy(line, c->src->text + sa, ind);
                snprintf(line + ind, strlen(name) + 16, "await %s\n", name);
                e[ne] = edit_at(c, at, at, line);
                /* Waiting for the task orders its effects before what
                 * follows the `await`. */
                c->behaviour = IRON_FIX_CHANGES_ORDER;
                c->order = fmt(c->arena, "the task started on line %u now finishes before the "
                                         "code after the new `await %s` runs",
                               (unsigned)s->span.line, name);
                if (where == 0)
                    add_new(c, "await", fmt(c->arena, "Await the task started on line %u at the "
                                                      "end of the block", (unsigned)s->span.line),
                            "the task is finished before the block ends; the code before that "
                            "still runs alongside it", 1, e, ne + 1, group);
                else
                    add_new(c, "await", fmt(c->arena, "Await the task started on line %u before "
                                                      "line %u", (unsigned)s->span.line,
                                            (unsigned)b->stmts[first]->span.line),
                            fmt(c->arena, "the task is finished before line %u; it no longer "
                                          "runs alongside that code",
                                (unsigned)b->stmts[first]->span.line), 1, e, ne + 1, group);
            }
        }
    }
}

/* B2: freed twice, one of the two a `defer free`. Remove the other. */
static void gen_drop_plain(Cands *c, const Tree *t, const Iron_Diagnostic *d) {
    if (!d->message || !strstr(d->message, "freed twice")) return;
    for (int s = 0; s < d->step_count; s++) {
        Place p;
        if (!stmt_at(t, point_of(d->steps[s].span), &p) || p.stmt->kind != IRON_NODE_FREE) continue;
        bool deferred = false;
        for (int o = 0; o < d->step_count; o++) {
            Place q;
            if (o != s && stmt_at(t, point_of(d->steps[o].span), &q) &&
                q.stmt->kind == IRON_NODE_DEFER)
                deferred = true;
        }
        if (!deferred) continue;
        size_t a, b;
        if (!whole_lines(c->src, p.stmt, &a, &b)) continue;
        const char *what = node_text(c->src, p.stmt, c->arena);
        Iron_FixEdit e = edit_at(c, a, b, "");
        c->behaviour = IRON_FIX_KEEPS_BEHAVIOUR;
        add_new(c, "remove", fmt(c->arena, "Remove `%s` on line %u", what,
                                 (unsigned)p.stmt->span.line),
                "the `defer` frees the value once, when the block ends", 0, &e, 1,
                c->next_group++);
    }
}

/* B1: the binding that takes the borrow is declared before what it
 * borrows from, so it is destroyed after it. Declare the origin before
 * that binding. */
static void gen_declare_before_borrower(Cands *c, const Tree *t, const Iron_Diagnostic *d) {
    const Iron_DiagStep *made = step_of(d, "creation"), *origin = step_of(d, "origin");
    if (!made || !origin) return;
    Place pm, po;
    if (!stmt_at(t, point_of(made->span), &pm) || !stmt_at(t, point_of(origin->span), &po)) return;
    if (po.stmt->kind != IRON_NODE_VAL_DECL && po.stmt->kind != IRON_NODE_VAR_DECL) return;
    const char *taker = NULL;
    if (pm.stmt->kind == IRON_NODE_ASSIGN) taker = root_name(((Iron_AssignStmt *)pm.stmt)->target);
    else if (pm.stmt->kind == IRON_NODE_METHOD_CALL)
        taker = root_name(((Iron_MethodCallExpr *)pm.stmt)->object);
    if (!taker) return;
    for (int k = 0; k < po.index; k++) {
        Iron_Node *s = po.block->stmts[k];
        if (!s || (s->kind != IRON_NODE_VAL_DECL && s->kind != IRON_NODE_VAR_DECL)) continue;
        const char *nm = s->kind == IRON_NODE_VAL_DECL ? ((Iron_ValDecl *)s)->name
                                                       : ((Iron_VarDecl *)s)->name;
        if (!nm || strcmp(nm, taker) != 0) continue;
        if (!independent(c->src, po.block, po.index, k, po.index - 1, -1, c->arena)) return;
        const char *name = po.stmt->kind == IRON_NODE_VAL_DECL ? ((Iron_ValDecl *)po.stmt)->name
                                                               : ((Iron_VarDecl *)po.stmt)->name;
        move_before_new(c, po.stmt, s, "move",
                        fmt(c->arena, "Declare `%s` before line %u", name ? name : "?",
                            (unsigned)s->span.line),
                        fmt(c->arena, "`%s` is destroyed after `%s`, which borrows from it: locals "
                                      "end in reverse order of declaration", name ? name : "?",
                            taker), 0);
        return;
    }
}

/* B1: an element lent to a call only, and kept past it. Take the element
 * into a local first: the borrow is then of the local. */
static void gen_bind_element(Cands *c, const Tree *t, const Iron_Diagnostic *d) {
    for (int s = 0; s < d->step_count; s++) {
        const Iron_DiagStep *st = &d->steps[s];
        if (!st->label || !strstr(st->label, "borrowed for this call only")) continue;
        Place p;
        if (!stmt_at(t, point_of(st->span), &p)) continue;
        NodeList all;
        collect(p.stmt, &all, c->arena);
        for (int i = 0; i < all.count; i++) {
            const Iron_Node *x = all.items[i];
            if (x->kind != IRON_NODE_INDEX || conditional_in(&all, p.stmt, x)) continue;
            /* The element that was lent, not an index of a literal or of
             * a result that holds the pointer (`[first(v[0])][0]`): bound
             * to a local, that is the stale pointer itself (#2747). */
            const Iron_Node *of = ((const Iron_IndexExpr *)x)->object;
            while (of && (of->kind == IRON_NODE_INDEX || of->kind == IRON_NODE_FIELD_ACCESS))
                of = of->kind == IRON_NODE_INDEX ? ((const Iron_IndexExpr *)of)->object
                                                 : ((const Iron_FieldAccess *)of)->object;
            if (!of || of->kind != IRON_NODE_IDENT) continue;
            /* A `val`, or a `var` when a method called on it changes it. */
            int group = c->next_group++;
            static const char *const kw[] = { "val", "var" };
            for (int k = 0; k < 2; k++)
                hoist_as(c, p.block, p.index, p.index, x, "item", kw[k], "bind", 1,
                         "; the borrow is of that copy, which lives to the end of the block",
                         group);
            return;
        }
    }
}

/* B5 in a function marked `//iron:borrow`: mark it `//iron:noborrow`
 * instead. */
static void gen_vouch_marked(Cands *c, Iron_Node *unit) {
    uint8_t hints = unit->kind == IRON_NODE_FUNC_DECL ? ((Iron_FuncDecl *)unit)->hints
                                                      : ((Iron_MethodDecl *)unit)->hints;
    if (!(hints & IRON_HINT_BORROW) || (hints & IRON_HINT_NOBORROW)) return;
    /* The marker is on one of the comment lines just above. */
    for (uint32_t l = unit->span.line; l > 1;) {
        l--;
        size_t a = line_start(c->src, l), e = line_next(c->src, l);
        size_t i = a;
        while (i < e && (c->src->text[i] == ' ' || c->src->text[i] == '\t')) i++;
        static const char mark[] = "//iron:borrow";
        size_t k = sizeof(mark) - 1;
        if (i + k <= e && memcmp(c->src->text + i, mark, k) == 0 &&
            (i + k == e || !ident_char(c->src->text[i + k]))) {
            Iron_FixEdit ed = edit_at(c, i, i + k, "//iron:noborrow");
            c->behaviour = IRON_FIX_VOUCH;
            add_new(c, "vouch", "Mark the function `//iron:noborrow` instead of `//iron:borrow`",
                    "the checker no longer checks the function: its author answers for the raw "
                    "memory in it; keep such functions small", 10, &ed, 1, c->next_group++);
            return;
        }
        if (i + 2 > e || c->src->text[i] != '/' || c->src->text[i + 1] != '/') return;
    }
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

static bool keeps(const Iron_BorrowFix *f) {
    return f->behaviour && strcmp(f->behaviour, IRON_FIX_KEEPS_BEHAVIOUR) == 0;
}

/* Does `a` rank after `b`: it costs more, or the same and only `b` keeps
 * the program's behaviour. */
static bool fix_after(const Iron_BorrowFix *a, const Iron_BorrowFix *b) {
    return a->cost > b->cost || (a->cost == b->cost && !keeps(a) && keeps(b));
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
    src.tree = &tree;
    Cands c = { NULL, 0, 0, arena, &src, target->span.filename, 0,
                &tree, target, borrow ? borrow->summaries : NULL, NULL, NULL, NULL, 0, 0,
                program, 0, 0, false, false };
    switch (target->code) {
        case IRON_ERR_BORROW_RAW_MEMORY:
            gen_vouch(&c, unit);
            gen_vouch_marked(&c, unit);
            break;
        case IRON_ERR_BORROW_CONSUMED:
            gen_drop_second(&c, &tree, target);
            gen_drop_plain(&c, &tree, target);
            gen_move_end(&c, &tree, target);
            gen_reorder(&c, &tree, target);
            gen_task(&c, &tree, unit, target);
            break;
        case IRON_ERR_BORROW_OUTLIVES:
            gen_move_end(&c, &tree, target);
            gen_declare_first(&c, &tree, target);
            gen_scope(&c, &tree, target);
            gen_declare_before_borrower(&c, &tree, target);
            gen_bind_element(&c, &tree, target);
            gen_reorder(&c, &tree, target);
            break;
        case IRON_ERR_BORROW_NOT_SENDABLE:
        case IRON_ERR_BORROW_GLOBAL_RACE:
            gen_await_first(&c, &tree, target);
            gen_task(&c, &tree, unit, target);
            gen_reorder(&c, &tree, target);
            break;
        case IRON_ERR_BORROW_STRUCTURAL: {
            const Iron_DiagStep *made = step_of(target, "creation");
            /* The loan is a `for` loop over the list, in the function or
             * in a callee it is given to. */
            if (made && made->label &&
                (strstr(made->label, "iterated") || strstr(made->label, "`for` loop over it")))
                gen_copy(&c, &tree, target);
            /* An operand given by address (a `var` argument, the place of
             * a compound assignment): a copy would take the change meant
             * for the place. */
            if (made && !(made->label && strstr(made->label, "its place is taken here")))
                gen_bind(&c, &tree, target);
            gen_reorder(&c, &tree, target);
            break;
        }
        case IRON_ERR_BORROW_LONG_LIVED:
            gen_reorder(&c, &tree, target);
            break;
        default:
            break;
    }
    if (c.count == 0) return 0;
    /* Cheapest first, of the same cost one that keeps the behaviour first
     * (stable, so a generator's order stands among equals), no more than IRON_BORROW_FIX_MAX_TRIED of them checked (each is an
     * analysis of the whole program), and none once
     * IRON_BORROW_FIX_MAX_OFFERED have passed. */
    for (int i = 1; i < c.count; i++) {
        Candidate x = c.items[i];
        int j = i - 1;
        while (j >= 0 && fix_after(&c.items[j].fix, &x.fix)) {
            c.items[j + 1] = c.items[j];
            j--;
        }
        c.items[j + 1] = x;
    }
    Iron_BorrowFix *fixes = (Iron_BorrowFix *)iron_arena_alloc(
        arena, sizeof(Iron_BorrowFix) * (size_t)c.count, _Alignof(Iron_BorrowFix));
    if (!fixes) return 0;
    int n = 0, tried = 0;
    int done_group = -1;
    for (int i = 0; i < c.count && tried < IRON_BORROW_FIX_MAX_TRIED &&
                    n < IRON_BORROW_FIX_MAX_OFFERED;
         i++) {
        if (c.items[i].group == done_group) continue;
        tried++;
        if (stats) stats->tried++;
        if (!verify(&c.items[i].fix, target, all, borrow, target->span.filename, text, len, recheck,
                    ctx))
            continue;
        if (stats) stats->verified++;
        fixes[n++] = c.items[i].fix;
        done_group = c.items[i].group;
    }
    /* Cheapest first, then one that keeps the behaviour, then fewest
     * edits; stable. */
    for (int i = 1; i < n; i++) {
        Iron_BorrowFix x = fixes[i];
        int j = i - 1;
        while (j >= 0 && (fix_after(&fixes[j], &x) ||
                          (fixes[j].cost == x.cost && keeps(&fixes[j]) == keeps(&x) &&
                           fixes[j].edit_count > x.edit_count))) {
            fixes[j + 1] = fixes[j];
            j--;
        }
        fixes[j + 1] = x;
    }
    for (int i = 0; stats && i < n; i++)
        if (keeps(&fixes[i])) stats->keeps_behaviour++;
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
    fputs(", \"behaviour\": ", out);
    iron_json_string(out, fix->behaviour ? fix->behaviour : IRON_FIX_CHANGES_ORDER);
    fputs(", \"order\": ", out);
    iron_json_string(out, fix->order);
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
