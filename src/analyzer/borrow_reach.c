/* borrow_reach.c — what a function can reach: the fully verified fact and
 * strict mode (#966).
 *
 * A stamp speaks for one body. This pass, run on every build once every
 * function has its stamp, follows the calls:
 *
 *   - a function is fully verified when it is verified and every Iron
 *     function it can reach is verified or vouched. Foreign code is outside
 *     the claim and is counted instead (the foreign boundary);
 *   - in a function checked as `strict`, a call that can reach a function
 *     that is not verified is E0381.
 *
 * A call reaches: the function or method it names; through an interface,
 * the method of every type that implements it; through a function value,
 * every function whose value is taken somewhere in the program and every
 * function that writes a lambda, of the same number of parameters. Calls
 * inside a lambda, a spawn or a parallel `for` belong to the function they
 * are written in.
 *
 * Calls the compiler inserts are followed too. A `to_string()` of an
 * interpolation and a deferred call are calls in the tree. The others have
 * no node: a `drop` block runs where a value's scope ends or the value is
 * overwritten, a `copy` block where it is copied, and `hash` and `equals`
 * where it is the key of a Map or a Set. For these a function reaches the
 * blocks of every type one of its expressions has, looking through
 * fields, elements, payloads and handles: more than what runs, never less.
 * A type read from a library stub has no such blocks there: its stub
 * states their stamps above the object (borrow_stub.h), and each stated
 * block is a unit of this pass only, with no body and no place in the
 * report. A stub of the format before that states nothing, and its types
 * then count as running a block that is not verified.
 *
 * Nothing here is cached: it reads only stamps and is one walk of each
 * body. E0381 is not a property of the function's own body, so it does not
 * change its stamp and is not part of a stored result (borrow_cache.h). */

#include "analyzer/borrow.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "vendor/stb_ds.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const Iron_Node *call;
    int             *targets;    /* stb_ds: units */
    int              value_arity; /* >= 0: through a function value of that many parameters */
    bool             implicit;    /* the compiler inserts the call for a value of this type */
} Site;

typedef struct {
    int unit;
    int arity;
} ValueSource;

typedef struct {
    Iron_BorrowResult          *result;
    const Iron_BorrowSummaries *table;
    struct { const Iron_Node *key; int value; }  *unit_of;
    struct { const Iron_Node *key; int *value; } *impls;      /* interface signature -> units */
    struct { const Iron_Node *key; bool value; } *callee_ids; /* identifiers in callee position */
    Site       **sites;      /* per unit, stb_ds */
    ValueSource *sources;    /* stb_ds: what a function value may be */
    int          cur;
    /* Inserted calls. */
    struct { const char *key; int *value; }      *blocks;    /* type name -> drop, copy units */
    struct { const Iron_Type *key; int *value; } *of_type;   /* type -> units it may run */
    struct { int key; bool value; }              *cur_seen;  /* units the current one has */
    const char ***builtins;  /* per unit, stb_ds: built-in functions it calls */
    /* Blocks of library types, stated by their stub: units count, count+1, … */
    Iron_BorrowFunc *stub_units;                             /* stb_ds */
    struct { const char *key; int *value; }      *key_blocks; /* type name -> hash, equals */
} Reach;

/* reason_message of a unit that stands for the blocks of a type whose stub
 * does not state them. */
static const char k_blocks_unknown[] = "the stub does not state the blocks of the type";

static int unit_index(Reach *x, const Iron_Node *decl) {
    ptrdiff_t at = decl ? hmgeti(x->unit_of, decl) : -1;
    return at >= 0 ? x->unit_of[at].value : -1;
}

static void add_target(Site *s, int unit) {
    if (unit < 0) return;
    for (int i = 0; i < (int)arrlen(s->targets); i++)
        if (s->targets[i] == unit) return;
    arrput(s->targets, unit);
}

static void add_source(Reach *x, int unit, int arity) {
    for (int i = 0; i < (int)arrlen(x->sources); i++)
        if (x->sources[i].unit == unit && x->sources[i].arity == arity) return;
    ValueSource s = { unit, arity };
    arrput(x->sources, s);
}

static int decl_arity(const Iron_Node *d) {
    if (d->kind == IRON_NODE_FUNC_DECL) return ((const Iron_FuncDecl *)d)->param_count;
    if (d->kind == IRON_NODE_METHOD_DECL) return ((const Iron_MethodDecl *)d)->param_count;
    return -1;
}

/* The call names `decl`: the function itself, or every implementor when it
 * is a signature of an interface. */
static void add_decl_targets(Reach *x, Site *s, const Iron_Node *decl) {
    int unit = unit_index(x, decl);
    if (unit >= 0) {
        add_target(s, unit);
        return;
    }
    ptrdiff_t at = hmgeti(x->impls, decl);
    if (at < 0) return;
    for (int i = 0; i < (int)arrlen(x->impls[at].value); i++) add_target(s, x->impls[at].value[i]);
}

/* `obj.f(args)` where `f` is a field that holds a function: the number of
 * parameters of that function, else -1. */
static int field_call_arity(const Iron_Node *n) {
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    if (!mc->object || !mc->method || mc->intrinsic || mc->is_memberwise || mc->is_builtin_copy ||
        mc->is_builtin_to_string)
        return -1;
    const Iron_Type *t = ((const Iron_ExprNode *)mc->object)->resolved_type;
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    if (t && t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl) return -1;
    const Iron_ObjectDecl *od = t->object.decl;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *fd = (const Iron_Field *)od->fields[i];
        if (!fd || !fd->name || strcmp(fd->name, mc->method) != 0) continue;
        const Iron_Type *ft = fd->resolved_type ? fd->resolved_type : fd->field_type_cached;
        while (ft && ft->kind == IRON_TYPE_NULLABLE) ft = ft->nullable.inner;
        return (ft && ft->kind == IRON_TYPE_FUNC) ? ft->func.param_count : -1;
    }
    return -1;
}

/* The units a value of type `t` may run without a call being written:
 * the `drop` and `copy` blocks of every object in it, and `hash` and
 * `equals` of the key of a Map or a Set. `key`: `t` is such a key. */
static void type_units(Reach *x, const Iron_Type *t, bool key, int **out, const Iron_Type ***seen,
                       int depth) {
    if (!t || depth > 16) return;
    for (int i = 0; i < (int)arrlen(*seen); i++)
        if ((*seen)[i] == t) return;
    arrput(*seen, t);
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE: type_units(x, t->nullable.inner, key, out, seen, depth + 1); break;
        case IRON_TYPE_RC:       type_units(x, t->rc.inner, false, out, seen, depth + 1); break;
        case IRON_TYPE_WEAK_RC:  type_units(x, t->weak_rc.inner, false, out, seen, depth + 1); break;
        case IRON_TYPE_PTR:      type_units(x, t->ptr.pointee, false, out, seen, depth + 1); break;
        case IRON_TYPE_ARRAY:    type_units(x, t->array.elem, false, out, seen, depth + 1); break;
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                type_units(x, t->tuple.elem_types[i], false, out, seen, depth + 1);
            break;
        case IRON_TYPE_ENUM:
            for (int i = 0; i < t->enu.type_arg_count; i++)
                type_units(x, t->enu.type_args[i], false, out, seen, depth + 1);
            if (t->enu.decl && t->enu.variant_payload_types) {
                for (int i = 0; i < t->enu.decl->variant_count; i++) {
                    const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[i];
                    for (int k = 0; ev && t->enu.variant_payload_types[i] && k < ev->payload_count; k++)
                        type_units(x, t->enu.variant_payload_types[i][k], false, out, seen, depth + 1);
                }
            }
            break;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od || !od->name) break;
            ptrdiff_t at = shgeti(x->blocks, od->name);
            for (int i = 0; at >= 0 && i < (int)arrlen(x->blocks[at].value); i++)
                arrput(*out, x->blocks[at].value[i]);
            if (key) {
                static const char *const names[] = { "hash", "equals" };
                for (int i = 0; i < 2; i++) {
                    int u = unit_index(x, iron_borrow_method_decl(x->table, od->name, names[i]));
                    if (u >= 0) arrput(*out, u);
                }
                ptrdiff_t kat = shgeti(x->key_blocks, od->name);
                for (int i = 0; kat >= 0 && i < (int)arrlen(x->key_blocks[kat].value); i++)
                    arrput(*out, x->key_blocks[kat].value[i]);
            }
            /* Map[K, V], Set[K], Box[T]: the first argument of a keyed
             * collection is hashed and compared. */
            bool keyed = strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0;
            type_units(x, t->object.elem, keyed, out, seen, depth + 1);
            type_units(x, t->object.elem2, false, out, seen, depth + 1);
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *fd = (const Iron_Field *)od->fields[i];
                if (!fd) continue;
                type_units(x, fd->resolved_type ? fd->resolved_type : fd->field_type_cached, false,
                           out, seen, depth + 1);
            }
            break;
        }
        default: break;
    }
}

/* An expression of the current unit: the blocks its value may run. One
 * site for each block, at the first expression that has it. */
static void implicit_site(Reach *x, const Iron_Node *n) {
    const Iron_Type *t = ((const Iron_ExprNode *)n)->resolved_type;
    if (!t) return;
    switch ((int)t->kind) {
        case IRON_TYPE_OBJECT: case IRON_TYPE_ENUM: case IRON_TYPE_NULLABLE: case IRON_TYPE_RC:
        case IRON_TYPE_WEAK_RC: case IRON_TYPE_PTR: case IRON_TYPE_ARRAY: case IRON_TYPE_TUPLE:
            break;
        default: return;
    }
    ptrdiff_t at = hmgeti(x->of_type, t);
    if (at < 0) {
        int *units = NULL;
        const Iron_Type **seen = NULL;
        type_units(x, t, false, &units, &seen, 0);
        arrfree(seen);
        hmput(x->of_type, t, units);
        at = hmgeti(x->of_type, t);
    }
    int *units = x->of_type[at].value;
    Site s = { n, NULL, -1, true };
    for (int i = 0; i < (int)arrlen(units); i++) {
        /* A block does not insert itself. */
        if (units[i] == x->cur || hmgeti(x->cur_seen, units[i]) >= 0) continue;
        hmput(x->cur_seen, units[i], true);
        add_target(&s, units[i]);
    }
    if (arrlen(s.targets) > 0) arrput(x->sites[x->cur], s);
}

static bool reach_visit(Iron_Visitor *v, Iron_Node *n) {
    Reach *x = (Reach *)v->ctx;
    if (x->blocks && n->kind >= IRON_NODE_INT_LIT && n->kind <= IRON_NODE_AWAIT) implicit_site(x, n);
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) {
        Site s = { n, NULL, -1, false };
        const Iron_Node *callee = iron_borrow_callee_of(x->table, n);
        if (n->kind == IRON_NODE_CALL) {
            const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
            bool ident = ce->callee && ce->callee->kind == IRON_NODE_IDENT;
            if (callee) hmput(x->callee_ids, ce->callee, true);
            if (!callee && !ce->desugared && !ce->is_primitive_cast && ce->callee) {
                const Iron_Symbol *sym = ident ? ((const Iron_Ident *)ce->callee)->resolved_sym : NULL;
                if (sym && sym->sym_kind == IRON_SYM_FUNCTION && !sym->decl_node && sym->name) {
                    /* `println`, `len`: no declaration, the runtime's code. */
                    const char **list = x->builtins[x->cur];
                    bool known = false;
                    for (int i = 0; i < (int)arrlen(list) && !known; i++)
                        known = strcmp(list[i], sym->name) == 0;
                    if (!known) arrput(x->builtins[x->cur], sym->name);
                } else if (sym && sym->sym_kind == IRON_SYM_TYPE) {
                    /* `T(a, b)`: the type's `init`. */
                    callee = iron_borrow_init_decl(x->table, ((const Iron_Ident *)ce->callee)->name,
                                                   ce->arg_count);
                } else if (!sym || sym->sym_kind == IRON_SYM_VARIABLE ||
                           sym->sym_kind == IRON_SYM_PARAM || sym->sym_kind == IRON_SYM_FIELD) {
                    const Iron_Type *t = ((const Iron_ExprNode *)ce->callee)->resolved_type;
                    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
                    if (t && t->kind == IRON_TYPE_FUNC) s.value_arity = t->func.param_count;
                }
            }
        }
        if (!callee && n->kind == IRON_NODE_METHOD_CALL) s.value_arity = field_call_arity(n);
        if (callee) add_decl_targets(x, &s, callee);
        if (arrlen(s.targets) > 0 || s.value_arity >= 0) arrput(x->sites[x->cur], s);
    } else if (n->kind == IRON_NODE_CONSTRUCT) {
        const Iron_ConstructExpr *ce = (const Iron_ConstructExpr *)n;
        if (!ce->desugared && ce->type_name) {
            Site s = { n, NULL, -1, false };
            const Iron_Node *init = iron_borrow_init_decl(x->table, ce->type_name, ce->arg_count);
            if (init) add_decl_targets(x, &s, init);
            if (arrlen(s.targets) > 0) arrput(x->sites[x->cur], s);
        }
    } else if (n->kind == IRON_NODE_IDENT) {
        /* A function named anywhere but as the callee: its value is taken. */
        const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
        if (sym && sym->sym_kind == IRON_SYM_FUNCTION && sym->decl_node &&
            hmgeti(x->callee_ids, (const Iron_Node *)n) < 0) {
            int unit = unit_index(x, sym->decl_node);
            if (unit >= 0) add_source(x, unit, decl_arity(sym->decl_node));
        }
    } else if (n->kind == IRON_NODE_LAMBDA) {
        add_source(x, x->cur, ((const Iron_LambdaExpr *)n)->param_count);
    }
    return true;
}

static Iron_Node *unit_body(const Iron_Node *d) {
    switch ((int)d->kind) {
        case IRON_NODE_FUNC_DECL:   return ((const Iron_FuncDecl *)d)->body;
        case IRON_NODE_METHOD_DECL: return ((const Iron_MethodDecl *)d)->body;
        case IRON_NODE_VAL_DECL:    return ((const Iron_ValDecl *)d)->init;
        case IRON_NODE_VAR_DECL:    return ((const Iron_VarDecl *)d)->init;
        default:                    return NULL;
    }
}

/* Which methods stand behind each interface signature. */
static void collect_impls(Reach *x, Iron_Program *program) {
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
        for (int k = 0; od->name && k < od->implements_count; k++) {
            const char *iface = od->implements_names ? od->implements_names[k] : NULL;
            for (int j = 0; iface && j < total; j++) {
                const Iron_Node *cand = program->decls[j];
                if (!cand || cand->kind != IRON_NODE_INTERFACE_DECL) continue;
                const Iron_InterfaceDecl *id = (const Iron_InterfaceDecl *)cand;
                if (!id->name || strcmp(id->name, iface) != 0) continue;
                for (int m = 0; m < id->method_count; m++) {
                    const Iron_Node *sig = id->method_sigs[m];
                    const char *name = (sig && sig->kind == IRON_NODE_FUNC_DECL)
                                           ? ((const Iron_FuncDecl *)sig)->name : NULL;
                    int impl = name ? unit_index(x, iron_borrow_method_decl(x->table, od->name, name))
                                    : -1;
                    if (impl < 0) continue;
                    ptrdiff_t at = hmgeti(x->impls, sig);
                    int *list = at >= 0 ? x->impls[at].value : NULL;
                    arrput(list, impl);
                    hmput(x->impls, sig, list);
                }
            }
        }
    }
}

/* The `drop` and `copy` blocks of each type, and the methods a keyed
 * collection calls. Left empty when the program has none of them, so that
 * such a program pays nothing for the inserted calls. */
static void collect_blocks(Reach *x) {
    bool any = false;
    for (int u = 0; u < x->result->count; u++) {
        const Iron_Node *d = x->result->funcs[u].decl;
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        if (!md->type_name) continue;
        if (md->is_drop || md->is_copy) {
            ptrdiff_t at = shgeti(x->blocks, md->type_name);
            int *list = at >= 0 ? x->blocks[at].value : NULL;
            arrput(list, u);
            shput(x->blocks, md->type_name, list);
            any = true;
        } else if (md->method_name && !md->is_static &&
                   (strcmp(md->method_name, "hash") == 0 || strcmp(md->method_name, "equals") == 0)) {
            any = true;
        }
    }
    /* A marker entry keeps the table non-NULL when only `hash` exists. */
    if (any && !x->blocks) shput(x->blocks, "", NULL);
}

/* The blocks of the types that come from a library stub, as the stub
 * states them: one unit each, after the units of the result. */
static void collect_stub_blocks(Reach *x, Iron_Program *program, Iron_Arena *arena) {
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
        if (!od->name) continue;
        Iron_BorrowStubBlock blocks[IRON_BORROW_STUB_BLOCKS];
        int n = iron_borrow_stub_blocks(d, blocks);
        if (n == 0) continue;
        for (int k = 0; k < (n < 0 ? 1 : n); k++) {
            Iron_BorrowFunc f;
            memset(&f, 0, sizeof(f));
            char name[256];
            if (n < 0) snprintf(name, sizeof(name), "%s", od->name);
            else snprintf(name, sizeof(name), "%s.%s", od->name, blocks[k].block);
            f.decl = d;
            f.name = iron_arena_strdup(arena, name, strlen(name));
            f.file = d->span.filename ? d->span.filename : "";
            f.line = d->span.line;
            f.group = IRON_BORROW_GROUP_LIBRARY;
            f.library = true;
            f.stamp = n < 0 ? IRON_BORROW_STAMP_VERIFIED : blocks[k].stamp;
            f.full = n < 0 ? false : blocks[k].full;
            if (n < 0) f.reason_message = k_blocks_unknown;
            int unit = x->result->count + (int)arrlen(x->stub_units);
            arrput(x->stub_units, f);
            bool key = n > 0 && (strcmp(blocks[k].block, "hash") == 0 ||
                                 strcmp(blocks[k].block, "equals") == 0);
            if (key || n < 0) {
                ptrdiff_t at = shgeti(x->key_blocks, od->name);
                int *list = at >= 0 ? x->key_blocks[at].value : NULL;
                arrput(list, unit);
                shput(x->key_blocks, od->name, list);
            }
            if (!key) {
                ptrdiff_t at = shgeti(x->blocks, od->name);
                int *list = at >= 0 ? x->blocks[at].value : NULL;
                arrput(list, unit);
                shput(x->blocks, od->name, list);
            } else if (!x->blocks) {
                shput(x->blocks, "", NULL);
            }
        }
    }
}

/* The number of calls on the shortest way from each unit to a unit of
 * `seeds`, and the unit to call next on that way (-1 at a seed). A way does
 * not pass through a unit of `stop` (may be NULL). */
static void distances(int count, int **callers, const bool *seeds, const bool *stop, int *dist,
                      int *next) {
    int *queue = NULL;
    for (int u = 0; u < count; u++) {
        dist[u] = seeds[u] ? 0 : INT_MAX;
        next[u] = -1;
        if (seeds[u]) arrput(queue, u);
    }
    for (int head = 0; head < (int)arrlen(queue); head++) {
        int at = queue[head];
        for (int i = 0; i < (int)arrlen(callers[at]); i++) {
            int from = callers[at][i];
            if (dist[from] != INT_MAX || (stop && stop[from])) continue;
            dist[from] = dist[at] + 1;
            next[from] = at;
            arrput(queue, from);
        }
    }
    arrfree(queue);
}

/* The target of `s` nearest to a seed, or -1. */
static int nearest(const Site *s, const int *dist) {
    int best = -1;
    for (int i = 0; i < (int)arrlen(s->targets); i++) {
        int t = s->targets[i];
        if (dist[t] != INT_MAX && (best < 0 || dist[t] < dist[best])) best = t;
    }
    return best;
}

static bool is_runtime_stub(const Iron_BorrowFunc *f) {
    return !(f->decl->kind == IRON_NODE_FUNC_DECL && ((const Iron_FuncDecl *)f->decl)->is_extern);
}

static bool is_carrier(const Iron_Type *t) {
    while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_ARRAY))
        t = t->kind == IRON_TYPE_NULLABLE ? t->nullable.inner : t->array.elem;
    return t && (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_VIEW ||
                 t->kind == IRON_TYPE_FUNC);
}

/* A function without a body that takes or returns a pointer, a view or a
 * function and declares no summary: the default ("borrows its arguments
 * for the call and keeps nothing") is an assumption about its code. */
static bool is_assumed(const Iron_BorrowFunc *f) {
    if (f->summary_declared || !f->decl) return false;
    Iron_Node **params = NULL;
    int count = 0;
    const Iron_Type *ret = NULL;
    if (f->decl->kind == IRON_NODE_FUNC_DECL) {
        params = ((const Iron_FuncDecl *)f->decl)->params;
        count = ((const Iron_FuncDecl *)f->decl)->param_count;
        ret = ((const Iron_FuncDecl *)f->decl)->resolved_return_type;
    } else if (f->decl->kind == IRON_NODE_METHOD_DECL) {
        params = ((const Iron_MethodDecl *)f->decl)->params;
        count = ((const Iron_MethodDecl *)f->decl)->param_count;
        ret = ((const Iron_MethodDecl *)f->decl)->resolved_return_type;
    } else {
        return false;
    }
    bool takes = false;
    for (int i = 0; i < count; i++) {
        const Iron_Param *p = (const Iron_Param *)params[i];
        if (p && p->kind == IRON_NODE_PARAM && is_carrier(p->resolved_type)) takes = true;
    }
    return takes || is_carrier(ret);
}

/* The function itself is where a way to unverified code ends: it failed a
 * rule, or it is a library function whose stub does not say ` full`, which
 * means the library's own build found that it reaches such a function. A
 * stub that records no stamp is foreign and claims nothing. */
static bool reaches_unverified(const Iron_BorrowFunc *f) {
    if (f->stamp == IRON_BORROW_STAMP_UNVERIFIED) return true;
    return f->library && f->stamp != IRON_BORROW_STAMP_FOREIGN && !f->full;
}

/* One call in a strict function that can reach a function that is not
 * verified and that nothing else reports. */
static void report_strict(const Iron_BorrowFunc *funcs, const Site *s, int target, const int *next,
                          Iron_Arena *arena, Iron_DiagList *diags) {
    int end = target, steps = 1;
    while (next[end] >= 0) { end = next[end]; steps++; }
    const Iron_BorrowFunc *bad = &funcs[end];

    char msg[768], label[768], related[640];
    bool inside = bad->library && bad->stamp != IRON_BORROW_STAMP_UNVERIFIED;
    bool unknown = bad->reason_message == k_blocks_unknown;
    bool block = bad->decl && bad->decl->kind == IRON_NODE_OBJECT_DECL;
    if (unknown)
        snprintf(msg, sizeof(msg),
                 "a value used here holds the library type `%s`, whose stub does not say whether "
                 "its `drop`, `copy`, `hash` and `equals` are verified", bad->name);
    else if (block && s->implicit && end == target)
        snprintf(msg, sizeof(msg),
                 "the compiler runs `%s` of a library type for a value used here, and it %s",
                 bad->name, inside ? "can reach code that is not verified" : "is not verified");
    else if (inside && end == target)
        snprintf(msg, sizeof(msg),
                 "`%s` is a library function that can reach code that is not verified, and "
                 "this function is checked as strict", bad->name);
    else if (inside)
        snprintf(msg, sizeof(msg),
                 "`%s` can reach the library function `%s`, which can reach code that is not "
                 "verified", funcs[target].name, bad->name);
    else if (s->implicit && end == target)
        snprintf(msg, sizeof(msg),
                 "the compiler runs `%s` for a value used here, and it is not verified", bad->name);
    else if (s->implicit)
        snprintf(msg, sizeof(msg),
                 "the compiler runs `%s` for a value used here, and it can reach `%s`, which is "
                 "not verified", funcs[target].name, bad->name);
    else if (s->value_arity >= 0 && end == target)
        snprintf(msg, sizeof(msg),
                 "the function value called here may be `%s`, which is not verified", bad->name);
    else if (s->value_arity >= 0)
        snprintf(msg, sizeof(msg),
                 "the function value called here may be `%s`, which can reach `%s`, and that is "
                 "not verified", funcs[target].name, bad->name);
    else if (end == target)
        snprintf(msg, sizeof(msg), "`%s` is not verified, and this function is checked as strict",
                 bad->name);
    else
        snprintf(msg, sizeof(msg), "`%s` can reach `%s`, which is not verified",
                 funcs[target].name, bad->name);

    /* The way there, callee by callee. */
    size_t used = 0;
    label[0] = '\0';
    if (steps > 2) {
        for (int at = target; at >= 0 && used + 8 < sizeof(label); at = next[at]) {
            int n = snprintf(label + used, sizeof(label) - used, "%s`%s`", used ? " calls " : "",
                             funcs[at].name);
            if (n < 0 || (size_t)n >= sizeof(label) - used) break;
            used += (size_t)n;
        }
    }
    if (bad->reason_code)
        snprintf(related, sizeof(related), "E%04d: %s", bad->reason_code,
                 bad->reason_message ? bad->reason_message : "");
    Iron_Span none;
    memset(&none, 0, sizeof(none));
    char hint[640];
    if (unknown)
        snprintf(hint, sizeof(hint),
                 "the stub of `%s` was written by a compiler that did not record them: build "
                 "the library again with this one", bad->name);
    else if (bad->library)
        snprintf(hint, sizeof(hint),
                 "`%s` comes from a library stub: run `--report-borrow` on the library to see "
                 "what it does not verify, or call it from a function marked `//iron:noborrow`",
                 bad->name);
    else
        snprintf(hint, sizeof(hint),
                 "make `%s` pass, or mark it `//iron:noborrow` once it has been reviewed",
                 bad->name);
    /* The failure is usually in another file, where a second location is
     * not shown: say it in words as well. */
    char note[900];
    note[0] = '\0';
    if (bad->reason_code)
        snprintf(note, sizeof(note), "`%s` fails at %s:%u: %s (E%04d)", bad->name, bad->file,
                 (unsigned)bad->reason_span.line,
                 bad->reason_message ? bad->reason_message : "", bad->reason_code);
    iron_diag_emit_labeled(diags, arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_STRICT_CALL,
                           s->call->span, msg, label[0] ? label : NULL,
                           bad->reason_code ? bad->reason_span : none,
                           bad->reason_code ? related : NULL, note[0] ? note : NULL, hint);
}

/* `a` calls `b` calls `c`: the shortest way from `u` to a function that is
 * not verified, for the report. */
static const char *path_text(const Iron_BorrowFunc *funcs, int u, const int *next,
                             Iron_Arena *arena) {
    char buf[1024];
    size_t used = 0;
    buf[0] = '\0';
    int end = u;
    for (int at = next[u]; at >= 0; at = next[at]) {
        int n = snprintf(buf + used, sizeof(buf) - used, "%s%s", used ? " -> " : "",
                         funcs[at].name);
        if (n < 0 || (size_t)n >= sizeof(buf) - used) break;
        used += (size_t)n;
        end = at;
    }
    const Iron_BorrowFunc *bad = &funcs[end];
    if (bad->reason_code && used + 32 < sizeof(buf))
        snprintf(buf + used, sizeof(buf) - used, " (E%04d at %s:%u)", bad->reason_code, bad->file,
                 (unsigned)bad->reason_span.line);
    return iron_arena_strdup(arena, buf, strlen(buf));
}

static int cmp_names(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static int cmp_foreign(const void *a, const void *b) {
    const Iron_BorrowForeign *x = (const Iron_BorrowForeign *)a;
    const Iron_BorrowForeign *y = (const Iron_BorrowForeign *)b;
    int c = strcmp(x->name, y->name);
    return c ? c : (int)x->is_extern - (int)y->is_extern;
}

void iron_borrow_reach(Iron_Program *program, Iron_BorrowResult *result, Iron_Arena *arena,
                       Iron_DiagList *diags, const _Atomic bool *cancel_flag) {
    if (!program || !result || result->count == 0) return;
    if (cancel_flag && atomic_load_explicit(cancel_flag, memory_order_relaxed)) return;
    int count = result->count;
    Iron_BorrowFunc *funcs = result->funcs;

    Reach x;
    memset(&x, 0, sizeof(x));
    x.result = result;
    x.table = result->summaries;
    for (int u = 0; u < count; u++) hmput(x.unit_of, funcs[u].decl, u);
    arrsetlen(x.sites, (size_t)count);
    memset(x.sites, 0, sizeof(Site *) * (size_t)count);
    arrsetlen(x.builtins, (size_t)count);
    memset(x.builtins, 0, sizeof(const char **) * (size_t)count);
    collect_impls(&x, program);
    collect_blocks(&x);
    collect_stub_blocks(&x, program, arena);
    /* The units of the result, then the blocks of library types. Read
     * through `all`; what this pass writes goes to `funcs`, which none of
     * the reads below depends on. */
    int real = count;
    count += (int)arrlen(x.stub_units);
    Iron_BorrowFunc *all = funcs;
    if (count > real) {
        all = (Iron_BorrowFunc *)iron_arena_alloc(arena, sizeof(Iron_BorrowFunc) * (size_t)count,
                                                  _Alignof(Iron_BorrowFunc));
        if (!all) { all = funcs; count = real; }
        else {
            memcpy(all, funcs, sizeof(Iron_BorrowFunc) * (size_t)real);
            memcpy(all + real, x.stub_units, sizeof(Iron_BorrowFunc) * (size_t)(count - real));
        }
        arrsetlen(x.sites, (size_t)count);
        memset(x.sites + real, 0, sizeof(Site *) * (size_t)(count - real));
        arrsetlen(x.builtins, (size_t)count);
        memset(x.builtins + real, 0, sizeof(const char **) * (size_t)(count - real));
    }

    Iron_Visitor walk = { &x, reach_visit, NULL };
    for (int u = 0; u < real; u++) {
        if (funcs[u].stamp == IRON_BORROW_STAMP_FOREIGN) continue;
        Iron_Node *body = unit_body(funcs[u].decl);
        if (!body) continue;
        x.cur = u;
        hmfree(x.cur_seen);
        iron_ast_walk(body, &walk);
    }

    /* A call through a function value: whatever such a value may be. */
    int **callers = NULL;
    arrsetlen(callers, (size_t)count);
    memset(callers, 0, sizeof(int *) * (size_t)count);
    for (int u = 0; u < count; u++) {
        for (int i = 0; i < (int)arrlen(x.sites[u]); i++) {
            Site *s = &x.sites[u][i];
            /* A unit is a source once for each number of parameters, and a
             * call through a value names nothing else. */
            if (s->value_arity >= 0)
                for (int k = 0; k < (int)arrlen(x.sources); k++)
                    if (x.sources[k].arity == s->value_arity) arrput(s->targets, x.sources[k].unit);
            for (int k = 0; k < (int)arrlen(s->targets); k++) {
                int t = s->targets[k];
                /* Units are taken in order: `u` is the last one if it is there. */
                int n = (int)arrlen(callers[t]);
                if (n == 0 || callers[t][n - 1] != u) arrput(callers[t], u);
            }
        }
    }

    bool *seeds = (bool *)iron_arena_alloc(arena, (size_t)count, 1);
    int *dist = (int *)iron_arena_alloc(arena, sizeof(int) * (size_t)count, _Alignof(int));
    int *next = (int *)iron_arena_alloc(arena, sizeof(int) * (size_t)count, _Alignof(int));
    if (seeds && dist && next) {
        /* Fully verified: no way to a function that is not verified. */
        for (int u = 0; u < count; u++) seeds[u] = reaches_unverified(&all[u]);
        distances(count, callers, seeds, NULL, dist, next);
        for (int u = 0; u < real; u++) {
            Iron_BorrowFunc *f = &funcs[u];
            f->fully_verified = f->stamp == IRON_BORROW_STAMP_VERIFIED && dist[u] == INT_MAX;
            f->unverified_path = (f->stamp == IRON_BORROW_STAMP_VERIFIED && dist[u] != INT_MAX &&
                                  !f->library)
                                     ? path_text(all, u, next, arena) : NULL;
            /* What the stub of a library records with ` full`: for a
             * function read from a stub it is already what the stub says. */
            if (!f->library)
                f->full = (f->stamp == IRON_BORROW_STAMP_VERIFIED ||
                           f->stamp == IRON_BORROW_STAMP_VOUCHED) && dist[u] == INT_MAX;
        }

        /* Strict. One mistake is reported once: a function that fails
         * where the checker is enforced has its own error, and a strict
         * function that calls into unverified code has this one, so their
         * callers are not told again. What is reported is the first call
         * out of strict code on the way to a function that is not verified
         * and not enforced: a vendored package that does not check itself,
         * a library. */
        bool *strict = (bool *)iron_arena_alloc(arena, (size_t)count, 1);
        bool any_strict = false, any_silent = false;
        for (int u = 0; strict && u < count; u++) {
            /* A library function has no body here, so nothing reports its
             * failure in this build whatever the mode. */
            seeds[u] = all[u].library
                           ? reaches_unverified(&all[u])
                           : all[u].stamp == IRON_BORROW_STAMP_UNVERIFIED &&
                             all[u].enforcement.mode == IRON_BORROW_OFF;
            strict[u] = all[u].enforcement.mode == IRON_BORROW_STRICT &&
                        !all[u].enforcement.vouched && !all[u].library &&
                        all[u].stamp != IRON_BORROW_STAMP_FOREIGN;
            any_silent = any_silent || seeds[u];
            any_strict = any_strict || strict[u];
        }
        if (any_strict && any_silent) {
            distances(count, callers, seeds, strict, dist, next);
            for (int u = 0; u < count; u++) {
                if (!strict[u]) continue;
                for (int i = 0; i < (int)arrlen(x.sites[u]); i++) {
                    int t = nearest(&x.sites[u][i], dist);
                    if (t >= 0) report_strict(all, &x.sites[u][i], t, next, arena, diags);
                }
            }
        }

        /* The foreign boundary of the package: what its code reaches that
         * has no Iron body. */
        int *stack = NULL;
        Iron_BorrowForeign *reached = NULL;
        memset(seeds, 0, (size_t)count);
        for (int u = 0; u < real; u++) {
            if (funcs[u].group != IRON_BORROW_GROUP_PACKAGE ||
                funcs[u].stamp == IRON_BORROW_STAMP_FOREIGN)
                continue;
            seeds[u] = true;
            arrput(stack, u);
        }
        while (arrlen(stack) > 0) {
            int at = arrpop(stack);
            for (int i = 0; i < (int)arrlen(x.builtins[at]); i++) {
                Iron_BorrowForeign f = { x.builtins[at][i], false, false };
                arrput(reached, f);
            }
            for (int i = 0; i < (int)arrlen(x.sites[at]); i++) {
                const Site *s = &x.sites[at][i];
                for (int k = 0; k < (int)arrlen(s->targets); k++) {
                    int t = s->targets[k];
                    if (seeds[t]) continue;
                    seeds[t] = true;
                    if (all[t].stamp != IRON_BORROW_STAMP_FOREIGN) {
                        arrput(stack, t);
                    } else {
                        Iron_BorrowForeign f = { all[t].name, !is_runtime_stub(&all[t]),
                                                 is_assumed(&all[t]) };
                        arrput(reached, f);
                    }
                }
            }
        }
        arrfree(stack);
        /* By name, each once. */
        int n = (int)arrlen(reached);
        if (n > 0) {
            qsort(reached, (size_t)n, sizeof(*reached), cmp_foreign);
            result->foreign = (Iron_BorrowForeign *)iron_arena_alloc(
                arena, sizeof(Iron_BorrowForeign) * (size_t)n, _Alignof(Iron_BorrowForeign));
            for (int i = 0; result->foreign && i < n; i++) {
                if (i > 0 && cmp_foreign(&reached[i - 1], &reached[i]) == 0) continue;
                result->foreign[result->foreign_count++] = reached[i];
                if (reached[i].assumed) result->foreign_assumed++;
                if (reached[i].is_extern) result->foreign_extern++;
                else result->foreign_runtime++;
            }
        }
        arrfree(reached);

        /* What each function calls there itself. */
        const char **names = NULL;
        for (int u = 0; u < real; u++) {
            arrsetlen(names, 0);
            for (int i = 0; i < (int)arrlen(x.builtins[u]); i++) arrput(names, x.builtins[u][i]);
            for (int i = 0; i < (int)arrlen(x.sites[u]); i++) {
                const Site *s = &x.sites[u][i];
                /* A call through a value names no function. */
                if (s->value_arity >= 0) continue;
                for (int k = 0; k < (int)arrlen(s->targets); k++)
                    if (all[s->targets[k]].stamp == IRON_BORROW_STAMP_FOREIGN)
                        arrput(names, all[s->targets[k]].name);
            }
            int m = (int)arrlen(names);
            if (m == 0) continue;
            qsort(names, (size_t)m, sizeof(*names), cmp_names);
            funcs[u].foreign_calls = (const char **)iron_arena_alloc(
                arena, sizeof(char *) * (size_t)m, _Alignof(const char *));
            for (int i = 0; funcs[u].foreign_calls && i < m; i++)
                if (i == 0 || strcmp(names[i - 1], names[i]) != 0)
                    funcs[u].foreign_calls[funcs[u].foreign_call_count++] = names[i];
        }
        arrfree(names);
    }

    for (int u = 0; u < count; u++) {
        for (int i = 0; i < (int)arrlen(x.sites[u]); i++) arrfree(x.sites[u][i].targets);
        arrfree(x.sites[u]);
        arrfree(x.builtins[u]);
        arrfree(callers[u]);
    }
    arrfree(x.sites);
    arrfree(x.builtins);
    arrfree(callers);
    arrfree(x.sources);
    for (int i = 0; i < (int)hmlen(x.impls); i++) arrfree(x.impls[i].value);
    hmfree(x.impls);
    hmfree(x.unit_of);
    hmfree(x.callee_ids);
    hmfree(x.cur_seen);
    for (int i = 0; i < (int)shlen(x.blocks); i++) arrfree(x.blocks[i].value);
    shfree(x.blocks);
    for (int i = 0; i < (int)hmlen(x.of_type); i++) arrfree(x.of_type[i].value);
    hmfree(x.of_type);
    for (int i = 0; i < (int)shlen(x.key_blocks); i++) arrfree(x.key_blocks[i].value);
    shfree(x.key_blocks);
    arrfree(x.stub_units);
}
