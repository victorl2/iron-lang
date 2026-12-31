/* A `match` that gives a value (manual 4.7.1) is written into the statement
 * `match` it stands for before any analysis runs, so name resolution, the
 * type checker, the borrow checker and code generation see only forms they
 * already know:
 *
 *     val n = match r {            var n          (no initializer; a val
 *         Ok(v) -> v                               once the match has run)
 *         Err(e) -> 0              match r {
 *     }                                Ok(v) -> n = v
 *                                      Err(e) -> n = 0
 *                                  }
 *
 *     return match s { A -> 1 ... }    match s { A -> return 1 ... }
 *     xs[i] = match s { A -> 1 ... }   match s { A -> xs[i] = 1 ... }
 *     f(a, match s { A -> 1 ... })     var __match_1
 *                                      match s { A -> __match_1 = 1 ... }
 *                                      f(a, __match_1)
 *
 * An arm's value is therefore what an assignment of that value is: a copy,
 * subject to every rule on copies (E0328, section 6.9.7), and an arm that
 * leaves with `return`, `break` or `continue` leaves as it does in a
 * statement match, with every local dropped by the code that already drops
 * them.
 *
 * The last form moves the match in front of its statement. Program order
 * (manual 7.5.1) is kept by refusing what the move would reorder: whatever
 * the statement evaluates before the match must be a literal, a binding
 * that cannot change while the match runs, or another value match (E0399);
 * a match in the right operand of `and` / `or`, in a `while` or `elif`
 * condition, or outside a function body is refused (E0398). */

#include "analyzer/match_value.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"
#include <stdio.h>
#include <string.h>

typedef enum { B_VAL, B_VAR, B_VAR_PARAM } BindKind;
typedef struct { const char *name; BindKind kind; } Binding;

typedef enum { G_NONE = 0, G_CONST, G_VAL, G_VAR } GlobalKind;

typedef struct {
    Iron_Arena    *arena;
    Iron_DiagList *diags;
    /* Top-level names of the program. */
    struct { char *key; int value; } *globals;
    /* Lexical bindings of the function being lowered, innermost last. */
    Binding *scope;
    /* Names read inside a lambda, a spawn body or a parallel loop of the
     * function, or whose address is taken: such a binding can change
     * without being named. */
    struct { char *key; int value; } *captured;
    /* Value matches moved in front of the statement being lowered. */
    Iron_MatchStmt **hoisted;
    /* Match expressions already reported, or lowered. */
    struct { Iron_Node *key; int value; } *done;
    int counter;
    /* Where statements moved in front of the statement being lowered go. */
    Iron_Node ***out;
    int *out_n;
    int reported;   /* errors of this pass, repeated ones included */
} Ctx;

/* What receives the value of an arm. */
typedef enum { T_BINDING, T_PLACE, T_RETURN } TargetKind;
typedef struct {
    TargetKind  kind;
    const char *name;     /* T_BINDING */
    Iron_Node  *place;    /* T_PLACE: cloned into each arm */
    bool        arm_flag; /* the assignments are arm values of a result binding */
    int         stores;   /* arms that give a value */
    bool        leaves_loop; /* an arm leaves with `break` or `continue` */
    Iron_VarDecl *decl;   /* T_BINDING: the binding, when this pass made it */
} Target;

static void lower_block(Ctx *c, Iron_Node *block);
static void lower_stmt(Ctx *c, Iron_Node *stmt, Iron_Node ***out, int *n);
static bool lower_expr(Ctx *c, Iron_Node **slot);
static void lower_match_stmt(Ctx *c, Iron_MatchStmt *m, Iron_Node ***out, int *n);
static void lower_match(Ctx *c, Iron_MatchStmt *m, Iron_Node ***out, int *n, bool hoisted);

/* Reports once: an instance of a generic repeats what its template was
 * told, at the same place. */
static void error(Ctx *c, int code, Iron_Span span, const char *msg, const char *help) {
    c->reported++;
    for (int i = 0; i < c->diags->count; i++) {
        const Iron_Diagnostic *d = &c->diags->items[i];
        if (d->code == code && d->span.line == span.line && d->span.col == span.col &&
            d->span.filename && span.filename && strcmp(d->span.filename, span.filename) == 0 &&
            d->message && strcmp(d->message, msg) == 0)
            return;
    }
    iron_diag_emit(c->diags, c->arena, IRON_DIAG_ERROR, code, span, msg, help);
}

static bool is_expr_kind(Iron_NodeKind k) {
    return (k >= IRON_NODE_INT_LIT && k <= IRON_NODE_MATCH_EXPR) || k == IRON_NODE_ENUM_CONSTRUCT;
}

/* ── Scans ───────────────────────────────────────────────────────────────── */

typedef struct { Ctx *c; bool found; const char *name; } Scan;

/* A value match below `n` that belongs to the statement holding `n` (not to
 * a lambda's body). */
static bool scan_match_visit(Iron_Visitor *v, Iron_Node *n) {
    Scan *s = v->ctx;
    if (s->found || n->kind == IRON_NODE_LAMBDA) return false;
    if (n->kind == IRON_NODE_MATCH_EXPR) { s->found = true; return false; }
    return true;
}
static bool contains_match(Iron_Node *n) {
    if (!n) return false;
    Scan s = {0};
    Iron_Visitor v = { &s, scan_match_visit, NULL };
    iron_ast_walk(n, &v);
    return s.found;
}

static bool scan_any_visit(Iron_Visitor *v, Iron_Node *n) {
    Scan *s = v->ctx;
    if (s->found) return false;
    if (n->kind == IRON_NODE_MATCH_EXPR) { s->found = true; return false; }
    return true;
}
/* A value match anywhere below `n`, lambdas included. */
static bool contains_any_match_expr(Iron_Node *n) {
    if (!n) return false;
    Scan s = {0};
    Iron_Visitor v = { &s, scan_any_visit, NULL };
    iron_ast_walk(n, &v);
    return s.found;
}

/* Anything in a match that can change a binding the match does not name: a
 * call, or a store other than the arm value itself. */
static bool scan_effect_visit(Iron_Visitor *v, Iron_Node *n) {
    Scan *s = v->ctx;
    if (s->found) return false;
    switch ((int)n->kind) {
        case IRON_NODE_ASSIGN:
            if (((Iron_AssignStmt *)n)->match_arm_value) return true;
            s->found = true; return false;
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_AWAIT:
        case IRON_NODE_SPAWN: case IRON_NODE_FREE: case IRON_NODE_LEAK:
        case IRON_NODE_DEFER: case IRON_NODE_COMPTIME: case IRON_NODE_CONSTRUCT:
        case IRON_NODE_INTERP_STRING:
            /* A construction runs an `init`, and an interpolation a
             * `to_string`: both are calls. */
            s->found = true; return false;
        default: return true;
    }
}
static bool match_has_effects(Iron_MatchStmt *m) {
    Scan s = {0};
    Iron_Visitor v = { &s, scan_effect_visit, NULL };
    iron_ast_walk((Iron_Node *)m, &v);
    return s.found;
}

/* The name at the root of a path of fields and elements. */
static const char *path_root(Iron_Node *e) {
    for (;;) {
        if (!e) return NULL;
        if (e->kind == IRON_NODE_FIELD_ACCESS) e = ((Iron_FieldAccess *)e)->object;
        else if (e->kind == IRON_NODE_INDEX) e = ((Iron_IndexExpr *)e)->object;
        else break;
    }
    return e->kind == IRON_NODE_IDENT ? ((Iron_Ident *)e)->name : NULL;
}
static bool rooted_at(Iron_Node *e, const char *name) {
    const char *r = path_root(e);
    return r && strcmp(r, name) == 0;
}
static bool any_rooted_at(Iron_Node **args, int count, const char *name) {
    for (int i = 0; i < count; i++)
        if (rooted_at(args[i], name)) return true;
    return false;
}

/* The match may change the local binding `name` (one no closure holds and
 * whose address is not taken): it stores into it, calls a method on it, or
 * hands it to a call, which may take it as a `var` parameter. */
static bool scan_write_visit(Iron_Visitor *v, Iron_Node *n) {
    Scan *s = v->ctx;
    if (s->found) return false;
    switch ((int)n->kind) {
        case IRON_NODE_ASSIGN:
            s->found = rooted_at(((Iron_AssignStmt *)n)->target, s->name); break;
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
            s->found = rooted_at(mc->object, s->name) ||
                       any_rooted_at(mc->args, mc->arg_count, s->name);
            break;
        }
        case IRON_NODE_CALL: {
            Iron_CallExpr *ce = (Iron_CallExpr *)n;
            s->found = any_rooted_at(ce->args, ce->arg_count, s->name);
            break;
        }
        case IRON_NODE_CONSTRUCT: {
            Iron_ConstructExpr *ce = (Iron_ConstructExpr *)n;
            s->found = any_rooted_at(ce->args, ce->arg_count, s->name);
            break;
        }
        case IRON_NODE_FREE: s->found = rooted_at(((Iron_FreeStmt *)n)->expr, s->name); break;
        case IRON_NODE_LEAK: s->found = rooted_at(((Iron_LeakStmt *)n)->expr, s->name); break;
        default: break;
    }
    return !s->found;
}
static bool match_may_write(Iron_MatchStmt *m, const char *name) {
    Scan s = { .name = name };
    Iron_Visitor v = { &s, scan_write_visit, NULL };
    iron_ast_walk((Iron_Node *)m, &v);
    return s.found;
}

/* `name` is written anywhere in the match: read, or bound by a pattern, a
 * declaration, a loop or a parameter. */
static bool same(const char *a, const char *b) { return a && b && strcmp(a, b) == 0; }
static bool scan_occurs_visit(Iron_Visitor *v, Iron_Node *n) {
    Scan *s = v->ctx;
    if (s->found) return false;
    switch ((int)n->kind) {
        case IRON_NODE_IDENT: s->found = same(((Iron_Ident *)n)->name, s->name); break;
        case IRON_NODE_PARAM: s->found = same(((Iron_Param *)n)->name, s->name); break;
        case IRON_NODE_VAR_DECL: s->found = same(((Iron_VarDecl *)n)->name, s->name); break;
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)n;
            s->found = same(vd->name, s->name);
            for (int i = 0; i < vd->binding_count && !s->found; i++)
                s->found = same(vd->binding_names[i], s->name);
            break;
        }
        case IRON_NODE_FOR:
            s->found = same(((Iron_ForStmt *)n)->var_name, s->name) ||
                       same(((Iron_ForStmt *)n)->var_name2, s->name);
            break;
        case IRON_NODE_SPAWN: s->found = same(((Iron_SpawnStmt *)n)->handle_name, s->name); break;
        case IRON_NODE_PATTERN: {
            Iron_Pattern *p = (Iron_Pattern *)n;
            for (int i = 0; i < p->binding_count && !s->found; i++)
                s->found = p->binding_names && same(p->binding_names[i], s->name);
            break;
        }
        default: break;
    }
    return !s->found;
}
static bool name_occurs(Iron_MatchStmt *m, const char *name) {
    Scan s = { .name = name };
    Iron_Visitor v = { &s, scan_occurs_visit, NULL };
    iron_ast_walk((Iron_Node *)m, &v);
    return s.found;
}

/* Every name read in a lambda, a spawn body or a parallel loop, or under
 * `&`. */
typedef struct { Ctx *c; int depth; } CapScan;
static bool is_capturing(Iron_Node *n) {
    return n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN ||
           (n->kind == IRON_NODE_FOR && ((Iron_ForStmt *)n)->is_parallel) ||
           (n->kind == IRON_NODE_UNARY && ((Iron_UnaryExpr *)n)->op == (Iron_OpKind)IRON_TOK_AMP);
}
static bool cap_visit(Iron_Visitor *v, Iron_Node *n) {
    CapScan *s = v->ctx;
    if (is_capturing(n)) s->depth++;
    if (s->depth > 0 && n->kind == IRON_NODE_IDENT && ((Iron_Ident *)n)->name)
        shput(s->c->captured, (char *)((Iron_Ident *)n)->name, 1);
    return true;
}
static void cap_post(Iron_Visitor *v, Iron_Node *n) {
    CapScan *s = v->ctx;
    if (is_capturing(n)) s->depth--;
}

/* ── Scope ───────────────────────────────────────────────────────────────── */

static void declare(Ctx *c, const char *name, BindKind kind) {
    if (!name) return;
    Binding b = { name, kind };
    arrput(c->scope, b);
}
static const Binding *lookup(Ctx *c, const char *name) {
    for (int i = (int)arrlen(c->scope) - 1; i >= 0; i--)
        if (strcmp(c->scope[i].name, name) == 0) return &c->scope[i];
    return NULL;
}
static void declare_pattern(Ctx *c, Iron_Node *pat) {
    if (!pat || pat->kind != IRON_NODE_PATTERN) return;
    Iron_Pattern *p = (Iron_Pattern *)pat;
    for (int i = 0; i < p->binding_count; i++) {
        if (p->binding_names && p->binding_names[i]) declare(c, p->binding_names[i], B_VAL);
        if (p->nested_patterns && p->nested_patterns[i]) declare_pattern(c, p->nested_patterns[i]);
    }
}
static void declare_params(Ctx *c, Iron_Node **params, int count) {
    for (int i = 0; i < count; i++) {
        if (!params[i] || params[i]->kind != IRON_NODE_PARAM) continue;
        Iron_Param *p = (Iron_Param *)params[i];
        declare(c, p->name, (p->is_var || p->is_mut_receiver) ? B_VAR_PARAM : B_VAL);
    }
}

/* The `match` keyword of a value match: where a hidden binding is declared
 * and read, for messages and editors. */
static Iron_Span keyword_span(Iron_Span s) {
    s.end_line = s.line;
    s.end_col = s.col + 4;
    return s;
}
/* `val name` of `val name = match ...`: the binding, without its match. */
static Iron_Span binding_span(Iron_Span s, const char *name) {
    s.end_line = s.line;
    s.end_col = s.col + 3 + (uint32_t)strlen(name);
    return s;
}

/* ── Node construction ───────────────────────────────────────────────────── */

static Iron_Node *make_ident(Ctx *c, const char *name, Iron_Span span) {
    Iron_Ident *id = ARENA_ALLOC(c->arena, Iron_Ident);
    if (!id) return NULL;
    memset(id, 0, sizeof *id);
    id->kind = IRON_NODE_IDENT;
    id->span = span;
    id->name = name;
    return (Iron_Node *)id;
}

static Iron_Node *make_result_binding(Ctx *c, const char *name, Iron_Node *type_ann,
                                      bool is_val, Iron_Span span) {
    Iron_VarDecl *vd = ARENA_ALLOC(c->arena, Iron_VarDecl);
    if (!vd) return NULL;
    memset(vd, 0, sizeof *vd);
    vd->kind         = IRON_NODE_VAR_DECL;
    vd->span         = span;
    vd->name         = name;
    vd->type_ann     = type_ann;
    vd->match_result = true;
    vd->match_val    = is_val;
    return (Iron_Node *)vd;
}

static Iron_Node *make_arm_store(Ctx *c, const Target *t, Iron_Node *value) {
    if (t->kind == T_RETURN) {
        Iron_ReturnStmt *r = ARENA_ALLOC(c->arena, Iron_ReturnStmt);
        if (!r) return value;
        memset(r, 0, sizeof *r);
        r->kind  = IRON_NODE_RETURN;
        r->span  = value->span;
        r->value = value;
        r->match_arm_value = true;
        return (Iron_Node *)r;
    }
    Iron_AssignStmt *as = ARENA_ALLOC(c->arena, Iron_AssignStmt);
    if (!as) return value;
    memset(as, 0, sizeof *as);
    as->kind   = IRON_NODE_ASSIGN;
    as->span   = value->span;
    as->target = t->kind == T_BINDING ? make_ident(c, t->name, value->span)
                                      : iron_ast_clone(c->arena, t->place, false);
    as->value  = value;
    as->op     = (Iron_OpKind)IRON_TOK_ASSIGN;
    as->match_arm_value = t->arm_flag;
    return (Iron_Node *)as;
}

/* ── Arms ────────────────────────────────────────────────────────────────── */

static void rewrite_arms(Ctx *c, Iron_MatchStmt *m, Target *t);

/* The last statement of an arm of a value match is its value, a nested
 * match whose arms give it, or `return` / `break` / `continue`. */
static void rewrite_arm(Ctx *c, Iron_Node *body, Iron_Span arm_span, Target *t) {
    if (!body || body->kind != IRON_NODE_BLOCK) return;
    Iron_Block *b = (Iron_Block *)body;
    if (b->stmt_count == 0) {
        error(c, IRON_ERR_MATCH_ARM_NO_VALUE, arm_span,
              "this arm of a match that gives a value is empty",
              "end the arm in a value, or leave with `return`, `break` or `continue`");
        return;
    }
    Iron_Node **last = &b->stmts[b->stmt_count - 1];
    switch ((int)(*last)->kind) {
        case IRON_NODE_BREAK: case IRON_NODE_CONTINUE:
            t->leaves_loop = true;
            return;
        case IRON_NODE_RETURN:
        case IRON_NODE_ERROR:
            return;
        case IRON_NODE_MATCH:
            if (!((Iron_MatchStmt *)*last)->is_comptime) {
                rewrite_arms(c, (Iron_MatchStmt *)*last, t);
                return;
            }
            break;
        default:
            if (is_expr_kind((*last)->kind)) {
                *last = make_arm_store(c, t, *last);
                t->stores++;
                return;
            }
            break;
    }
    error(c, IRON_ERR_MATCH_ARM_NO_VALUE, (*last)->span,
          "this arm of a match that gives a value ends in a statement",
          "end the arm in the value it gives (an expression on its own line), "
          "or leave with `return`, `break` or `continue`");
}

static void rewrite_arms(Ctx *c, Iron_MatchStmt *m, Target *t) {
    for (int i = 0; i < m->case_count; i++) {
        Iron_MatchCase *mc = (Iron_MatchCase *)m->cases[i];
        if (mc && mc->kind == IRON_NODE_MATCH_CASE) rewrite_arm(c, mc->body, mc->span, t);
    }
    if (m->else_body) rewrite_arm(c, m->else_body, m->else_body->span, t);
}

/* Rewrites the arms of a value match; a match none of whose arms gives a
 * value has none. */
static void give_arms(Ctx *c, Iron_MatchStmt *m, Target *t, int errs_before) {
    rewrite_arms(c, m, t);
    if (t->decl && c->reported != errs_before) t->decl->match_arm_error = true;
    if (t->decl) t->decl->match_arm_leaves_loop = t->leaves_loop;
    if (t->stores == 0 && t->kind != T_RETURN && c->reported == errs_before)
        error(c, IRON_ERR_MATCH_ARM_NO_VALUE, m->span,
              "no arm of this match gives a value",
              "every arm leaves with `return`, `break` or `continue`: write the match as a "
              "statement");
}

/* ── Program order ───────────────────────────────────────────────────────── */

static GlobalKind global_kind(Ctx *c, const char *name) {
    ptrdiff_t i = shgeti(c->globals, name);
    return i < 0 ? G_NONE : (GlobalKind)c->globals[i].value;
}

static bool is_result_name(const char *name) {
    return name && strncmp(name, "__match_", 8) == 0;
}

/* `e`, evaluated by the statement before the matches hoisted[from..], reads
 * the same value after them. */
static bool operand_is_stable(Ctx *c, Iron_Node *e, int from) {
    if (!e) return true;
    int n = (int)arrlen(c->hoisted);
    bool effects = false;
    for (int i = from; i < n && !effects; i++) effects = match_has_effects(c->hoisted[i]);
    switch ((int)e->kind) {
        case IRON_NODE_INT_LIT: case IRON_NODE_FLOAT_LIT: case IRON_NODE_STRING_LIT:
        case IRON_NODE_BOOL_LIT: case IRON_NODE_NULL_LIT: case IRON_NODE_ERROR:
            return true;
        case IRON_NODE_UNARY: {
            Iron_UnaryExpr *u = (Iron_UnaryExpr *)e;
            return u->op == (Iron_OpKind)IRON_TOK_MINUS && u->operand &&
                   (u->operand->kind == IRON_NODE_INT_LIT || u->operand->kind == IRON_NODE_FLOAT_LIT);
        }
        case IRON_NODE_IDENT: {
            const char *name = ((Iron_Ident *)e)->name;
            if (!name) return true;
            if (is_result_name(name)) return true;
            const Binding *b = lookup(c, name);
            if (b) {
                if (b->kind == B_VAL) return true;
                if (b->kind == B_VAR_PARAM) return !effects;
                if (shgeti(c->captured, name) >= 0) return !effects;
                for (int i = from; i < n; i++)
                    if (match_may_write(c->hoisted[i], name)) return false;
                return true;
            }
            GlobalKind g = global_kind(c, name);
            if (g == G_CONST || g == G_VAL) return true;
            return !effects;
        }
        case IRON_NODE_FIELD_ACCESS: {
            /* `Side.Buy`: a constant of a type. Any other field can be
             * reached through a handle or a pointer the match does not
             * name, so it stays put only when the match changes nothing. */
            Iron_Node *root = e;
            while (root && root->kind == IRON_NODE_FIELD_ACCESS)
                root = ((Iron_FieldAccess *)root)->object;
            if (!root || root->kind != IRON_NODE_IDENT || !((Iron_Ident *)root)->name) return false;
            const char *name = ((Iron_Ident *)root)->name;
            if (!lookup(c, name) && global_kind(c, name) == G_CONST) return true;
            return !effects;
        }
        default:
            return false;
    }
}

/* A receiver or an indexed list is a place, read when the call or the
 * element read runs: a path of names and fields stays put whatever the
 * match does, provided the type checker finds a value that is used where
 * it lives (Iron_MethodCallExpr.receiver_before_match). */
static bool is_place_path(Iron_Node *e) {
    while (e && e->kind == IRON_NODE_FIELD_ACCESS) e = ((Iron_FieldAccess *)e)->object;
    return e && e->kind == IRON_NODE_IDENT;
}

static void order_error(Ctx *c, Iron_Node *e) {
    error(c, IRON_ERR_MATCH_VALUE_ORDER, e->span,
          "this is evaluated before the match in the same statement, and the match may change it",
          "bind it to a `val` before this statement, or bind the value of the match first: "
          "`val m = match ...`");
}

/* Until type checking, the parser writes both Cell[Int] and fs[i] as
 * an index. Only a function or type name can take written type arguments.
 * A local with the same name, or a global holding a list, is a real read. */
static bool is_type_application(Ctx *c, Iron_Node *e) {
    if (!e || e->kind != IRON_NODE_INDEX) return false;
    Iron_Node *base = ((Iron_IndexExpr *)e)->object;
    if (!base || base->kind != IRON_NODE_IDENT) return false;
    const char *name = ((Iron_Ident *)base)->name;
    return name && !lookup(c, name) && global_kind(c, name) == G_CONST;
}

/* Children of one expression in program order. `kids[i]` evaluated before a
 * match in `kids[j]`, j > i, must read the same value after it. */
typedef struct { Iron_Node **slot; bool place; } Kid;

static bool lower_kids(Ctx *c, Iron_Node *parent, Kid *kids, int count) {
    bool any = false;
    int ends[64];
    if (count > 64) count = 64;
    for (int i = 0; i < count; i++) {
        if (kids[i].slot && *kids[i].slot && lower_expr(c, kids[i].slot)) any = true;
        ends[i] = (int)arrlen(c->hoisted);
    }
    if (!any) return false;
    for (int i = 0; i < count; i++) {
        if (!kids[i].slot || !*kids[i].slot) continue;
        if (ends[i] == (int)arrlen(c->hoisted)) break;      /* no match after it */
        Iron_Node *e = *kids[i].slot;
        if (operand_is_stable(c, e, ends[i])) continue;
        if (kids[i].place && is_place_path(e) && parent->kind == IRON_NODE_METHOD_CALL) {
            ((Iron_MethodCallExpr *)parent)->receiver_before_match = true;
            continue;
        }
        order_error(c, e);
    }
    return true;
}

static void lower_lambda(Ctx *c, Iron_LambdaExpr *l) {
    int mark = (int)arrlen(c->scope);
    Iron_MatchStmt **saved = c->hoisted;
    c->hoisted = NULL;
    declare_params(c, l->params, l->param_count);
    if (l->body && l->body->kind == IRON_NODE_BLOCK) lower_block(c, l->body);
    arrfree(c->hoisted);
    c->hoisted = saved;
    arrsetlen(c->scope, mark);
}

static void push_stmt(Ctx *c, Iron_Node ***out, int *n, Iron_Node *s) {
    if (!s) return;
    IRON_ARENA_ARR_PUSH(c->arena, *out, *n, s);
    (*n)++;
}

static bool mark_done_visit(Iron_Visitor *v, Iron_Node *n) {
    Ctx *c = v->ctx;
    if (n->kind == IRON_NODE_MATCH_EXPR) {
        hmput(c->done, n, 1);
        ((Iron_MatchExpr *)n)->reported = true;
    }
    return true;
}
static void mark_done(Ctx *c, Iron_Node *n) {
    if (!n) return;
    Iron_Visitor v = { c, mark_done_visit, NULL };
    iron_ast_walk(n, &v);
}

/* Moves the value match in `*slot` in front of the statement being lowered:
 * a hidden binding receives its value and is read in its place. */
static bool hoist_match(Ctx *c, Iron_Node **slot, Iron_Node *type_ann) {
    Iron_Node *e = *slot;
    Iron_MatchExpr *me = (Iron_MatchExpr *)e;
    Iron_MatchStmt *m = (Iron_MatchStmt *)me->match;
    hmput(c->done, e, 1);
    if (!m || m->kind != IRON_NODE_MATCH) return false;
    char buf[32];
    snprintf(buf, sizeof buf, "__match_%d", ++c->counter);
    const char *name = iron_arena_strdup(c->arena, buf, strlen(buf));
    if (!name) return false;
    Iron_Node *rb = make_result_binding(c, name, type_ann, true, keyword_span(e->span));
    push_stmt(c, c->out, c->out_n, rb);
    Target t = { T_BINDING, name, NULL, true, 0, false, (Iron_VarDecl *)rb };
    give_arms(c, m, &t, c->reported);
    lower_match(c, m, c->out, c->out_n, true);
    arrput(c->hoisted, m);
    *slot = make_ident(c, name, keyword_span(e->span));
    return true;
}

/* Lowers the value matches of the expression in `*slot`, in program order.
 * True when it held one. */
static bool lower_expr(Ctx *c, Iron_Node **slot) {
    Iron_Node *e = *slot;
    if (!e) return false;
    switch ((int)e->kind) {
        case IRON_NODE_MATCH_EXPR:
            return hoist_match(c, slot, NULL);
        case IRON_NODE_LAMBDA:
            lower_lambda(c, (Iron_LambdaExpr *)e);
            return false;
        case IRON_NODE_BINARY: {
            Iron_BinaryExpr *b = (Iron_BinaryExpr *)e;
            if ((b->op == (Iron_OpKind)IRON_TOK_AND || b->op == (Iron_OpKind)IRON_TOK_OR) &&
                contains_match(b->right)) {
                error(c, IRON_ERR_MATCH_VALUE_PLACE, b->right->span,
                      "a match cannot give a value in the right operand of `and` or `or`",
                      "the right operand runs only when the left one does not decide: "
                      "use an `if`, or bind the value of the match first");
                Kid kl[1] = { { &b->left, false } };
                bool r = lower_kids(c, e, kl, 1);
                mark_done(c, b->right);
                return r;
            }
            Kid k[2] = { { &b->left, false }, { &b->right, false } };
            return lower_kids(c, e, k, 2);
        }
        case IRON_NODE_UNARY: {
            Kid k[1] = { { &((Iron_UnaryExpr *)e)->operand, false } };
            return lower_kids(c, e, k, 1);
        }
        case IRON_NODE_CALL: {
            Iron_CallExpr *ce = (Iron_CallExpr *)e;
            Kid *k = NULL;
            /* The name of a function is not evaluated; a binding that holds
             * a function is. */
            if (ce->callee && !is_type_application(c, ce->callee) &&
                !(ce->callee->kind == IRON_NODE_IDENT &&
                  ((Iron_Ident *)ce->callee)->name &&
                  !lookup(c, ((Iron_Ident *)ce->callee)->name))) {
                Kid kc = { &ce->callee, false };
                arrput(k, kc);
            }
            for (int i = 0; i < ce->arg_count; i++) { Kid ka = { &ce->args[i], false }; arrput(k, ka); }
            bool r = lower_kids(c, e, k, (int)arrlen(k));
            arrfree(k);
            return r;
        }
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)e;
            Kid *k = NULL;
            if (!is_type_application(c, mc->object)) {
                Kid kr = { &mc->object, true };
                arrput(k, kr);
            }
            for (int i = 0; i < mc->arg_count; i++) { Kid ka = { &mc->args[i], false }; arrput(k, ka); }
            bool r = lower_kids(c, e, k, (int)arrlen(k));
            arrfree(k);
            return r;
        }
        case IRON_NODE_FIELD_ACCESS: {
            Kid k[1] = { { &((Iron_FieldAccess *)e)->object, false } };
            return lower_kids(c, e, k, 1);
        }
        case IRON_NODE_INDEX: {
            Iron_IndexExpr *ix = (Iron_IndexExpr *)e;
            Kid k[2] = { { &ix->object, true }, { &ix->index, false } };
            return lower_kids(c, e, k, 2);
        }
        case IRON_NODE_SLICE: {
            Iron_SliceExpr *sl = (Iron_SliceExpr *)e;
            Kid k[3] = { { &sl->object, true }, { &sl->start, false }, { &sl->end, false } };
            return lower_kids(c, e, k, 3);
        }
        case IRON_NODE_CONSTRUCT: {
            Iron_ConstructExpr *ce = (Iron_ConstructExpr *)e;
            Kid *k = NULL;
            for (int i = 0; i < ce->arg_count; i++) { Kid ka = { &ce->args[i], false }; arrput(k, ka); }
            bool r = lower_kids(c, e, k, (int)arrlen(k));
            arrfree(k);
            return r;
        }
        case IRON_NODE_ENUM_CONSTRUCT: {
            Iron_EnumConstruct *ec = (Iron_EnumConstruct *)e;
            Kid *k = NULL;
            for (int i = 0; i < ec->arg_count; i++) { Kid ka = { &ec->args[i], false }; arrput(k, ka); }
            bool r = lower_kids(c, e, k, (int)arrlen(k));
            arrfree(k);
            return r;
        }
        case IRON_NODE_ARRAY_LIT: {
            Iron_ArrayLit *al = (Iron_ArrayLit *)e;
            Kid *k = NULL;
            for (int i = 0; i < al->element_count; i++) { Kid ka = { &al->elements[i], false }; arrput(k, ka); }
            bool r = lower_kids(c, e, k, (int)arrlen(k));
            arrfree(k);
            return r;
        }
        case IRON_NODE_INTERP_STRING: {
            Iron_InterpString *is = (Iron_InterpString *)e;
            Kid *k = NULL;
            for (int i = 0; i < is->part_count; i++) { Kid ka = { &is->parts[i], false }; arrput(k, ka); }
            bool r = lower_kids(c, e, k, (int)arrlen(k));
            arrfree(k);
            return r;
        }
        case IRON_NODE_HEAP: {
            Iron_HeapExpr *h = (Iron_HeapExpr *)e;
            Kid k[2] = { { &h->arena_expr, false }, { &h->inner, false } };
            return lower_kids(c, e, k, 2);
        }
        case IRON_NODE_RC: {
            Kid k[1] = { { &((Iron_RcExpr *)e)->inner, false } };
            return lower_kids(c, e, k, 1);
        }
        case IRON_NODE_IS: {
            Kid k[1] = { { &((Iron_IsExpr *)e)->expr, false } };
            return lower_kids(c, e, k, 1);
        }
        case IRON_NODE_AWAIT: {
            Kid k[1] = { { &((Iron_AwaitExpr *)e)->handle, false } };
            return lower_kids(c, e, k, 1);
        }
        default:
            /* Literals and names hold no match; a form not listed here that
             * does is reported by the final sweep (E0398). */
            return false;
    }
}

/* The expressions a statement evaluates itself, `slots` in program order. */
static void lower_stmt_exprs(Ctx *c, Iron_Node *stmt, Kid *kids, int count,
                             Iron_Node ***out, int *n) {
    Iron_Node ***saved_out = c->out;
    int *saved_n = c->out_n;
    Iron_MatchStmt **saved = c->hoisted;
    c->hoisted = NULL;
    c->out = out; c->out_n = n;
    (void)lower_kids(c, stmt, kids, count);
    arrfree(c->hoisted);
    c->hoisted = saved;
    c->out = saved_out; c->out_n = saved_n;
}

static void refuse_matches(Ctx *c, Iron_Node *e, const char *msg, const char *help) {
    if (!e || !contains_match(e)) return;
    error(c, IRON_ERR_MATCH_VALUE_PLACE, e->span, msg, help);
    mark_done(c, e);
}

/* `hoisted`: the match is itself being moved in front of a statement, so a
 * value match in its subject joins the matches of that statement and is
 * checked against what the statement evaluated before it. */
static void lower_match(Ctx *c, Iron_MatchStmt *m, Iron_Node ***out, int *n, bool hoisted) {
    if (!m->is_comptime) {
        Kid k[1] = { { &m->subject, false } };
        if (hoisted) (void)lower_kids(c, (Iron_Node *)m, k, 1);
        else lower_stmt_exprs(c, (Iron_Node *)m, k, 1, out, n);
    }
    for (int i = 0; i < m->case_count; i++) {
        Iron_MatchCase *mc = (Iron_MatchCase *)m->cases[i];
        if (!mc || mc->kind != IRON_NODE_MATCH_CASE) continue;
        int mark = (int)arrlen(c->scope);
        if (!m->is_comptime) declare_pattern(c, mc->pattern);
        lower_block(c, mc->body);
        arrsetlen(c->scope, mark);
    }
    lower_block(c, m->else_body);
    push_stmt(c, out, n, (Iron_Node *)m);
}

static void lower_match_stmt(Ctx *c, Iron_MatchStmt *m, Iron_Node ***out, int *n) {
    lower_match(c, m, out, n, false);
}

/* `val x: T = match ...` whose match uses the name `x`: the hidden binding
 * takes the annotation, so the arms are checked against it. */
static void lower_decl_through_hidden(Ctx *c, Iron_Node *decl, Iron_Node **init,
                                      Iron_Node *type_ann, Iron_Node ***out, int *n) {
    Iron_Node ***saved_out = c->out;
    int *saved_n = c->out_n;
    Iron_MatchStmt **saved = c->hoisted;
    c->hoisted = NULL;
    c->out = out; c->out_n = n;
    (void)hoist_match(c, init, type_ann ? iron_ast_clone(c->arena, type_ann, false) : NULL);
    arrfree(c->hoisted);
    c->hoisted = saved;
    c->out = saved_out; c->out_n = saved_n;
    push_stmt(c, out, n, decl);
}

static void lower_stmt(Ctx *c, Iron_Node *s, Iron_Node ***out, int *n) {
    if (!s) return;
    switch ((int)s->kind) {
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)s;
            if (vd->init && vd->init->kind == IRON_NODE_MATCH_EXPR && vd->binding_count == 0 &&
                vd->name && !vd->is_global && ((Iron_MatchExpr *)vd->init)->match &&
                ((Iron_MatchExpr *)vd->init)->match->kind == IRON_NODE_MATCH &&
                name_occurs((Iron_MatchStmt *)((Iron_MatchExpr *)vd->init)->match, vd->name)) {
                /* `val v = match r { Ok(v) -> v ... }`, `val n = match n
                 * {...}`: inside the match the name is not this binding, so
                 * a hidden one receives the value and initializes it. */
                lower_decl_through_hidden(c, s, &vd->init, vd->type_ann, out, n);
                declare(c, vd->name, B_VAL);
                return;
            }
            if (vd->init && vd->init->kind == IRON_NODE_MATCH_EXPR && vd->binding_count == 0 &&
                vd->name && !vd->is_global && ((Iron_MatchExpr *)vd->init)->match &&
                ((Iron_MatchExpr *)vd->init)->match->kind == IRON_NODE_MATCH) {
                Iron_MatchStmt *m = (Iron_MatchStmt *)((Iron_MatchExpr *)vd->init)->match;
                hmput(c->done, vd->init, 1);
                Iron_VarDecl *rb = (Iron_VarDecl *)make_result_binding(
                    c, vd->name, vd->type_ann, true, binding_span(vd->span, vd->name));
                if (rb) rb->align = vd->align;
                push_stmt(c, out, n, (Iron_Node *)rb);
                Target t = { T_BINDING, vd->name, NULL, true, 0, false, rb };
                give_arms(c, m, &t, c->reported);
                lower_match_stmt(c, m, out, n);
                declare(c, vd->name, B_VAL);
                return;
            }
            if (vd->init && vd->init->kind == IRON_NODE_SPAWN) {
                /* `val h = spawn(...) { body }` */
                Iron_SpawnStmt *sp = (Iron_SpawnStmt *)vd->init;
                Kid k[1] = { { &sp->pool_expr, false } };
                lower_stmt_exprs(c, s, k, 1, out, n);
                lower_block(c, sp->body);
            } else {
                Kid k[1] = { { &vd->init, false } };
                lower_stmt_exprs(c, s, k, 1, out, n);
            }
            push_stmt(c, out, n, s);
            if (vd->binding_count > 0) {
                for (int i = 0; i < vd->binding_count; i++)
                    if (vd->binding_names[i]) declare(c, vd->binding_names[i], B_VAL);
            } else {
                declare(c, vd->name, B_VAL);
            }
            return;
        }
        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *vd = (Iron_VarDecl *)s;
            if (vd->init && vd->init->kind == IRON_NODE_MATCH_EXPR && vd->name && !vd->is_global &&
                ((Iron_MatchExpr *)vd->init)->match &&
                ((Iron_MatchExpr *)vd->init)->match->kind == IRON_NODE_MATCH &&
                name_occurs((Iron_MatchStmt *)((Iron_MatchExpr *)vd->init)->match, vd->name)) {
                lower_decl_through_hidden(c, s, &vd->init, vd->type_ann, out, n);
                declare(c, vd->name, B_VAR);
                return;
            }
            if (vd->init && vd->init->kind == IRON_NODE_MATCH_EXPR && vd->name && !vd->is_global &&
                ((Iron_MatchExpr *)vd->init)->match &&
                ((Iron_MatchExpr *)vd->init)->match->kind == IRON_NODE_MATCH) {
                Iron_MatchStmt *m = (Iron_MatchStmt *)((Iron_MatchExpr *)vd->init)->match;
                hmput(c->done, vd->init, 1);
                vd->init = NULL;
                vd->match_result = true;
                vd->span = binding_span(vd->span, vd->name);
                push_stmt(c, out, n, s);
                Target t = { T_BINDING, vd->name, NULL, true, 0, false, vd };
                give_arms(c, m, &t, c->reported);
                lower_match_stmt(c, m, out, n);
                declare(c, vd->name, B_VAR);
                return;
            }
            if (vd->init && vd->init->kind == IRON_NODE_SPAWN) {
                Iron_SpawnStmt *sp = (Iron_SpawnStmt *)vd->init;
                Kid k[1] = { { &sp->pool_expr, false } };
                lower_stmt_exprs(c, s, k, 1, out, n);
                lower_block(c, sp->body);
            } else {
                Kid k[1] = { { &vd->init, false } };
                lower_stmt_exprs(c, s, k, 1, out, n);
            }
            push_stmt(c, out, n, s);
            declare(c, vd->name, B_VAR);
            return;
        }
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *as = (Iron_AssignStmt *)s;
            if (as->op == (Iron_OpKind)IRON_TOK_ASSIGN && as->value &&
                as->value->kind == IRON_NODE_MATCH_EXPR && as->target &&
                ((Iron_MatchExpr *)as->value)->match &&
                ((Iron_MatchExpr *)as->value)->match->kind == IRON_NODE_MATCH) {
                /* `place = value`: the value first, then the expressions
                 * inside the place, then the store (7.5.1): each arm does
                 * exactly that. */
                Iron_MatchStmt *m = (Iron_MatchStmt *)((Iron_MatchExpr *)as->value)->match;
                hmput(c->done, as->value, 1);
                Target t = { T_PLACE, NULL, as->target, as->match_arm_value, 0, false, NULL };
                give_arms(c, m, &t, c->reported);
                mark_done(c, as->target);
                lower_match_stmt(c, m, out, n);
                return;
            }
            if (as->op == (Iron_OpKind)IRON_TOK_ASSIGN) {
                Kid k[2] = { { &as->value, false }, { &as->target, true } };
                lower_stmt_exprs(c, s, k, 2, out, n);
            } else {
                Kid k[2] = { { &as->target, true }, { &as->value, false } };
                lower_stmt_exprs(c, s, k, 2, out, n);
            }
            push_stmt(c, out, n, s);
            return;
        }
        case IRON_NODE_RETURN: {
            Iron_ReturnStmt *r = (Iron_ReturnStmt *)s;
            if (r->value && r->value->kind == IRON_NODE_MATCH_EXPR &&
                ((Iron_MatchExpr *)r->value)->match &&
                ((Iron_MatchExpr *)r->value)->match->kind == IRON_NODE_MATCH) {
                Iron_MatchStmt *m = (Iron_MatchStmt *)((Iron_MatchExpr *)r->value)->match;
                hmput(c->done, r->value, 1);
                Target t = { T_RETURN, NULL, NULL, false, 0, false, NULL };
                give_arms(c, m, &t, c->reported);
                lower_match_stmt(c, m, out, n);
                return;
            }
            Kid k[1] = { { &r->value, false } };
            lower_stmt_exprs(c, s, k, 1, out, n);
            push_stmt(c, out, n, s);
            return;
        }
        case IRON_NODE_IF: {
            Iron_IfStmt *is = (Iron_IfStmt *)s;
            Kid k[1] = { { &is->condition, false } };
            lower_stmt_exprs(c, s, k, 1, out, n);
            lower_block(c, is->body);
            for (int i = 0; i < is->elif_count; i++) {
                refuse_matches(c, is->elif_conds[i],
                               "a match cannot give a value in an `elif` condition",
                               "the condition runs only when the ones before it are false: "
                               "use `else` with an `if` inside it and bind the value of the match there");
                Kid ke[1] = { { &is->elif_conds[i], false } };
                lower_stmt_exprs(c, s, ke, 1, out, n);   /* lambdas in it */
                lower_block(c, is->elif_bodies[i]);
            }
            lower_block(c, is->else_body);
            push_stmt(c, out, n, s);
            return;
        }
        case IRON_NODE_WHILE: {
            Iron_WhileStmt *w = (Iron_WhileStmt *)s;
            refuse_matches(c, w->condition,
                           "a match cannot give a value in a `while` condition",
                           "the condition runs before every pass: use `while true`, bind the "
                           "value of the match in the body and `break` on it");
            Kid k[1] = { { &w->condition, false } };
            lower_stmt_exprs(c, s, k, 1, out, n);
            lower_block(c, w->body);
            push_stmt(c, out, n, s);
            return;
        }
        case IRON_NODE_FOR: {
            Iron_ForStmt *f = (Iron_ForStmt *)s;
            Kid k[2] = { { &f->iterable, false }, { &f->pool_expr, false } };
            lower_stmt_exprs(c, s, k, 2, out, n);
            int mark = (int)arrlen(c->scope);
            declare(c, f->var_name, B_VAL);
            declare(c, f->var_name2, B_VAL);
            lower_block(c, f->body);
            arrsetlen(c->scope, mark);
            push_stmt(c, out, n, s);
            return;
        }
        case IRON_NODE_MATCH:
            lower_match_stmt(c, (Iron_MatchStmt *)s, out, n);
            return;
        case IRON_NODE_BLOCK:
            lower_block(c, s);
            push_stmt(c, out, n, s);
            return;
        case IRON_NODE_IN_ARENA: {
            Iron_InArenaBlock *ia = (Iron_InArenaBlock *)s;
            Kid k[1] = { { &ia->arena_expr, false } };
            lower_stmt_exprs(c, s, k, 1, out, n);
            lower_block(c, ia->body);
            push_stmt(c, out, n, s);
            return;
        }
        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *sp = (Iron_SpawnStmt *)s;
            Kid k[1] = { { &sp->pool_expr, false } };
            lower_stmt_exprs(c, s, k, 1, out, n);
            lower_block(c, sp->body);
            push_stmt(c, out, n, s);
            declare(c, sp->handle_name, B_VAL);
            return;
        }
        case IRON_NODE_DEFER: {
            Iron_DeferStmt *d = (Iron_DeferStmt *)s;
            if (d->expr && d->expr->kind == IRON_NODE_BLOCK) {
                lower_block(c, d->expr);
            } else {
                refuse_matches(c, d->expr,
                               "a match cannot give a value in a deferred expression",
                               "defer a block: `defer { ... }`, and use the match inside it");
                Kid k[1] = { { &d->expr, false } };
                lower_stmt_exprs(c, s, k, 1, out, n);
            }
            push_stmt(c, out, n, s);
            return;
        }
        case IRON_NODE_FREE: {
            Kid k[1] = { { &((Iron_FreeStmt *)s)->expr, false } };
            lower_stmt_exprs(c, s, k, 1, out, n);
            push_stmt(c, out, n, s);
            return;
        }
        case IRON_NODE_LEAK: {
            Kid k[1] = { { &((Iron_LeakStmt *)s)->expr, false } };
            lower_stmt_exprs(c, s, k, 1, out, n);
            push_stmt(c, out, n, s);
            return;
        }
        default:
            if (is_expr_kind(s->kind)) {
                Iron_Node *e = s;
                Kid k[1] = { { &e, false } };
                lower_stmt_exprs(c, s, k, 1, out, n);
                push_stmt(c, out, n, e);
                return;
            }
            push_stmt(c, out, n, s);
            return;
    }
}

static void lower_block(Ctx *c, Iron_Node *block) {
    if (!block || block->kind != IRON_NODE_BLOCK) return;
    Iron_Block *b = (Iron_Block *)block;
    int mark = (int)arrlen(c->scope);
    Iron_Node **out = NULL;
    int n = 0;
    for (int i = 0; i < b->stmt_count; i++) lower_stmt(c, b->stmts[i], &out, &n);
    b->stmts = out;
    b->stmt_count = n;
    arrsetlen(c->scope, mark);
}

/* ── Driver ──────────────────────────────────────────────────────────────── */

static void lower_function(Ctx *c, Iron_Node *root, Iron_Node **params, int param_count,
                           Iron_Node *body) {
    if (!body || !contains_any_match_expr(body)) return;
    CapScan cs = { c, 0 };
    Iron_Visitor v = { &cs, cap_visit, cap_post };
    iron_ast_walk(root, &v);
    declare_params(c, params, param_count);
    lower_block(c, body);
    arrsetlen(c->scope, 0);
    shfree(c->captured);
    c->captured = NULL;
}

static bool driver_visit(Iron_Visitor *v, Iron_Node *n) {
    Ctx *c = v->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_FUNC_DECL: {
            Iron_FuncDecl *f = (Iron_FuncDecl *)n;
            if (!f->source_body && contains_any_match_expr(f->body))
                f->source_body = iron_ast_clone(c->arena, f->body, false);
            lower_function(c, n, f->params, f->param_count, f->body);
            return false;
        }
        case IRON_NODE_METHOD_DECL: {
            Iron_MethodDecl *m = (Iron_MethodDecl *)n;
            if (!m->source_body && contains_any_match_expr(m->body))
                m->source_body = iron_ast_clone(c->arena, m->body, false);
            declare(c, "self", B_VAR_PARAM);
            lower_function(c, n, m->params, m->param_count, m->body);
            arrsetlen(c->scope, 0);
            return false;
        }
        case IRON_NODE_BLOCK:
            /* An `init`, `drop` or `copy` block of an object. */
            declare(c, "self", B_VAR_PARAM);
            lower_function(c, n, NULL, 0, n);
            arrsetlen(c->scope, 0);
            return false;
        case IRON_NODE_LAMBDA: {
            /* A lambda outside any function: a global's initializer. */
            Iron_LambdaExpr *l = (Iron_LambdaExpr *)n;
            lower_function(c, n, l->params, l->param_count, l->body);
            return false;
        }
        default:
            return true;
    }
}

static bool sweep_visit(Iron_Visitor *v, Iron_Node *n) {
    Ctx *c = v->ctx;
    if (n->kind == IRON_NODE_MATCH_EXPR && hmgeti(c->done, n) < 0) {
        error(c, IRON_ERR_MATCH_VALUE_PLACE, n->span,
              "a match cannot give a value here",
              "a match gives a value inside a function body: in an initializer, an "
              "assignment, an argument, an operand or a `return`");
        hmput(c->done, n, 1);
    }
    if (n->kind == IRON_NODE_MATCH_EXPR) ((Iron_MatchExpr *)n)->reported = true;
    return true;
}

void iron_match_value_lower(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags) {
    if (!program) return;
    int from = program->match_lowered_count;
    if (from < 0 || from > program->decl_count) from = 0;
    program->match_lowered_count = program->decl_count;
    bool any = false;
    for (int i = from; i < program->decl_count && !any; i++)
        any = program->decls[i] && contains_any_match_expr(program->decls[i]);
    if (!any) return;
    Ctx c = { .arena = arena, .diags = diags };
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d) continue;
        switch ((int)d->kind) {
            case IRON_NODE_VAL_DECL:
                if (((Iron_ValDecl *)d)->name) shput(c.globals, (char *)((Iron_ValDecl *)d)->name, G_VAL);
                break;
            case IRON_NODE_VAR_DECL:
                if (((Iron_VarDecl *)d)->name) shput(c.globals, (char *)((Iron_VarDecl *)d)->name, G_VAR);
                break;
            case IRON_NODE_FUNC_DECL:
                if (((Iron_FuncDecl *)d)->name) shput(c.globals, (char *)((Iron_FuncDecl *)d)->name, G_CONST);
                break;
            case IRON_NODE_OBJECT_DECL:
                if (((Iron_ObjectDecl *)d)->name) shput(c.globals, (char *)((Iron_ObjectDecl *)d)->name, G_CONST);
                break;
            case IRON_NODE_ENUM_DECL:
                if (((Iron_EnumDecl *)d)->name) shput(c.globals, (char *)((Iron_EnumDecl *)d)->name, G_CONST);
                break;
            case IRON_NODE_INTERFACE_DECL:
                if (((Iron_InterfaceDecl *)d)->name) shput(c.globals, (char *)((Iron_InterfaceDecl *)d)->name, G_CONST);
                break;
            default: break;
        }
    }
    Iron_Visitor dv = { &c, driver_visit, NULL };
    Iron_Visitor sv = { &c, sweep_visit, NULL };
    for (int i = from; i < program->decl_count; i++) {
        if (!program->decls[i]) continue;
        iron_ast_walk(program->decls[i], &dv);
        iron_ast_walk(program->decls[i], &sv);
    }
    shfree(c.globals);
    shfree(c.captured);
    arrfree(c.scope);
    arrfree(c.hoisted);
    hmfree(c.done);
}

/* `text` with every `'__match_N'` (quoted or not) replaced. NULL when it
 * names none. */
static const char *present_text(Iron_Arena *arena, const char *text) {
    if (!text || !strstr(text, "__match_")) return NULL;
    static const char with[] = "the value of this match";
    size_t cap = strlen(text) * 3 + sizeof with + 1;
    char *out = (char *)iron_arena_alloc(arena, cap, 1);
    if (!out) return NULL;
    size_t o = 0;
    for (const char *p = text; *p; ) {
        const char *q = p;
        bool quoted = (*q == '\'' || *q == '`');
        if (quoted) q++;
        if (strncmp(q, "__match_", 8) == 0 && q[8] >= '0' && q[8] <= '9') {
            const char *e = q + 8;
            while (*e >= '0' && *e <= '9') e++;
            if (quoted && *e == *p) e++;
            else if (quoted) { out[o++] = *p; }
            memcpy(out + o, with, sizeof with - 1);
            o += sizeof with - 1;
            p = e;
            continue;
        }
        out[o++] = *p++;
    }
    out[o] = 0;
    return out;
}

void iron_match_value_present(Iron_DiagList *diags, Iron_Arena *arena, int first) {
    if (!diags) return;
    for (int i = first < 0 ? 0 : first; i < diags->count; i++) {
        Iron_Diagnostic *d = &diags->items[i];
        const char *m = present_text(arena, d->message);
        if (m) d->message = m;
        const char *h = present_text(arena, d->suggestion);
        if (h) d->suggestion = h;
    }
}

void iron_match_value_flush(Iron_DiagList *from, Iron_DiagList *to, Iron_Arena *arena) {
    if (!from || !to) return;
    for (int i = 0; i < from->count; i++) {
        const Iron_Diagnostic *d = &from->items[i];
        iron_diag_emit(to, arena, d->level, d->code, d->span, d->message, d->suggestion);
    }
}
