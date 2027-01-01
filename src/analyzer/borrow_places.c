/* borrow_places.c — elements, fields and entries of a local aggregate that
 * does not escape (#1110). See borrow_places.h for what is followed. */
#include "analyzer/borrow_places.h"
#include "analyzer/borrow_alloc.h"
#include "analyzer/scope.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>

enum { OWNER_LIST, OWNER_OBJECT, OWNER_MAP };

typedef struct { const Iron_Node *key; int value; } SlotIndex;
typedef struct { const Iron_Node *key; Iron_PlaceEvent value; } EventIndex;
typedef struct { const Iron_Node *key; unsigned value; } OwnerIndex;

struct Iron_LocalPlaces {
    Iron_Place *places;
    SlotIndex  *stores;
    EventIndex *events;
    OwnerIndex *owners;
};

/* What the walk saw of one candidate local. */
typedef struct {
    const Iron_Node  *key;        /* its declaration */
    const char       *name;
    int               kind;
    const Iron_Type  *part;       /* element or entry value type */
    const Iron_ObjectDecl *obj;   /* OWNER_OBJECT */
    const Iron_Node  *block;      /* the block that declares it */
    const Iron_Node **stores;     /* list: in order; object: per field */
    const Iron_Node  *key_binding;
    bool              literal_keys;
    bool              unknown;
    bool              seen;       /* its declaration was visited */
    unsigned          uses;
} Owner;

/* An access or a map operation, placed once the walk is over. */
typedef struct {
    const Iron_Node *expr;
    const Iron_Node *owner;
    Iron_PlaceUse    use;
    int64_t          index;       /* element, literal key; -1 for the key binding */
    const char      *field;
    const Iron_Node *top;
} Access;

typedef struct {
    Owner            *owners;
    Access           *accesses;
    const Iron_Program *program;
    const Iron_Node **parents;
    int               closures;   /* lambdas, tasks and defers around the node */
    const Iron_Node  *root;
    const Iron_BorrowSummaries *summaries;
} Scan;

static const Iron_Type *type_of(const Iron_Node *e) {
    return e ? ((const Iron_ExprNode *)e)->resolved_type : NULL;
}

static const Iron_Node *binding(const Iron_Node *e) {
    return e && e->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(e).decl : NULL;
}

/* An Int `val` that is not global and does not destructure, or a `val`
 * parameter: one value for as long as a local declared in its scope. */
static bool immutable_int(const Iron_Node *d) {
    const Iron_Type *t = NULL;
    if (!d) return false;
    if (d->kind == IRON_NODE_VAL_DECL) {
        const Iron_ValDecl *v = (const Iron_ValDecl *)d;
        if (v->is_global || v->binding_count) return false;
        t = v->declared_type;
    } else if (d->kind == IRON_NODE_PARAM) {
        const Iron_Param *p = (const Iron_Param *)d;
        if (p->is_var) return false;
        t = p->resolved_type;
    }
    return t && t->kind == IRON_TYPE_INT;
}

/* The value of a nonnegative decimal literal, followed through `val`
 * chains. Otherwise -1, and *last is the last immutable binding of the
 * chain (NULL if there is none). */
static int64_t constant_index(const Iron_Node *e, const Iron_Node **last) {
    if (last) *last = NULL;
    for (int depth = 0; e && depth < 16; depth++) {
        if (e->kind == IRON_NODE_INT_LIT) {
            const char *s = ((const Iron_IntLit *)e)->value;
            if (!s || !*s) return -1;
            int64_t n = 0;
            for (; *s; s++) {
                if (*s < '0' || *s > '9') return -1;
                if (n > (INT64_MAX - (*s - '0')) / 10) return -1;
                n = n * 10 + (*s - '0');
            }
            return n;
        }
        const Iron_Node *d = binding(e);
        if (!immutable_int(d)) return -1;
        if (last) *last = d;
        if (d->kind != IRON_NODE_VAL_DECL) return -1;
        e = ((const Iron_ValDecl *)d)->init;
    }
    return -1;
}

/* An `init` decides what a field holds; a `copy` or a `drop` block runs
 * code of its own on the fields (it may keep a handle or call a closure). */
static bool has_blocks(const Iron_Program *program, const char *type_name) {
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    if (!program) return true;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        const Iron_MethodDecl *m = (const Iron_MethodDecl *)d;
        if ((m->is_init || m->is_copy || m->is_drop) && m->type_name &&
            strcmp(m->type_name, type_name) == 0)
            return true;
    }
    return false;
}

/* Does the type, or a patch of it, declare a method of that name? */
static bool has_method(const Iron_Program *program, const char *type_name, const char *name) {
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    if (!program) return true;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        const Iron_MethodDecl *m = (const Iron_MethodDecl *)d;
        if (m->type_name && m->method_name && strcmp(m->type_name, type_name) == 0 &&
            strcmp(m->method_name, name) == 0 && !m->is_copy && !m->is_drop)
            return true;
    }
    return false;
}

/* The arguments of a positional construction of `od`, or NULL. */
static Iron_Node **construction_args(const Iron_Node *init, const Iron_ObjectDecl *od, int *argc) {
    if (init->kind == IRON_NODE_CONSTRUCT) {
        const Iron_ConstructExpr *ce = (const Iron_ConstructExpr *)init;
        if (ce->desugared || !ce->type_name || strcmp(ce->type_name, od->name) != 0) return NULL;
        *argc = ce->arg_count;
        return ce->args;
    }
    if (init->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *call = (const Iron_CallExpr *)init;
        if (call->desugared || call->is_primitive_cast || !call->callee ||
            call->callee->kind != IRON_NODE_IDENT)
            return NULL;
        const Iron_Symbol *sym = ((const Iron_Ident *)call->callee)->resolved_sym;
        if (!sym || sym->decl_node != (const Iron_Node *)od) return NULL;
        *argc = call->arg_count;
        return call->args;
    }
    return NULL;
}

static bool empty_map(const Iron_Node *init) {
    const Iron_Node *d = init->kind == IRON_NODE_CONSTRUCT ? ((const Iron_ConstructExpr *)init)->desugared
                       : init->kind == IRON_NODE_CALL      ? ((const Iron_CallExpr *)init)->desugared
                                                           : NULL;
    if (!d || d->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)d;
    return mc->is_ctor_desugar && mc->arg_count == 0;
}

static void candidate(Scan *s, const Iron_Node *d, const Iron_Program *program,
                      Iron_PlaceWant want, void *ctx) {
    const Iron_Type *type;
    const Iron_Node *init;
    const char *name;
    if (d->kind == IRON_NODE_VAR_DECL) {
        const Iron_VarDecl *v = (const Iron_VarDecl *)d;
        if (v->is_global) return;
        type = v->declared_type, init = v->init, name = v->name;
    } else if (d->kind == IRON_NODE_VAL_DECL) {
        const Iron_ValDecl *v = (const Iron_ValDecl *)d;
        if (v->is_global || v->binding_count) return;
        type = v->declared_type, init = v->init, name = v->name;
    } else {
        return;
    }
    if (!type || !init || !name) return;
    Owner o = { .key = d, .name = name };
    if (type->kind == IRON_TYPE_ARRAY) {
        if (init->kind != IRON_NODE_ARRAY_LIT || ((const Iron_ArrayLit *)init)->size) return;
        const Iron_ArrayLit *lit = (const Iron_ArrayLit *)init;
        if (!type->array.elem || lit->element_count > IRON_PLACE_LIMIT) return;
        if (want && !want(IRON_PLACE_ELEMENT, type->array.elem, ctx)) return;
        o.kind = OWNER_LIST;
        o.part = type->array.elem;
        for (int i = 0; i < lit->element_count; i++) arrput(o.stores, lit->elements[i]);
    } else if (type->kind == IRON_TYPE_OBJECT && type->object.decl && type->object.decl->name &&
               strcmp(type->object.decl->name, "Map") == 0) {
        if (!type->object.elem || type->object.elem->kind != IRON_TYPE_INT || !type->object.elem2 ||
            !empty_map(init))
            return;
        if (want && !want(IRON_PLACE_ENTRY, type->object.elem2, ctx)) return;
        o.kind = OWNER_MAP;
        o.part = type->object.elem2;
    } else if (type->kind == IRON_TYPE_OBJECT && type->object.decl && type->object.decl->name &&
               !type->object.elem && !type->object.elem2) {
        const Iron_ObjectDecl *od = type->object.decl;
        int argc = 0;
        Iron_Node **args = construction_args(init, od, &argc);
        if (!args || argc != od->field_count || argc > IRON_PLACE_LIMIT || od->generic_param_count)
            return;
        bool wanted = false;
        for (int i = 0; i < od->field_count; i++) {
            const Iron_Node *fn = od->fields[i];
            if (!fn || fn->kind != IRON_NODE_FIELD) return;
            const Iron_Field *fd = (const Iron_Field *)fn;
            if (!fd->name || !fd->resolved_type) return;
            if (!want || want(IRON_PLACE_FIELD, fd->resolved_type, ctx)) wanted = true;
        }
        if (!wanted || has_blocks(program, od->name)) return;
        o.kind = OWNER_OBJECT;
        o.obj = od;
        for (int i = 0; i < argc; i++) arrput(o.stores, args[i]);
    } else {
        return;
    }
    hmputs(s->owners, o);
}

static bool closure(const Iron_Node *n) {
    return n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_DEFER ||
           (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel);
}

/* The node `up` levels above the identifier being visited (0: its parent). */
static const Iron_Node *above(const Scan *s, int up) {
    ptrdiff_t at = arrlen(s->parents) - 1 - up;
    return at >= 0 ? s->parents[at] : NULL;
}

/* Is the statement at parents[at] run exactly once per instance of the
 * local: in its block, or in plain blocks nested in it? */
static bool once(const Scan *s, ptrdiff_t at, const Owner *o) {
    for (; at >= 0; at--) {
        if (s->parents[at] == o->block) return true;
        if (s->parents[at]->kind != IRON_NODE_BLOCK) return false;
    }
    return false;
}

static bool in(Iron_Node *const *list, int count, const Iron_Node *e) {
    for (int i = 0; i < count; i++)
        if (list[i] == e) return true;
    return false;
}

static bool has_blocks(const Iron_Program *program, const char *type_name);

/* Is `arg` given to the call by value? An argument to a `var` parameter is
 * written as a plain expression and may be replaced by the callee. A
 * callee that is not a declaration in view (a function value) gives no
 * answer. */
static bool by_value(const Scan *s, const Iron_Node *call, const Iron_Node *arg) {
    Iron_Node **args = NULL, **params = NULL;
    int argc = 0, count = 0, recv = 0;
    const Iron_Node *decl = NULL;
    if (call->kind == IRON_NODE_CONSTRUCT) {
        const Iron_ConstructExpr *ce = (const Iron_ConstructExpr *)call;
        /* A positional construction stores each argument in a field. */
        return !ce->desugared && ce->type_name && !has_blocks(s->program, ce->type_name);
    }
    if (call->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
        if (ce->desugared || !ce->callee || ce->callee->kind != IRON_NODE_IDENT) return false;
        const Iron_Symbol *sym = ((const Iron_Ident *)ce->callee)->resolved_sym;
        if (!sym || !sym->decl_node) return false;
        if (sym->sym_kind == IRON_SYM_TYPE) return !has_blocks(s->program, sym->name);
        if (sym->sym_kind != IRON_SYM_FUNCTION || sym->decl_node->kind != IRON_NODE_FUNC_DECL)
            return false;
        decl = sym->decl_node;
        args = ce->args, argc = ce->arg_count;
    } else if (call->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
        decl = iron_borrow_callee_of(s->summaries, call);
        args = mc->args, argc = mc->arg_count;
        if (!decl) {
            /* The built-in methods of a list or a map take values. */
            const Iron_Type *t = type_of(mc->object);
            return s->summaries && t &&
                   (t->kind == IRON_TYPE_ARRAY ||
                    (t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
                     (strcmp(t->object.decl->name, "Map") == 0 ||
                      strcmp(t->object.decl->name, "Set") == 0)));
        }
    } else {
        return false;
    }
    if (decl->kind == IRON_NODE_FUNC_DECL) {
        params = ((const Iron_FuncDecl *)decl)->params;
        count = ((const Iron_FuncDecl *)decl)->param_count;
    } else if (decl->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)decl;
        params = md->params, count = md->param_count;
        recv = iron_method_recv_count(md);
    } else {
        return false;
    }
    for (int i = 0; i < argc; i++) {
        if (args[i] != arg) continue;
        int at = recv + i;
        if (at < 0 || at >= count || !params[at] || params[at]->kind != IRON_NODE_PARAM) return false;
        return !((const Iron_Param *)params[at])->is_var;
    }
    return false;
}

/* Reading `cur` as a value here does not change it and lends it to no one. */
static bool reads_value(const Scan *s, const Iron_Node *p, const Iron_Node *cur) {
    switch ((int)p->kind) {
        case IRON_NODE_VAL_DECL: return ((const Iron_ValDecl *)p)->init == cur;
        case IRON_NODE_VAR_DECL: return ((const Iron_VarDecl *)p)->init == cur;
        case IRON_NODE_ASSIGN:   return ((const Iron_AssignStmt *)p)->value == cur;
        case IRON_NODE_BINARY:   return true;
        case IRON_NODE_UNARY: {
            int op = (int)((const Iron_UnaryExpr *)p)->op;
            return op == IRON_TOK_NOT || op == IRON_TOK_MINUS || op == IRON_TOK_TILDE;
        }
        case IRON_NODE_CALL:
        case IRON_NODE_METHOD_CALL:
        case IRON_NODE_CONSTRUCT:
            return by_value(s, p, cur);
        case IRON_NODE_ARRAY_LIT:
            return in(((const Iron_ArrayLit *)p)->elements, ((const Iron_ArrayLit *)p)->element_count, cur);
        case IRON_NODE_INTERP_STRING: {
            /* A value held in place is formatted by its own `to_string`. */
            const Iron_Type *t = type_of(cur);
            if (t && (t->kind == IRON_TYPE_OBJECT || t->kind == IRON_TYPE_TUPLE ||
                      t->kind == IRON_TYPE_ENUM))
                return false;
            return in(((const Iron_InterpString *)p)->parts, ((const Iron_InterpString *)p)->part_count, cur);
        }
        case IRON_NODE_RETURN:   return ((const Iron_ReturnStmt *)p)->value == cur;
        case IRON_NODE_IF: {
            const Iron_IfStmt *is = (const Iron_IfStmt *)p;
            return is->condition == cur || in(is->elif_conds, is->elif_count, cur);
        }
        case IRON_NODE_WHILE:    return ((const Iron_WhileStmt *)p)->condition == cur;
        default:                 return false;
    }
}

static bool goes_through(const Iron_Type *t, bool method) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t) return false;
    if (t->kind == IRON_TYPE_PTR) return true;
    /* A method on a handle may make another handle (`weak()`). */
    return t->kind == IRON_TYPE_RC && !method;
}

/* How the access (an INDEX or FIELD_ACCESS whose object is the local, the
 * innermost parent of the identifier) is used. NO_USE: in a way that may
 * change or lend the part. */
static Iron_PlaceUse access_use(const Scan *s, const Iron_Node **top) {
    const Iron_Node *cur = above(s, 0);
    for (int up = 1;; up++) {
        const Iron_Node *p = above(s, up);
        *top = cur;
        if (!p) return IRON_PLACE_NO_USE;
        const Iron_Type *t = type_of(cur);
        if (p->kind == IRON_NODE_FIELD_ACCESS && ((const Iron_FieldAccess *)p)->object == cur) {
            if (goes_through(t, false)) return IRON_PLACE_THROUGH;
            /* Still inside the part: one of its own fields. */
            if (t && (t->kind == IRON_TYPE_OBJECT || t->kind == IRON_TYPE_TUPLE)) {
                cur = p;
                continue;
            }
            return IRON_PLACE_NO_USE;
        }
        if (p->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)p)->object == cur)
            return goes_through(t, true) ? IRON_PLACE_THROUGH : IRON_PLACE_NO_USE;
        if (p->kind == IRON_NODE_CALL && ((const Iron_CallExpr *)p)->callee == cur)
            return IRON_PLACE_CALL;
        return reads_value(s, p, cur) ? IRON_PLACE_COPY : IRON_PLACE_NO_USE;
    }
}

static void access(Scan *s, Owner *o, const Iron_Node *expr, Iron_PlaceUse use, int64_t index,
                   const char *field, const Iron_Node *top) {
    if (use == IRON_PLACE_NO_USE) { o->unknown = true; return; }
    o->uses |= 1u << use;
    Access a = { expr, o->key, use, index, field, top };
    arrput(s->accesses, a);
}

/* A map's `put`, `remove` or `clear`, run once per instance of the map. */
static void map_use(Scan *s, Owner *o, const Iron_Node *id) {
    const Iron_Node *p = above(s, 0);
    if (!p || p->kind != IRON_NODE_METHOD_CALL) { o->unknown = true; return; }
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)p;
    if (mc->object != id || !mc->method || !once(s, arrlen(s->parents) - 2, o)) {
        o->unknown = true;
        return;
    }
    Iron_PlaceUse use = strcmp(mc->method, "put") == 0 && mc->arg_count == 2      ? IRON_PLACE_PUT
                      : strcmp(mc->method, "remove") == 0 && mc->arg_count == 1   ? IRON_PLACE_REMOVE
                      : strcmp(mc->method, "clear") == 0 && mc->arg_count == 0    ? IRON_PLACE_CLEAR
                                                                                  : IRON_PLACE_NO_USE;
    if (use == IRON_PLACE_NO_USE) { o->unknown = true; return; }
    int64_t key = -1;
    if (use != IRON_PLACE_CLEAR) {
        const Iron_Node *named;
        key = constant_index(mc->args[0], &named);
        if (key >= 0) {
            o->literal_keys = true;
        } else if (named && (!o->key_binding || o->key_binding == named)) {
            o->key_binding = named;
        } else {
            o->unknown = true;
            return;
        }
        /* An unknown key may or may not be a literal one. */
        if (o->literal_keys && o->key_binding) { o->unknown = true; return; }
    }
    access(s, o, p, use, key, NULL, p);
}

static void list_use(Scan *s, Owner *o, const Iron_Node *id) {
    const Iron_Node *p = above(s, 0);
    /* Given whole to a helper the summaries describe: `append(xs, v)`, one
     * `push` of v; `total(xs)`, a read through each element. */
    int depth = 0;
    const Iron_Node *arg = id;
    if (p && p->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)p)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) {
        arg = p;
        depth = 1;
    }
    const Iron_Node *call = above(s, depth);
    if (call && call->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
        const Iron_BorrowSummary *sum =
            ce->desugared ? NULL
                          : iron_borrow_summary_of(s->summaries, iron_borrow_callee_of(s->summaries, call));
        if (sum && ce->arg_count == 2 && ce->args[0] == arg && sum->appends_element &&
            once(s, arrlen(s->parents) - 2 - depth, o) && arrlen(o->stores) < IRON_PLACE_LIMIT) {
            arrput(o->stores, ce->args[1]);
            return;
        }
        if (sum && ce->arg_count == 1 && ce->args[0] == arg && sum->reads_elements) {
            access(s, o, call, IRON_PLACE_EVERY, -1, NULL, call);
            return;
        }
    }
    if (p && p->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)p)->object == id) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)p;
        if (!mc->method || iron_borrow_method_decl(s->summaries, "__Array", mc->method)) {
            o->unknown = true;
            return;
        }
        if ((strcmp(mc->method, "len") == 0 || strcmp(mc->method, "is_empty") == 0) &&
            mc->arg_count == 0)
            return;
        if (strcmp(mc->method, "push") == 0 && mc->arg_count == 1 &&
            once(s, arrlen(s->parents) - 2, o) && arrlen(o->stores) < IRON_PLACE_LIMIT) {
            arrput(o->stores, mc->args[0]);
            return;
        }
        o->unknown = true;
        return;
    }
    if (p && p->kind == IRON_NODE_INDEX && ((const Iron_IndexExpr *)p)->object == id) {
        int64_t i = constant_index(((const Iron_IndexExpr *)p)->index, NULL);
        if (i < 0) { o->unknown = true; return; }
        /* Before the element is stored, in the order of the block: the
         * list is shorter here, and the access fails at run time. */
        if (i >= arrlen(o->stores)) return;
        const Iron_Node *top;
        Iron_PlaceUse use = access_use(s, &top);
        access(s, o, p, use, i, NULL, top);
        return;
    }
    o->unknown = true;
}

static int field_index(const Iron_ObjectDecl *od, const char *name) {
    for (int i = 0; i < od->field_count; i++)
        if (strcmp(((const Iron_Field *)od->fields[i])->name, name) == 0) return i;
    return -1;
}

static void object_use(Scan *s, Owner *o, const Iron_Node *id) {
    const Iron_Node *p = above(s, 0);
    if (p && p->kind == IRON_NODE_FIELD_ACCESS && ((const Iron_FieldAccess *)p)->object == id &&
        ((const Iron_FieldAccess *)p)->field && !((const Iron_FieldAccess *)p)->reflected_field &&
        field_index(o->obj, ((const Iron_FieldAccess *)p)->field) >= 0) {
        const Iron_Node *top;
        Iron_PlaceUse use = access_use(s, &top);
        access(s, o, p, use, -1, ((const Iron_FieldAccess *)p)->field, top);
        return;
    }
    /* `o.f(x)` on a field of function type, where the type has no method
     * `f`: the field is called (#196). The access is the call itself. */
    if (p && p->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)p)->object == id) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)p;
        int fi = mc->method ? field_index(o->obj, mc->method) : -1;
        const Iron_Type *ft = fi >= 0 ? ((const Iron_Field *)o->obj->fields[fi])->resolved_type : NULL;
        if (ft && ft->kind == IRON_TYPE_FUNC && !has_method(s->program, o->obj->name, mc->method)) {
            access(s, o, p, IRON_PLACE_CALL, -1, mc->method, p);
            return;
        }
    }
    o->unknown = true;
}

static bool visit(Iron_Visitor *v, Iron_Node *n) {
    Scan *s = v->ctx;
    /* An owner is a `val` or `var` declaration. */
    ptrdiff_t at = n->kind == IRON_NODE_VAL_DECL || n->kind == IRON_NODE_VAR_DECL
                       ? hmgeti(s->owners, (const Iron_Node *)n) : -1;
    if (at >= 0) {
        Owner *o = &s->owners[at];
        o->seen = true;
        o->block = arrlen(s->parents) ? arrlast(s->parents) : NULL;
        if (s->closures || !o->block || o->block->kind != IRON_NODE_BLOCK) o->unknown = true;
    }
    const Iron_Node *d = binding(n);
    at = d ? hmgeti(s->owners, d) : -1;
    if (at >= 0) {
        Owner *o = &s->owners[at];
        if (!o->seen || s->closures) o->unknown = true;
        else if (!o->unknown) {
            if (o->kind == OWNER_LIST) list_use(s, o, n);
            else if (o->kind == OWNER_MAP) map_use(s, o, n);
            else object_use(s, o, n);
        }
    }
    if (n != s->root && closure(n)) s->closures++;
    arrput(s->parents, (const Iron_Node *)n);
    return true;
}

static void leave(Iron_Visitor *v, Iron_Node *n) {
    Scan *s = v->ctx;
    (void)arrpop(s->parents);
    if (n != s->root && closure(n)) s->closures--;
}

static void dispose(void *ptr) {
    Iron_LocalPlaces *p = ptr;
    arrfree(p->places);
    hmfree(p->stores);
    hmfree(p->events);
    hmfree(p->owners);
}

static const char *place_name(Iron_Arena *arena, const Owner *o, int64_t index, const char *field) {
    char buf[256];
    if (field) snprintf(buf, sizeof(buf), "%s.%s", o->name, field);
    else if (index >= 0) snprintf(buf, sizeof(buf), "%s[%lld]", o->name, (long long)index);
    else snprintf(buf, sizeof(buf), "%s[%s]", o->name,
                  o->key_binding && o->key_binding->kind == IRON_NODE_PARAM
                      ? ((const Iron_Param *)o->key_binding)->name
                      : ((const Iron_ValDecl *)o->key_binding)->name);
    return iron_arena_strdup(arena, buf, strlen(buf));
}

/* The slot of an access to `o`, or -1 (an element past the last store: the
 * access fails at run time). */
static int slot_of(const Iron_LocalPlaces *p, int first, int count, const Access *a) {
    for (int i = first; i < first + count; i++) {
        const Iron_Place *pl = &p->places[i];
        if (pl->kind == IRON_PLACE_FIELD ? strcmp(pl->field, a->field) == 0 : pl->index == a->index)
            return i;
    }
    return -1;
}

Iron_LocalPlaces *iron_local_places(Iron_Node *root, const Iron_FlowBindings *bindings,
                                    const Iron_Program *program,
                                    const Iron_BorrowSummaries *summaries, Iron_PlaceWant want,
                                    void *want_ctx, Iron_Arena *arena) {
    if (iron_places_generic(root)) return NULL;
    Scan s = { .root = root, .summaries = summaries, .program = program };
    for (int i = 0; i < iron_flow_binding_count(bindings); i++) {
        const Iron_Node *d = iron_flow_binding_at(bindings, i).decl;
        if (d && hmgeti(s.owners, d) < 0) candidate(&s, d, program, want, want_ctx);
    }
    if (!s.owners) return NULL;
    Iron_Visitor v = { &s, visit, leave };
    iron_ast_walk(root, &v);

    Iron_LocalPlaces *p = BORROW_ARRAY(arena, Iron_LocalPlaces, 1);
    if (!iron_arena_on_free(arena, dispose, p)) iron_oom_abort("borrow aggregate places");
    for (ptrdiff_t k = 0; k < hmlen(s.owners); k++) {
        Owner *o = &s.owners[k];
        if (o->unknown || !o->seen) continue;
        int first = (int)arrlen(p->places);
        /* The places, before any access is matched to one. */
        if (o->kind == OWNER_LIST || o->kind == OWNER_OBJECT) {
            int count = (int)arrlen(o->stores);
            if (first + count > IRON_PLACE_LIMIT) continue;
            for (int i = 0; i < count; i++) {
                Iron_Place pl = { .owner = o->key, .owner_name = o->name, .store = o->stores[i] };
                if (o->kind == OWNER_LIST) {
                    pl.kind = IRON_PLACE_ELEMENT, pl.type = o->part, pl.index = i;
                } else {
                    const Iron_Field *fd = (const Iron_Field *)o->obj->fields[i];
                    pl.kind = IRON_PLACE_FIELD, pl.type = fd->resolved_type, pl.index = -1;
                    pl.field = fd->name;
                }
                pl.name = place_name(arena, o, pl.index, pl.field);
                arrput(p->places, pl);
            }
        } else {
            bool full = false;
            for (ptrdiff_t a = 0; a < arrlen(s.accesses) && !full; a++) {
                const Access *ac = &s.accesses[a];
                if (ac->owner != o->key || ac->use == IRON_PLACE_CLEAR || ac->use == IRON_PLACE_EVERY)
                    continue;
                int count = (int)arrlen(p->places) - first;
                if (slot_of(p, first, count, ac) >= 0) continue;
                if (arrlen(p->places) >= IRON_PLACE_LIMIT) { full = true; break; }
                Iron_Place pl = { .owner = o->key, .owner_name = o->name, .kind = IRON_PLACE_ENTRY,
                                  .type = o->part, .index = ac->index,
                                  .key = ac->index < 0 ? o->key_binding : NULL };
                pl.name = place_name(arena, o, pl.index, NULL);
                arrput(p->places, pl);
            }
            if (full) {
                arrsetlen(p->places, first);
                continue;
            }
        }
        int count = (int)arrlen(p->places) - first;
        for (int i = first; i < first + count; i++)
            if (p->places[i].store) hmput(p->stores, p->places[i].store, i);
        for (ptrdiff_t a = 0; a < arrlen(s.accesses); a++) {
            const Access *ac = &s.accesses[a];
            if (ac->owner != o->key) continue;
            Iron_PlaceEvent ev = { ac->use, -1, o->key, ac->top };
            if (ac->use != IRON_PLACE_CLEAR && ac->use != IRON_PLACE_EVERY) {
                ev.slot = slot_of(p, first, count, ac);
                if (ev.slot < 0) continue;
            }
            hmput(p->events, ac->expr, ev);
            if (ac->use == IRON_PLACE_PUT)
                hmput(p->stores, ((const Iron_MethodCallExpr *)ac->expr)->args[1], ev.slot);
        }
        hmput(p->owners, o->key, o->uses);
    }
    for (ptrdiff_t k = 0; k < hmlen(s.owners); k++) arrfree(s.owners[k].stores);
    hmfree(s.owners);
    arrfree(s.accesses);
    arrfree(s.parents);
    /* Nothing followed: the rule keeps no state for it. */
    return arrlen(p->places) ? p : NULL;
}

/* A generic body is checked once per instance on the same tree: the types
 * on its nodes are those of the last one. */
bool iron_places_generic(const Iron_Node *decl) {
    if (!decl) return false;
    if (decl->kind == IRON_NODE_FUNC_DECL) return ((const Iron_FuncDecl *)decl)->generic_param_count > 0;
    if (decl->kind != IRON_NODE_METHOD_DECL) return false;
    const Iron_MethodDecl *md = (const Iron_MethodDecl *)decl;
    if (md->generic_param_count > 0) return true;
    const Iron_Node *owner = md->owner_sym ? md->owner_sym->decl_node : NULL;
    return !owner || (owner->kind == IRON_NODE_OBJECT_DECL &&
                      ((const Iron_ObjectDecl *)owner)->generic_param_count > 0);
}

int iron_place_count(const Iron_LocalPlaces *p) { return p ? (int)arrlen(p->places) : 0; }

const Iron_Place *iron_place_at(const Iron_LocalPlaces *p, int slot) { return &p->places[slot]; }

/* The stb_ds lookups take the table by lvalue: read through a copy. */
bool iron_place_owner(const Iron_LocalPlaces *p, const Iron_Node *decl) {
    if (!p || !decl || !p->owners) return false;
    OwnerIndex *owners = p->owners;
    return hmgeti(owners, decl) >= 0;
}

unsigned iron_place_owner_uses(const Iron_LocalPlaces *p, const Iron_Node *decl) {
    if (!iron_place_owner(p, decl)) return 0;
    OwnerIndex *owners = p->owners;
    return hmget(owners, decl);
}

int iron_place_store(const Iron_LocalPlaces *p, const Iron_Node *expr) {
    if (!p || !p->stores || !expr) return -1;
    SlotIndex *stores = p->stores;
    ptrdiff_t i = hmgeti(stores, expr);
    return i < 0 ? -1 : stores[i].value;
}

Iron_PlaceEvent iron_place_event(const Iron_LocalPlaces *p, const Iron_Node *expr) {
    Iron_PlaceEvent none = { IRON_PLACE_NO_USE, -1, NULL, NULL };
    if (!p || !p->events || !expr) return none;
    EventIndex *events = p->events;
    ptrdiff_t i = hmgeti(events, expr);
    return i < 0 ? none : events[i].value;
}
