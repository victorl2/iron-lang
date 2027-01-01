/* borrow_runs.c — the `drop` and `copy` blocks a function runs, each as a
 * call of the block (#3673, #3684).
 *
 * The compiler runs the `drop` block of a value where the value ends and its
 * `copy` block where it is copied. No expression of the program says so. The
 * thread rule compares calls, so each such run is given to it as a method
 * call that the program did not write: the block is the callee and the value
 * the receiver. What is not decided here is what the block does: the readers
 * ask its summary and its body, as they do for a method.
 *
 * Where the values of a body end is what borrow_operands.c says for the rule
 * of views (iron_borrow_blocks_of_local and its neighbours). This file adds
 * which expressions give their value away (a field of a new object, an
 * element of a list) and so end nothing, which of them copy a place, and
 * which operations of a collection end elements. A block that can neither
 * start a task nor touch what another thread may reach is left out. */
#include "analyzer/borrow_runs.h"

#include "analyzer/borrow_operands.h"
#include "analyzer/borrow_receiver.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "util/arena.h"
#include "diagnostics/diagnostics.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>

typedef struct { const Iron_Node *key; Iron_BlockRun *value; } RunsOf;
typedef struct { const Iron_Node *key; char value; } NodeFlag;

static _Thread_local RunsOf   *g_runs;
static _Thread_local NodeFlag *g_read;      /* the bodies read */
static _Thread_local NodeFlag *g_matters;   /* block -> 1 when it does, 2 when not */
enum { MATTERS = 1, NOTHING, ASKED, NOT_YET };   /* while asked; no, unless one still asked does */
static _Thread_local bool      g_circle;    /* the answer rests on one of the last two */
static _Thread_local const Iron_Node **g_not_yet;
static _Thread_local Iron_Arena g_arena;
static _Thread_local bool      g_arena_made;

/* The names of the methods the calls name: compared by address. */
static const char RUN_DROP[] = "drop";
static const char RUN_COPY[] = "copy";

void iron_borrow_runs_forget(void) {
    for (ptrdiff_t i = 0; i < hmlen(g_runs); i++) arrfree(g_runs[i].value);
    hmfree(g_runs);
    hmfree(g_read);
    hmfree(g_matters);
    g_runs = NULL;
    g_read = NULL;
    g_matters = NULL;
    if (g_arena_made) iron_arena_free(&g_arena);
    g_arena_made = false;
}

static void *new_node(size_t size) {
    if (!g_arena_made) {
        g_arena = iron_arena_create(4096);
        g_arena_made = true;
    }
    void *p = iron_arena_alloc(&g_arena, size, _Alignof(max_align_t));
    if (!p) iron_oom_abort("runs of blocks");
    memset(p, 0, size);
    return p;
}

const Iron_Node *iron_borrow_run_block(const Iron_Node *call) {
    if (!call || call->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    return mc->method == RUN_DROP || mc->method == RUN_COPY ? mc->generic_args[0] : NULL;
}

const Iron_Node *iron_borrow_run_site(const Iron_Node *call) {
    return iron_borrow_run_block(call) ? ((const Iron_MethodCallExpr *)call)->generic_args[1] : NULL;
}

/* ── Which blocks matter ─────────────────────────────────────────────────── */

static bool is_expression(const Iron_Node *n) {
    return (n->kind >= IRON_NODE_INT_LIT && n->kind <= IRON_NODE_AWAIT) || n->kind == IRON_NODE_ENUM_CONSTRUCT;
}

static const Iron_Type *type_of(const Iron_Node *n) {
    return n && is_expression(n) ? ((const Iron_ExprNode *)n)->resolved_type : NULL;
}

typedef struct {
    const Iron_BorrowSummaries *table;
    int  depth;
    bool found;
} Matters;

static bool code_matters(const Iron_BorrowSummaries *table, const Iron_Node *decl, int depth);

static bool matters_visit(Iron_Visitor *v, Iron_Node *n) {
    Matters *m = v->ctx;
    if (m->found) return false;
    if (n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_LAMBDA) {
        m->found = true;
        return false;
    }
    const Iron_Type *t = type_of(n);
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    if (sym && (sym->sym_kind == IRON_SYM_FUNCTION || sym->sym_kind == IRON_SYM_TYPE)) return true;
    if (t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC || t->kind == IRON_TYPE_FUNC ||
              t->kind == IRON_TYPE_INTERFACE || t->kind == IRON_TYPE_GENERIC_PARAM))
        m->found = true;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (d && ((d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global) ||
              (d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global)))
        m->found = true;
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT) {
        const Iron_Node *callee = iron_borrow_call_target(m->table, n);
        if (callee && code_matters(m->table, callee, m->depth + 1)) m->found = true;
    }
    /* A value it makes, copies or ends may run a block that does. */
    if (t && !m->found && !(sym && sym->name && strcmp(sym->name, "self") == 0)) {
        const Iron_Node **blocks = iron_borrow_operand_blocks_of(t);
        for (ptrdiff_t i = 0; i < arrlen(blocks) && !m->found; i++)
            m->found = code_matters(m->table, blocks[i], m->depth + 1);
    }
    return !m->found;
}

/* May the code start a task, or touch an object another thread holds a
 * handle to or a global? By what it says, so that the answer is the same
 * before and after the summaries are inferred. */
/* A block of a library whose stub says what it touches (format 27). */
static bool block_is_stated(const Iron_Node *decl) {
    const char *file = decl->span.filename;
    if (!file || !iron_borrow_decl_is_foreign(decl) || !iron_borrow_is_library_stub(file) ||
        iron_borrow_stub_unreadable(file) ||
        iron_stub_borrow_version(file) < IRON_STUB_BLOCKS_FORMAT)
        return false;
    if (decl->kind == IRON_NODE_METHOD_DECL)
        return ((const Iron_MethodDecl *)decl)->is_drop || ((const Iron_MethodDecl *)decl)->is_copy;
    return iron_borrow_operand_is_stub_blocks(decl);
}

static bool code_matters(const Iron_BorrowSummaries *table, const Iron_Node *decl, int depth) {
    if (depth > 32) return true;
    ptrdiff_t at = hmgeti(g_matters, decl);
    if (at >= 0) {
        if (g_matters[at].value >= ASKED) g_circle = true;
        return g_matters[at].value == MATTERS;
    }
    const Iron_Node *body = decl->kind == IRON_NODE_FUNC_DECL     ? ((const Iron_FuncDecl *)decl)->body
                            : decl->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)decl)->body : NULL;
    bool found;
    if (!body || iron_borrow_decl_is_foreign(decl)) {
        /* A function of C, or of a library: its line says what it does. */
        const Iron_BorrowSummary *s = iron_borrow_summary_of(table, decl);
        found = s && (s->task_fact_count || s->read_global_count || s->written_global_count ||
                      s->changed_global_count || s->reads_globals || s->writes_globals || s->runs_unknown ||
                      s->runs_any || s->touches_guarded || s->handle_lock ||
                      s->block_touches ||
                      (decl->span.filename && iron_borrow_is_library_stub(decl->span.filename) &&
                       !block_is_stated(decl)));
        for (int i = 0; s && i < s->param_count; i++) found = found || s->params[i].shared_writes;
    } else {
        /* (A function that calls itself adds nothing by that. A no that
         * rests on one still asked about holds when the first one asked
         * about does not matter, and is asked again when it does.) */
        bool outer = g_circle;
        g_circle = false;
        hmput(g_matters, decl, ASKED);
        Matters m = { table, depth, false };
        Iron_Visitor v = { &m, matters_visit, NULL };
        iron_ast_walk((Iron_Node *)body, &v);
        found = m.found;
        bool open = !found && g_circle && depth > 0;
        if (open) arrput(g_not_yet, decl);
        g_circle = outer || open;
        hmput(g_matters, decl, found ? MATTERS : open ? NOT_YET : NOTHING);
        for (ptrdiff_t i = 0; !depth && i < arrlen(g_not_yet); i++) {
            if (found) (void)hmdel(g_matters, g_not_yet[i]);
            else hmput(g_matters, g_not_yet[i], NOTHING);
        }
        if (!depth) arrfree(g_not_yet);
        return found;
    }
    hmput(g_matters, decl, found ? MATTERS : NOTHING);
    return found;
}

uint8_t iron_borrow_block_touches(const Iron_BorrowSummaries *table, const Iron_Node *block) {
    const Iron_BorrowSummary *s = iron_borrow_summary_of(table, block);
    if (s && block_is_stated(block)) return s->block_touches;
    if (!code_matters(table, block, 0)) return 0;
    if (!s || s->incomplete || s->runs_unknown || s->runs_any || iron_borrow_decl_is_foreign(block))
        return IRON_BORROW_BLOCK_WRITES;
    for (int i = 0; i < s->param_count; i++)
        if (s->params[i].shared_writes) return IRON_BORROW_BLOCK_WRITES;
    return IRON_BORROW_BLOCK_READS;
}

typedef struct { const Iron_BorrowSummaries *table; } AnyRun;

static bool run_matters(const Iron_Node *block, void *ctx) {
    return code_matters(((AnyRun *)ctx)->table, block, 0);
}

bool iron_borrow_runs_any(const Iron_BorrowSummaries *table) {
    AnyRun a = { table };
    return iron_borrow_operand_any_blocks() && iron_borrow_operand_some_block(run_matters, &a);
}

/* ── The runs of a body ──────────────────────────────────────────────────── */

typedef struct { const Iron_Node *key; Iron_Symbol *value; } SymbolOf;

typedef struct {
    const Iron_BorrowSummaries *table;
    const Iron_Node            *decl;
    const Iron_Node           **parents;   /* stb_ds */
    SymbolOf                   *symbols;   /* a local's declaration -> its symbol */
} Reader;

static bool is_copy_block(const Iron_Node *b) {
    return b->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)b)->is_copy;
}

bool iron_borrow_runs_then(const Iron_BlockRun *a, const Iron_BlockRun *b) {
    const Iron_MethodCallExpr *x = (const Iron_MethodCallExpr *)a->run;
    const Iron_MethodCallExpr *y = (const Iron_MethodCallExpr *)b->run;
    if (a->when != b->when || x->object != y->object || x->generic_args[1] != y->generic_args[1]) {
        const Iron_Type *s = type_of(x->object), *t = type_of(y->object);
        if (a->when != IRON_RUN_AFTER || b->when != IRON_RUN_AFTER || !s || !t) return b > a;
        /* The temporaries of one full expression: those that are copied
         * end in the order they were made, and then the `nocopy` ones from
         * the last to the first. */
        bool first = iron_type_nocopy_part(s) != NULL, second = iron_type_nocopy_part(t) != NULL;
        return first != second ? second : first ? b < a : b > a;
    }
    return iron_borrow_operand_ends_then(type_of(x->object), x->generic_args[0], y->generic_args[0]);
}

/* Files the blocks of the kind asked for, run on `value`. */
static void file_runs(Reader *r, const Iron_Node *site, Iron_RunWhen when, const char *name,
                      const Iron_Node *value, const Iron_Node *const *blocks, bool copies, Iron_Span at) {
    const Iron_Type *t = type_of(value);
    for (ptrdiff_t i = 0; i < arrlen(blocks); i++) {
        if (is_copy_block(blocks[i]) != copies || !code_matters(r->table, blocks[i], 0)) continue;
        /* (A list may be of any block of the program, for a function and an
         * interface value: those a lambda captured, those of implementors.) */
        if (t && !iron_borrow_operand_ends(t, blocks[i])) continue;
        ptrdiff_t row = hmgeti(g_runs, site);
        Iron_BlockRun *list = row >= 0 ? g_runs[row].value : NULL;
        bool had = false;
        for (ptrdiff_t k = 0; !had && k < arrlen(list); k++) {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)list[k].run;
            had = list[k].when == when && mc->generic_args[0] == blocks[i] && mc->object == value;
        }
        if (had) continue;
        Iron_MethodCallExpr *mc = new_node(sizeof(*mc));
        mc->span = at;
        mc->kind = IRON_NODE_METHOD_CALL;
        mc->object = (Iron_Node *)value;
        mc->method = copies ? RUN_COPY : RUN_DROP;
        /* Not arguments (generic_arg_count is 0, and no walk goes there):
         * the block, and the node it is filed under. */
        mc->generic_args = new_node(2 * sizeof(Iron_Node *));
        mc->generic_args[0] = (Iron_Node *)blocks[i];
        mc->generic_args[1] = (Iron_Node *)site;
        arrput(list, ((Iron_BlockRun){ when, name, (const Iron_Node *)mc }));
        hmput(g_runs, site, list);
    }
}

static const Iron_Node *name_node(const char *name, const Iron_Type *t, Iron_Symbol *sym, Iron_Span at) {
    Iron_Ident *id = new_node(sizeof(*id));
    id->span = at;
    id->kind = IRON_NODE_IDENT;
    id->name = name ? name : "_";
    id->resolved_type = (Iron_Type *)t;
    id->resolved_sym = sym;
    return (const Iron_Node *)id;
}

static Iron_Symbol *symbol_of(Reader *r, const Iron_Node *decl, const char *name, const Iron_Type *t) {
    ptrdiff_t at = hmgeti(r->symbols, decl);
    if (at >= 0 && name && r->symbols[at].value->name && strcmp(r->symbols[at].value->name, name) == 0)
        return r->symbols[at].value;
    Iron_Symbol *sym = new_node(sizeof(*sym));
    sym->name = name ? name : "_";
    sym->sym_kind = IRON_SYM_VARIABLE;
    sym->type = (Iron_Type *)t;
    sym->decl_node = (Iron_Node *)decl;
    sym->span = decl->span;
    return sym;
}

static void file_binding(Reader *r, const Iron_Node *decl, const char *name, const Iron_Type *t,
                         Iron_EndBlocks *ends) {
    if (arrlen(ends->owned) || arrlen(ends->late)) {
        const Iron_Node *value = name_node(name, t, symbol_of(r, decl, name, t), decl->span);
        file_runs(r, decl, IRON_RUN_SCOPE, name, value, ends->owned, false, decl->span);
        file_runs(r, decl, IRON_RUN_SCOPE, name, value, ends->late, false, decl->span);
    }
    arrfree(ends->owned);
    arrfree(ends->late);
    ends->owned = ends->late = NULL;
}

/* The bindings a pattern makes, as view_check.c names their owners. */
static void pattern_runs(Reader *r, const Iron_Node *subject, const Iron_Node *pat, const Iron_Type *t) {
    if (!pat || pat->kind != IRON_NODE_PATTERN) return;
    const Iron_Pattern *p = (const Iron_Pattern *)pat;
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t || t->kind != IRON_TYPE_ENUM || !t->enu.decl || !t->enu.variant_payload_types || !p->variant_name) return;
    int v = 0;
    while (v < t->enu.decl->variant_count &&
           (!t->enu.decl->variants[v] ||
            strcmp(((const Iron_EnumVariant *)t->enu.decl->variants[v])->name, p->variant_name) != 0))
        v++;
    if (v == t->enu.decl->variant_count || !t->enu.variant_payload_types[v]) return;
    int count = ((const Iron_EnumVariant *)t->enu.decl->variants[v])->payload_count;
    for (int i = 0; i < p->binding_count && i < count; i++) {
        const Iron_Type *held = t->enu.variant_payload_types[v][i];
        if (p->nested_patterns && i < (int)arrlen(p->nested_patterns) && p->nested_patterns[i]) {
            pattern_runs(r, subject, p->nested_patterns[i], held);
        } else if (p->binding_names && p->binding_names[i]) {
            Iron_EndBlocks ends = { NULL, NULL };
            iron_borrow_blocks_of_payload(subject, held, false, &ends);
            file_binding(r, pat, p->binding_names[i], held, &ends);
        }
    }
}

static bool is_container(const Iron_Type *t) {
    while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_PTR))
        t = t->kind == IRON_TYPE_NULLABLE ? t->nullable.inner
            : t->kind == IRON_TYPE_RC     ? t->rc.inner : t->ptr.pointee;
    if (!t) return false;
    if (t->kind == IRON_TYPE_ARRAY) return true;
    const char *name = t->kind == IRON_TYPE_OBJECT && t->object.decl ? t->object.decl->name : NULL;
    return name && (strcmp(name, "Map") == 0 || strcmp(name, "Set") == 0);
}

/* Is the method built in, or native code of the standard library
 * (`filter`)? */
static bool not_iron(const Reader *r, const Iron_Node *call) {
    const Iron_Node *target = iron_borrow_call_target(r->table, call);
    return !target || (iron_borrow_decl_is_foreign(target) &&
                       iron_stdlib_origin_classify(target->span.filename) == 1);
}

/* Does the native method of the standard library keep what it is given: a
 * value set through a guard, one sent on a channel? */
static bool native_keeps(const Reader *r, const Iron_Node *call, const Iron_Node *e) {
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    const Iron_Node *target = iron_borrow_call_target(r->table, call);
    if (!target || !iron_borrow_decl_is_foreign(target)) return false;
    const Iron_BorrowSummary *s = iron_borrow_summary_of(r->table, target);
    int self = s ? iron_borrow_summary_self_slot(s) : -1;
    for (int i = 0; self >= 0 && i < mc->arg_count; i++) {
        int slot = self + 1 + i;
        if (mc->args[i] == e && slot < s->param_count)
            return s->params[slot].escapes || ((s->params[slot].to_param >> self) & 1u);
    }
    return false;
}

/* Is the value of the operand `e` of `p` taken over by what `p` makes or
 * stores: a field, an element, a payload, a message, a result? It ends with
 * that, and naming a place there copies it. A call that is written in Iron
 * is lent what it is given. */
static bool taken_over(const Reader *r, const Iron_Node *p, const Iron_Node *e) {
    switch ((int)p->kind) {
        case IRON_NODE_VAL_DECL:  return ((const Iron_ValDecl *)p)->init == e;
        case IRON_NODE_VAR_DECL:  return ((const Iron_VarDecl *)p)->init == e;
        case IRON_NODE_ASSIGN:    return ((const Iron_AssignStmt *)p)->value == e;
        case IRON_NODE_RETURN: case IRON_NODE_ARRAY_LIT: case IRON_NODE_ENUM_CONSTRUCT:
        case IRON_NODE_RC: case IRON_NODE_HEAP: case IRON_NODE_LAMBDA:
            return true;
        case IRON_NODE_CONSTRUCT:
            return !iron_borrow_call_target(r->table, p);
        case IRON_NODE_CALL: {
            const Iron_Node *callee = ((const Iron_CallExpr *)p)->callee;
            const Iron_Symbol *sym = callee && callee->kind == IRON_NODE_IDENT
                                         ? ((const Iron_Ident *)callee)->resolved_sym : NULL;
            if (e == callee || !sym || iron_borrow_call_target(r->table, p)) return false;
            /* (`fill(n, v)` makes a list of copies of `v`.) */
            const Iron_CallExpr *ce = (const Iron_CallExpr *)p;
            return sym->sym_kind == IRON_SYM_TYPE ||
                   (ce->arg_count == 2 && ce->args[1] == e && sym->name && strcmp(sym->name, "fill") == 0);
        }
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)p;
            if (mc->object == e) return mc->moves_binding || mc->is_value_copy;
            return !iron_borrow_call_target(r->table, p) || native_keeps(r, p, e);
        }
        default: return false;
    }
}

/* The local that gives its value away in `return x`: nothing is copied. */
static bool moves_out(const Iron_Node *p, const Iron_Node *e) {
    if (p->kind != IRON_NODE_RETURN || e->kind != IRON_NODE_IDENT) return false;
    const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    return d && ((d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global) ||
                 (d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global));
}

/* The operation of a collection that ends no element: it adds one, moves
 * some, or hands one out. */
static bool ends_no_element(const char *method) {
    static const char *const KEEPS[] = { "push", "insert", "pop", "take", "reverse", "sort", "sort_by",
                                         "swap", "reserve", "spare", "view_mut" };
    for (size_t i = 0; i < sizeof(KEEPS) / sizeof(KEEPS[0]); i++)
        if (strcmp(method, KEEPS[i]) == 0) return true;
    return false;
}

static const Iron_CaptureEntry *captures(const Iron_Node *n, int *count) {
    if (n->kind == IRON_NODE_LAMBDA) {
        *count = ((const Iron_LambdaExpr *)n)->capture_count;
        return ((const Iron_LambdaExpr *)n)->captures;
    }
    if (n->kind == IRON_NODE_SPAWN) {
        *count = ((const Iron_SpawnStmt *)n)->capture_count;
        return ((const Iron_SpawnStmt *)n)->captures;
    }
    if (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel) {
        *count = ((const Iron_ForStmt *)n)->pfor_capture_count;
        return ((const Iron_ForStmt *)n)->pfor_captures;
    }
    *count = 0;
    return NULL;
}

/* What the closure or the task written at `n` copies in, and what a task
 * ends when it is over. */
static void capture_runs(Reader *r, const Iron_Node *n) {
    int count = 0;
    const Iron_CaptureEntry *caps = captures(n, &count);
    for (int i = 0; caps && i < count; i++) {
        if (caps[i].is_borrowed || caps[i].is_mutable || caps[i].is_heap_handle || !caps[i].type) continue;
        const Iron_Node **blocks = iron_borrow_operand_blocks_of(caps[i].type);
        if (!arrlen(blocks)) continue;
        const Iron_Node *value = name_node(caps[i].name, caps[i].type, caps[i].sym,
                                           caps[i].span.line ? caps[i].span : n->span);
        if (iron_borrow_copy_block_in(caps[i].type))
            file_runs(r, n, IRON_RUN_AT, NULL, value, blocks, true, value->span);
        if (n->kind != IRON_NODE_LAMBDA) file_runs(r, n, IRON_RUN_TASK, NULL, value, blocks, false, value->span);
    }
}

/* A call that is given a temporary ends it when it returns, but for a value
 * that cannot be copied, which lasts as long as the full expression. */
static void temporary_runs(Reader *r, const Iron_Node *n) {
    ptrdiff_t top = arrlen(r->parents) - 1;
    const Iron_Node *p = top >= 0 ? r->parents[top] : NULL;
    if (!p || taken_over(r, p, n)) return;
    const Iron_Node **blocks = NULL;
    iron_borrow_blocks_of_temporary(n, &blocks);
    if (arrlen(blocks)) {
        bool entered = (p->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)p)->iterable == n) ||
                       (p->kind == IRON_NODE_MATCH && ((const Iron_MatchStmt *)p)->subject == n);
        bool call = p->kind == IRON_NODE_CALL || p->kind == IRON_NODE_METHOD_CALL ||
                    p->kind == IRON_NODE_CONSTRUCT || p->kind == IRON_NODE_BINARY ||
                    p->kind == IRON_NODE_INTERP_STRING;
        const Iron_Type *t = type_of(n);
        if (entered) {
            file_runs(r, n, IRON_RUN_LEFT, NULL, n, blocks, false, n->span);
        } else if (call && t && !iron_type_nocopy_part(t)) {
            file_runs(r, p, IRON_RUN_AT, NULL, n, blocks, false, n->span);
        } else {
            const Iron_Node *full = n;
            for (ptrdiff_t i = top; i >= 0 && is_expression(r->parents[i]) &&
                                    r->parents[i]->kind != IRON_NODE_LAMBDA; i--)
                full = r->parents[i];
            file_runs(r, full, IRON_RUN_AFTER, NULL, n, blocks, false, n->span);
        }
    }
    arrfree(blocks);
}

/* A value of the type needs nothing done when it ends: numbers, and objects
 * of those with no `drop` block. (A String, a list, a handle is let go of.)
 * Any doubt is a no. */
static bool owns_nothing(const Iron_Type *t, int depth) {
    enum { DEPTH = 8 };
    if (!t || depth > DEPTH) return false;
    if (t->kind == IRON_TYPE_BOOL || iron_type_is_numeric(t)) return true;
    if (t->kind == IRON_TYPE_NULLABLE) return owns_nothing(t->nullable.inner, depth + 1);
    const Iron_ObjectDecl *od = t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    if (!od || od->extends_name || t->object.elem || t->object.elem2) return false;
    const Iron_Node **blocks = iron_borrow_operand_blocks_of(t);
    for (ptrdiff_t i = 0; i < arrlen(blocks); i++)
        if (blocks[i]->kind != IRON_NODE_METHOD_DECL || !((const Iron_MethodDecl *)blocks[i])->is_copy) return false;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (!f || !owns_nothing(f->resolved_type ? f->resolved_type : f->field_type_cached, depth + 1)) return false;
    }
    return true;
}

/* `make().part`: the part of a value that a call of the program or a
 * construction has just made is moved out of it when that value owns
 * nothing. Else the part is copied and the value ends with all its parts. One
 * behind a handle, or an element, is copied. */
static bool part_of_new(const Reader *r, const Iron_Node *n) {
    if (n->kind != IRON_NODE_FIELD_ACCESS) return false;
    while (n && n->kind == IRON_NODE_FIELD_ACCESS) {
        n = ((const Iron_FieldAccess *)n)->object;
        const Iron_Type *t = n ? type_of(n) : NULL;
        if (!t || t->kind != IRON_TYPE_OBJECT) return false;
    }
    if (!n || !owns_nothing(type_of(n), 0)) return false;
    if (n->kind == IRON_NODE_CONSTRUCT) return true;
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL) return false;
    if (n->kind == IRON_NODE_CALL) {
        const Iron_Node *f = ((const Iron_CallExpr *)n)->callee;
        const Iron_Symbol *sym = f && f->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)f)->resolved_sym : NULL;
        if (sym && sym->sym_kind == IRON_SYM_TYPE) return true;
    }
    const Iron_Node *target = iron_borrow_call_target(r->table, n);
    return target && !iron_borrow_decl_is_foreign(target);
}

/* Has a value of the type surely something to let go of: a String, a list, a
 * handle, an object with a `drop` block? Any doubt is a no. */
static bool owns_surely(const Iron_Type *t, int depth) {
    enum { DEPTH = 8 };
    if (!t || depth > DEPTH) return false;
    if (t->kind == IRON_TYPE_STRING || t->kind == IRON_TYPE_RC) return true;
    if (t->kind == IRON_TYPE_ARRAY) return t->array.size <= 0;
    const Iron_ObjectDecl *od = t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    if (!od || od->extends_name || t->object.elem || t->object.elem2) return false;
    const Iron_Node **blocks = iron_borrow_operand_blocks_of(t);
    for (ptrdiff_t i = 0; i < arrlen(blocks); i++) {
        const Iron_MethodDecl *md = blocks[i]->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)blocks[i] : NULL;
        if (md && md->is_drop && md->type_name && od->name && strcmp(md->type_name, od->name) == 0) return true;
    }
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && owns_surely(f->resolved_type ? f->resolved_type : f->field_type_cached, depth + 1)) return true;
    }
    return false;
}

bool iron_borrow_part_copied(const Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_FIELD_ACCESS) return false;
    while (n && n->kind == IRON_NODE_FIELD_ACCESS) {
        n = ((const Iron_FieldAccess *)n)->object;
        const Iron_Type *t = n ? type_of(n) : NULL;
        if (!t || t->kind != IRON_TYPE_OBJECT) return false;
    }
    return n && (n->kind == IRON_NODE_CONSTRUCT || n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) &&
           owns_surely(type_of(n), 0);
}

/* The value a copy is made of when `n` is read there. */
static void copy_runs(Reader *r, const Iron_Node *n) {
    ptrdiff_t top = arrlen(r->parents) - 1;
    const Iron_Node *p = top >= 0 ? r->parents[top] : NULL;
    bool place = n->kind == IRON_NODE_IDENT || n->kind == IRON_NODE_FIELD_ACCESS || n->kind == IRON_NODE_INDEX;
    bool copies = false;
    if (place && p) {
        const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
        if (sym && (sym->sym_kind == IRON_SYM_FUNCTION || sym->sym_kind == IRON_SYM_TYPE)) return;
        const Iron_MethodCallExpr *mc = p->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)p : NULL;
        copies = taken_over(r, p, n) && !moves_out(p, n) && !part_of_new(r, n) && !(mc && mc->moves_binding);
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        /* A copy the collection hands out, and `x.copy()`. What `map` and
         * `reduce` hand out the function they are given made. */
        copies = mc->is_builtin_copy ||
                 (mc->object && is_container(type_of(mc->object)) && not_iron(r, n) && mc->method &&
                  !ends_no_element(mc->method) && strcmp(mc->method, "map") != 0 &&
                  strcmp(mc->method, "reduce") != 0);
    } else if (n->kind == IRON_NODE_SLICE) {
        const Iron_Type *t = type_of(n);   /* (a slice of a view is a view) */
        copies = t && t->kind == IRON_TYPE_ARRAY;
    } else if (n->kind == IRON_NODE_FOR) {
        const Iron_Node *over = ((const Iron_ForStmt *)n)->iterable;
        const Iron_Type *t = type_of(over);
        /* (The entries of a map or a set are copied out.) */
        if (over && is_container(t) && t->kind != IRON_TYPE_ARRAY && iron_borrow_copy_block_in(t))
            file_runs(r, over, IRON_RUN_AFTER, NULL, over, iron_borrow_operand_blocks_of(t), true, over->span);
        return;
    }
    const Iron_Type *t = copies ? type_of(n) : NULL;
    if (t && iron_borrow_copy_block_in(t))
        file_runs(r, n, IRON_RUN_AT, NULL, n, iron_borrow_operand_blocks_of(t), true, n->span);
}

static void ended_runs(Reader *r, const Iron_Node *n) {
    const Iron_Node **blocks = NULL;
    const Iron_Node *value = NULL;
    if (n->kind == IRON_NODE_ASSIGN) {
        iron_borrow_blocks_replaced(r->decl, n, &blocks);
        value = ((const Iron_AssignStmt *)n)->target;
    } else if (n->kind == IRON_NODE_FREE) {
        value = ((const Iron_FreeStmt *)n)->expr;
        if (value) iron_borrow_blocks_of_kept(value, &blocks);
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        if (mc->object && mc->method && !iron_borrow_call_target(r->table, n) &&
            iron_builtin_receiver_use(type_of(mc->object), mc->method) == IRON_RECEIVER_CHANGED &&
            !ends_no_element(mc->method)) {
            value = mc->object;
            iron_borrow_blocks_of_kept(value, &blocks);
        } else if (mc->object && mc->method && mc->arg_count == 1 && strcmp(mc->method, "set") == 0 &&
                   native_keeps(r, n, mc->args[0])) {
            /* The value a guard held is replaced. */
            const Iron_Type *t = type_of(mc->object);
            if (t && t->kind == IRON_TYPE_OBJECT && t->object.elem) {
                const Iron_Node **held = iron_borrow_operand_blocks_of(t->object.elem);
                file_runs(r, n, IRON_RUN_AT, NULL, mc->object, held, false, n->span);
            }
        } else if (mc->object && mc->method && mc->arg_count == 2 && strcmp(mc->method, "reduce") == 0 &&
                   is_container(type_of(mc->object)) && not_iron(r, n) && type_of(n)) {
            /* Each round replaces what the one before made, the first the
             * value the call is given. */
            const Iron_Node **held = iron_borrow_operand_blocks_of(type_of(n));
            if (iron_borrow_copy_block_in(type_of(n)))
                file_runs(r, n, IRON_RUN_AT, NULL, mc->args[0], held, true, n->span);
            file_runs(r, n, IRON_RUN_AT, NULL, mc->args[0], held, false, n->span);
            file_runs(r, n, IRON_RUN_AT, NULL, n, held, false, n->span);
        }
    }
    if (value) file_runs(r, n, IRON_RUN_AT, NULL, value, blocks, false, n->span);
    arrfree(blocks);
}

typedef struct {
    const Iron_Node  *decl;
    const char       *name;
    const Iron_Node **parents;   /* stb_ds */
    int               closures;  /* around the node that is visited */
    int               home;      /* around the declaration */
    bool              other;     /* a use that may give it another value */
} Kept;

static bool is_closure(const Iron_Node *n) {
    return n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN ||
           (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel);
}

static bool kept_visit(Iron_Visitor *v, Iron_Node *n) {
    Kept *k = v->ctx;
    const Iron_Node *up = arrlen(k->parents) ? arrlast(k->parents) : NULL;
    if (n == k->decl) k->home = k->closures;
    if (n->kind == IRON_NODE_IDENT && ((const Iron_Ident *)n)->name && strcmp(((const Iron_Ident *)n)->name, k->name) == 0) {
        const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
        bool reads = up && ((up->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)up)->object == n) ||
                            (up->kind == IRON_NODE_FIELD_ACCESS && ((const Iron_FieldAccess *)up)->object == n));
        if ((!sym || !sym->decl_node || sym->decl_node == k->decl) && (!reads || k->closures != k->home)) k->other = true;
    }
    if (is_closure(n)) k->closures++;
    arrput(k->parents, (const Iron_Node *)n);
    return true;
}

static void kept_post(Iron_Visitor *v, Iron_Node *n) {
    Kept *k = v->ctx;
    if (!arrlen(k->parents) || arrlast(k->parents) != n) return;
    (void)arrpop(k->parents);
    if (is_closure(n)) k->closures--;
}

/* `Own(c)`: a new object, of the type that is written there. */
static bool is_construction(const Iron_Node *n) {
    if (!n) return false;
    if (n->kind == IRON_NODE_CONSTRUCT) return !((const Iron_ConstructExpr *)n)->desugared;
    if (n->kind != IRON_NODE_CALL) return false;
    const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
    const Iron_Symbol *f = !ce->desugared && !ce->is_primitive_cast && ce->callee && ce->callee->kind == IRON_NODE_IDENT
                               ? ((const Iron_Ident *)ce->callee)->resolved_sym : NULL;
    return f && f->sym_kind == IRON_SYM_TYPE;
}

/* The type of the value a local ends with. One declared with an interface
 * type may hold an object of any implementor, those that a library hides
 * among them. It is known to hold the object it was declared with, and to end
 * that, when both hold:
 *   - its initializer constructs the object in place (`var a: Runs = Own(c)`);
 *   - every other use of its name, in the function that declares it, calls a
 *     method of it or reads a field (`a.start()`, `a.n`), outside of closures,
 *     tasks and the turns of a parallel `for` that do not declare it.
 * Any other use (an assignment, an argument, a capture) leaves it the type it
 * is declared with. */
static const Iron_Type *held_type(const Reader *r, const Iron_Node *decl, const char *name,
                                  const Iron_Type *declared, const Iron_Node *init) {
    const Iron_Type *made = type_of(init);
    if (!declared) return made;
    if (declared->kind != IRON_TYPE_INTERFACE || !made || made->kind != IRON_TYPE_OBJECT || !name ||
        !is_construction(init))
        return declared;
    Kept k = { .decl = decl, .name = name };
    Iron_Visitor v = { &k, kept_visit, kept_post };
    iron_ast_walk((Iron_Node *)r->decl, &v);
    arrfree(k.parents);
    return k.other ? declared : made;
}

static void binding_runs(Reader *r, const Iron_Node *n) {
    Iron_EndBlocks ends = { NULL, NULL };
    if (n->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)n)->is_global) {
        const Iron_ValDecl *d = (const Iron_ValDecl *)n;
        const Iron_Type *t = d->declared_type && !d->binding_count ? d->declared_type : type_of(d->init);
        for (int i = 0; i < d->binding_count; i++) {
            const Iron_Type *part = t && t->kind == IRON_TYPE_TUPLE && i < t->tuple.elem_count
                                        ? t->tuple.elem_types[i] : t;
            iron_borrow_blocks_of_local(n, i, &ends);
            file_binding(r, n, d->binding_names[i], part, &ends);
        }
        if (d->binding_count == 0) {
            iron_borrow_blocks_of_local(n, 0, &ends);
            file_binding(r, n, d->name, held_type(r, n, d->name, d->declared_type, d->init), &ends);
        }
    } else if (n->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)n)->is_global) {
        const Iron_VarDecl *d = (const Iron_VarDecl *)n;
        iron_borrow_blocks_of_local(n, 0, &ends);
        file_binding(r, n, d->name, held_type(r, n, d->name, d->declared_type, d->init), &ends);
    } else if (n->kind == IRON_NODE_FOR) {
        const Iron_ForStmt *fs = (const Iron_ForStmt *)n;
        const Iron_Type *t = type_of(fs->iterable);
        bool pairs = t && t->kind == IRON_TYPE_OBJECT;
        iron_borrow_blocks_of_round(n, false, &ends);
        file_binding(r, n, fs->var_name, pairs ? t->object.elem : NULL, &ends);
        if (fs->var_name2) {
            iron_borrow_blocks_of_round(n, true, &ends);
            file_binding(r, n, fs->var_name2, pairs ? t->object.elem2 : NULL, &ends);
        }
    } else if (n->kind == IRON_NODE_MATCH) {
        const Iron_MatchStmt *m = (const Iron_MatchStmt *)n;
        for (int i = 0; i < m->case_count; i++) {
            const Iron_MatchCase *mc = (const Iron_MatchCase *)m->cases[i];
            if (mc && mc->kind == IRON_NODE_MATCH_CASE)
                pattern_runs(r, m->subject, mc->pattern, type_of(m->subject));
        }
    }
}

static bool symbols_visit(Iron_Visitor *v, Iron_Node *n) {
    Reader *r = v->ctx;
    Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((Iron_Ident *)n)->resolved_sym : NULL;
    if (sym && sym->decl_node && hmgeti(r->symbols, sym->decl_node) < 0) hmput(r->symbols, sym->decl_node, sym);
    return true;
}

static bool runs_visit(Iron_Visitor *v, Iron_Node *n) {
    Reader *r = v->ctx;
    copy_runs(r, n);
    ended_runs(r, n);
    capture_runs(r, n);
    binding_runs(r, n);
    arrput(r->parents, (const Iron_Node *)n);
    return true;
}

static void runs_post(Iron_Visitor *v, Iron_Node *n) {
    Reader *r = v->ctx;
    if (arrlen(r->parents) && arrlast(r->parents) == n) (void)arrpop(r->parents);
    /* (In the order they are made: what a value is made from comes first.) */
    if (is_expression(n)) temporary_runs(r, n);
}

void iron_borrow_runs_read(const Iron_BorrowSummaries *table, const Iron_Node *decl) {
    if (!decl || hmgeti(g_read, decl) >= 0) return;
    hmput(g_read, decl, 1);
    if (!iron_borrow_runs_any(table)) return;
    Reader r = { .table = table, .decl = decl };
    Iron_Visitor names = { &r, symbols_visit, NULL };
    iron_ast_walk((Iron_Node *)decl, &names);
    Iron_Visitor v = { &r, runs_visit, runs_post };
    iron_ast_walk((Iron_Node *)decl, &v);
    arrfree(r.parents);
    hmfree(r.symbols);
}

const Iron_BlockRun *iron_borrow_runs_of(const Iron_Node *n) {
    if (!g_runs || !n) return NULL;
    ptrdiff_t at = hmgeti(g_runs, n);
    return at >= 0 ? g_runs[at].value : NULL;
}

const char *iron_borrow_run_text(const Iron_Node *call, char *buf, size_t size) {
    const Iron_Node *block = iron_borrow_run_block(call);
    const Iron_Node *site = iron_borrow_run_site(call);
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    if (!block) return NULL;
    const char *type = block->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)block)->type_name : NULL;
    const char *name = mc->object && mc->object->kind == IRON_NODE_IDENT
                           ? ((const Iron_Ident *)mc->object)->name : NULL;
    char what[96];
    if (name) snprintf(what, sizeof(what), "`%s`", name);
    else snprintf(what, sizeof(what), "the value");
    bool replaced = site && (site->kind == IRON_NODE_ASSIGN || site->kind == IRON_NODE_METHOD_CALL) &&
                    mc->object != site && name;
    snprintf(buf, size, "the `%s` block of `%s`, which runs when %s is %s", mc->method, type ? type : "?", what,
             mc->method == RUN_COPY ? "copied" : replaced ? "changed" : "ended");
    return buf;
}
