/* borrow_flow.c — see borrow_flow.h. */

#include "analyzer/borrow_flow.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "lexer/lexer.h"
#include "analyzer/borrow_alloc.h"
#include "vendor/stb_ds.h"

#include <stdint.h>
#include <string.h>

/* A loop whose state still changes after this many passes is an engine or
 * client bug (a join that is not monotone): stop instead of spinning. */
#define FLOW_MAX_PASSES 256

static bool cancelled(const _Atomic bool *flag) {
    return flag != NULL && atomic_load_explicit(flag, memory_order_relaxed);
}

bool iron_flow_binding_eq(Iron_FlowBinding a, Iron_FlowBinding b) {
    if (a.decl != b.decl) return false;
    if (a.name == b.name) return true;
    return a.name && b.name && strcmp(a.name, b.name) == 0;
}

Iron_FlowBinding iron_flow_ident_binding(const Iron_Node *ident) {
    Iron_FlowBinding b = { NULL, NULL };
    if (!ident || ident->kind != IRON_NODE_IDENT) return b;
    const Iron_Symbol *sym = ((const Iron_Ident *)ident)->resolved_sym;
    if (!sym) return b;
    b.decl = sym->decl_node;
    b.name = sym->name;
    return b;
}

const char IRON_FLOW_ELEMENTS[] = "[]";

bool iron_flow_place_of(const Iron_Node *expr, Iron_FlowPlace *out) {
    /* The expression is read outside in; the path is stored inside out. */
    const char *steps[64];
    int n = 0;
    const Iron_Node *e = expr;
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX)) {
        if (n == 64) return false;
        if (e->kind == IRON_NODE_FIELD_ACCESS) {
            steps[n++] = ((const Iron_FieldAccess *)e)->field;
            e = ((const Iron_FieldAccess *)e)->object;
        } else {
            steps[n++] = IRON_FLOW_ELEMENTS;
            e = ((const Iron_IndexExpr *)e)->object;
        }
    }
    Iron_FlowBinding root = iron_flow_ident_binding(e);
    if (!root.decl) return false;
    memset(out, 0, sizeof(*out));
    out->root = root;
    out->truncated = n > IRON_FLOW_PLACE_MAX;
    out->depth = out->truncated ? IRON_FLOW_PLACE_MAX : n;
    for (int i = 0; i < out->depth; i++) out->path[i] = steps[n - 1 - i];
    return true;
}

static bool same_step(const char *a, const char *b) {
    if (a == b) return true;
    if (!a || !b || a == IRON_FLOW_ELEMENTS || b == IRON_FLOW_ELEMENTS) return false;
    return strcmp(a, b) == 0;
}

bool iron_flow_place_is_prefix(const Iron_FlowPlace *a, const Iron_FlowPlace *b) {
    if (!iron_flow_binding_eq(a->root, b->root) || a->depth > b->depth) return false;
    for (int i = 0; i < a->depth; i++)
        if (!same_step(a->path[i], b->path[i])) return false;
    /* A truncated place holds everything under it, so an equal path is
     * still a prefix; a longer `b` under a complete `a` is one too. */
    return true;
}

bool iron_flow_place_overlaps(const Iron_FlowPlace *a, const Iron_FlowPlace *b) {
    return iron_flow_place_is_prefix(a, b) || iron_flow_place_is_prefix(b, a);
}

static bool is_statement(const Iron_Node *n) {
    switch ((int)n->kind) {
        case IRON_NODE_VAL_DECL: case IRON_NODE_VAR_DECL: case IRON_NODE_ASSIGN:
        case IRON_NODE_RETURN: case IRON_NODE_IF: case IRON_NODE_WHILE:
        case IRON_NODE_FOR: case IRON_NODE_MATCH: case IRON_NODE_DEFER:
        case IRON_NODE_FREE: case IRON_NODE_LEAK: case IRON_NODE_SPAWN:
        case IRON_NODE_BLOCK: case IRON_NODE_BREAK: case IRON_NODE_CONTINUE:
        case IRON_NODE_IN_ARENA:
            return true;
        default:
            return false;
    }
}

/* ── Forward engine ──────────────────────────────────────────────────────── */

/* A state, or the absence of one: `live` is false where control cannot be. */
typedef struct {
    bool  live;
    void *data;
} St;

typedef struct {
    const Iron_Node  *scope;
    Iron_FlowBinding *locals;   /* stb_ds, in declaration order */
    Iron_Node       **defers;   /* stb_ds, in registration order */
    /* Not a scope: `scope` is a `for` loop or a `match` being run, and this
     * the expression it was entered with, whose value ends where it is left
     * (Iron_FlowClient.full_expr). */
    Iron_Node        *entered;
} Frame;

typedef struct {
    int frame_base;             /* frames from here up belong to the loop */
    St *brk;
    St *cont;
} Loop;

struct Iron_Flow {
    const Iron_FlowClient *client;
    Iron_FlowAssume        assume;      /* NULL: conditions are not reported */
    size_t                 pass_limit;
    Iron_Arena            *arena;
    int                    arena_depth; /* lambdas read with an arena of their own */
    Iron_FlowRehome        rehome;      /* iron_flow_set_rehome() */
    const _Atomic bool    *cancel;
    Frame                 *frames;      /* stb_ds stack */
    Loop                  *loops;       /* stb_ds stack */
    int                    func_base;   /* first frame of the body `return` leaves */
    int                    loop_base;   /* first loop of that body */
    St                    *ret;         /* join of the states that leave the body */
    int                    quiet;       /* > 0 while repeating a loop body */
    int                    in_defer;    /* > 0 while running deferred statements */
    /* The full expression being evaluated and its statement, for a `try`
     * that returns from the middle of it. */
    Iron_Node             *whole_stmt, *whole;
    const Iron_Node       *exiting;     /* the scope whose deferred statements run */
    Iron_FlowExitKind      exiting_kind; /* how that scope is being left */
    bool                   failed;
};

void *iron_flow_ctx(const Iron_Flow *f) { return f->client->ctx; }
Iron_Arena *iron_flow_arena(const Iron_Flow *f) { return f->arena; }
int iron_flow_arena_depth(const Iron_Flow *f) { return f->arena_depth; }
void iron_flow_set_rehome(Iron_Flow *f, Iron_FlowRehome rehome) { f->rehome = rehome; }
bool iron_flow_final(const Iron_Flow *f) { return f->quiet == 0; }
const Iron_Node *iron_flow_exiting_scope(const Iron_Flow *f) { return f->exiting; }
Iron_FlowExitKind iron_flow_exiting_kind(const Iron_Flow *f) {
    return f->exiting ? f->exiting_kind : IRON_FLOW_EXIT_FALL;
}

static St st_new(Iron_Flow *f) {
    St s = { false, NULL };
    size_t size = f->client->state_size ? f->client->state_size : 1;
    s.data = iron_arena_alloc(f->arena, size, _Alignof(max_align_t));
    if (!s.data) f->failed = true;
    else memset(s.data, 0, size);
    return s;
}

static void st_copy(Iron_Flow *f, St *dst, const St *src) {
    dst->live = src->live && dst->data && src->data;
    if (dst->live) f->client->copy(f, dst->data, src->data);
}

static St st_dup(Iron_Flow *f, const St *src) {
    St s = st_new(f);
    st_copy(f, &s, src);
    return s;
}

static bool st_join(Iron_Flow *f, St *dst, const St *src) {
    if (!src->live || !dst->data) return false;
    if (!dst->live) {
        st_copy(f, dst, src);
        return dst->live;
    }
    return f->client->join(f, dst->data, src->data);
}

bool iron_flow_callee_last(const Iron_CallExpr *call) {
    if (!call || call->desugared || call->is_primitive_cast) return false;
    const Iron_Node *callee = call->callee;
    /* `o.f.copy()` of a function value is lowered as `o.f`. */
    while (callee && callee->kind == IRON_NODE_METHOD_CALL &&
           ((const Iron_MethodCallExpr *)callee)->is_value_copy)
        callee = ((const Iron_MethodCallExpr *)callee)->object;
    return callee && callee->kind != IRON_NODE_IDENT && callee->kind != IRON_NODE_FIELD_ACCESS;
}

static void flow_node(Iron_Flow *f, Iron_Node *n, St *s);
static void flow_expr(Iron_Flow *f, Iron_Node *n, St *s);
static void flow_stmt(Iron_Flow *f, Iron_Node *n, St *s);

static void frame_push(Iron_Flow *f, const Iron_Node *scope) {
    Frame fr = { scope, NULL, NULL, NULL };
    arrput(f->frames, fr);
}

static void frame_pop(Iron_Flow *f) {
    Frame fr = arrpop(f->frames);
    arrfree(fr.locals);
    arrfree(fr.defers);
}

/* The innermost frame that is a scope, -1 when there is none. */
static int scope_frame(const Iron_Flow *f) {
    int i = (int)arrlen(f->frames) - 1;
    while (i >= 0 && f->frames[i].entered) i--;
    return i;
}

static void declare_binding(Iron_Flow *f, St *s, const Iron_Node *decl, const char *name,
                            const Iron_Node *init) {
    int in = scope_frame(f);
    if (!s->live || in < 0) return;
    Iron_FlowBinding b = { decl, name };
    arrput(f->frames[in].locals, b);
    if (f->client->declare) f->client->declare(f, s->data, b, init);
}

static void declare(Iron_Flow *f, St *s, const Iron_Node *decl, const char *name,
                    const Iron_Node *init) {
    if (name) declare_binding(f, s, decl, name, init);
}

static void full_expr(Iron_Flow *f, St *s, Iron_Node *stmt, Iron_Node *expr) {
    if (s->live && !f->failed && expr && f->client->full_expr)
        f->client->full_expr(f, s->data, stmt, expr, false);
}

/* flow_expr() for the full expression `expr` of `stmt`. */
static void flow_whole(Iron_Flow *f, Iron_Node *stmt, Iron_Node *expr, St *s) {
    Iron_Node *outer_stmt = f->whole_stmt, *outer = f->whole;
    f->whole_stmt = stmt;
    f->whole = expr;
    flow_expr(f, expr, s);
    f->whole_stmt = outer_stmt;
    f->whole = outer;
}

/* Leave frame `i` without popping it: its deferred statements, last
 * registered first, then its locals, last declared first
 * (docs/dev/DEFER-SEMANTICS.md). */
static void frame_exit(Iron_Flow *f, int i, St *s, Iron_FlowExitKind kind) {
    if (f->frames[i].entered) {
        if (s->live && !f->failed)
            f->client->full_expr(f, s->data, (Iron_Node *)f->frames[i].scope,
                                 f->frames[i].entered, true);
        return;
    }
    const Iron_Node *outer_exiting = f->exiting;
    Iron_FlowExitKind outer_kind = f->exiting_kind;
    f->in_defer++;
    f->exiting = f->frames[i].scope;
    f->exiting_kind = kind;
    for (int d = (int)arrlen(f->frames[i].defers) - 1; d >= 0 && s->live; d--) {
        Iron_Node *deferred = f->frames[i].defers[d];   /* re-read: the stack may move */
        flow_node(f, deferred, s);
    }
    f->in_defer--;
    f->exiting = outer_exiting;
    f->exiting_kind = outer_kind;
    if (!s->live || !f->client->scope_exit) return;
    int count = (int)arrlen(f->frames[i].locals);
    Iron_FlowBinding *rev = NULL;
    if (count > 0) {
        rev = (Iron_FlowBinding *)iron_arena_alloc(f->arena, sizeof(*rev) * (size_t)count,
                                                   _Alignof(Iron_FlowBinding));
        if (!rev) { f->failed = true; return; }
        for (int k = 0; k < count; k++) rev[k] = f->frames[i].locals[count - 1 - k];
    }
    f->client->scope_exit(f, s->data, f->frames[i].scope, rev, count, kind);
}

/* A `for` loop or a `match` is entered with the value of `expr`, and left
 * by the end of it (a jump out of it unwinds the frame). A client that does
 * not ask for the ends of expressions sees no frame. */
static bool enter_with(Iron_Flow *f, Iron_Node *stmt, Iron_Node *expr) {
    if (!f->client->full_expr || !expr) return false;
    frame_push(f, stmt);
    f->frames[arrlen(f->frames) - 1].entered = expr;
    return true;
}

static void leave_with(Iron_Flow *f, St *s, bool entered) {
    if (!entered) return;
    if (s->live) frame_exit(f, (int)arrlen(f->frames) - 1, s, IRON_FLOW_EXIT_FALL);
    frame_pop(f);
}

/* `return`, `break`, `continue`: leave every frame from the innermost down
 * to `base`. The frames stay; the code after the jump is not reached. */
static void unwind(Iron_Flow *f, St *s, int base, Iron_FlowExitKind kind) {
    for (int i = (int)arrlen(f->frames) - 1; i >= base && s->live; i--)
        frame_exit(f, i, s, kind);
}

static void flow_block(Iron_Flow *f, Iron_Node *n, St *s) {
    Iron_Block *b = (Iron_Block *)n;
    frame_push(f, n);
    for (int i = 0; i < b->stmt_count && s->live && !f->failed; i++)
        flow_node(f, b->stmts[i], s);
    if (s->live) frame_exit(f, (int)arrlen(f->frames) - 1, s, IRON_FLOW_EXIT_FALL);
    frame_pop(f);
}

static void declare_pattern(Iron_Flow *f, St *s, const Iron_Node *pat) {
    if (!pat || pat->kind != IRON_NODE_PATTERN) return;
    const Iron_Pattern *p = (const Iron_Pattern *)pat;
    for (int i = 0; i < p->binding_count; i++) {
        const Iron_Node *nested =
            p->nested_patterns && i < (int)arrlen(p->nested_patterns) ? p->nested_patterns[i] : NULL;
        if (nested) declare_pattern(f, s, nested);
        else if (p->binding_names && p->binding_names[i]) declare(f, s, pat, p->binding_names[i], NULL);
    }
}

/* The body of a lambda, run from `s`: its own frames, its own `return`. */
static void flow_closure_body(Iron_Flow *f, Iron_Node *n, St *s) {
    /* (The block of a `spawn`, for a client that reads it where the task
     * is started: it has no parameter.) */
    Iron_LambdaExpr *le = n->kind == IRON_NODE_LAMBDA ? (Iron_LambdaExpr *)n : NULL;
    Iron_Node *body = le ? le->body : ((Iron_SpawnStmt *)n)->body;
    int  saved_func = f->func_base, saved_loop = f->loop_base;
    /* A body that is read while a deferred statement runs (`defer { f() }`,
     * `defer { await h }`) is no deferred statement itself: its `return`
     * leaves the body, with the state it has there. Left as it was, the
     * state of such a `return` was dropped, and with it what the body
     * had changed (#2843). */
    int  saved_defer = f->in_defer;
    Iron_Node *saved_stmt = f->whole_stmt, *saved_whole = f->whole;
    St  *saved_ret = f->ret;
    St   ret = st_new(f);
    f->whole_stmt = f->whole = NULL;
    f->func_base = (int)arrlen(f->frames);
    f->loop_base = (int)arrlen(f->loops);
    f->in_defer = 0;
    f->ret = &ret;
    frame_push(f, n);
    for (int i = 0; le && i < le->param_count; i++)
        if (le->params[i] && le->params[i]->kind == IRON_NODE_PARAM)
            declare(f, s, le->params[i], ((Iron_Param *)le->params[i])->name, NULL);
    flow_node(f, body, s);
    if (s->live) frame_exit(f, (int)arrlen(f->frames) - 1, s, IRON_FLOW_EXIT_FALL);
    frame_pop(f);
    st_join(f, &ret, s);
    *s = ret;
    f->func_base = saved_func;
    f->loop_base = saved_loop;
    f->in_defer = saved_defer;
    f->whole_stmt = saved_stmt;
    f->whole = saved_whole;
    f->ret = saved_ret;
}

/* -1 when the number of iterations is unknown. The parser normalizes
 * integer literals. A user function named range has its own declaration. */
static int small_trip_count(const Iron_Node *n) {
    if (n->kind != IRON_NODE_FOR) return -1;
    const Iron_Node *it = ((const Iron_ForStmt *)n)->iterable;
    if (!it) return -1;
    if (it->kind == IRON_NODE_ARRAY_LIT) {
        const Iron_ArrayLit *lit = (const Iron_ArrayLit *)it;
        const Iron_Type *t = lit->resolved_type;
        if (t && t->kind == IRON_TYPE_ARRAY && !t->array.is_bounded && t->array.size >= 0)
            return t->array.size > 1 ? 2 : (int)t->array.size;
        return lit->size ? -1 : lit->element_count;
    }
    if (it->kind != IRON_NODE_CALL) return -1;
    const Iron_CallExpr *call = (const Iron_CallExpr *)it;
    if (!call->callee || call->callee->kind != IRON_NODE_IDENT || call->arg_count != 1 ||
        !call->args[0] || call->args[0]->kind != IRON_NODE_INT_LIT) return -1;
    const Iron_Ident *id = (const Iron_Ident *)call->callee;
    if (!id->name || strcmp(id->name, "range") != 0 ||
        (id->resolved_sym && id->resolved_sym->decl_node)) return -1;
    const char *bound = ((const Iron_IntLit *)call->args[0])->value;
    if (bound && strcmp(bound, "0") == 0) return 0;
    if (bound && strcmp(bound, "1") == 0) return 1;
    return -1;
}

/* Determine the result only. flow_expr still visits every operand that
 * can execute, including a call on the left of "and false". */
static bool literal_bool_value(const Iron_Node *expr, bool *value) {
    bool negate = false;
    while (expr && expr->kind == IRON_NODE_UNARY) {
        const Iron_UnaryExpr *unary = (const Iron_UnaryExpr *)expr;
        if (unary->op != IRON_TOK_NOT) return false;
        negate = !negate;
        expr = unary->operand;
    }
    if (!expr) return false;
    if (expr->kind == IRON_NODE_BOOL_LIT) {
        *value = ((const Iron_BoolLit *)expr)->value != negate;
        return true;
    }
    if (expr->kind != IRON_NODE_BINARY) return false;
    const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)expr;
    if (b->op != IRON_TOK_AND && b->op != IRON_TOK_OR) return false;
    bool decisive = b->op == IRON_TOK_OR;
    bool left, right;
    bool known_left = literal_bool_value(b->left, &left);
    if (known_left && left == decisive) *value = decisive;
    else if (literal_bool_value(b->right, &right) && (known_left || right == decisive))
        *value = right;
    else return false;
    *value = *value != negate;
    return true;
}

/* One pass over a repeated body from the state at its head. `out` collects
 * the states that leave the loop, `back` those that reach the head again. */
static void loop_pass(Iron_Flow *f, Iron_Node *n, const St *head, St *out, St *back) {
    St cur = st_dup(f, head);
    switch ((int)n->kind) {
        case IRON_NODE_WHILE: {
            Iron_WhileStmt *w = (Iron_WhileStmt *)n;
            flow_whole(f, n, w->condition, &cur);
            full_expr(f, &cur, n, w->condition);
            bool value;
            bool known = literal_bool_value(w->condition, &value);
            if ((!known || !value) && f->client->loop_exit && cur.live) {
                St leave = st_dup(f, &cur);
                f->client->loop_exit(f, leave.data, n);
                st_join(f, out, &leave);
            } else if (!known || !value) {
                st_join(f, out, &cur);
            }
            if (known && !value) return;
            Loop lp = { (int)arrlen(f->frames), out, back };
            arrput(f->loops, lp);
            flow_node(f, w->body, &cur);
            (void)arrpop(f->loops);
            break;
        }
        case IRON_NODE_FOR: {
            Iron_ForStmt *fs = (Iron_ForStmt *)n;
            if (small_trip_count(n) < 0) st_join(f, out, &cur);
            Loop lp = { (int)arrlen(f->frames), out, back };
            arrput(f->loops, lp);
            /* The loop variable is a fresh local in each iteration. */
            frame_push(f, n);
            declare(f, &cur, n, fs->var_name, NULL);
            declare(f, &cur, n, fs->var_name2, NULL);
            flow_node(f, fs->body, &cur);
            if (cur.live) frame_exit(f, (int)arrlen(f->frames) - 1, &cur, IRON_FLOW_EXIT_FALL);
            frame_pop(f);
            (void)arrpop(f->loops);
            break;
        }
        default: /* an inline lambda: called zero or more times */
            st_join(f, out, &cur);
            flow_closure_body(f, n, &cur);
            break;
    }
    st_join(f, back, &cur);
    /* A known nonempty iterable can finish only after a turn (including
     * a continue) or a break. The incoming head includes the entry state. */
    if (n->kind == IRON_NODE_FOR && small_trip_count(n) > 1) st_join(f, out, back);
}

static void flow_loop(Iron_Flow *f, Iron_Node *n, St *s) {
    St head = st_dup(f, s);
    int count = small_trip_count(n);
    if (count == 0) return;
    if (count == 1) {
        St out = st_new(f), back = st_new(f);
        loop_pass(f, n, &head, &out, &back);
        st_join(f, &out, &back);   /* the end of the one turn leaves the loop */
        *s = out;
        return;
    }
    St out = st_new(f);
    f->quiet++;
    for (size_t pass = 0;; pass++) {
        if (pass >= f->pass_limit || cancelled(f->cancel)) { f->failed = true; break; }
        St back = st_new(f);
        out = st_new(f);
        loop_pass(f, n, &head, &out, &back);
        if (f->failed || !st_join(f, &head, &back)) break;
    }
    f->quiet--;
    /* The last pass ran from the state the loop settles on. Inside an
     * enclosing loop's quiet pass a pass more would do the same again,
     * and with every level of nesting doing so the body of the innermost
     * loop would be walked 2^depth times. Only the outermost loop walks
     * once more, to report. */
    if (!f->failed && f->quiet == 0) {
        St back = st_new(f);
        out = st_new(f);
        loop_pass(f, n, &head, &out, &back);
    }
    *s = out;
}

void iron_flow_call_lambda_once(Iron_Flow *f, void *state, Iron_Node *lambda) {
    St nested = { true, state };
    flow_closure_body(f, lambda, &nested);
    if (nested.live) f->client->copy(f, state, nested.data);
}

void iron_flow_invoke_lambda(Iron_Flow *f, void *state, Iron_Node *lambda) {
    St nested = { true, state };
    if (!f->rehome) {
        flow_loop(f, lambda, &nested);
        if (nested.live) f->client->copy(f, state, nested.data);
        return;
    }
    /* The states of the passes over the body and what they refer to are
     * of no use once the body is read: they go with an arena of this
     * reading, and the client keeps what the state that leaves refers to. */
    Iron_Arena *outer = f->arena;
    Iron_Arena inner = iron_arena_create(4096);
    f->arena = &inner;
    f->arena_depth++;
    flow_loop(f, lambda, &nested);
    f->arena = outer;
    f->arena_depth--;
    if (nested.live && nested.data != state) {
        f->client->copy(f, state, nested.data);
        f->rehome(f, state, f->arena_depth + 1);
    }
    iron_arena_free(&inner);
}

static Iron_FlowClosureAction ask_closure(Iron_Flow *f, St *s, Iron_Node *n,
                                          Iron_FlowClosureKind kind) {
    if (!f->client->closure || !s->live) return IRON_FLOW_CLOSURE_SKIP;
    return f->client->closure(f, s->data, n, kind);
}

static void flow_exprs(Iron_Flow *f, Iron_Node **nodes, int count, St *s) {
    for (int i = 0; i < count; i++) flow_expr(f, nodes[i], s);
}

static void flow_expr(Iron_Flow *f, Iron_Node *n, St *s) {
    if (!n || !s->live || f->failed) return;
    if (is_statement(n)) { flow_stmt(f, n, s); return; }
    switch ((int)n->kind) {
        case IRON_NODE_BINARY: {
            Iron_BinaryExpr *b = (Iron_BinaryExpr *)n;
            flow_expr(f, b->left, s);
            if (b->op == IRON_TOK_AND || b->op == IRON_TOK_OR) {
                bool left;
                if (literal_bool_value(b->left, &left)) {
                    if (left == (b->op == IRON_TOK_AND)) flow_expr(f, b->right, s);
                    break;
                }
                /* The right side may not run. */
                St rhs = st_dup(f, s);
                flow_expr(f, b->right, &rhs);
                st_join(f, s, &rhs);
            } else {
                flow_expr(f, b->right, s);
            }
            break;
        }
        case IRON_NODE_UNARY:
            flow_expr(f, ((Iron_UnaryExpr *)n)->operand, s);
            /* `try x` returns from the function when x is an Err: that
             * path leaves every scope here, as a `return` would. */
            if ((int)((Iron_UnaryExpr *)n)->op == IRON_TOK_TRY && s->live && f->in_defer == 0) {
                St left = st_dup(f, s);
                /* What was made to the left of it ends first. */
                full_expr(f, &left, f->whole_stmt, f->whole);
                unwind(f, &left, f->func_base, IRON_FLOW_EXIT_RETURN);
                st_join(f, f->ret, &left);
            }
            break;
        case IRON_NODE_CALL: {
            Iron_CallExpr *c = (Iron_CallExpr *)n;
            if (c->desugared) { flow_expr(f, c->desugared, s); return; }
            bool last = iron_flow_callee_last(c);
            if (!last) flow_expr(f, c->callee, s);
            flow_exprs(f, c->args, c->arg_count, s);
            if (last) flow_expr(f, c->callee, s);
            break;
        }
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *m = (Iron_MethodCallExpr *)n;
            flow_expr(f, m->object, s);
            flow_exprs(f, m->args, m->arg_count, s);
            break;
        }
        case IRON_NODE_FIELD_ACCESS:
            flow_expr(f, ((Iron_FieldAccess *)n)->object, s);
            break;
        case IRON_NODE_INDEX: {
            Iron_IndexExpr *ix = (Iron_IndexExpr *)n;
            flow_expr(f, ix->object, s);
            flow_expr(f, ix->index, s);
            break;
        }
        case IRON_NODE_SLICE: {
            Iron_SliceExpr *sl = (Iron_SliceExpr *)n;
            flow_expr(f, sl->object, s);
            flow_expr(f, sl->start, s);
            flow_expr(f, sl->end, s);
            break;
        }
        case IRON_NODE_INTERP_STRING: {
            Iron_InterpString *is = (Iron_InterpString *)n;
            flow_exprs(f, is->parts, is->part_count, s);
            break;
        }
        case IRON_NODE_HEAP: {
            Iron_HeapExpr *h = (Iron_HeapExpr *)n;
            flow_expr(f, h->arena_expr, s);
            flow_expr(f, h->inner, s);
            break;
        }
        case IRON_NODE_RC:
            flow_expr(f, ((Iron_RcExpr *)n)->inner, s);
            break;
        case IRON_NODE_COMPTIME:
            flow_expr(f, ((Iron_ComptimeExpr *)n)->inner, s);
            break;
        case IRON_NODE_IS:
            flow_expr(f, ((Iron_IsExpr *)n)->expr, s);
            break;
        case IRON_NODE_AWAIT:
            flow_expr(f, ((Iron_AwaitExpr *)n)->handle, s);
            break;
        case IRON_NODE_CONSTRUCT: {
            Iron_ConstructExpr *c = (Iron_ConstructExpr *)n;
            if (c->desugared) { flow_expr(f, c->desugared, s); return; }
            flow_exprs(f, c->args, c->arg_count, s);
            break;
        }
        case IRON_NODE_ENUM_CONSTRUCT: {
            Iron_EnumConstruct *c = (Iron_EnumConstruct *)n;
            flow_exprs(f, c->args, c->arg_count, s);
            break;
        }
        case IRON_NODE_ARRAY_LIT: {
            Iron_ArrayLit *a = (Iron_ArrayLit *)n;
            flow_expr(f, a->size, s);
            flow_exprs(f, a->elements, a->element_count, s);
            break;
        }
        case IRON_NODE_LAMBDA:
            if (ask_closure(f, s, n, IRON_FLOW_CLOSURE_LAMBDA) == IRON_FLOW_CLOSURE_INLINE)
                flow_loop(f, n, s);
            break;
        case IRON_NODE_INT_LIT: case IRON_NODE_FLOAT_LIT: case IRON_NODE_STRING_LIT:
        case IRON_NODE_BOOL_LIT: case IRON_NODE_NULL_LIT: case IRON_NODE_IDENT:
        case IRON_NODE_WEAK_RC_NULL:
            break;
        default:
            return;   /* a type annotation, a pattern, an error node: not evaluated */
    }
    if (s->live && f->client->expr) f->client->expr(f, s->data, n);
}

static void stmt_event(Iron_Flow *f, St *s, Iron_Node *n) {
    if (s->live && f->client->stmt) f->client->stmt(f, s->data, n);
}

static void flow_stmt(Iron_Flow *f, Iron_Node *n, St *s) {
    if (!n || !s->live || f->failed) return;
    if (cancelled(f->cancel)) { f->failed = true; return; }
    switch ((int)n->kind) {
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *v = (Iron_ValDecl *)n;
            flow_whole(f, n, v->init, s);
            if (v->binding_count > 0) {
                bool unnamed = false;
                const Iron_ArrayLit *tuple = v->init && v->init->kind == IRON_NODE_ARRAY_LIT
                    ? (const Iron_ArrayLit *)v->init : NULL;
                for (int i = 0; i < v->binding_count; i++) {
                    const Iron_Node *item = tuple && tuple->resolved_type &&
                        tuple->resolved_type->kind == IRON_TYPE_TUPLE && i < tuple->element_count
                        ? tuple->elements[i] : v->init;
                    declare(f, s, n, v->binding_names[i], item);
                    if (!v->binding_names[i] && !unnamed && f->client->full_expr) {
                        declare_binding(f, s, n, NULL, item);
                        unnamed = true;
                    }
                }
            } else {
                declare(f, s, n, v->name, v->init);
            }
            full_expr(f, s, n, v->init);
            break;
        }
        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *v = (Iron_VarDecl *)n;
            flow_whole(f, n, v->init, s);
            declare(f, s, n, v->name, v->init);
            full_expr(f, s, n, v->init);
            break;
        }
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *a = (Iron_AssignStmt *)n;
            /* What the target is computed from is read; the target itself
             * is written when the statement takes effect. A plain `=`
             * computes the value first, and `+=` the target. */
            Iron_Node *t = a->target;
            const bool plain = a->op == IRON_TOK_ASSIGN;
            if (plain) flow_whole(f, n, a->value, s);
            if (t && t->kind == IRON_NODE_FIELD_ACCESS) {
                flow_expr(f, ((Iron_FieldAccess *)t)->object, s);
            } else if (t && t->kind == IRON_NODE_INDEX) {
                flow_expr(f, ((Iron_IndexExpr *)t)->object, s);
                flow_expr(f, ((Iron_IndexExpr *)t)->index, s);
            } else if (t && t->kind != IRON_NODE_IDENT) {
                flow_expr(f, t, s);
            }
            if (!plain) flow_whole(f, n, a->value, s);
            stmt_event(f, s, n);
            /* (What is made last ends first.) */
            if (plain && t && t->kind != IRON_NODE_IDENT) full_expr(f, s, n, t);
            full_expr(f, s, n, a->value);
            if (!plain && t && t->kind != IRON_NODE_IDENT) full_expr(f, s, n, t);
            break;
        }
        case IRON_NODE_RETURN:
            flow_whole(f, n, ((Iron_ReturnStmt *)n)->value, s);
            stmt_event(f, s, n);
            full_expr(f, s, n, ((Iron_ReturnStmt *)n)->value);
            if (f->in_defer == 0) {
                unwind(f, s, f->func_base, IRON_FLOW_EXIT_RETURN);
                st_join(f, f->ret, s);
            }
            s->live = false;
            break;
        case IRON_NODE_BREAK:
        case IRON_NODE_CONTINUE: {
            bool is_break = n->kind == IRON_NODE_BREAK;
            if (f->in_defer == 0 && (int)arrlen(f->loops) > f->loop_base) {
                Loop lp = f->loops[arrlen(f->loops) - 1];
                unwind(f, s, lp.frame_base,
                       is_break ? IRON_FLOW_EXIT_BREAK : IRON_FLOW_EXIT_CONTINUE);
                st_join(f, is_break ? lp.brk : lp.cont, s);
            }
            s->live = false;
            break;
        }
        case IRON_NODE_IF: {
            Iron_IfStmt *is = (Iron_IfStmt *)n;
            St out = st_new(f);
            /* s follows the path on which no earlier condition held. */
            for (int i = 0; s->live && i <= is->elif_count; i++) {
                Iron_Node *cond = i == 0 ? is->condition : is->elif_conds[i - 1];
                Iron_Node *body = i == 0 ? is->body : is->elif_bodies[i - 1];
                flow_whole(f, n, cond, s);
                full_expr(f, s, n, cond);
                bool value;
                bool known = literal_bool_value(cond, &value);
                if (known && !value) continue;
                St taken = st_dup(f, s);
                if (f->assume) f->assume(f, taken.data, cond, true);
                flow_node(f, body, &taken);
                st_join(f, &out, &taken);
                if (known && value) s->live = false;
                else if (f->assume) f->assume(f, s->data, cond, false);
            }
            if (is->else_body) flow_node(f, is->else_body, s);
            st_join(f, &out, s);
            *s = out;
            break;
        }
        case IRON_NODE_WHILE:
            flow_loop(f, n, s);
            break;
        case IRON_NODE_FOR: {
            Iron_ForStmt *fs = (Iron_ForStmt *)n;
            flow_whole(f, n, fs->iterable, s);
            full_expr(f, s, n, fs->iterable);
            flow_expr(f, fs->pool_expr, s);
            if (fs->is_parallel &&
                ask_closure(f, s, n, IRON_FLOW_CLOSURE_PARALLEL_FOR) != IRON_FLOW_CLOSURE_INLINE)
                break;
            bool entered = enter_with(f, n, fs->iterable);
            flow_loop(f, n, s);
            leave_with(f, s, entered);
            break;
        }
        case IRON_NODE_MATCH: {
            Iron_MatchStmt *m = (Iron_MatchStmt *)n;
            if (!m->is_comptime) {
                flow_whole(f, n, m->subject, s);
                full_expr(f, s, n, m->subject);
            }
            bool entered = enter_with(f, n, m->is_comptime ? NULL : m->subject);
            St out = st_new(f);
            for (int i = 0; i < m->case_count; i++) {
                Iron_MatchCase *mc = (Iron_MatchCase *)m->cases[i];
                if (!mc || mc->kind != IRON_NODE_MATCH_CASE) continue;
                St arm = st_dup(f, s);
                frame_push(f, (Iron_Node *)mc);
                declare_pattern(f, &arm, mc->pattern);
                flow_node(f, mc->body, &arm);
                if (arm.live) frame_exit(f, (int)arrlen(f->frames) - 1, &arm, IRON_FLOW_EXIT_FALL);
                frame_pop(f);
                st_join(f, &out, &arm);
            }
            /* Type checking requires a runtime match without else to be
             * exhaustive. An unexpanded comptime match can select no arm. */
            if (m->else_body || m->is_comptime) {
                flow_node(f, m->else_body, s);
                st_join(f, &out, s);
            }
            *s = out;
            leave_with(f, s, entered);
            break;
        }
        case IRON_NODE_DEFER: {
            stmt_event(f, s, n);
            int in = scope_frame(f);
            if (in >= 0 && ((Iron_DeferStmt *)n)->expr)
                arrput(f->frames[in].defers, ((Iron_DeferStmt *)n)->expr);
            break;
        }
        case IRON_NODE_FREE:
            flow_expr(f, ((Iron_FreeStmt *)n)->expr, s);
            stmt_event(f, s, n);
            break;
        case IRON_NODE_LEAK:
            flow_expr(f, ((Iron_LeakStmt *)n)->expr, s);
            stmt_event(f, s, n);
            break;
        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *sp = (Iron_SpawnStmt *)n;
            flow_expr(f, sp->pool_expr, s);
            (void)ask_closure(f, s, n, IRON_FLOW_CLOSURE_SPAWN);
            declare(f, s, n, sp->handle_name, NULL);
            stmt_event(f, s, n);
            break;
        }
        case IRON_NODE_BLOCK:
            flow_block(f, n, s);
            break;
        case IRON_NODE_IN_ARENA: {
            Iron_InArenaBlock *ia = (Iron_InArenaBlock *)n;
            flow_expr(f, ia->arena_expr, s);
            stmt_event(f, s, n);
            flow_node(f, ia->body, s);
            break;
        }
        default:
            flow_expr(f, n, s);
            break;
    }
}

static void flow_node(Iron_Flow *f, Iron_Node *n, St *s) {
    if (!n) return;
    if (is_statement(n)) {
        flow_stmt(f, n, s);
    } else {
        flow_whole(f, n, n, s);
        full_expr(f, s, n, n);
    }
}

/* The parameters and the body of an analyzable root. */
static void root_parts(Iron_Node *root, Iron_Node ***params, int *param_count, Iron_Node **body) {
    *params = NULL;
    *param_count = 0;
    *body = root;
    switch ((int)root->kind) {
        case IRON_NODE_FUNC_DECL: {
            Iron_FuncDecl *fd = (Iron_FuncDecl *)root;
            *params = fd->params; *param_count = fd->param_count; *body = fd->body;
            break;
        }
        case IRON_NODE_METHOD_DECL: {
            Iron_MethodDecl *md = (Iron_MethodDecl *)root;
            *params = md->params; *param_count = md->param_count; *body = md->body;
            break;
        }
        case IRON_NODE_LAMBDA: {
            Iron_LambdaExpr *le = (Iron_LambdaExpr *)root;
            *params = le->params; *param_count = le->param_count; *body = le->body;
            break;
        }
        case IRON_NODE_SPAWN:
            *body = ((Iron_SpawnStmt *)root)->body;
            break;
        case IRON_NODE_FOR:
            *body = ((Iron_ForStmt *)root)->body;
            break;
        default:
            break;
    }
}

static bool flow_run(const Iron_FlowClient *client, Iron_Node *root, Iron_Arena *arena,
                     const _Atomic bool *cancel_flag, size_t pass_limit, Iron_FlowAssume assume);

bool iron_flow_run(const Iron_FlowClient *client, Iron_Node *root, Iron_Arena *arena,
                   const _Atomic bool *cancel_flag) {
    return flow_run(client, root, arena, cancel_flag, FLOW_MAX_PASSES, NULL);
}

bool iron_flow_run_assuming(const Iron_FlowClient *client, Iron_Node *root, Iron_Arena *arena,
                            const _Atomic bool *cancel_flag, Iron_FlowAssume assume) {
    return flow_run(client, root, arena, cancel_flag, FLOW_MAX_PASSES, assume);
}

bool iron_flow_run_bounded(const Iron_FlowClient *client, Iron_Node *root, Iron_Arena *arena,
                           const _Atomic bool *cancel_flag, size_t pass_limit) {
    return flow_run(client, root, arena, cancel_flag, pass_limit, NULL);
}

static bool flow_run(const Iron_FlowClient *client, Iron_Node *root, Iron_Arena *arena,
                     const _Atomic bool *cancel_flag, size_t pass_limit, Iron_FlowAssume assume) {
    if (!client || !client->init || !client->copy || !client->join || !root || !arena)
        return false;
    Iron_Flow f;
    memset(&f, 0, sizeof(f));
    f.client = client;
    f.assume = assume;
    f.arena = arena;
    f.cancel = cancel_flag;
    f.pass_limit = pass_limit;

    St ret = st_new(&f);
    St s = st_new(&f);
    f.ret = &ret;
    if (f.failed) return false;
    s.live = true;
    client->init(&f, s.data);

    Iron_Node **params; int param_count; Iron_Node *body;
    root_parts(root, &params, &param_count, &body);

    frame_push(&f, root);
    for (int i = 0; i < param_count; i++)
        if (params[i] && params[i]->kind == IRON_NODE_PARAM)
            declare(&f, &s, params[i], ((Iron_Param *)params[i])->name, NULL);
    if (root->kind == IRON_NODE_FOR) {
        declare(&f, &s, root, ((Iron_ForStmt *)root)->var_name, NULL);
        declare(&f, &s, root, ((Iron_ForStmt *)root)->var_name2, NULL);
    }
    flow_node(&f, body, &s);
    if (s.live) frame_exit(&f, 0, &s, IRON_FLOW_EXIT_FALL);
    st_join(&f, &ret, &s);
    while (arrlen(f.frames) > 0) frame_pop(&f);
    arrfree(f.frames);
    arrfree(f.loops);

    if (f.failed || cancelled(cancel_flag)) return false;
    if (ret.live && client->func_exit) client->func_exit(&f, ret.data);
    return true;
}

/* ── Liveness ────────────────────────────────────────────────────────────── */

typedef struct { const Iron_Node *key; uint64_t *value; } AfterSet;

typedef struct { const Iron_Node *key; int value; } BindingIndex;

struct Iron_FlowBindings {
    Iron_FlowBinding *items;    /* traversal order, names of one declaration adjacent */
    BindingIndex     *first;
    int               count;
};

struct Iron_FlowLiveness {
    Iron_Arena        *arena;
    Iron_FlowBindings *table;
    int                words;
    uint64_t          *pinned;
    uint64_t          *drops;       /* bindings used where their scope ends */
    AfterSet          *after;       /* stb_ds hash: statement -> live after it */
};

typedef struct { int exit_base; uint64_t *brk; uint64_t *cont; } LiveLoop;

typedef struct {
    Iron_FlowLiveness  *lv;
    const _Atomic bool *cancel;
    uint64_t          **exits;      /* stb_ds stack: what leaving each open block uses */
    LiveLoop           *loops;      /* stb_ds stack */
    bool                failed;
    bool                has_try;    /* the body has a `try` of its own */
} Live;

static void tb_add(Iron_FlowBinding **list, const Iron_Node *decl, const char *name) {
    if (!decl || !name) return;
    Iron_FlowBinding b = { decl, name };
    for (int i = (int)arrlen(*list) - 1; i >= 0 && (*list)[i].decl == decl; i--)
        if (iron_flow_binding_eq((*list)[i], b)) return;
    arrput(*list, b);
}

static void tb_add_pattern(Iron_FlowBinding **list, const Iron_Node *pat) {
    if (!pat || pat->kind != IRON_NODE_PATTERN) return;
    const Iron_Pattern *p = (const Iron_Pattern *)pat;
    /* Every name of one pattern first, so they stay adjacent. */
    for (int i = 0; i < p->binding_count; i++)
        if (p->binding_names && p->binding_names[i]) tb_add(list, pat, p->binding_names[i]);
    for (int i = 0; i < p->binding_count; i++)
        if (p->nested_patterns && i < (int)arrlen(p->nested_patterns) && p->nested_patterns[i])
            tb_add_pattern(list, p->nested_patterns[i]);
}

static bool collect_visit(Iron_Visitor *v, Iron_Node *n) {
    Iron_FlowBinding **list = (Iron_FlowBinding **)v->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_PARAM:
            tb_add(list, n, ((Iron_Param *)n)->name);
            break;
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)n;
            if (vd->binding_count > 0)
                for (int i = 0; i < vd->binding_count; i++) tb_add(list, n, vd->binding_names[i]);
            else
                tb_add(list, n, vd->name);
            break;
        }
        case IRON_NODE_VAR_DECL:
            tb_add(list, n, ((Iron_VarDecl *)n)->name);
            break;
        case IRON_NODE_FOR:
            tb_add(list, n, ((Iron_ForStmt *)n)->var_name);
            tb_add(list, n, ((Iron_ForStmt *)n)->var_name2);
            break;
        case IRON_NODE_SPAWN:
            tb_add(list, n, ((Iron_SpawnStmt *)n)->handle_name);
            break;
        case IRON_NODE_MATCH_CASE:
            tb_add_pattern(list, ((Iron_MatchCase *)n)->pattern);
            break;
        default:
            break;
    }
    return true;
}

static void free_binding_index(void *ctx) {
    Iron_FlowBindings *t = ctx;
    hmfree(t->first);
}

Iron_FlowBindings *iron_flow_bindings(Iron_Node *root, Iron_Arena *arena) {
    if (!root || !arena) return NULL;
    Iron_FlowBindings *t = BORROW_ARRAY(arena, Iron_FlowBindings, 1);
    Iron_FlowBinding *list = NULL;
    Iron_Visitor collect = { &list, collect_visit, NULL };
    iron_ast_walk(root, &collect);
    int n = (int)arrlen(list);
    if (n > 0) {
        t->items = BORROW_ARRAY(arena, Iron_FlowBinding, (size_t)n);
        if (!iron_arena_on_free(arena, free_binding_index, t))
            iron_oom_abort("borrow binding index");
        memcpy(t->items, list, sizeof(*list) * (size_t)n);
        t->count = n;
        /* A shared AST node can be visited twice. Keep its first group. */
        for (int i = n - 1; i >= 0; i--)
            if (i == 0 || list[i].decl != list[i - 1].decl)
                hmput(t->first, list[i].decl, i);
    }
    arrfree(list);
    return t;
}

int iron_flow_binding_count(const Iron_FlowBindings *t) { return t ? t->count : 0; }

Iron_FlowBinding iron_flow_binding_at(const Iron_FlowBindings *t, int index) {
    Iron_FlowBinding none = { NULL, NULL };
    return t && index >= 0 && index < t->count ? t->items[index] : none;
}

int iron_flow_binding_index(const Iron_FlowBindings *t, Iron_FlowBinding b) {
    if (!t || !t->first || !b.decl) return -1;
    /* The table is populated before use. A missing key returns -1. */
    ptrdiff_t slot;
    BindingIndex *index = t->first;
    (void)hmgeti_ts(index, b.decl, slot);
    if (slot < 0) return -1;
    for (int i = t->first[slot].value; i < t->count && t->items[i].decl == b.decl; i++)
        if (iron_flow_binding_eq(t->items[i], b)) return i;
    return -1;
}

static int lv_index(const Iron_FlowLiveness *lv, Iron_FlowBinding b) {
    return iron_flow_binding_index(lv->table, b);
}

static uint64_t *set_new(Iron_FlowLiveness *lv) {
    size_t bytes = sizeof(uint64_t) * (size_t)(lv->words ? lv->words : 1);
    uint64_t *s = (uint64_t *)iron_arena_alloc(lv->arena, bytes, _Alignof(uint64_t));
    if (s) memset(s, 0, bytes);
    return s;
}
static uint64_t *set_dup(Iron_FlowLiveness *lv, const uint64_t *src) {
    uint64_t *s = set_new(lv);
    if (s && src) memcpy(s, src, sizeof(uint64_t) * (size_t)lv->words);
    return s;
}
static bool set_or(Iron_FlowLiveness *lv, uint64_t *dst, const uint64_t *src) {
    bool changed = false;
    if (!dst || !src) return false;
    for (int i = 0; i < lv->words; i++) {
        uint64_t next = dst[i] | src[i];
        if (next != dst[i]) { dst[i] = next; changed = true; }
    }
    return changed;
}
static void set_bit(uint64_t *s, int i) { if (s && i >= 0) s[i / 64] |= (uint64_t)1 << (i % 64); }
static void clear_bit(uint64_t *s, int i) { if (s && i >= 0) s[i / 64] &= ~((uint64_t)1 << (i % 64)); }
static bool has_bit(const uint64_t *s, int i) { return s && i >= 0 && ((s[i / 64] >> (i % 64)) & 1); }

typedef struct { Iron_FlowLiveness *lv; uint64_t *set; } UseCtx;

static bool use_visit(Iron_Visitor *v, Iron_Node *n) {
    UseCtx *u = (UseCtx *)v->ctx;
    if (n->kind == IRON_NODE_IDENT)
        set_bit(u->set, lv_index(u->lv, iron_flow_ident_binding(n)));
    return true;
}

/* Every binding the tree under `n` mentions, closures included. */
static void add_uses(Iron_FlowLiveness *lv, uint64_t *set, Iron_Node *n) {
    if (!n) return;
    UseCtx u = { lv, set };
    Iron_Visitor v = { &u, use_visit, NULL };
    iron_ast_walk(n, &v);
}

static bool pin_visit(Iron_Visitor *v, Iron_Node *n) {
    Iron_FlowLiveness *lv = (Iron_FlowLiveness *)v->ctx;
    Iron_Node *body = NULL;
    if (n->kind == IRON_NODE_LAMBDA) body = ((Iron_LambdaExpr *)n)->body;
    else if (n->kind == IRON_NODE_SPAWN) body = ((Iron_SpawnStmt *)n)->body;
    else if (n->kind == IRON_NODE_FOR && ((Iron_ForStmt *)n)->is_parallel)
        body = ((Iron_ForStmt *)n)->body;
    if (body) add_uses(lv, lv->pinned, body);
    return true;
}

static const Iron_Type *decl_type(const Iron_Node *decl) {
    switch ((int)decl->kind) {
        case IRON_NODE_VAL_DECL: return ((const Iron_ValDecl *)decl)->declared_type;
        case IRON_NODE_VAR_DECL: return ((const Iron_VarDecl *)decl)->declared_type;
        case IRON_NODE_PARAM:    return ((const Iron_Param *)decl)->resolved_type;
        default:                 return NULL;
    }
}

static void live_record(Live *L, const Iron_Node *stmt, const uint64_t *set) {
    Iron_FlowLiveness *lv = L->lv;
    ptrdiff_t slot = hmgeti(lv->after, stmt);
    if (slot >= 0) set_or(lv, lv->after[slot].value, set);
    else hmput(lv->after, stmt, set_dup(lv, set));
}

static void add_exits(Live *L, uint64_t *set, int base) {
    for (int i = (int)arrlen(L->exits) - 1; i >= base; i--) set_or(L->lv, set, L->exits[i]);
}

/* A `try` (#2037) may leave the function where it stands, so what the
 * deferred statements and the drops of every open block read is live
 * there, as at a `return`. */
static bool try_visit(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) return false;
    if (n->kind == IRON_NODE_UNARY && (int)((Iron_UnaryExpr *)n)->op == IRON_TOK_TRY)
        *(bool *)v->ctx = true;
    return !*(bool *)v->ctx;
}

static bool expr_has_try(Iron_Node *n) {
    if (!n) return false;
    bool found = false;
    Iron_Visitor v = { &found, try_visit, NULL };
    iron_ast_walk(n, &v);
    return found;
}

/* Whether the expressions of the statement itself, not of the statements
 * nested in it, hold a `try`. */
static bool stmt_has_try(const Live *L, Iron_Node *n) {
    if (!L->has_try || !n) return false;
    switch ((int)n->kind) {
        case IRON_NODE_VAL_DECL: return expr_has_try(((Iron_ValDecl *)n)->init);
        case IRON_NODE_VAR_DECL: return expr_has_try(((Iron_VarDecl *)n)->init);
        case IRON_NODE_ASSIGN:
            return expr_has_try(((Iron_AssignStmt *)n)->target) ||
                   expr_has_try(((Iron_AssignStmt *)n)->value);
        case IRON_NODE_RETURN: return expr_has_try(((Iron_ReturnStmt *)n)->value);
        case IRON_NODE_IF: {
            Iron_IfStmt *is = (Iron_IfStmt *)n;
            if (expr_has_try(is->condition)) return true;
            for (int i = 0; i < is->elif_count; i++)
                if (expr_has_try(is->elif_conds[i])) return true;
            return false;
        }
        case IRON_NODE_WHILE: return expr_has_try(((Iron_WhileStmt *)n)->condition);
        case IRON_NODE_FOR:
            return expr_has_try(((Iron_ForStmt *)n)->iterable) ||
                   expr_has_try(((Iron_ForStmt *)n)->pool_expr);
        case IRON_NODE_MATCH: return expr_has_try(((Iron_MatchStmt *)n)->subject);
        case IRON_NODE_IN_ARENA: return expr_has_try(((Iron_InArenaBlock *)n)->arena_expr);
        case IRON_NODE_BLOCK: case IRON_NODE_DEFER: case IRON_NODE_SPAWN:
        case IRON_NODE_BREAK: case IRON_NODE_CONTINUE:
            return false;
        default:
            return expr_has_try(n);
    }
}

/* `out` is what is live after `n`; the result is what is live before it.
 * Never modifies `out`. */
static uint64_t *live_node(Live *L, Iron_Node *n, const uint64_t *out);

static uint64_t *live_block(Live *L, Iron_Node *n, const uint64_t *out) {
    Iron_FlowLiveness *lv = L->lv;
    Iron_Block *b = (Iron_Block *)n;
    /* Leaving the block runs its deferred statements and destroys its
     * locals. All of them count at every exit, including those a jump
     * leaves before they are reached: an over-approximation. */
    uint64_t *exit_uses = set_new(lv);
    for (int i = 0; i < b->stmt_count; i++) {
        Iron_Node *st = b->stmts[i];
        if (!st) continue;
        if (st->kind == IRON_NODE_DEFER) {
            add_uses(lv, exit_uses, ((Iron_DeferStmt *)st)->expr);
        } else if (st->kind == IRON_NODE_VAL_DECL || st->kind == IRON_NODE_VAR_DECL) {
            const char *name = st->kind == IRON_NODE_VAL_DECL ? ((Iron_ValDecl *)st)->name
                                                              : ((Iron_VarDecl *)st)->name;
            Iron_FlowBinding bd = { st, name };
            int idx = lv_index(lv, bd);
            if (has_bit(lv->drops, idx)) set_bit(exit_uses, idx);
        }
    }
    arrput(L->exits, exit_uses);
    live_record(L, n, out);
    uint64_t *cur = set_dup(lv, out);
    set_or(lv, cur, exit_uses);
    for (int i = b->stmt_count - 1; i >= 0 && !L->failed; i--) {
        if (!b->stmts[i]) continue;
        if (stmt_has_try(L, b->stmts[i])) {
            /* What runs before the `try` in the same statement is followed
             * by the exit too. */
            uint64_t *after = set_dup(lv, cur);
            add_exits(L, after, 0);
            live_record(L, b->stmts[i], after);
        } else {
            live_record(L, b->stmts[i], cur);
        }
        cur = live_node(L, b->stmts[i], cur);
    }
    (void)arrpop(L->exits);
    return cur;
}

static void kill_pattern(Iron_FlowLiveness *lv, uint64_t *set, const Iron_Node *pat) {
    if (!pat || pat->kind != IRON_NODE_PATTERN) return;
    const Iron_Pattern *p = (const Iron_Pattern *)pat;
    for (int i = 0; i < p->binding_count; i++) {
        if (p->binding_names && p->binding_names[i]) {
            Iron_FlowBinding b = { pat, p->binding_names[i] };
            clear_bit(set, lv_index(lv, b));
        }
        if (p->nested_patterns && i < (int)arrlen(p->nested_patterns))
            kill_pattern(lv, set, p->nested_patterns[i]);
    }
}

static uint64_t *live_node(Live *L, Iron_Node *n, const uint64_t *out) {
    Iron_FlowLiveness *lv = L->lv;
    uint64_t *cur = set_dup(lv, out);
    if (!n || !cur) return cur;
    if (cancelled(L->cancel)) { L->failed = true; return cur; }
    switch ((int)n->kind) {
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *v = (Iron_ValDecl *)n;
            if (v->binding_count > 0) {
                for (int i = 0; i < v->binding_count; i++) {
                    Iron_FlowBinding b = { n, v->binding_names[i] };
                    clear_bit(cur, lv_index(lv, b));
                }
            } else {
                Iron_FlowBinding b = { n, v->name };
                clear_bit(cur, lv_index(lv, b));
            }
            add_uses(lv, cur, v->init);
            break;
        }
        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *v = (Iron_VarDecl *)n;
            Iron_FlowBinding b = { n, v->name };
            clear_bit(cur, lv_index(lv, b));
            add_uses(lv, cur, v->init);
            break;
        }
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *a = (Iron_AssignStmt *)n;
            if (a->target && a->target->kind == IRON_NODE_IDENT && a->op == IRON_TOK_ASSIGN) {
                int idx = lv_index(lv, iron_flow_ident_binding(a->target));
                /* The old value of a binding with `drop` is destroyed here. */
                if (!has_bit(lv->drops, idx)) clear_bit(cur, idx);
            } else {
                add_uses(lv, cur, a->target);
            }
            add_uses(lv, cur, a->value);
            break;
        }
        case IRON_NODE_RETURN:
            memset(cur, 0, sizeof(uint64_t) * (size_t)lv->words);
            add_exits(L, cur, 0);
            add_uses(lv, cur, ((Iron_ReturnStmt *)n)->value);
            break;
        case IRON_NODE_BREAK:
        case IRON_NODE_CONTINUE: {
            if (arrlen(L->loops) == 0) break;
            const uint64_t *target = n->kind == IRON_NODE_BREAK
                ? L->loops[arrlen(L->loops) - 1].brk : L->loops[arrlen(L->loops) - 1].cont;
            memcpy(cur, target, sizeof(uint64_t) * (size_t)lv->words);
            add_exits(L, cur, L->loops[arrlen(L->loops) - 1].exit_base);
            break;
        }
        case IRON_NODE_IF: {
            Iron_IfStmt *is = (Iron_IfStmt *)n;
            /* Backwards through the chain: what is live when no earlier
             * condition held. */
            uint64_t *chain = is->else_body ? live_node(L, is->else_body, out) : set_dup(lv, out);
            for (int i = is->elif_count - 1; i >= 0; i--) {
                set_or(lv, chain, live_node(L, is->elif_bodies[i], out));
                add_uses(lv, chain, is->elif_conds[i]);
            }
            set_or(lv, chain, live_node(L, is->body, out));
            add_uses(lv, chain, is->condition);
            cur = chain;
            break;
        }
        case IRON_NODE_WHILE:
        case IRON_NODE_FOR: {
            Iron_Node *cond = NULL, *body;
            Iron_ForStmt *fs = n->kind == IRON_NODE_FOR ? (Iron_ForStmt *)n : NULL;
            if (fs) body = fs->body;
            else { cond = ((Iron_WhileStmt *)n)->condition; body = ((Iron_WhileStmt *)n)->body; }
            int count = small_trip_count(n);
            if (count == 0) {
                /* Only the iterable is evaluated. */
            } else if (fs && fs->is_parallel) {
                add_uses(lv, cur, body);
            } else {
                /* `head` is what is live where an iteration starts. */
                uint64_t *head = cur;
                add_uses(lv, head, cond);
                if (L->has_try && expr_has_try(cond)) add_exits(L, head, 0);
                LiveLoop lp = { (int)arrlen(L->exits), set_dup(lv, out), head };
                arrput(L->loops, lp);
                for (int pass = 0; !L->failed; pass++) {
                    if (pass >= FLOW_MAX_PASSES) { L->failed = true; break; }
                    uint64_t *in = live_node(L, body, head);
                    if (fs) {
                        Iron_FlowBinding b1 = { n, fs->var_name }, b2 = { n, fs->var_name2 };
                        clear_bit(in, lv_index(lv, b1));
                        if (fs->var_name2) clear_bit(in, lv_index(lv, b2));
                    }
                    if (count == 1) { cur = in; break; }
                    if (!set_or(lv, head, in)) {
                        if (count > 1) cur = in;
                        break;
                    }
                }
                (void)arrpop(L->loops);
            }
            if (fs) {
                add_uses(lv, cur, fs->iterable);
                add_uses(lv, cur, fs->pool_expr);
            }
            break;
        }
        case IRON_NODE_MATCH: {
            Iron_MatchStmt *m = (Iron_MatchStmt *)n;
            uint64_t *res = m->else_body ? live_node(L, m->else_body, out)
                                         : set_dup(lv, m->is_comptime ? out : NULL);
            for (int i = 0; i < m->case_count; i++) {
                Iron_MatchCase *mc = (Iron_MatchCase *)m->cases[i];
                if (!mc || mc->kind != IRON_NODE_MATCH_CASE) continue;
                uint64_t *arm = live_node(L, mc->body, out);
                kill_pattern(lv, arm, mc->pattern);
                set_or(lv, res, arm);
            }
            if (!m->is_comptime) add_uses(lv, res, m->subject);
            cur = res;
            break;
        }
        case IRON_NODE_DEFER:
            /* Counted where the block is left (live_block). */
            break;
        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *sp = (Iron_SpawnStmt *)n;
            Iron_FlowBinding h = { n, sp->handle_name };
            if (sp->handle_name) clear_bit(cur, lv_index(lv, h));
            add_uses(lv, cur, sp->pool_expr);
            add_uses(lv, cur, sp->body);
            break;
        }
        case IRON_NODE_BLOCK:
            cur = live_block(L, n, out);
            break;
        case IRON_NODE_IN_ARENA: {
            Iron_InArenaBlock *ia = (Iron_InArenaBlock *)n;
            cur = live_node(L, ia->body, out);
            add_uses(lv, cur, ia->arena_expr);
            break;
        }
        default:
            /* `free`, `leak` and expression statements. */
            add_uses(lv, cur, n);
            break;
    }
    if (stmt_has_try(L, n)) add_exits(L, cur, 0);
    return cur;
}

Iron_FlowLiveness *iron_flow_liveness(Iron_Node *root, const char *const *drop_types,
                                      int drop_type_count, Iron_Arena *arena,
                                      const _Atomic bool *cancel_flag) {
    if (!root || !arena) return NULL;
    Iron_FlowLiveness *lv = ARENA_ALLOC(arena, Iron_FlowLiveness);
    if (!lv) return NULL;
    memset(lv, 0, sizeof(*lv));
    lv->arena = arena;

    lv->table = iron_flow_bindings(root, arena);
    if (!lv->table) return NULL;
    lv->words = (lv->table->count + 63) / 64;
    lv->pinned = set_new(lv);
    lv->drops = set_new(lv);

    for (int i = 0; i < lv->table->count; i++) {
        const Iron_Type *t = decl_type(lv->table->items[i].decl);
        if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl) continue;
        for (int k = 0; k < drop_type_count; k++)
            if (drop_types[k] && strcmp(drop_types[k], t->object.decl->name) == 0) {
                set_bit(lv->drops, i);
                break;
            }
    }

    Iron_Node **params; int param_count; Iron_Node *body;
    root_parts(root, &params, &param_count, &body);
    /* Closures inside the body, not the body itself when it is one. */
    Iron_Visitor pin = { lv, pin_visit, NULL };
    if (body) {
        if (body == root) {
            iron_ast_walk(root, &pin);
        } else if (body->kind == IRON_NODE_BLOCK) {
            Iron_Block *b = (Iron_Block *)body;
            for (int i = 0; i < b->stmt_count; i++)
                if (b->stmts[i]) iron_ast_walk(b->stmts[i], &pin);
        } else {
            iron_ast_walk(body, &pin);
        }
    }

    Live L;
    memset(&L, 0, sizeof(L));
    L.lv = lv;
    L.cancel = cancel_flag;
    L.has_try = expr_has_try(body);
    uint64_t *none = set_new(lv);
    if (body && none) (void)live_node(&L, body, none);
    arrfree(L.exits);
    arrfree(L.loops);
    if (L.failed || cancelled(cancel_flag)) {
        iron_flow_liveness_free(lv);
        return NULL;
    }
    return lv;
}

void iron_flow_liveness_free(Iron_FlowLiveness *lv) {
    if (!lv) return;
    hmfree(lv->after);
    lv->after = NULL;
}

bool iron_flow_live_after(const Iron_FlowLiveness *lv, const Iron_Node *stmt,
                          Iron_FlowBinding binding) {
    if (!lv || !stmt) return true;
    int idx = lv_index(lv, binding);
    if (idx < 0 || has_bit(lv->pinned, idx)) return true;
    ptrdiff_t slot = hmgeti(((Iron_FlowLiveness *)lv)->after, stmt);
    if (slot < 0) return true;
    return has_bit(lv->after[slot].value, idx);
}

const char *const *iron_flow_drop_types(const Iron_Program *program, Iron_Arena *arena, int *count) {
    *count = 0;
    if (!program) return NULL;
    int total = program->decl_count + program->prelude_decl_count;
    int n = 0;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (d && d->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)d)->is_drop) n++;
    }
    if (n == 0) return NULL;
    const char **names = (const char **)iron_arena_alloc(arena, sizeof(char *) * (size_t)n,
                                                         _Alignof(const char *));
    if (!names) return NULL;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (d && d->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)d)->is_drop &&
            ((const Iron_MethodDecl *)d)->type_name)
            names[(*count)++] = ((const Iron_MethodDecl *)d)->type_name;
    }
    return names;
}
