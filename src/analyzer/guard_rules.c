/* Two rules about lock guards that hold with or without the borrow checker
 * (manual 7.3).
 *
 *   E0386  A guard (`MutexGuard`, `RWReadGuard`, `RWWriteGuard`) is held
 *          only by a local, a parameter or a temporary. Its lock is
 *          released where that binding or temporary ends; a guard kept in
 *          a field, an element, a tuple, an optional or a global, or
 *          returned, has no such place (#1342: the lock was never
 *          released, and the next `lock()` blocked forever).
 *
 *   E0387  A lock is not reentrant. Taking one while a guard of it is held
 *          by the same code, a named guard still in scope or an unnamed one
 *          of the same full expression, never returns (#1343). Reported
 *          where both are written and the lock is named the same way: a
 *          `val`, a parameter or a chain of `val` fields of one. Two read
 *          guards of one `RWLock` are not reported.
 *
 * Both walk checked function bodies after type checking. Neither follows
 * calls: a callee that takes a lock its caller holds is not seen. */

#include "analyzer/guard_rules.h"
#include "analyzer/check_reuse.h"

#include "analyzer/thread_safety.h"
#include "analyzer/types.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    const Iron_Node *place;   /* the lock, as it is written */
    Iron_Span        span;    /* where it was taken */
    bool             read;
} Held;

typedef struct {
    Iron_Arena    *arena;
    Iron_DiagList *diags;
    Held          *named;     /* stb_ds: guards held by a `val` in scope */
    Held          *temps;     /* stb_ds: unnamed guards of this full expression */
    const Iron_Node *own_init; /* the `lock()` that initializes a named guard */
    uint32_t       stored_line; /* the last line E0386 was reported on */
    const char    *stored_file;
    const void   **told;      /* stb_ds: objects reported at one of their fields */
} Ctx;

static bool is_named(const Iron_Type *t, const char *name) {
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
           strcmp(t->object.decl->name, name) == 0;
}

static bool is_guard(const Iron_Type *t) {
    return is_named(t, "MutexGuard") || is_named(t, "RWReadGuard") || is_named(t, "RWWriteGuard");
}

/* Does a value of type `t` keep a guard in it, at any depth? A pointer to
 * a guard and a function that is given one keep none. */
static bool holds_guard(const Iron_Type *t, const void ***seen, int depth) {
    if (!t || depth > 32) return false;
    if (is_guard(t)) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE: return holds_guard(t->nullable.inner, seen, depth + 1);
        case IRON_TYPE_ARRAY:    return holds_guard(t->array.elem, seen, depth + 1);
        case IRON_TYPE_RC:       return holds_guard(t->rc.inner, seen, depth + 1);
        case IRON_TYPE_WEAK_RC:  return holds_guard(t->weak_rc.inner, seen, depth + 1);
        case IRON_TYPE_FUNC:     return holds_guard(t->func.return_type, seen, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (holds_guard(t->tuple.elem_types[i], seen, depth + 1)) return true;
            return false;
        case IRON_TYPE_ENUM: {
            const Iron_EnumDecl *ed = t->enu.decl;
            for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
                if ((*seen)[i] == (const void *)t) return false;
            arrput(*seen, (const void *)t);
            if (!ed || !t->enu.variant_payload_types) return false;
            for (int i = 0; i < ed->variant_count; i++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[i];
                for (int k = 0; ev && k < ev->payload_count; k++)
                    if (t->enu.variant_payload_types[i] &&
                        holds_guard(t->enu.variant_payload_types[i][k], seen, depth + 1))
                        return true;
            }
            return false;
        }
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (holds_guard(t->object.elem, seen, depth + 1) ||
                holds_guard(t->object.elem2, seen, depth + 1))
                return true;
            if (!od) return false;
            for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
                if ((*seen)[i] == (const void *)od) return false;
            arrput(*seen, (const void *)od);
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && holds_guard(f->resolved_type ? f->resolved_type : f->field_type_cached,
                                     seen, depth + 1))
                    return true;
            }
            return false;
        }
        default:
            return false;
    }
}

/* A type other than a guard itself that keeps one. */
static bool keeps_guard(const Iron_Type *t) {
    if (!t || is_guard(t)) return false;
    const void **seen = NULL;
    bool hit = holds_guard(t, &seen, 0);
    arrfree(seen);
    return hit;
}

static void report_stored(Ctx *c, Iron_Span span, const char *where) {
    if (c->stored_file == span.filename && c->stored_line == span.line) return;
    c->stored_file = span.filename;
    c->stored_line = span.line;
    char msg[512];
    snprintf(msg, sizeof msg,
             "a lock guard is kept in %s: a guard is held only by a local, a parameter or a "
             "temporary, and releases its lock where that ends",
             where);
    iron_diag_emit(c->diags, c->arena, IRON_DIAG_ERROR, IRON_ERR_GUARD_STORED, span,
                   iron_arena_strdup(c->arena, msg, strlen(msg)),
                   "keep the lock there instead (`Mutex`, `RWLock`) and take the guard where "
                   "it is used");
}

static void report_type(Ctx *c, Iron_Span span, const Iron_Type *t) {
    /* An object that keeps a guard in a field is reported there, once. */
    const Iron_Type *o = t;
    while (o && (o->kind == IRON_TYPE_NULLABLE || o->kind == IRON_TYPE_RC))
        o = o->kind == IRON_TYPE_RC ? o->rc.inner : o->nullable.inner;
    if (o && o->kind == IRON_TYPE_OBJECT)
        for (ptrdiff_t i = 0; i < arrlen(c->told); i++)
            if (c->told[i] == (const void *)o->object.decl) return;
    char where[256];
    snprintf(where, sizeof where, "a value of type `%s`", iron_type_to_string(t, c->arena));
    report_stored(c, span, where);
}

/* ── E0387 ───────────────────────────────────────────────────────────────── */

/* `l`, `p.l`, `p.q.l`: a lock named by a `val`, a parameter or a chain of
 * `val` fields of one, which names the same lock wherever it is written. */
static const Iron_Node *lock_place(const Iron_Node *n) {
    const Iron_Type *t = n ? ((const Iron_ExprNode *)n)->resolved_type : NULL;
    if (t && t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
    /* A `val` handle names one lock as long as it lives (#1405). */
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    if (!is_named(t, "Mutex") && !is_named(t, "RWLock")) return NULL;
    for (const Iron_Node *x = n; x;) {
        if (x->kind == IRON_NODE_FIELD_ACCESS) {
            const Iron_Field *f = iron_thread_field((const Iron_FieldAccess *)x, NULL);
            if (!f || f->is_var) return NULL;
            x = ((const Iron_FieldAccess *)x)->object;
            continue;
        }
        if (x->kind != IRON_NODE_IDENT || !((const Iron_Ident *)x)->resolved_sym) return NULL;
        const Iron_Node *d = ((const Iron_Ident *)x)->resolved_sym->decl_node;
        if (!d) return NULL;
        if (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->binding_count == 0) {
            /* `val m2 = m`, a copy of a handle to a lock, names the lock
             * `m` does (#1405). */
            const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
            const Iron_Type *it = x == n && vd->init ? ((const Iron_ExprNode *)vd->init)->resolved_type : NULL;
            const Iron_Node *from = it && it->kind == IRON_TYPE_RC && !vd->is_global &&
                                    (vd->init->kind == IRON_NODE_IDENT ||
                                     vd->init->kind == IRON_NODE_FIELD_ACCESS)
                                        ? lock_place(vd->init) : NULL;
            return from ? from : n;
        }
        if (d->kind == IRON_NODE_PARAM && !((const Iron_Param *)d)->is_var) return n;
        return NULL;
    }
    return NULL;
}

static bool same_place(const Iron_Node *a, const Iron_Node *b) {
    if (!a || !b || a->kind != b->kind) return false;
    if (a->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *x = ((const Iron_Ident *)a)->resolved_sym;
        const Iron_Symbol *y = ((const Iron_Ident *)b)->resolved_sym;
        return x && y && x->decl_node && x->decl_node == y->decl_node;
    }
    if (a->kind != IRON_NODE_FIELD_ACCESS) return false;
    const Iron_FieldAccess *fa = (const Iron_FieldAccess *)a, *fb = (const Iron_FieldAccess *)b;
    return fa->field && fb->field && strcmp(fa->field, fb->field) == 0 &&
           same_place(fa->object, fb->object);
}

/* `l.lock()`, `l.write()`, `l.read()`: the lock `l`. */
static const Iron_Node *locked_by(const Iron_Node *g, bool *read) {
    if (!g || g->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)g;
    if (!mc->method || mc->arg_count != 0) return NULL;
    *read = strcmp(mc->method, "read") == 0;
    if (!*read && strcmp(mc->method, "lock") != 0 && strcmp(mc->method, "write") != 0) return NULL;
    return lock_place(mc->object);
}

static const char *place_text(Ctx *c, const Iron_Node *p) {
    if (p->kind == IRON_NODE_IDENT) return ((const Iron_Ident *)p)->name;
    const Iron_FieldAccess *fa = (const Iron_FieldAccess *)p;
    const char *left = place_text(c, fa->object);
    size_t n = strlen(left) + strlen(fa->field) + 2;
    char *out = iron_arena_alloc(c->arena, n, 1);
    if (!out) return fa->field;
    snprintf(out, n, "%s.%s", left, fa->field);
    return out;
}

static void took(Ctx *c, const Iron_Node *call, const Iron_Node *place, bool read) {
    const Held *first = NULL;
    for (ptrdiff_t i = 0; !first && i < arrlen(c->named); i++)
        if (!(read && c->named[i].read) && same_place(place, c->named[i].place))
            first = &c->named[i];
    bool unnamed = false;
    for (ptrdiff_t i = 0; !first && i < arrlen(c->temps); i++)
        if (!(read && c->temps[i].read) && same_place(place, c->temps[i].place)) {
            first = &c->temps[i];
            unnamed = true;
        }
    if (first) {
        char msg[512];
        snprintf(msg, sizeof msg,
                 "this takes the lock `%s` while a guard of it is still held: a lock is not "
                 "reentrant, so the program would wait here forever",
                 place_text(c, place));
        iron_diag_emit_labeled(
            c->diags, c->arena, IRON_DIAG_ERROR, IRON_ERR_LOCK_HELD, call->span,
            iron_arena_strdup(c->arena, msg, strlen(msg)), "taken again here", first->span,
            unnamed ? "this guard lives to the end of the whole expression"
                    : "this guard is held until its binding leaves scope",
            NULL,
            unnamed ? "take the guard once (`val g = l.lock()`) and use `g` for both"
                    : "use the guard already held, or end its block before taking the lock again");
    }
    if (call != c->own_init) arrput(c->temps, ((Held){ place, call->span, read }));
}

static void stmt(Ctx *c, Iron_Node *n);

/* A body that runs at another time or on another thread: nothing held here
 * is held there. */
static void apart(Ctx *c, Iron_Node *body) {
    Held *named = c->named, *temps = c->temps;
    c->named = NULL;
    c->temps = NULL;
    stmt(c, body);
    arrfree(c->named);
    arrfree(c->temps);
    c->named = named;
    c->temps = temps;
}

static bool is_statement(const Iron_Node *n) {
    switch ((int)n->kind) {
        case IRON_NODE_BLOCK: case IRON_NODE_IF: case IRON_NODE_WHILE: case IRON_NODE_FOR:
        case IRON_NODE_MATCH: case IRON_NODE_SPAWN: case IRON_NODE_DEFER: case IRON_NODE_IN_ARENA:
        case IRON_NODE_VAL_DECL: case IRON_NODE_VAR_DECL:
            return true;
        default:
            return false;
    }
}

static bool expr_visit(Iron_Visitor *v, Iron_Node *n) {
    Ctx *c = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA) {
        const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)n;
        if (le->body) apart(c, le->body);
        return false;
    }
    if (is_statement(n)) {
        /* A statement inside an expression has full expressions of its
         * own; what this one holds is not compared with them. */
        Held *temps = c->temps;
        c->temps = NULL;
        stmt(c, n);
        arrfree(c->temps);
        c->temps = temps;
        return false;
    }
    switch ((int)n->kind) {
        case IRON_NODE_CALL: case IRON_NODE_CONSTRUCT: case IRON_NODE_ARRAY_LIT:
        case IRON_NODE_RC: case IRON_NODE_HEAP: case IRON_NODE_ENUM_CONSTRUCT:
        case IRON_NODE_METHOD_CALL: {
            const Iron_Type *t = ((const Iron_ExprNode *)n)->resolved_type;
            if (keeps_guard(t)) report_type(c, n->span, t);
            break;
        }
        default:
            break;
    }
    if (n->kind == IRON_NODE_METHOD_CALL) {
        /* The receiver and the arguments run first. */
        bool read = false;
        const Iron_Node *place = locked_by(n, &read);
        if (place) {
            took(c, n, place, read);
            /* The receiver is a name: nothing in it to walk. */
            return false;
        }
    }
    return true;
}

/* One full expression: the unnamed guards in it live to its end. */
static void full(Ctx *c, Iron_Node *e) {
    if (!e) return;
    if (is_statement(e)) {
        stmt(c, e);
        return;
    }
    Held *temps = c->temps;
    c->temps = NULL;
    Iron_Visitor v = { c, expr_visit, NULL };
    iron_ast_walk(e, &v);
    arrfree(c->temps);
    c->temps = temps;
}

static void stmt(Ctx *c, Iron_Node *n) {
    if (!n) return;
    switch ((int)n->kind) {
        case IRON_NODE_BLOCK: {
            const Iron_Block *b = (const Iron_Block *)n;
            ptrdiff_t mark = arrlen(c->named);
            for (int i = 0; i < b->stmt_count; i++) stmt(c, b->stmts[i]);
            if (c->named) arrsetlen(c->named, mark);
            return;
        }
        case IRON_NODE_IF: {
            const Iron_IfStmt *s = (const Iron_IfStmt *)n;
            full(c, s->condition);
            stmt(c, s->body);
            for (int i = 0; i < s->elif_count; i++) {
                full(c, s->elif_conds[i]);
                stmt(c, s->elif_bodies[i]);
            }
            stmt(c, s->else_body);
            return;
        }
        case IRON_NODE_WHILE: {
            const Iron_WhileStmt *s = (const Iron_WhileStmt *)n;
            full(c, s->condition);
            stmt(c, s->body);
            return;
        }
        case IRON_NODE_FOR: {
            const Iron_ForStmt *s = (const Iron_ForStmt *)n;
            full(c, s->iterable);
            full(c, s->pool_expr);
            if (s->is_parallel) apart(c, s->body);
            else stmt(c, s->body);
            return;
        }
        case IRON_NODE_MATCH: {
            const Iron_MatchStmt *s = (const Iron_MatchStmt *)n;
            full(c, s->subject);
            for (int i = 0; i < s->case_count; i++) {
                const Iron_MatchCase *mc = (const Iron_MatchCase *)s->cases[i];
                if (mc) full(c, mc->body);
            }
            full(c, s->else_body);
            return;
        }
        case IRON_NODE_SPAWN: {
            const Iron_SpawnStmt *s = (const Iron_SpawnStmt *)n;
            full(c, s->pool_expr);
            if (s->body) apart(c, s->body);
            return;
        }
        case IRON_NODE_DEFER:
            /* Runs when the scope ends, with whatever is held then. */
            apart(c, ((const Iron_DeferStmt *)n)->expr);
            return;
        case IRON_NODE_IN_ARENA: {
            const Iron_InArenaBlock *s = (const Iron_InArenaBlock *)n;
            full(c, s->arena_expr);
            stmt(c, s->body);
            return;
        }
        case IRON_NODE_VAL_DECL: {
            const Iron_ValDecl *d = (const Iron_ValDecl *)n;
            if (keeps_guard(d->declared_type)) report_type(c, n->span, d->declared_type);
            bool read = false;
            const Iron_Node *place = d->binding_count == 0 ? locked_by(d->init, &read) : NULL;
            const Iron_Node *was = c->own_init;
            if (place) c->own_init = d->init;
            full(c, d->init);
            c->own_init = was;
            if (place) arrput(c->named, ((Held){ place, d->init->span, read }));
            return;
        }
        case IRON_NODE_VAR_DECL: {
            const Iron_VarDecl *d = (const Iron_VarDecl *)n;
            if (keeps_guard(d->declared_type)) report_type(c, n->span, d->declared_type);
            full(c, d->init);
            return;
        }
        default: {
            Held *temps = c->temps;
            c->temps = NULL;
            Iron_Visitor v = { c, expr_visit, NULL };
            iron_ast_walk(n, &v);
            arrfree(c->temps);
            c->temps = temps;
            return;
        }
    }
}

static void body(Ctx *c, Iron_Node *b) {
    if (!b) return;
    stmt(c, b);
    arrfree(c->named);
    arrfree(c->temps);
    c->named = NULL;
    c->temps = NULL;
}

/* The lock types hand out their own guards. */
static bool lock_type_name(const char *name) {
    return name && (strcmp(name, "Mutex") == 0 || strcmp(name, "RWLock") == 0);
}

void iron_guard_rules_check(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags) {
    if (!program) return;
    Ctx c = { .arena = arena, .diags = diags };
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *decl = program->decls[i];
        if (!decl || decl->kind != IRON_NODE_OBJECT_DECL) continue;
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)decl;
        for (int k = 0; k < od->field_count; k++) {
            const Iron_Field *f = (const Iron_Field *)od->fields[k];
            const Iron_Type *t = f ? (f->resolved_type ? f->resolved_type
                                                       : f->field_type_cached) : NULL;
            if (!t) continue;
            const void **seen = NULL;
            if (holds_guard(t, &seen, 0)) {
                char where[256];
                snprintf(where, sizeof where, "the field `%s`", f->name ? f->name : "?");
                report_stored(&c, f->span, where);
                arrput(c.told, (const void *)od);
            }
            arrfree(seen);
        }
    }
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *decl = program->decls[i];
        if (!decl || iron_check_reuse_skip(decl, diags)) continue;
        switch ((int)decl->kind) {
            case IRON_NODE_VAL_DECL: case IRON_NODE_VAR_DECL: {
                const Iron_Type *t = decl->kind == IRON_NODE_VAL_DECL
                                         ? ((const Iron_ValDecl *)decl)->declared_type
                                         : ((const Iron_VarDecl *)decl)->declared_type;
                const void **seen = NULL;
                if (holds_guard(t, &seen, 0)) report_stored(&c, decl->span, "a global");
                arrfree(seen);
                break;
            }
            case IRON_NODE_FUNC_DECL: {
                Iron_FuncDecl *fd = (Iron_FuncDecl *)decl;
                const void **seen = NULL;
                if (holds_guard(fd->resolved_return_type, &seen, 0)) {
                    char where[256];
                    snprintf(where, sizeof where, "the result of `%s`", fd->name ? fd->name : "?");
                    report_stored(&c, fd->return_type ? fd->return_type->span : decl->span, where);
                }
                arrfree(seen);
                body(&c, fd->body);
                break;
            }
            case IRON_NODE_METHOD_DECL: {
                Iron_MethodDecl *md = (Iron_MethodDecl *)decl;
                const void **seen = NULL;
                if (!lock_type_name(md->type_name) &&
                    holds_guard(md->resolved_return_type, &seen, 0)) {
                    char where[256];
                    snprintf(where, sizeof where, "the result of `%s`",
                             md->method_name ? md->method_name : "?");
                    report_stored(&c, md->return_type ? md->return_type->span : decl->span, where);
                }
                arrfree(seen);
                body(&c, md->body);
                break;
            }
            default:
                break;
        }
    }
    arrfree(c.told);
    (void)iron_check_reuse_skip(NULL, diags);
}
