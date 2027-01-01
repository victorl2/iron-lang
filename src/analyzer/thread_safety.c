/* Structural thread safety, shared by type checking and B7. */
#include "analyzer/thread_safety.h"
#include "vendor/stb_ds.h"
#include "hir/stdlib_origin.h"
#include <stdio.h>
#include <string.h>

typedef struct { const Iron_ObjectDecl *key; int value; } DeclMemo;
typedef struct {
    DeclMemo *sendable;
    /* The objects `frozen` has entered, by how it asked: [own_kept][in_table]. */
    DeclMemo *frozen[2][2];
    /* Objects entered inside a lock, where a handle is no part: a type met
     * there says nothing about the same type met outside one. */
    DeclMemo *sendable_locked;
    int in_lock;
    const char *writable_field;
    const char *native;       /* the type native_state answered yes for */
    bool allow_ro_ptr, proof;
    /* The first pass of a question looks only for what no ordering of the
     * threads makes safe (a pointer, a view, hidden state): a handle is
     * looked through, and nothing behind one but hidden state counts. */
    bool flat;
    int behind_handle;
    /* Only: does the type hold a checked pointer, behind a handle too? */
    bool only_ptr;
    /* Only: does the type hold a function or interface value at all? */
    bool may_hide;
    /* frozen: the value is used through an interface with no method that
     * writes `self`, so what it stores itself is only read, whatever `var`
     * fields it has. What it reaches through a handle has other names. */
    bool own_kept;
    /* frozen: inside an element of a list, a map or a set. */
    bool in_table;
    /* frozen: an interface or a function value is taken for one that writes
     * nothing (iron_thread_written_by_value). */
    bool skip_writers;
} Ctx;

/* ── What a value hides (#1467) ──────────────────────────────────────────── */

typedef struct {
    const Iron_Type *fn;      /* a function type; or */
    const char *iface;        /* an interface, by name */
    const char *why;
    bool pointer;             /* what is hidden is a checked pointer */
} HiddenPart;

static _Thread_local HiddenPart *g_hidden_parts;   /* stb_ds */
static _Thread_local bool g_hidden_parts_on;
/* The table is made when it is first asked: most functions never ask. */
static _Thread_local const Iron_Program *g_hidden_program;
static _Thread_local Iron_Arena *g_hidden_arena;
static void hidden_parts_make(void);

static const HiddenPart *hidden_find(const Iron_Type *t, bool pointer) {
    if (g_hidden_program && !g_hidden_parts_on) hidden_parts_make();
    if (!g_hidden_parts_on || !t) return NULL;
    for (ptrdiff_t i = 0; i < arrlen(g_hidden_parts); i++) {
        const HiddenPart *h = &g_hidden_parts[i];
        if (pointer && !h->pointer) continue;
        if (t->kind == IRON_TYPE_FUNC) {
            if (!h->fn) continue;
            /* The promise is not part of what the value is. */
            if (h->fn == t || iron_type_same_value(h->fn, t)) return h;
        } else if (t->kind == IRON_TYPE_INTERFACE) {
            if (h->iface && t->interface.decl && t->interface.decl->name &&
                strcmp(h->iface, t->interface.decl->name) == 0)
                return h;
        }
    }
    return NULL;
}

static const HiddenPart *hidden_part(const Iron_Type *t) { return hidden_find(t, false); }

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
        "Mutex", "RWLock", "Channel", "Arena", "Pool", "TaskGroup", "AtomicInt", "AtomicBool",
        "AtomicCell", "MutexGuard", "RWReadGuard", "RWWriteGuard", "Task", NULL
    };
    for (int i = 0; names[i]; i++)
        if (strcmp(t->object.decl->name, names[i]) == 0) return true;
    return false;
}

static bool part_of(Ctx *c, const Iron_Type *t, Iron_ThreadPart *out, int depth);

static bool is_table(const Iron_Type *t) {
    return is_named_object(t, "Map") || is_named_object(t, "Set");
}

/* What a `shared [T]` shares: the object src/stdlib/list.iron keeps the list
 * in. Its one field is a `val`, and the list in it is changed all the same,
 * through the handle (`h.push(1)`). */
static bool is_shared_list(const Iron_ObjectDecl *od) {
    return od->name && strncmp(od->name, "__RcList", 8) == 0;
}

/* May the object behind a function or an interface value of this type be
 * written? (writers_make) */
static bool writer_part(const Ctx *c, const Iron_Type *t);

static void frozen_free(Ctx *c) {
    for (int i = 0; i < 4; i++) hmfree(c->frozen[i / 2][i % 2]);
}

/* A type of the standard library whose fields say nothing of what its
 * methods write: they hold a number, and the state it stands for is in C.
 * It counts as written, like an object with a `var` field, unless its
 * declaration says `threadsafe object`: there the C code locks its own
 * state, and any thread may use it (#4177). tests/integration/
 * native_state_matrix.py names every such type and its answer.
 *
 * Tensors, modules, optimizers and the others of iron_thread_native_decl are
 * no part of this: some of their methods write and others do not, tasks that
 * compute with one model are ordinary code, and borrow_tensors.c asks what
 * each side does with them, in a list too (#4184). */
static bool native_state(const Ctx *c, const Iron_ObjectDecl *od) {
    if (!od->name || od->is_threadsafe || !iron_origin_is_standard(od->span.filename)) return false;
    if (iron_thread_native_decl(od)) return false;
    if (c->in_table && od->is_nocopy) return true;
    static const char *const names[] = { "handle", "fd", "raw", "map", NULL };
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (!f || !f->name || !f->resolved_type || f->resolved_type->kind != IRON_TYPE_INT) continue;
        if (f->name[0] == '_') return true;
        for (int k = 0; names[k]; k++)
            if (strcmp(f->name, names[k]) == 0) return true;
    }
    return false;
}

/* Can nothing reached through a shared handle to `t` be written? Every
 * field is a `val`, and so on through the objects it holds by value and
 * the handles in it. A list, a map or a set kept in a `val` can neither
 * grow, shrink nor have an element assigned (E0235, E0267), under any name:
 * it is written only where its elements are (#1839). One behind a handle of
 * its own is written through that handle. A lock or an atomic synchronizes
 * its own writes. */
static bool frozen(Ctx *c, const Iron_Type *t, int depth) {
    if (!t) return true;
    if (depth > 256) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_FUNC:
            if (t->func.is_threadsafe) return true;
            return !c->proof && !hidden_part(t) && !writer_part(c, t);
        /* A ThreadSafe bound permits objects with var fields: passing one
         * by value is safe, sharing its storage still requires a lock. So a
         * `threadsafe` interface is asked what implements it, too (#4169). */
        case IRON_TYPE_INTERFACE:
            if (c->proof || writer_part(c, t)) return false;
            return (t->interface.decl && t->interface.decl->is_threadsafe) || !hidden_part(t);
        case IRON_TYPE_GENERIC_PARAM: return !c->proof;
        case IRON_TYPE_PTR:
        case IRON_TYPE_VIEW:
            return false;
        case IRON_TYPE_RC:
        case IRON_TYPE_WEAK_RC: {
            const Iron_Type *in = t->kind == IRON_TYPE_RC ? t->rc.inner : t->weak_rc.inner;
            const Iron_Type *held = in;
            while (held && held->kind == IRON_TYPE_NULLABLE) held = held->nullable.inner;
            if (held && (held->kind == IRON_TYPE_ARRAY || is_table(held))) return false;
            const bool own = c->own_kept;
            c->own_kept = false;
            const bool ok = frozen(c, in, depth + 1);
            c->own_kept = own;
            return ok;
        }
        case IRON_TYPE_NULLABLE: return frozen(c, t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY: {
            const bool was = c->in_table;
            c->in_table = true;
            const bool ok = frozen(c, t->array.elem, depth + 1);
            c->in_table = was;
            return ok;
        }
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
            if (!od) return true;
            if (iron_sync_type(t)) {
                /* A lock synchronizes its own writes, and guards what it
                 * holds only when that may be shared under a lock: not a
                 * pointer, a view or hidden state (#1419). */
                if (!is_named_object(t, "Mutex") && !is_named_object(t, "RWLock")) return true;
                Iron_ThreadPart held;
                memset(&held, 0, sizeof(held));
                int was = c->in_lock;
                c->in_lock = 1;
                bool bad = part_of(c, t->object.elem, &held, depth + 1);
                c->in_lock = was;
                return !bad;
            }
            const bool was_table = c->in_table;
            c->in_table |= is_table(t);
            const bool held = frozen(c, t->object.elem, depth + 1) && frozen(c, t->object.elem2, depth + 1);
            c->in_table = was_table;
            if (!held) return false;
            if (is_table(t)) return true;
            if (is_shared_list(od)) return false;
            if (native_state(c, od)) {
                c->native = od->name;
                return false;
            }
            DeclMemo **met = &c->frozen[c->own_kept][c->in_table];
            if (hmgeti(*met, od) >= 0) return true;
            hmput(*met, od, 1);
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (!f) continue;
                const bool written = f->is_var && !c->own_kept;
                if (written || !frozen(c, f->resolved_type, depth + 1)) {
                    if (written) c->writable_field = f->name;
                    (void)hmdel(*met, od);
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
 * an object, and not to a list, a map or a set, whose fields are all frozen
 * is sendable. */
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
            if (t->ptr.is_unchecked || c->may_hide) return false;
            if (c->allow_ro_ptr) return false;   /* every checked *T is read-only */
            if (c->flat && c->behind_handle) return false;
            return part_leaf(out, IRON_THREAD_PART_POINTER, t);
        case IRON_TYPE_VIEW:
            if (c->only_ptr) return false;
            if (c->may_hide || (c->flat && c->behind_handle)) return false;
            return part_leaf(out, IRON_THREAD_PART_VIEW, t);
        case IRON_TYPE_RC:
        case IRON_TYPE_WEAK_RC: {
            const Iron_Type *in = t->kind == IRON_TYPE_RC ? t->rc.inner : t->weak_rc.inner;
            if (c->only_ptr || c->in_lock || iron_sync_handle_target(in)) return part_of(c, in, out, depth + 1);
            if (c->flat) {
                c->behind_handle++;
                bool bad = part_of(c, in, out, depth + 1);
                c->behind_handle--;
                return bad;
            }
            return handle_is_frozen(c, in)
                       ? false
                       : part_leaf(out, t->kind == IRON_TYPE_RC ? IRON_THREAD_PART_RC : IRON_THREAD_PART_WEAK, t);
        }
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
        case IRON_TYPE_FUNC: {
            if (t->func.is_threadsafe) return false;
            if (c->proof || c->may_hide) return part_leaf(out, IRON_THREAD_PART_OPAQUE, t);
            const HiddenPart *h = hidden_find(t, c->only_ptr);
            if (!h) return false;
            out->hidden = h->why;
            return part_leaf(out, IRON_THREAD_PART_HIDDEN, t);
        }
        case IRON_TYPE_INTERFACE: {
            if (t->interface.decl && t->interface.decl->is_threadsafe) return false;
            if (c->proof || c->may_hide) return part_leaf(out, IRON_THREAD_PART_OPAQUE, t);
            const HiddenPart *h = hidden_find(t, c->only_ptr);
            if (!h) return false;
            out->hidden = h->why;
            return part_leaf(out, IRON_THREAD_PART_HIDDEN, t);
        }
        case IRON_TYPE_GENERIC_PARAM:
            return c->proof && !t->generic_param.is_threadsafe && part_leaf(out, IRON_THREAD_PART_OPAQUE, t);
        case IRON_TYPE_OBJECT:
            return part_of_object(c, t, out, depth);
        default:
            return false;
    }
}

/* A part of `t` that no ordering of the threads makes safe. */
static bool flat_part(const Iron_Type *t, Iron_ThreadPart *out) {
    Ctx state = { .flat = true };
    memset(out, 0, sizeof(*out));
    bool bad = part_of(&state, t, out, 0);
    frozen_free(&state);
    hmfree(state.sendable);
    hmfree(state.sendable_locked);
    return bad;
}

/* Does a value of `t` hold a checked pointer, anywhere the turns of a
 * parallel `for` reach from it, behind a handle and in a closure or an
 * interface value too (#2429)? */
bool iron_thread_holds_pointer(const Iron_Type *t, Iron_ThreadPart *out) {
    Ctx state = { .only_ptr = true };
    memset(out, 0, sizeof(*out));
    bool found = part_of(&state, t, out, 0) &&
                 (out->kind == IRON_THREAD_PART_POINTER || out->kind == IRON_THREAD_PART_HIDDEN);
    frozen_free(&state);
    hmfree(state.sendable);
    hmfree(state.sendable_locked);
    return found;
}

/* Does a value of `t` hold a function or an interface value that is not
 * promised thread-safe, anywhere in it? What the type alone says, whatever
 * the program's closures are: the facts a function's summary keeps may ask
 * no more than this. */
bool iron_thread_may_hide(const Iron_Type *t) {
    Ctx state = { .flat = true, .may_hide = true };
    Iron_ThreadPart part;
    memset(&part, 0, sizeof(part));
    bool found = part_of(&state, t, &part, 0);
    frozen_free(&state);
    hmfree(state.sendable);
    hmfree(state.sendable_locked);
    return found;
}

typedef struct {
    Iron_Arena *arena;
    bool changed;
} HiddenScan;

static void hidden_add(HiddenScan *k, const Iron_Type *fn, const char *iface, const char *why, bool pointer) {
    HiddenPart h = { fn, iface, k->arena && why ? iron_arena_strdup(k->arena, why, strlen(why)) : NULL, pointer };
    arrput(g_hidden_parts, h);
    k->changed = true;
}

static bool hidden_lambda_visit(Iron_Visitor *v, Iron_Node *n) {
    HiddenScan *k = v->ctx;
    if (n->kind != IRON_NODE_LAMBDA) return true;
    const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)n;
    const Iron_Type *ft = le->resolved_type;
    if (!ft || ft->kind != IRON_TYPE_FUNC || hidden_find(ft, true)) return true;
    const bool known = hidden_part(ft) != NULL;
    char why[480], detail[320];
    for (int i = 0; i < le->capture_count; i++) {
        const Iron_CaptureEntry *cap = &le->captures[i];
        Iron_ThreadPart part;
        const Iron_Type *ct = cap->type ? cap->type : cap->sym ? cap->sym->type : NULL;
        if (iron_thread_holds_pointer(ct, &part)) {
            detail[0] = '\0';
            if (k->arena) iron_describe_thread_part(k->arena, &part, detail, sizeof(detail));
            snprintf(why, sizeof(why), "a closure of that type captures `%s` (line %u): %s", cap->name,
                     (unsigned)n->span.line, detail);
            hidden_add(k, ft, NULL, why, true);
            return true;
        }
    }
    for (int i = 0; !known && i < le->capture_count; i++) {
        const Iron_CaptureEntry *cap = &le->captures[i];
        const Iron_Node *d = cap->sym ? cap->sym->decl_node : NULL;
        const Iron_Node *init = d && d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->init
                              : d && d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->init : NULL;
        Iron_ThreadPart part;
        if (cap->is_mutable)
            snprintf(why, sizeof(why), "a closure of that type captures the `var` `%s` (line %u)",
                     cap->name, (unsigned)n->span.line);
        else if (init && init->kind == IRON_NODE_HEAP)
            snprintf(why, sizeof(why), "a closure of that type captures the `heap` value `%s` (line %u)",
                     cap->name, (unsigned)n->span.line);
        else if (flat_part(cap->type ? cap->type : cap->sym ? cap->sym->type : NULL, &part)) {
            /* (no arena: only which types hide something is wanted) */
            detail[0] = '\0';
            if (k->arena) iron_describe_thread_part(k->arena, &part, detail, sizeof(detail));
            snprintf(why, sizeof(why), "a closure of that type captures `%s` (line %u): %s", cap->name,
                     (unsigned)n->span.line, detail);
        } else
            continue;
        hidden_add(k, ft, NULL, why, false);
        break;
    }
    return true;
}

static void writers_free(void);

void iron_thread_hidden_free(void) {
    writers_free();
    arrfree(g_hidden_parts);
    g_hidden_parts = NULL;
    g_hidden_parts_on = false;
    g_hidden_program = NULL;
    g_hidden_arena = NULL;
}

void iron_thread_hidden_build(const Iron_Program *program, Iron_Arena *arena) {
    iron_thread_hidden_free();
    g_hidden_program = program;
    g_hidden_arena = arena;
}

static void hidden_parts_make(void) {
    const Iron_Program *program = g_hidden_program;
    Iron_Arena *arena = g_hidden_arena;
    g_hidden_parts_on = true;
    HiddenScan k = { arena, false };
    int total = program->decl_count + program->prelude_decl_count;
    /* A capture may itself be a closure, and a field an interface value:
     * until nothing is added. */
    for (int pass = 0; pass < 16; pass++) {
        k.changed = false;
        for (int i = 0; i < total; i++) {
            Iron_Node *d = program->decls[i];
            if (!d) continue;
            if (d->kind == IRON_NODE_OBJECT_DECL) {
                const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
                if (od->implements_count <= 0 || od->is_threadsafe) continue;
                Iron_Type self = { .kind = IRON_TYPE_OBJECT, .object.decl = (Iron_ObjectDecl *)d };
                Iron_ThreadPart part;
                const bool pointer = iron_thread_holds_pointer(&self, &part);
                if (!pointer && !flat_part(&self, &part)) continue;
                char why[480], detail[320];
                detail[0] = '\0';
                if (arena) iron_describe_thread_part(arena, &part, detail, sizeof(detail));
                snprintf(why, sizeof(why), "`%s` implements it: %s", od->name ? od->name : "?", detail);
                for (int j = 0; j < od->implements_count; j++) {
                    const char *name = od->implements_names[j];
                    bool had = false;
                    for (ptrdiff_t h = 0; name && h < arrlen(g_hidden_parts); h++)
                        had |= g_hidden_parts[h].iface && strcmp(g_hidden_parts[h].iface, name) == 0 &&
                               (g_hidden_parts[h].pointer || !pointer);
                    if (name && !had) hidden_add(&k, NULL, name, why, pointer);
                }
            } else if (d->kind == IRON_NODE_FUNC_DECL || d->kind == IRON_NODE_METHOD_DECL) {
                Iron_Visitor v = { &k, hidden_lambda_visit, NULL };
                iron_ast_walk(d, &v);
            }
        }
        if (!k.changed) break;
    }
}

/* ── What a value may write (#4169) ─────────────────────────────────────── */

/* The interfaces some implementing type of which can be written once it is
 * shared (a `var` field, or a handle to an object with one), and the function
 * types some closure of which holds such an object. The type of the value
 * says nothing of either. */
typedef struct {
    const Iron_Type *fn;
    const char *iface;
    bool in_table;            /* only when asked inside a list, a map or a set */
} Writer;

static _Thread_local Writer *g_writers;   /* stb_ds */
static _Thread_local bool g_writers_on;

static void writers_free(void) {
    arrfree(g_writers);
    g_writers = NULL;
    g_writers_on = false;
}

static bool writer_find(const Iron_Type *t, bool in_table) {
    const bool fn = t->kind == IRON_TYPE_FUNC;
    const char *name = !fn && t->interface.decl ? t->interface.decl->name : NULL;
    for (ptrdiff_t i = 0; i < arrlen(g_writers); i++) {
        const Writer *w = &g_writers[i];
        if (w->in_table && !in_table) continue;
        if (fn ? w->fn && (w->fn == t || iron_type_equals(w->fn, t))
               : w->iface && name && strcmp(w->iface, name) == 0)
            return true;
    }
    return false;
}

static bool shared_unwritten(const Iron_Type *t, bool own_kept, bool in_table) {
    Ctx state = { .own_kept = own_kept, .in_table = in_table };
    bool ok = frozen(&state, t, 0);
    frozen_free(&state);
    hmfree(state.sendable);
    hmfree(state.sendable_locked);
    return ok;
}

typedef struct {
    bool in_table, changed;
} WriterScan;

static bool writer_lambda_visit(Iron_Visitor *v, Iron_Node *n) {
    WriterScan *k = v->ctx;
    if (n->kind != IRON_NODE_LAMBDA) return true;
    const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)n;
    const Iron_Type *ft = le->resolved_type;
    if (!ft || ft->kind != IRON_TYPE_FUNC || writer_find(ft, k->in_table)) return true;
    for (int i = 0; i < le->capture_count; i++) {
        const Iron_CaptureEntry *cap = &le->captures[i];
        /* (what a closure holds of a `val` is a copy it cannot write) */
        if (shared_unwritten(cap->type ? cap->type : cap->sym ? cap->sym->type : NULL, !cap->is_mutable, k->in_table))
            continue;
        arrput(g_writers, ((Writer){ ft, NULL, k->in_table }));
        k->changed = true;
        break;
    }
    return true;
}

/* Does no method of the interface write `self`? */
static bool only_reads_self(const Iron_Program *program, const char *iface) {
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_INTERFACE_DECL) continue;
        const Iron_InterfaceDecl *id = (const Iron_InterfaceDecl *)d;
        if (!id->name || strcmp(id->name, iface) != 0) continue;
        for (int m = 0; m < id->method_count; m++) {
            const Iron_Node *sig = id->method_sigs[m];
            if (!sig || sig->kind != IRON_NODE_FUNC_DECL) return false;
            const Iron_FuncDecl *fd = (const Iron_FuncDecl *)sig;
            if (!fd->is_static && !fd->is_readonly && !fd->is_pure) return false;
        }
        return true;
    }
    return false;
}

/* Until nothing is added: a field may itself be an interface value, and a
 * capture a closure. Each pass but the last adds a type of the program. */
static void writers_make(void) {
    const Iron_Program *program = g_hidden_program;
    int total = program->decl_count + program->prelude_decl_count;
    g_writers_on = true;
    WriterScan k = { false, true };
    while (k.changed) {
        k.changed = false;
        for (int i = 0; i < 2 * total; i++) {
            Iron_Node *d = program->decls[i / 2];
            if (!d) continue;
            k.in_table = i % 2;
            if (d->kind == IRON_NODE_FUNC_DECL || d->kind == IRON_NODE_METHOD_DECL) {
                Iron_Visitor v = { &k, writer_lambda_visit, NULL };
                iron_ast_walk(d, &v);
            }
            if (d->kind != IRON_NODE_OBJECT_DECL) continue;
            const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
            Iron_Type self = { .kind = IRON_TYPE_OBJECT, .object.decl = (Iron_ObjectDecl *)d };
            if (od->implements_count <= 0 || shared_unwritten(&self, false, k.in_table)) continue;
            const bool own_only = shared_unwritten(&self, true, k.in_table);
            for (int j = 0; j < od->implements_count; j++) {
                const char *name = od->implements_names[j];
                bool had = !name;
                for (ptrdiff_t w = 0; !had && w < arrlen(g_writers); w++)
                    had = g_writers[w].iface && strcmp(g_writers[w].iface, name) == 0 &&
                          (k.in_table || !g_writers[w].in_table);
                if (had || (own_only && only_reads_self(program, name))) continue;
                arrput(g_writers, ((Writer){ NULL, name, k.in_table }));
                k.changed = true;
            }
        }
    }
}

static bool writer_part(const Ctx *c, const Iron_Type *t) {
    if (c->skip_writers) return false;
    if (!g_hidden_program) return true;   /* nothing says what it holds */
    if (!g_writers_on) writers_make();
    return writer_find(t, c->in_table);
}

static uint64_t hidden_hash_mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}

static uint64_t hidden_hash_type(const Iron_Type *t, int depth) {
    if (!t || depth > 16) return 7;
    uint64_t h = hidden_hash_mix(0x53, (uint64_t)t->kind);
    switch ((int)t->kind) {
        case IRON_TYPE_FUNC:
            for (int i = 0; i < t->func.param_count; i++)
                h = hidden_hash_mix(h, hidden_hash_type(t->func.param_types[i], depth + 1));
            return hidden_hash_mix(h, hidden_hash_type(t->func.return_type, depth + 1));
        case IRON_TYPE_RC:       return hidden_hash_mix(h, hidden_hash_type(t->rc.inner, depth + 1));
        case IRON_TYPE_WEAK_RC:  return hidden_hash_mix(h, hidden_hash_type(t->weak_rc.inner, depth + 1));
        case IRON_TYPE_NULLABLE: return hidden_hash_mix(h, hidden_hash_type(t->nullable.inner, depth + 1));
        case IRON_TYPE_ARRAY:    return hidden_hash_mix(h, hidden_hash_type(t->array.elem, depth + 1));
        case IRON_TYPE_OBJECT:
            for (const char *s = t->object.decl ? t->object.decl->name : NULL; s && *s; s++)
                h = hidden_hash_mix(h, (unsigned char)*s);
            h = hidden_hash_mix(h, hidden_hash_type(t->object.elem, depth + 1));
            return hidden_hash_mix(h, hidden_hash_type(t->object.elem2, depth + 1));
        case IRON_TYPE_INTERFACE:
            for (const char *s = t->interface.decl ? t->interface.decl->name : NULL; s && *s; s++)
                h = hidden_hash_mix(h, (unsigned char)*s);
            return h;
        default:
            return h;
    }
}

/* Of the table as it stands: which types hide something, not why. */
uint64_t iron_thread_hidden_hash(void) {
    uint64_t h = 0x70617274;
    if (g_hidden_program && !g_hidden_parts_on) hidden_parts_make();
    for (ptrdiff_t i = 0; i < arrlen(g_hidden_parts); i++) {
        const HiddenPart *p = &g_hidden_parts[i];
        if (p->fn) h = hidden_hash_mix(h, hidden_hash_type(p->fn, 0));
        for (const char *s = p->iface; s && *s; s++) h = hidden_hash_mix(h, (unsigned char)*s);
        h = hidden_hash_mix(h, 0xff);
    }
    if (g_hidden_program && !g_writers_on) writers_make();
    for (ptrdiff_t i = 0; i < arrlen(g_writers); i++) {
        const Writer *w = &g_writers[i];
        if (w->fn) h = hidden_hash_mix(h, hidden_hash_type(w->fn, 0));
        for (const char *s = w->iface; s && *s; s++) h = hidden_hash_mix(h, (unsigned char)*s);
        h = hidden_hash_mix(h, w->in_table ? 0xfd : 0xfe);
    }
    return h;
}

bool iron_thread_unsafe_type(const Iron_Type *t, bool allow_ro_ptr, bool require_proof, Iron_ThreadPart *out) {
    Ctx state = { .allow_ro_ptr = allow_ro_ptr, .proof = require_proof };
    Ctx *c = &state;
    memset(out, 0, sizeof(*out));
    /* What no ordering makes safe first, wherever in the type it is: a
     * handle met before it must not answer for the whole value. */
    c->flat = true;
    bool bad = part_of(c, t, out, 0);
    c->flat = false;
    if (!bad) {
        hmfree(c->sendable);
        hmfree(c->sendable_locked);
        c->sendable = NULL;
        c->sendable_locked = NULL;
        memset(out, 0, sizeof(*out));
        bad = part_of(c, t, out, 0);
    }
    /* What was entered belongs to this question alone. The answer for an
     * object depends on whether the task is awaited (a read-only pointer
     * is then let through) and, inside a cycle, on where the walk came in:
     * neither holds for the next question. */
    out->writable_field = c->writable_field;
    out->native = c->native;
    frozen_free(c);
    hmfree(c->sendable);
    hmfree(c->sendable_locked);
    return bad;
}

/* Is a handle of type `t` unsafe to share only for what an interface or a
 * function value in the object may write? The object itself is then written
 * by no field of its own, and two threads that read it do not conflict. */
bool iron_thread_written_by_value(const Iron_Type *t) {
    Ctx state = { .skip_writers = true };
    Iron_ThreadPart part;
    memset(&part, 0, sizeof(part));
    bool bad = part_of(&state, t, &part, 0);
    frozen_free(&state);
    hmfree(state.sendable);
    hmfree(state.sendable_locked);
    return !bad;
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
    if (p->kind == IRON_THREAD_PART_HIDDEN) {
        snprintf(buf, n, "%s is a `%s`, and %s", where, type,
                 p->hidden ? p->hidden : "a value of that type may hold state that one thread owns");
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
    if (p->native && (p->kind == IRON_THREAD_PART_RC || p->kind == IRON_THREAD_PART_WEAK)) {
        snprintf(buf, n, "%s is %s (`%s`): the methods of `%s` change state that no field shows", where, what,
                 type ? type : "?", p->native);
        return;
    }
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

/* Source order: the file (its interned name, by address), then the place. */
static int span_order(const Iron_Span *a, const Iron_Span *b) {
    if (a->filename != b->filename) return (uintptr_t)a->filename < (uintptr_t)b->filename ? -1 : 1;
    if (a->line != b->line) return a->line < b->line ? -1 : 1;
    if (a->col != b->col) return a->col < b->col ? -1 : 1;
    return 0;
}

static int site_order(const void *a, const void *b) {
    return span_order(&(*(const Iron_Node *const *)a)->span, &(*(const Iron_Node *const *)b)->span);
}

static void index_sites(Iron_Program *program, Iron_Arena *arena) {
    int n = 0;
    for (const Iron_ThreadSafetyCheck *c = program->thread_checks; c; c = c->next)
        if (c->value) n++;
    program->thread_sites = NULL;
    program->thread_site_count = 0;
    if (!n) return;
    const Iron_Node **sites =
        (const Iron_Node **)iron_arena_alloc(arena, (size_t)n * sizeof(*sites), _Alignof(const Iron_Node *));
    if (!sites) return;
    n = 0;
    for (const Iron_ThreadSafetyCheck *c = program->thread_checks; c; c = c->next)
        if (c->value) sites[n++] = c->value;
    qsort(sites, (size_t)n, sizeof(*sites), site_order);
    program->thread_sites = sites;
    program->thread_site_count = n;
}

int iron_thread_sites_in(const Iron_Program *program, const Iron_Span *span,
                         const Iron_Node *const **first) {
    int lo = 0, hi = program ? program->thread_site_count : 0;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (span_order(&program->thread_sites[mid]->span, span) < 0) lo = mid + 1;
        else hi = mid;
    }
    Iron_Span end = *span;
    end.line = span->end_line;
    end.col = span->end_col;
    int n = 0;
    while (lo + n < program->thread_site_count &&
           span_order(&program->thread_sites[lo + n]->span, &end) <= 0)
        n++;
    if (first) *first = n ? &program->thread_sites[lo] : NULL;
    return n;
}

void iron_thread_check_stores(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags) {
    char why[400], msg[768];
    index_sites(program, arena);
    for (Iron_ThreadSafetyCheck *c = program->thread_checks; c; c = c->next) {
        if (!iron_thread_unsafe_value(c->value, true, arena, why, sizeof(why))) continue;
        if (c->field)
            snprintf(msg, sizeof(msg), "the field `%s.%s` is `threadsafe`, but %s",
                     c->owner, c->field->name, why);
        else snprintf(msg, sizeof(msg), "a `threadsafe` function value is required, but %s", why);
        promise_error(arena, diags, c->value->span, msg);
    }
}

/* ── Objects LibTorch keeps ──────────────────────────────────────────────── */

bool iron_thread_native_decl(const Iron_ObjectDecl *od) {
    static const char *const names[] = { "MlTensorOwner", "MlModuleOwner", "MlOptimizerOwner", "MlSchedulerOwner",
                                         "MlGradScalerOwner", "MlInputArchiveOwner", "MlOutputArchiveOwner", NULL };
    if (!od || !od->name || strncmp(od->name, "Ml", 2) != 0 || !iron_origin_is_standard(od->span.filename)) return false;
    for (int i = 0; names[i]; i++)
        if (strcmp(od->name, names[i]) == 0) return true;
    return false;
}

bool iron_thread_native_owner(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_OBJECT && iron_thread_native_decl(t->object.decl);
}

bool iron_thread_native_archive(const Iron_Type *t) {
    const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    return od && od->name && iron_origin_is_standard(od->span.filename) &&
           (strcmp(od->name, "MlOutputArchive") == 0 || strcmp(od->name, "MlOutputArchiveOwner") == 0);
}
