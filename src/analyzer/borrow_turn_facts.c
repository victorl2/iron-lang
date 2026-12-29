/* borrow_turn_facts.c: which data of the program changes (#3835).
 *
 * A global holds what it was declared with for as long as nothing changes
 * it, and then a turn of a parallel `for` that asks what it holds gets that.
 * "Nothing changes it" is read off every body of the program, by kind of
 * place: `x.n = 1` changes the field `n` of any object, `xs[0] = x` an
 * element of any list of such values. So no alias has to be followed. A lock,
 * an atomic or a channel that its declaration made is told from the others,
 * as long as it is only used by its name.
 *
 * Two sets are kept: what the turns do, in the body of the loop and in all
 * that it calls, and what everything else does. A function that both run is
 * in both. A block that runs by itself (`drop`, `copy`) is too. */
#include "analyzer/borrow_turn_facts.h"

#include "analyzer/borrow.h"
#include "analyzer/borrow_receiver.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/scope.h"
#include "analyzer/thread_safety.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { char *key; int value; } Changed;
typedef struct { const Iron_Node *key; int value; } Seen;

typedef struct {
    Changed          *changed;   /* stb_ds */
    bool              all;       /* something that is not told apart */
    bool              locks;     /* what any lock holds */
    Seen             *seen;
    const Iron_Node **work;      /* stb_ds: bodies to be read */
} Side;

struct Iron_TurnFacts {
    const Iron_BorrowSummaries *table;
    const Iron_Program         *program;
    const Iron_ForStmt         *loop;
    Side                        side[2];    /* 0: all other code, 1: the turns */
    Changed                    *given;      /* stb_ds: the locks that are named and not used there */
};

typedef struct {
    Iron_TurnFacts  *f;
    Side            *s;
    const Iron_Node *decl;    /* the function being read */
    Seen            *used;    /* stb_ds: names of locks that are used where they stand */
    Seen            *named;   /* stb_ds: calls that take a lock, whose guard has a name or is used there */
} Scan;

/* A change of a lock that is known by its name, and of one that is not. */
#define SOME_LOCK "#?"

static bool is_value(const Iron_Node *e) {
    return e && ((e->kind >= IRON_NODE_INT_LIT && e->kind <= IRON_NODE_MATCH_EXPR) || e->kind == IRON_NODE_ENUM_CONSTRUCT);
}

static const Iron_Type *value_type(const Iron_Node *e) {
    if (!e || e->kind < IRON_NODE_INT_LIT || e->kind > IRON_NODE_AWAIT) return NULL;
    return ((const Iron_ExprNode *)e)->resolved_type;
}

static bool plain(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL || t->kind == IRON_TYPE_STRING);
}

static void key_of(char *out, size_t n, Iron_PlaceKind kind, const Iron_Node *decl, const char *name,
                   const Iron_Type *t) {
    if (kind == IRON_PLACE_BINDING) {
        snprintf(out, n, "=%p/%s", (const void *)decl, name ? name : "");
    } else if (kind == IRON_PLACE_FIELD) {
        snprintf(out, n, ".%s", name ? name : "");
    } else if (kind == IRON_PLACE_SYNC) {
        if (decl) snprintf(out, n, "#%p/%s", (const void *)decl, name ? name : "");
        else snprintf(out, n, SOME_LOCK);
    } else {
        t = iron_receiver_type(t);
        const char *of = t && t->kind == IRON_TYPE_OBJECT && t->object.decl ? t->object.decl->name : "";
        snprintf(out, n, "%c%d/%s", kind == IRON_PLACE_ELEMENT ? '[' : '+', t ? (int)t->kind : -1, of ? of : "");
    }
}

static void add(Scan *x, Iron_PlaceKind kind, const Iron_Node *decl, const char *name, const Iron_Type *t) {
    char key[256];
    key_of(key, sizeof(key), kind, decl, name, t);
    if (!x->s->changed) sh_new_strdup(x->s->changed);
    shput(x->s->changed, key, 1);
}

bool iron_turn_facts_changes(const Iron_TurnFacts *f, bool turns, Iron_PlaceKind kind,
                             const Iron_Node *decl, const char *name, const Iron_Type *type) {
    if (!f) return true;
    Side *s = (Side *)&f->side[turns];
    char key[256];
    key_of(key, sizeof(key), kind, decl, name, type);
    if (kind == IRON_PLACE_SYNC) {
        if (s->all || !decl) return s->all || s->locks;
        return (s->changed && shgeti(s->changed, key) >= 0) ||
               (s->changed && shgeti(s->changed, SOME_LOCK) >= 0 && f->given && shgeti(((Iron_TurnFacts *)f)->given, key) >= 0);
    }
    return s->all || (s->changed && shgeti(s->changed, key) >= 0);
}

/* The parts of a list, a map, a set or a view. */
static void add_parts(Scan *x, const Iron_Type *t, bool length) {
    t = iron_receiver_type(t);
    const Iron_Type *of = !t ? NULL : t->kind == IRON_TYPE_ARRAY ? t->array.elem
                        : t->kind == IRON_TYPE_VIEW ? t->view.elem
                        : t->kind == IRON_TYPE_OBJECT ? (t->object.elem2 ? t->object.elem2 : t->object.elem) : NULL;
    if (!of && !(t && t->kind == IRON_TYPE_OBJECT)) {
        x->s->all = true;
        return;
    }
    if (!of) return;    /* (a StringBuilder: what it holds is never known) */
    add(x, IRON_PLACE_ELEMENT, NULL, NULL, of);
    if (length) add(x, IRON_PLACE_LENGTH, NULL, NULL, of);
}

static void add_place(Scan *x, const Iron_Node *e) {
    while (e && e->kind == IRON_NODE_UNARY) e = ((const Iron_UnaryExpr *)e)->operand;
    if (!e) return;
    if (e->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        if (!d) return;
        add(x, IRON_PLACE_BINDING, d, sym->name, NULL);
        /* The variable of a loop may be the element, a binding of an arm the
         * payload, and `*p` what a pointer leads to. */
        if (d->kind == IRON_NODE_FOR) add(x, IRON_PLACE_ELEMENT, NULL, NULL, value_type(e));
        const Iron_Type *t = value_type(e);
        if (t && t->kind == IRON_TYPE_PTR) x->s->all = true;
    } else if (e->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_FieldAccess *f = (const Iron_FieldAccess *)e;
        const Iron_Symbol *sym = f->object && f->object->kind == IRON_NODE_IDENT
                                     ? ((const Iron_Ident *)f->object)->resolved_sym : NULL;
        /* An `init` fills the object that it makes. */
        if (x->decl && x->decl->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)x->decl)->is_init &&
            sym && sym->name && strcmp(sym->name, "self") == 0)
            return;
        add(x, IRON_PLACE_FIELD, NULL, f->field, NULL);
    } else if (e->kind == IRON_NODE_INDEX) {
        add_parts(x, value_type(((const Iron_IndexExpr *)e)->object), false);
    } else if (is_value(e) && e->kind != IRON_NODE_SLICE && e->kind != IRON_NODE_MATCH_EXPR) {
        return;    /* a value that was made for this */
    } else {
        x->s->all = true;
    }
}

static bool user_code(const Iron_Node *d) {
    return iron_stdlib_origin_classify(d->span.filename) != 1 && !iron_borrow_is_library_stub(d->span.filename);
}

static void reach(Scan *x, const Iron_Node *decl) {
    if (!decl || !user_code(decl) || hmgeti(x->s->seen, decl) >= 0) return;
    hmput(x->s->seen, decl, 1);
    arrput(x->s->work, decl);
}

/* Every method of that name: the ones a call of an interface may run. */
static void reach_named(Scan *x, const char *name) {
    for (int i = 0; name && i < x->f->program->decl_count; i++) {
        const Iron_MethodDecl *m = (const Iron_MethodDecl *)x->f->program->decls[i];
        if (m && m->kind == IRON_NODE_METHOD_DECL && m->method_name && strcmp(m->method_name, name) == 0)
            reach(x, (const Iron_Node *)m);
    }
}

static void add_args(Scan *x, const Iron_Node *callee, Iron_Node *const *args, int argc) {
    Iron_Node *const *params = NULL;
    int count = 0, first = 0;
    if (callee && callee->kind == IRON_NODE_FUNC_DECL) {
        params = ((const Iron_FuncDecl *)callee)->params;
        count = ((const Iron_FuncDecl *)callee)->param_count;
    } else if (callee && callee->kind == IRON_NODE_METHOD_DECL) {
        params = ((const Iron_MethodDecl *)callee)->params;
        count = ((const Iron_MethodDecl *)callee)->param_count;
        first = count > argc ? count - argc : 0;
    }
    for (int i = 0; i < argc; i++) {
        const Iron_Param *p = first + i < count ? (const Iron_Param *)params[first + i] : NULL;
        if (!p || p->kind != IRON_NODE_PARAM || p->is_var) add_place(x, args[i]);
    }
    /* A library without its code may do anything with an object. */
    if (callee && !user_code(callee) && iron_stdlib_origin_classify(callee->span.filename) != 1)
        for (int i = 0; i < argc; i++) x->s->all |= !plain(value_type(args[i]));
}

static const Iron_Node *without_address(const Iron_Node *e) {
    while (e && e->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        e = ((const Iron_UnaryExpr *)e)->operand;
    return e;
}

/* The name of the lock, when its declaration made it: `M`, `M.lock()`, or
 * `g` of a `val g = M.lock()`. NULL when it may be any. */
static const Iron_Symbol *lock_named(const Iron_Node *e, int depth) {
    e = without_address(e);
    if (e && e->kind == IRON_NODE_METHOD_CALL) return lock_named(((const Iron_MethodCallExpr *)e)->object, depth);
    if (!e || e->kind != IRON_NODE_IDENT || depth > 4) return NULL;
    const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
    const Iron_ValDecl *d = sym && sym->decl_node && sym->decl_node->kind == IRON_NODE_VAL_DECL
                                ? (const Iron_ValDecl *)sym->decl_node : NULL;
    const Iron_Node *made = d && d->binding_count == 0 ? d->init : NULL;
    if (made && made->kind == IRON_NODE_RC) made = ((const Iron_RcExpr *)made)->inner;
    if (!made) return NULL;
    const Iron_Node *callee = made->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)made)->callee
                            : made->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)made)->object : NULL;
    const Iron_Symbol *of = callee && callee->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)callee)->resolved_sym : NULL;
    if (made->kind == IRON_NODE_CONSTRUCT || (of && of->sym_kind == IRON_SYM_TYPE)) return sym;
    return made->kind == IRON_NODE_METHOD_CALL ? lock_named(((const Iron_MethodCallExpr *)made)->object, depth + 1) : NULL;
}

/* Something else than its name leads to the lock from here on. */
static void give(Scan *x, const Iron_Symbol *sym) {
    if (!sym || !sym->decl_node) return;
    char key[256];
    key_of(key, sizeof(key), IRON_PLACE_SYNC, sym->decl_node, sym->name, NULL);
    if (!x->f->given) sh_new_strdup(x->f->given);
    shput(x->f->given, key, 1);
}

static const char *written(const Iron_Node *e) {
    if (e && e->kind == IRON_NODE_INT_LIT) return ((const Iron_IntLit *)e)->value;
    if (e && e->kind == IRON_NODE_BOOL_LIT) return ((const Iron_BoolLit *)e)->value ? "true" : "false";
    return NULL;
}

/* Does the call put back what the lock or the atomic was declared with? */
static bool puts_back(const Iron_MethodCallExpr *mc, const Iron_Symbol *lock) {
    if (!lock || lock->decl_node->kind != IRON_NODE_VAL_DECL || strcmp(mc->method, "set") != 0 || mc->arg_count != 1) return false;
    const Iron_Node *made = ((const Iron_ValDecl *)lock->decl_node)->init;
    if (made && made->kind == IRON_NODE_RC) made = ((const Iron_RcExpr *)made)->inner;
    const Iron_Node *in = !made ? NULL
                        : made->kind == IRON_NODE_CALL && ((const Iron_CallExpr *)made)->arg_count == 1 ? ((const Iron_CallExpr *)made)->args[0]
                        : made->kind == IRON_NODE_CONSTRUCT && ((const Iron_ConstructExpr *)made)->arg_count == 1 ? ((const Iron_ConstructExpr *)made)->args[0]
                        : made->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)made)->arg_count == 1 ? ((const Iron_MethodCallExpr *)made)->args[0] : NULL;
    const char *was = written(in), *now = written(mc->args[0]);
    return was && now && in->kind == mc->args[0]->kind && strcmp(was, now) == 0;
}

static bool visit(Iron_Visitor *v, Iron_Node *n) {
    Scan *x = v->ctx;
    if (x->s->all) return false;
    if (n == (const Iron_Node *)x->f->loop && x->s == &x->f->side[0]) {
        iron_ast_walk(((const Iron_ForStmt *)n)->iterable, v);
        return false;
    }
    switch ((int)n->kind) {
        case IRON_NODE_ASSIGN:
            add_place(x, ((const Iron_AssignStmt *)n)->target);
            break;
        case IRON_NODE_UNARY:
            if (((const Iron_UnaryExpr *)n)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) add_place(x, n);
            break;
        case IRON_NODE_IDENT: {
            const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
            if (sym && sym->sym_kind == IRON_SYM_FUNCTION) reach(x, sym->decl_node);
            if (sym && iron_sync_type(iron_receiver_type(value_type(n))) && hmgeti(x->used, (const Iron_Node *)n) < 0) {
                give(x, sym);
                give(x, lock_named(n, 0));   /* (of a guard) */
            }
            const Iron_Node *fn = iron_borrow_function_value(n);
            if (fn && fn->kind == IRON_NODE_FUNC_DECL) reach(x, fn);
            /* A closure that a name from elsewhere holds runs here. */
            if (fn && fn->kind == IRON_NODE_LAMBDA && hmgeti(x->s->seen, fn) < 0) {
                hmput(x->s->seen, fn, 1);
                arrput(x->s->work, fn);
            }
            break;
        }
        case IRON_NODE_VAL_DECL:
            if (((const Iron_ValDecl *)n)->binding_count == 0 && ((const Iron_ValDecl *)n)->init)
                hmput(x->named, (const Iron_Node *)((const Iron_ValDecl *)n)->init, 1);
            break;
        case IRON_NODE_CALL: {
            const Iron_CallExpr *c = (const Iron_CallExpr *)n;
            const Iron_Node *callee = iron_borrow_call_target(x->f->table, n);
            const Iron_Symbol *sym = c->callee && c->callee->kind == IRON_NODE_IDENT
                                         ? ((const Iron_Ident *)c->callee)->resolved_sym : NULL;
            reach(x, callee);
            if (c->desugared) iron_ast_walk(c->desugared, v);
            /* (a function of the language changes nothing it is given, but
             * for a swap, which has no declaration either) */
            bool reads = sym && !sym->decl_node && sym->name && strcmp(sym->name, "swap") != 0;
            if (!reads && !c->is_primitive_cast) add_args(x, callee, c->args, c->arg_count);
            break;
        }
        case IRON_NODE_CONSTRUCT: {
            const Iron_ConstructExpr *c = (const Iron_ConstructExpr *)n;
            const Iron_Node *callee = iron_borrow_call_target(x->f->table, n);
            reach(x, callee);
            if (c->desugared) iron_ast_walk(c->desugared, v);
            if (callee) add_args(x, callee, c->args, c->arg_count);
            break;
        }
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
            const Iron_Node *callee = iron_borrow_call_target(x->f->table, n);
            const Iron_Type *t = iron_receiver_type(value_type(mc->object));
            const char *m = mc->method ? mc->method : "";
            reach(x, callee);
            if (!callee || callee->kind != IRON_NODE_METHOD_DECL) reach_named(x, m);
            if (mc->moves_binding || mc->moves_payload || mc->moves_match_result) add_place(x, mc->object);
            Iron_ReceiverUse use = iron_builtin_receiver_use(t, m);
            if (use != IRON_RECEIVER_UNKNOWN) {
                if (use == IRON_RECEIVER_CHANGED)
                    add_parts(x, t, strcmp(m, "set") != 0 && strcmp(m, "set_unchecked") != 0);
                break;
            }
            const Iron_Symbol *of = mc->object && mc->object->kind == IRON_NODE_IDENT
                                        ? ((const Iron_Ident *)mc->object)->resolved_sym : NULL;
            if (iron_sync_type(t) && !(of && of->sym_kind == IRON_SYM_TYPE)) {
                const Iron_Node *name = without_address(mc->object);
                if (name && name->kind == IRON_NODE_IDENT) hmput(x->used, name, 1);
                if (name && name->kind == IRON_NODE_METHOD_CALL) hmput(x->named, name, 1);
                if (strcmp(m, "get") != 0 && strcmp(m, "lock") != 0 && strcmp(m, "read") != 0 && strcmp(m, "write") != 0) {
                    const Iron_Symbol *lock = lock_named(name, 0);
                    if (x->s == &x->f->side[0] && puts_back(mc, lock)) break;
                    x->s->locks = true;
                    add(x, IRON_PLACE_SYNC, lock ? lock->decl_node : NULL, lock ? lock->name : NULL, NULL);
                    /* (`var g = m.lock()`, `var c = AtomicInt.new(0)`) */
                    const Iron_Symbol *own = !lock && name && name->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)name)->resolved_sym : NULL;
                    if (own && own->decl_node) add(x, IRON_PLACE_SYNC, own->decl_node, own->name, NULL);
                } else if (strcmp(m, "get") != 0 && hmgeti(x->named, (const Iron_Node *)n) < 0) {
                    give(x, lock_named(n, 0));   /* the guard goes elsewhere */
                }
                break;
            }
            add_args(x, callee, mc->args, mc->arg_count);
            /* A method in C that changes its object. */
            if (callee && !user_code(callee) && callee->kind == IRON_NODE_METHOD_DECL && !plain(t) &&
                !((const Iron_MethodDecl *)callee)->is_static && !((const Iron_MethodDecl *)callee)->is_readonly &&
                !((const Iron_MethodDecl *)callee)->is_pure)
                x->s->all = true;
            break;
        }
        default: break;
    }
    return true;
}

static Iron_Node *body_of(const Iron_Node *d) {
    switch ((int)d->kind) {
        case IRON_NODE_FUNC_DECL:   return ((const Iron_FuncDecl *)d)->body;
        case IRON_NODE_METHOD_DECL: return ((const Iron_MethodDecl *)d)->body;
        case IRON_NODE_LAMBDA:      return ((const Iron_LambdaExpr *)d)->body;
        case IRON_NODE_VAL_DECL:    return ((const Iron_ValDecl *)d)->init;
        case IRON_NODE_VAR_DECL:    return ((const Iron_VarDecl *)d)->init;
        default: return NULL;
    }
}

static void read_all(Scan *x) {
    for (ptrdiff_t i = 0; i < arrlen(x->s->work) && !x->s->all; i++) {
        x->decl = x->s->work[i];
        Iron_Visitor v = { x, visit, NULL };
        Iron_Node *body = body_of(x->decl);
        if (body) iron_ast_walk(body, &v);
    }
}

Iron_TurnFacts *iron_turn_facts(const Iron_BorrowSummaries *table, const Iron_Program *program,
                                const Iron_ForStmt *loop) {
    if (!program || !iron_borrow_whole_program(program)) return NULL;
    Iron_TurnFacts *f = calloc(1, sizeof(*f));
    if (!f) return NULL;
    f->table = table;
    f->program = program;
    f->loop = loop;
    Scan in = { .f = f, .s = &f->side[1] }, out = { .f = f, .s = &f->side[0] };
    for (int i = 0; i < program->decl_count; i++) {
        const Iron_MethodDecl *m = (const Iron_MethodDecl *)program->decls[i];
        if (m && m->kind == IRON_NODE_METHOD_DECL && (m->is_drop || m->is_copy)) reach(&in, (const Iron_Node *)m);
    }
    Iron_Visitor v = { &in, visit, NULL };
    iron_ast_walk(loop->body, &v);
    read_all(&in);
    for (int i = 0; i < program->decl_count; i++) {
        const Iron_Node *d = program->decls[i];
        const Iron_MethodDecl *m = d && d->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)d : NULL;
        const Iron_FuncDecl *fn = d && d->kind == IRON_NODE_FUNC_DECL ? (const Iron_FuncDecl *)d : NULL;
        if (!d || !body_of(d)) continue;
        /* All else is run by one of these. */
        if ((m && (m->is_drop || m->is_copy)) || (fn && fn->name && strcmp(fn->name, "main") == 0) || d->kind == IRON_NODE_VAL_DECL ||
            d->kind == IRON_NODE_VAR_DECL)
            reach(&out, d);
    }
    read_all(&out);
    hmfree(in.used);
    hmfree(out.used);
    hmfree(in.named);
    hmfree(out.named);
    return f;
}

void iron_turn_facts_free(Iron_TurnFacts *f) {
    if (!f) return;
    shfree(f->given);
    for (int i = 0; i < 2; i++) {
        shfree(f->side[i].changed);
        hmfree(f->side[i].seen);
        arrfree(f->side[i].work);
    }
    free(f);
}
