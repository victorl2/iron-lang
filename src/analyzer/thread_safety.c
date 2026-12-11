/* Structural thread safety, shared by type checking and B7. */
#include "analyzer/thread_safety.h"
#include "vendor/stb_ds.h"
#include "hir/stdlib_origin.h"
#include <stdio.h>
#include <string.h>

typedef struct { const Iron_ObjectDecl *key; int value; } DeclMemo;
typedef struct {
    DeclMemo *sendable, *frozen;
    /* Objects entered inside a lock, where a handle is no part: a type met
     * there says nothing about the same type met outside one. */
    DeclMemo *sendable_locked;
    int in_lock;
    const char *writable_field;
    bool allow_ro_ptr, proof;
} Ctx;

static bool is_named_object(const Iron_Type *t, const char *name) {
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
           strcmp(t->object.decl->name, name) == 0;
}

/* The types tasks share on purpose: every operation on them synchronizes. */
bool iron_sync_type(const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name)
        return false;
    const char *filename = t->object.decl->span.filename;
    if (iron_origin_is_library_stub(filename) || iron_stdlib_origin_classify(filename) == 0) return false;
    static const char *const names[] = {
        "Mutex", "RWLock", "Channel", "Arena", "Pool", "AtomicInt", "AtomicBool",
        "AtomicCell", "MutexGuard", "RWReadGuard", "RWWriteGuard", "Task", NULL
    };
    for (int i = 0; names[i]; i++)
        if (strcmp(t->object.decl->name, names[i]) == 0) return true;
    return false;
}

static bool part_of(Ctx *c, const Iron_Type *t, Iron_ThreadPart *out, int depth);

/* Can nothing reached through a shared handle to `t` be written? Every
 * field is a `val`, and so on through the objects it holds by value and
 * the handles in it. A `val` list field cannot grow or shrink (E0235), and
 * a lock or an atomic synchronizes its own writes. */
static bool frozen(Ctx *c, const Iron_Type *t, int depth) {
    if (!t) return true;
    if (depth > 256) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_FUNC: return !c->proof || t->func.is_threadsafe;
        /* A ThreadSafe bound permits objects with var fields: passing one
         * by value is safe, sharing its storage still requires a lock. */
        case IRON_TYPE_INTERFACE:
        case IRON_TYPE_GENERIC_PARAM: return !c->proof;
        case IRON_TYPE_PTR:
        case IRON_TYPE_VIEW:
            return false;
        case IRON_TYPE_RC:       return frozen(c, t->rc.inner, depth + 1);
        case IRON_TYPE_WEAK_RC:  return frozen(c, t->weak_rc.inner, depth + 1);
        case IRON_TYPE_NULLABLE: return frozen(c, t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY:    return false;
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (!frozen(c, t->tuple.elem_types[i], depth + 1)) return false;
            return true;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types) return true;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                if (!ev || !t->enu.variant_payload_types[v]) continue;
                for (int k = 0; k < ev->payload_count; k++)
                    if (!frozen(c, t->enu.variant_payload_types[v][k], depth + 1)) return false;
            }
            return true;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od || iron_sync_type(t)) return true;
            if (is_named_object(t, "Map") || is_named_object(t, "Set")) return false;
            if (!frozen(c, t->object.elem, depth + 1) || !frozen(c, t->object.elem2, depth + 1))
                return false;
            if (hmgeti(c->frozen, od) >= 0) return true;
            hmput(c->frozen, od, 1);
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (!f) continue;
                if (f->is_var || !frozen(c, f->resolved_type, depth + 1)) {
                    if (f->is_var) c->writable_field = f->name;
                    (void)hmdel(c->frozen, od);
                    return false;
                }
            }
            return true;
        }
        default:
            return true;
    }
}

/* An `rc` or `weak rc` handle shares one object between the threads that
 * hold it. That is a race only when the object can be written: a handle to
 * an object, and not to a list, whose fields are all frozen is sendable. */
static bool handle_is_frozen(Ctx *c, const Iron_Type *inner) {
    return inner && inner->kind == IRON_TYPE_OBJECT && inner->object.decl &&
           !inner->object.elem && frozen(c, inner, 0);
}

/* A handle to a lock, a channel, an atomic, an arena or a pool is that
 * object under one more name. Every operation on it synchronizes, whoever
 * holds the handle, so the handle is judged as the object is: a channel
 * goes anywhere, and a lock goes where what it guards may go (#1405). A
 * guard and a task belong to the thread that made them, and stay parts. */
bool iron_sync_handle_target(const Iron_Type *inner) {
    if (!iron_sync_type(inner)) return false;
    return !is_named_object(inner, "MutexGuard") && !is_named_object(inner, "RWReadGuard") &&
           !is_named_object(inner, "RWWriteGuard") && !is_named_object(inner, "Task");
}

static bool part_leaf(Iron_ThreadPart *out, Iron_ThreadPartKind kind, const Iron_Type *t) {
    out->kind = kind;
    out->type = t;
    return true;
}

static bool part_of_object(Ctx *c, const Iron_Type *t, Iron_ThreadPart *out, int depth) {
    const Iron_ObjectDecl *od = t->object.decl;
    if (!od) return false;
    if (iron_sync_type(t) && (is_named_object(t, "Mutex") || is_named_object(t, "RWLock"))) {
        /* The lock guards what it holds, and every object reached from
         * that through `shared` and `weak` handles: all of it is used
         * under a guard, and B7 lets none of it outlive one (6.9.8). */
        int was = c->in_lock;
        c->in_lock = 1;
        bool bad = part_of(c, t->object.elem, out, depth + 1);
        c->in_lock = was;
        return bad;
    }
    if (iron_sync_type(t)) return false;
    /* Box[T], Map[K, V], Set[T]: what they hold. */
    if (t->object.elem && part_of(c, t->object.elem, out, depth + 1)) return true;
    if (t->object.elem2 && part_of(c, t->object.elem2, out, depth + 1)) return true;

    /* A type the question has entered already adds nothing: had it held a
     * part that is not sendable, the question would have ended there. */
    if (c->in_lock) {
        if (hmgeti(c->sendable_locked, od) >= 0) return false;
        hmput(c->sendable_locked, od, 1);
    } else {
        if (hmgeti(c->sendable, od) >= 0) return false;
        hmput(c->sendable, od, 1);
    }
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (!f || !f->resolved_type) continue;
        if (f->is_threadsafe && (f->resolved_type->kind == IRON_TYPE_INTERFACE ||
                                 f->resolved_type->kind == IRON_TYPE_FUNC)) continue;
        int at = out->depth;
        if (at < IRON_THREAD_PATH_MAX_FIELDS) out->fields[at] = f->name;
        out->depth = at + 1;
        if (part_of(c, f->resolved_type, out, depth + 1)) return true;
        out->depth = at;
    }
    return false;
}

/* True when `t` is not sendable; `out` then says why. */
static bool part_of(Ctx *c, const Iron_Type *t, Iron_ThreadPart *out, int depth) {
    if (!t) return false;
    if (depth > 256) return part_leaf(out, IRON_THREAD_PART_OPAQUE, t);
    switch ((int)t->kind) {
        case IRON_TYPE_PTR:
            /* An unchecked pointer is the raw memory rule's (E0374). */
            if (t->ptr.is_unchecked) return false;
            if (c->allow_ro_ptr) return false;   /* every checked *T is read-only */
            return part_leaf(out, IRON_THREAD_PART_POINTER, t);
        case IRON_TYPE_VIEW:     return part_leaf(out, IRON_THREAD_PART_VIEW, t);
        case IRON_TYPE_RC:
            if (c->in_lock || iron_sync_handle_target(t->rc.inner))
                return part_of(c, t->rc.inner, out, depth + 1);
            return handle_is_frozen(c, t->rc.inner) ? false : part_leaf(out, IRON_THREAD_PART_RC, t);
        case IRON_TYPE_WEAK_RC:
            if (c->in_lock || iron_sync_handle_target(t->weak_rc.inner))
                return part_of(c, t->weak_rc.inner, out, depth + 1);
            return handle_is_frozen(c, t->weak_rc.inner) ? false : part_leaf(out, IRON_THREAD_PART_WEAK, t);
        case IRON_TYPE_NULLABLE: return part_of(c, t->nullable.inner, out, depth + 1);
        case IRON_TYPE_ARRAY:    return part_of(c, t->array.elem, out, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (part_of(c, t->tuple.elem_types[i], out, depth + 1)) return true;
            return false;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types) return false;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                if (!ev || !t->enu.variant_payload_types[v]) continue;
                for (int k = 0; k < ev->payload_count; k++)
                    if (part_of(c, t->enu.variant_payload_types[v][k], out, depth + 1))
                        return true;
            }
            return false;
        case IRON_TYPE_FUNC:
            return c->proof && !t->func.is_threadsafe && part_leaf(out, IRON_THREAD_PART_OPAQUE, t);
        case IRON_TYPE_INTERFACE:
            return c->proof && (!t->interface.decl || !t->interface.decl->is_threadsafe) &&
                   part_leaf(out, IRON_THREAD_PART_OPAQUE, t);
        case IRON_TYPE_GENERIC_PARAM:
            return c->proof && !t->generic_param.is_threadsafe && part_leaf(out, IRON_THREAD_PART_OPAQUE, t);
        case IRON_TYPE_OBJECT:
            return part_of_object(c, t, out, depth);
        default:
            return false;
    }
}

bool iron_thread_unsafe_type(const Iron_Type *t, bool allow_ro_ptr, bool require_proof, Iron_ThreadPart *out) {
    Ctx state = { .allow_ro_ptr = allow_ro_ptr, .proof = require_proof };
    Ctx *c = &state;
    memset(out, 0, sizeof(*out));
    bool bad = part_of(c, t, out, 0);
    /* What was entered belongs to this question alone. The answer for an
     * object depends on whether the task is awaited (a read-only pointer
     * is then let through) and, inside a cycle, on where the walk came in:
     * neither holds for the next question. */
    out->writable_field = c->writable_field;
    hmfree(c->frozen);
    hmfree(c->sendable);
    hmfree(c->sendable_locked);
    return bad;
}

/* "its field `a.b` is a checked pointer (`*Int`)" */
void iron_describe_thread_part(Iron_Arena *arena, const Iron_ThreadPart *p, char *buf, size_t n) {
    char where[160] = "it";
    if (p->depth > 0) {
        size_t at = (size_t)snprintf(where, sizeof(where), "its field `");
        int shown = p->depth < IRON_THREAD_PATH_MAX_FIELDS ? p->depth : IRON_THREAD_PATH_MAX_FIELDS;
        for (int i = 0; i < shown && at < sizeof(where); i++)
            at += (size_t)snprintf(where + at, sizeof(where) - at, "%s%s", i ? "." : "",
                                   p->fields[i] ? p->fields[i] : "?");
        if (at < sizeof(where)) snprintf(where + at, sizeof(where) - at, "`");
    }
    const char *type = iron_type_to_string(p->type, arena);
    if (p->writable_field) {
        snprintf(buf, n, "%s is a `%s`, which has the `var` field `%s`", where, type, p->writable_field);
        return;
    }
    if (p->kind == IRON_THREAD_PART_OPAQUE) {
        snprintf(buf, n, "%s has type `%s` without a thread-safety guarantee", where, type);
        return;
    }
    const char *what = p->kind == IRON_THREAD_PART_POINTER ? "a checked pointer"
                     : p->kind == IRON_THREAD_PART_VIEW    ? "a view"
                     : p->kind == IRON_THREAD_PART_RC      ? "a `shared` handle to a value both can write"
                                               : "a `weak` handle to a value both can write";
    snprintf(buf, n, "%s is %s (`%s`)", where, what, type ? type : "?");
}

const Iron_Field *iron_thread_field(const Iron_FieldAccess *access, const char **owner) {
    const Iron_Type *t = access->object ? ((Iron_ExprNode *)access->object)->resolved_type : NULL;
    if (t && t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !access->field) return NULL;
    const Iron_ObjectDecl *od = t->object.decl;
    if (owner) *owner = od->name;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *field = (Iron_Field *)od->fields[i];
        if (field->name && strcmp(field->name, access->field) == 0) return field;
    }
    return NULL;
}

static const Iron_Node *initializer(const Iron_Symbol *sym) {
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (d && d->kind == IRON_NODE_VAL_DECL) return ((const Iron_ValDecl *)d)->init;
    if (d && d->kind == IRON_NODE_VAR_DECL) return ((const Iron_VarDecl *)d)->init;
    return NULL;
}

static bool unsafe_value(const Iron_Node *value, bool proof, Iron_Arena *arena,
                         char *why, size_t size, unsigned depth) {
    if (!value || value->kind == IRON_NODE_SPAWN) return false;
    if (depth > 128) {
        snprintf(why, size, "the capture's type cannot be proved thread-safe");
        return proof;
    }
    const Iron_Type *type = ((const Iron_ExprNode *)value)->resolved_type;
    if (value->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_Field *field = iron_thread_field((const Iron_FieldAccess *)value, NULL);
        if (field && field->is_threadsafe) return false;
    }
    if (value->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)value)->resolved_sym;
        if (sym && sym->sym_kind == IRON_SYM_FUNCTION) return false;
        const Iron_Node *init = initializer(sym);
        if (init && (init->kind == IRON_NODE_HEAP ||
                     (type && type->kind == IRON_TYPE_FUNC && !sym->is_mutable)))
            return unsafe_value(init, proof, arena, why, size, depth + 1);
    }
    if (value->kind == IRON_NODE_HEAP) {
        snprintf(why, size, "it is a `heap` value");
        return true;
    }
    if (value->kind == IRON_NODE_LAMBDA) {
        const Iron_LambdaExpr *lambda = (const Iron_LambdaExpr *)value;
        for (int i = 0; i < lambda->capture_count; i++) {
            const Iron_CaptureEntry *cap = &lambda->captures[i];
            if (cap->is_mutable) {
                snprintf(why, size, "this closure captures the `var` `%s`", cap->name);
                return true;
            }
            const Iron_Node *init = initializer(cap->sym);
            Iron_ThreadPart part;
            if (init && init->kind == IRON_NODE_HEAP) {
                snprintf(why, size, "this closure captures the `heap` value `%s`", cap->name);
                return true;
            }
            if (init && cap->type && cap->type->kind == IRON_TYPE_FUNC) {
                if (unsafe_value(init, proof, arena, why, size, depth + 1)) return true;
                continue;
            }
            if (iron_thread_unsafe_type(cap->type, false, proof, &part)) {
                if (part.kind == IRON_THREAD_PART_POINTER && !part.depth)
                    snprintf(why, size, "this closure captures the pointer `%s`", cap->name);
                else {
                    char detail[320];
                    iron_describe_thread_part(arena, &part, detail, sizeof(detail));
                    snprintf(why, size, "this closure captures `%s`: %s", cap->name, detail);
                }
                return true;
            }
        }
        return false;
    }
    Iron_ThreadPart part;
    if (!iron_thread_unsafe_type(type, false, proof, &part)) return false;
    iron_describe_thread_part(arena, &part, why, size);
    return true;
}

bool iron_thread_unsafe_value(const Iron_Node *value, bool proof, Iron_Arena *arena,
                              char *why, size_t size) {
    return unsafe_value(value, proof, arena, why, size, 0);
}

static void promise_error(Iron_Arena *arena, Iron_DiagList *diags, Iron_Span at, const char *msg) {
    iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_THREADSAFE, at,
                   iron_arena_strdup(arena, msg, strlen(msg)), NULL);
}

const char *iron_thread_interface(const Iron_ObjectDecl *od, Iron_Scope *scope) {
    for (int i = 0; i < od->implements_count; i++) {
        Iron_Symbol *sym = iron_scope_lookup(scope, od->implements_names[i]);
        if (sym && sym->decl_node && sym->decl_node->kind == IRON_NODE_INTERFACE_DECL &&
            ((Iron_InterfaceDecl *)sym->decl_node)->is_threadsafe)
            return od->implements_names[i];
    }
    return NULL;
}

void iron_thread_check_declarations(Iron_Program *program, Iron_Scope *scope, Iron_Arena *arena,
                                Iron_DiagList *diags) {
    char why[400], msg[768];
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *decl = program->decls[i];
        if (decl && decl->kind == IRON_NODE_INTERFACE_DECL) {
            const char *name = ((Iron_InterfaceDecl *)decl)->name;
            if (name && strcmp(name, "ThreadSafe") == 0)
                promise_error(arena, diags, decl->span, "`ThreadSafe` is a built-in type parameter constraint");
        }
        if (!decl || decl->kind != IRON_NODE_OBJECT_DECL) continue;
        Iron_ObjectDecl *od = (Iron_ObjectDecl *)decl;
        for (int j = 0; j < od->implements_count; j++)
            if (strcmp(od->implements_names[j], "ThreadSafe") == 0)
                promise_error(arena, diags, decl->span,
                              "`ThreadSafe` is a built-in constraint; write `threadsafe object`");
        const char *iface = iron_thread_interface(od, scope);
        if (!iface && !od->is_threadsafe) continue;
        Iron_Type type = { .kind = IRON_TYPE_OBJECT, .object.decl = od };
        Iron_ThreadPart part;
        if (!iron_thread_unsafe_type(&type, false, true, &part)) continue;
        iron_describe_thread_part(arena, &part, why, sizeof(why));
        Iron_Span at = decl->span;
        if (iface) snprintf(msg, sizeof(msg), "`%s` implements `threadsafe interface %s`, but %s",
                            od->name, iface, why);
        else {
            snprintf(msg, sizeof(msg), "`%s` is declared `threadsafe`, but %s", od->name, why);
            for (int j = 0; part.depth && j < od->field_count; j++) {
                Iron_Field *field = (Iron_Field *)od->fields[j];
                if (field->name == part.fields[0]) at = field->span;
            }
        }
        promise_error(arena, diags, at, msg);
    }
}

void iron_thread_check_stores(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags) {
    char why[400], msg[768];
    for (Iron_ThreadSafetyCheck *c = program->thread_checks; c; c = c->next) {
        if (!iron_thread_unsafe_value(c->value, true, arena, why, sizeof(why))) continue;
        if (c->field)
            snprintf(msg, sizeof(msg), "the field `%s.%s` is `threadsafe`, but %s",
                     c->owner, c->field->name, why);
        else snprintf(msg, sizeof(msg), "a `threadsafe` function value is required, but %s", why);
        promise_error(arena, diags, c->value->span, msg);
    }
}
