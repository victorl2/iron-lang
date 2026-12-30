/* lir_reach.c -- drop the functions a program cannot call (#1123).
 * See lir_reach.h for the roots and the edges. */
#include "lir/lir_reach.h"
#include "util/arena.h"
#include "vendor/stb_ds.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* The names the emitter calls without a call instruction in the LIR: the
 * drop and copy glue calls a type's drop / copy block, the hash tables
 * call hash and equals, string conversion to_string. */
static const char *const k_hook_methods[] = {
    "drop", &IRON_COPY_BLOCK_SUFFIX[1], "hash", "equals", "to_string",
};

typedef struct { char *key; int *value; } ReachNameMap;   /* key -> func indices */

/* The comparison key of a function name: without an Iron_ prefix, lower
 * case. Two names the emitter could resolve to one C symbol share a key. */
static char *reach_key(const char *name, char *buf, size_t cap) {
    if (strncmp(name, "Iron_", 5) == 0) name += 5;
    size_t n = 0;
    for (; name[n] && n + 1 < cap; n++)
        buf[n] = (char)tolower((unsigned char)name[n]);
    buf[n] = '\0';
    return buf;
}

static bool reach_is_lifted(const char *name) {
    return strncmp(name, "__", 2) == 0 || strncmp(name, "lambda_", 7) == 0 ||
           strncmp(name, "spawn_", 6) == 0 || strncmp(name, "parallel_", 9) == 0;
}

static bool reach_ends_with_method(const char *key, const char *method) {
    size_t kl = strlen(key), ml = strlen(method);
    return kl > ml + 1 && key[kl - ml - 1] == '_' && strcmp(key + kl - ml, method) == 0;
}

/* The owner of hook method `key` (`<owner>_<hook>`) when it is a declared
 * type; k_no_owner when no declared type starts the key (a builtin or
 * runtime type: always kept); NULL when a declared type starts the key but
 * the rest is not the hook (the ml operator `Ml.as_strided_copy`, key
 * `ml_as_strided_copy`, is no `copy` hook) (#1287). */
static const char k_no_owner[] = "";

static const char *reach_hook_owner(void *type_keys_map, const char *key, const char *hook,
                                    Iron_Arena *arena) {
    struct { char *key; bool value; } *types = type_keys_map;
    size_t kl = strlen(key), hl = strlen(hook);
    char owner[512];
    if (kl - hl - 1 < sizeof(owner)) {
        memcpy(owner, key, kl - hl - 1);
        owner[kl - hl - 1] = '\0';
        if (shgeti(types, owner) >= 0) return iron_arena_strdup(arena, owner, kl - hl - 1);
    }
    for (size_t i = 1; i + 1 < kl && i < sizeof(owner); i++) {
        if (key[i] != '_') continue;
        memcpy(owner, key, i);
        owner[i] = '\0';
        if (shgeti(types, owner) >= 0) return NULL;
    }
    return k_no_owner;
}

typedef struct { int fi; const char *owner; } HookFunc;

/* The types in use (below). */
typedef struct {
    struct { char *key; bool value; } *names;          /* type decl names in use */
    struct { const Iron_Type *key; bool value; } *seen; /* types walked */
    Iron_IfaceRegistry *ifaces;   /* (stb_ds lookups write a temporary) */
    struct { char *key; bool value; } *methods; /* with `list_methods`: those the interfaces declare */
    bool list_methods;
} TypeReach;
static void types_collect(TypeReach *tr, const IronLIR_Module *module, const bool *live);

typedef struct {
    IronLIR_Module *module;
    ReachNameMap   *by_name;
    bool           *live;
    int            *work;    /* stb_ds stack of func indices */
} ReachCtx;

static void reach_mark_index(ReachCtx *rc, int fi) {
    if (rc->live[fi]) return;
    rc->live[fi] = true;
    arrput(rc->work, fi);
}

static void reach_mark_name(ReachCtx *rc, const char *name) {
    if (!name || !*name) return;
    char buf[512];
    ptrdiff_t i = shgeti(rc->by_name, reach_key(name, buf, sizeof(buf)));
    if (i < 0) return;
    int *idx = rc->by_name[i].value;
    for (ptrdiff_t k = 0; k < arrlen(idx); k++) reach_mark_index(rc, idx[k]);
}

/* A direct call names the AST declaration, whose LIR function may carry a
 * fresh `u`-prefixed name (hir_lower.c plan_user_func_names); the FUNC_REF
 * of the same call names the LIR function, but mark both spellings. */
static void reach_mark_decl_name(ReachCtx *rc, const char *name) {
    if (!name) return;
    reach_mark_name(rc, name);
    char buf[512];
    size_t n = strlen(name);
    for (int k = 1; k <= 4 && n + (size_t)k + 1 < sizeof(buf); k++) {
        memset(buf, 'u', (size_t)k);
        memcpy(buf + k, name, n + 1);
        reach_mark_name(rc, buf);
    }
}

static void reach_scan_func(ReachCtx *rc, IronLIR_Func *fn) {
    for (ptrdiff_t vi = 0; vi < arrlen(fn->value_table); vi++) {
        IronLIR_Instr *in = fn->value_table[vi];
        if (!in) continue;
        switch ((int)in->kind) {
            case IRON_LIR_CALL:
                if (in->call.func_decl) reach_mark_decl_name(rc, in->call.func_decl->name);
                break;
            case IRON_LIR_FUNC_REF:
                reach_mark_name(rc, in->func_ref.func_name);
                break;
            case IRON_LIR_MAKE_CLOSURE:
                reach_mark_name(rc, in->make_closure.lifted_func_name);
                break;
            case IRON_LIR_SPAWN:
                reach_mark_name(rc, in->spawn.lifted_func_name);
                break;
            case IRON_LIR_PARALLEL_FOR:
                reach_mark_name(rc, in->parallel_for.chunk_func_name);
                break;
            /* -Wswitch-enum opt-out: no other instruction names a function. */
            default:
                break;
        }
    }
}

/* Method names an interface dispatcher may call on an implementor. */
static void reach_iface_methods(const Iron_IfaceRegistry *reg, const char ***out) {
    if (!reg || !reg->map) return;
    for (ptrdiff_t i = 0; i < shlen(reg->map); i++) {
        Iron_InterfaceDecl *decl = reg->map[i].value.iface_decl;
        if (!decl) continue;
        for (int m = 0; m < decl->method_count; m++) {
            Iron_FuncDecl *sig = (Iron_FuncDecl *)decl->method_sigs[m];
            if (sig && sig->name) arrput(*out, sig->name);
        }
    }
}

int iron_lir_prune_unreachable(IronLIR_Module *module, const IronLIR_ReachOptions *opts) {
    if (!module || module->func_count == 0) return 0;
    int n = module->func_count;
    ReachCtx rc = { module, NULL, (bool *)calloc((size_t)n, sizeof(bool)), NULL };
    if (!rc.live) return 0;
    sh_new_strdup(rc.by_name);

    const char **hooks = NULL;
    for (size_t h = 0; h < sizeof(k_hook_methods) / sizeof(k_hook_methods[0]); h++)
        arrput(hooks, k_hook_methods[h]);
    reach_iface_methods(opts ? opts->ifaces : NULL, &hooks);
    for (ptrdiff_t h = 0; h < arrlen(hooks); h++) {
        char buf[256];
        reach_key(hooks[h], buf, sizeof(buf));
        hooks[h] = iron_arena_strdup(module->arena, buf, strlen(buf));
    }

    HookFunc *deferred = NULL;
    /* The declared types, by their comparison key. */
    struct { char *key; bool value; } *type_keys = NULL;
    sh_new_strdup(type_keys);
    char buf[512];
    for (int ti = 0; ti < module->type_decl_count; ti++) {
        const IronLIR_TypeDecl *td = module->type_decls[ti];
        if (td && td->name) shput(type_keys, reach_key(td->name, buf, sizeof(buf)), true);
    }
    for (int fi = 0; fi < n; fi++) {
        IronLIR_Func *f = module->funcs[fi];
        if (!f || !f->name) { rc.live[fi] = true; continue; }
        const char *key = reach_key(f->name, buf, sizeof(buf));
        ptrdiff_t i = shgeti(rc.by_name, key);
        if (i < 0) {
            int *idx = NULL;
            arrput(idx, fi);
            shput(rc.by_name, key, idx);
        } else {
            arrput(rc.by_name[i].value, fi);
        }
    }

    for (int fi = 0; fi < n; fi++) {
        IronLIR_Func *f = module->funcs[fi];
        if (rc.live[fi]) continue;   /* unnamed */
        bool root = strcmp(f->name, "main") == 0 || strcmp(f->name, "Iron_main") == 0 ||
                    reach_is_lifted(f->name) ||
                    (opts && opts->archive && (!f->from_stdlib || f->public_api));
        if (!root) {
            /* (What a dispatcher calls for a method lives as the method.) */
            const char *key = reach_key(f->dispatch_of ? f->dispatch_of : f->name, buf, sizeof(buf));
            for (ptrdiff_t h = 0; h < arrlen(hooks) && !root; h++) {
                if (strcmp(key, hooks[h]) == 0) { root = true; break; }
                if (!reach_ends_with_method(key, hooks[h])) continue;
                const char *owner = reach_hook_owner(type_keys, key, hooks[h], module->arena);
                if (owner == k_no_owner) root = true;   /* a builtin or runtime type */
                else if (owner) {
                    /* A hook of a declared type: live once the type is. */
                    HookFunc hf = { fi, owner };
                    arrput(deferred, hf);
                    break;
                }
            }
        }
        if (root) reach_mark_index(&rc, fi);
    }
    for (int t = 0; t < module->test_count; t++)
        reach_mark_decl_name(&rc, module->test_funcs[t]);

    for (;;) {
        while (arrlen(rc.work) > 0) {
            int fi = arrpop(rc.work);
            reach_scan_func(&rc, module->funcs[fi]);
        }
        /* The hooks of the types the live functions use (#1287). */
        if (arrlen(deferred) == 0) break;
        TypeReach tr = { NULL, NULL, opts ? opts->ifaces : NULL, NULL, false };
        sh_new_strdup(tr.names);
        types_collect(&tr, module, rc.live);
        struct { char *key; bool value; } *used = NULL;
        sh_new_strdup(used);
        for (ptrdiff_t i = 0; i < shlen(tr.names); i++)
            shput(used, reach_key(tr.names[i].key, buf, sizeof(buf)), true);
        shfree(tr.names);
        hmfree(tr.seen);
        for (ptrdiff_t i = 0; i < arrlen(deferred); i++)
            if (!rc.live[deferred[i].fi] && shgeti(used, deferred[i].owner) >= 0)
                reach_mark_index(&rc, deferred[i].fi);
        shfree(used);
        if (arrlen(rc.work) == 0) break;
    }
    arrfree(deferred);

    int kept = 0, removed = 0;
    for (int fi = 0; fi < n; fi++) {
        if (rc.live[fi]) {
            module->funcs[kept++] = module->funcs[fi];
        } else {
            iron_lir_func_destroy(module->funcs[fi]);
            removed++;
        }
    }
    arrsetlen(module->funcs, kept);
    module->func_count = kept;
    iron_lir_module_funcs_removed(module);

    for (ptrdiff_t i = 0; i < shlen(rc.by_name); i++) arrfree(rc.by_name[i].value);
    shfree(rc.by_name);
    shfree(type_keys);
    arrfree(hooks);
    arrfree(rc.work);
    free(rc.live);
    return removed;
}

/* ── Types in use (#1287) ─────────────────────────────────────────────── */

static void types_visit(TypeReach *tr, const Iron_Type *t);

static void types_mark_name(TypeReach *tr, const char *name) {
    if (name && shgeti(tr->names, name) < 0) shput(tr->names, name, true);
}

static void types_visit_iface(TypeReach *tr, const char *name);

static void types_visit_object(TypeReach *tr, const Iron_ObjectDecl *od) {
    if (!od || !od->name || shgeti(tr->names, od->name) >= 0) return;
    shput(tr->names, od->name, true);
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f) types_visit(tr, f->resolved_type);
    }
    types_mark_name(tr, od->extends_name);
}

static void types_visit_enum(TypeReach *tr, const Iron_Type *t) {
    const Iron_EnumDecl *ed = t->enu.decl;
    const char *name = t->enu.mangled_name ? t->enu.mangled_name : ed ? ed->name : NULL;
    types_mark_name(tr, name);
    for (int i = 0; i < t->enu.type_arg_count; i++) types_visit(tr, t->enu.type_args[i]);
    if (!ed || !t->enu.variant_payload_types) return;
    for (int v = 0; v < ed->variant_count; v++) {
        const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[v];
        if (!ev || !t->enu.variant_payload_types[v]) continue;
        for (int k = 0; k < ev->payload_count; k++)
            types_visit(tr, t->enu.variant_payload_types[v][k]);
    }
}

static void types_visit(TypeReach *tr, const Iron_Type *t) {
    if (!t || hmgeti(tr->seen, t) >= 0) return;
    hmput(tr->seen, t, true);
    switch ((int)t->kind) {
        case IRON_TYPE_OBJECT:
            types_visit_object(tr, t->object.decl);
            types_visit(tr, t->object.elem);
            types_visit(tr, t->object.elem2);
            break;
        case IRON_TYPE_ENUM:
            types_visit_enum(tr, t);
            break;
        case IRON_TYPE_INTERFACE:
            if (t->interface.decl) types_visit_iface(tr, t->interface.decl->name);
            for (int m = 0; tr->list_methods && t->interface.decl && m < t->interface.decl->method_count; m++) {
                const Iron_FuncDecl *sig = (const Iron_FuncDecl *)t->interface.decl->method_sigs[m];
                char buf[256];
                if (sig && sig->name) shput(tr->methods, reach_key(sig->name, buf, sizeof(buf)), true);
            }
            break;
        case IRON_TYPE_NULLABLE: types_visit(tr, t->nullable.inner); break;
        case IRON_TYPE_RC:       types_visit(tr, t->rc.inner); break;
        case IRON_TYPE_WEAK_RC:  types_visit(tr, t->weak_rc.inner); break;
        case IRON_TYPE_PTR:      types_visit(tr, t->ptr.pointee); break;
        case IRON_TYPE_ARRAY:    types_visit(tr, t->array.elem); break;
        case IRON_TYPE_VIEW:     types_visit(tr, t->view.elem); break;
        case IRON_TYPE_SIMD:     types_visit(tr, t->simd.elem); break;
        case IRON_TYPE_FUNC:
            for (int i = 0; i < t->func.param_count; i++) types_visit(tr, t->func.param_types[i]);
            types_visit(tr, t->func.return_type);
            break;
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++) types_visit(tr, t->tuple.elem_types[i]);
            break;
        case IRON_TYPE_GENERIC_PARAM:
            types_visit(tr, t->generic_param.constraint);
            break;
        /* -Wswitch-enum opt-out: the other kinds name no declared type. */
        default:
            break;
    }
}

/* An interface: its union holds each live implementor, and its
 * dispatchers take and return the types of its method signatures. */
static void types_visit_iface(TypeReach *tr, const char *name) {
    if (!name || shgeti(tr->names, name) >= 0) return;
    shput(tr->names, name, true);
    if (!tr->ifaces || !tr->ifaces->map) return;
    ptrdiff_t i = shgeti(tr->ifaces->map, name);
    if (i < 0) return;
    const Iron_IfaceEntry *e = &tr->ifaces->map[i].value;
    for (int k = 0; k < e->impl_count; k++) {
        if (!e->impls[k].is_alive) continue;
        if (e->impls[k].type) types_visit(tr, e->impls[k].type);
        else if (e->impls[k].decl) types_visit_object(tr, e->impls[k].decl);
        else types_mark_name(tr, e->impls[k].type_name);
    }
    const Iron_InterfaceDecl *decl = e->iface_decl;
    for (int m = 0; decl && m < decl->method_count; m++) {
        const Iron_Node *n = decl->method_sigs[m];
        if (!n || n->kind != IRON_NODE_FUNC_DECL) continue;
        const Iron_FuncDecl *sig = (const Iron_FuncDecl *)n;
        types_visit(tr, sig->resolved_return_type);
        for (int p = 0; p < sig->param_count; p++) {
            const Iron_Param *pa = (const Iron_Param *)sig->params[p];
            if (pa) types_visit(tr, pa->resolved_type);
        }
    }
}

static void types_visit_captures(TypeReach *tr, const Iron_CaptureEntry *caps, int n) {
    for (int i = 0; caps && i < n; i++) types_visit(tr, caps[i].type);
}

static void types_visit_func(TypeReach *tr, const IronLIR_Func *fn) {
    types_visit(tr, fn->return_type);
    for (int i = 0; i < fn->param_count; i++) types_visit(tr, fn->params[i].type);
    types_visit_captures(tr, fn->capture_metadata, fn->capture_count);
    for (int b = 0; b < fn->block_count; b++) {
        const IronLIR_Block *blk = fn->blocks[b];
        for (int k = 0; k < blk->instr_count; k++) {
            const IronLIR_Instr *in = blk->instrs[k];
            if (!in) continue;
            types_visit(tr, in->type);
            switch ((int)in->kind) {
                case IRON_LIR_ALLOCA:    types_visit(tr, in->alloca.alloc_type); break;
                case IRON_LIR_CAST:      types_visit(tr, in->cast.target_type); break;
                case IRON_LIR_CONSTRUCT: types_visit(tr, in->construct.type); break;
                case IRON_LIR_ARRAY_LIT: types_visit(tr, in->array_lit.elem_type); break;
                case IRON_LIR_FUNC_REF:  types_visit(tr, in->func_ref.res_elem); break;
                case IRON_LIR_MAKE_CLOSURE:
                    types_visit_captures(tr, in->make_closure.capture_metadata,
                                         in->make_closure.capture_count);
                    break;
                case IRON_LIR_SPAWN:
                    types_visit_captures(tr, in->spawn.capture_metadata,
                                         in->spawn.capture_count);
                    break;
                case IRON_LIR_PARALLEL_FOR:
                    types_visit_captures(tr, in->parallel_for.capture_metadata,
                                         in->parallel_for.capture_count);
                    break;
                /* -Wswitch-enum opt-out: no other instruction carries a type
                 * besides its result type. */
                default:
                    break;
            }
        }
    }
}

/* The types the functions marked in `live` (all when NULL), the globals,
 * the extern declarations and the interfaces use. */
static void types_collect(TypeReach *tr, const IronLIR_Module *module, const bool *live) {
    for (int fi = 0; fi < module->func_count; fi++) {
        const IronLIR_Func *f = module->funcs[fi];
        if (!f || (live && !live[fi])) continue;
        types_visit_func(tr, f);
    }
    for (int g = 0; g < module->global_count; g++) types_visit(tr, module->globals[g].type);
    for (int e = 0; e < module->extern_decl_count; e++) {
        const IronLIR_ExternDecl *ed = module->extern_decls[e];
        if (!ed) continue;
        types_visit(tr, ed->return_type);
        for (int p = 0; p < ed->param_count; p++) types_visit(tr, ed->param_types[p]);
    }
    if (tr->ifaces && tr->ifaces->map)
        for (ptrdiff_t i = 0; i < shlen(tr->ifaces->map); i++)
            types_visit_iface(tr, tr->ifaces->map[i].key);
}

void iron_lir_keep_used_implementors(const IronLIR_Module *module, Iron_IfaceRegistry *ifaces) {
    if (!module || !ifaces || !ifaces->map) return;
    TypeReach tr = { NULL, NULL, ifaces, NULL, false };
    sh_new_strdup(tr.names);
    types_collect(&tr, module, NULL);
    /* (An implementor found here was walked with its fields already: keeping
     * it brings no other type into use, and one walk is enough.) */
    for (ptrdiff_t i = 0; i < shlen(ifaces->map); i++) {
        Iron_IfaceEntry *e = &ifaces->map[i].value;
        for (int k = 0; k < e->impl_count; k++) {
            Iron_IfaceImpl *impl = &e->impls[k];
            if (impl->is_alive || !impl->type_name || shgeti(tr.names, impl->type_name) < 0) continue;
            impl->is_alive = true;
            e->alive_count++;
        }
    }
    shfree(tr.names);
    hmfree(tr.seen);
}

int iron_lir_prune_unused_types(IronLIR_Module *module, const Iron_IfaceRegistry *ifaces) {
    if (!module || module->type_decl_count == 0) return 0;
    TypeReach tr = { NULL, NULL, (Iron_IfaceRegistry *)ifaces, NULL, false };
    sh_new_strdup(tr.names);
    types_collect(&tr, module, NULL);

    int kept = 0, removed = 0;
    for (int i = 0; i < module->type_decl_count; i++) {
        IronLIR_TypeDecl *td = module->type_decls[i];
        if (!td || !td->name || shgeti(tr.names, td->name) >= 0) module->type_decls[kept++] = td;
        else removed++;
    }
    arrsetlen(module->type_decls, kept);
    module->type_decl_count = kept;
    shfree(tr.names);
    hmfree(tr.seen);
    return removed;
}

struct IronLIR_TypeUse {
    TypeReach types;
    ptrdiff_t keyed;                                  /* names of `types` that are in `used` */
    struct { char *key; bool value; } *used;          /* the types in use, by their comparison key */
    struct { char *key; bool value; } *declared;      /* every declared type */
};

IronLIR_TypeUse *iron_lir_type_use_new(void) {
    IronLIR_TypeUse *use = (IronLIR_TypeUse *)calloc(1, sizeof(*use));
    if (!use) return NULL;
    use->types.list_methods = true;
    sh_new_strdup(use->types.names);
    sh_new_strdup(use->types.methods);
    sh_new_strdup(use->used);
    sh_new_strdup(use->declared);
    return use;
}

void iron_lir_type_use_add(IronLIR_TypeUse *use, const IronLIR_Module *module, const IronLIR_Func *fn) {
    char buf[512];
    if (shlen(use->declared) == 0)
        for (int ti = 0; ti < module->type_decl_count; ti++) {
            const IronLIR_TypeDecl *td = module->type_decls[ti];
            if (td && td->name) shput(use->declared, reach_key(td->name, buf, sizeof(buf)), true);
        }
    types_visit_func(&use->types, fn);
    for (; use->keyed < shlen(use->types.names); use->keyed++)
        shput(use->used, reach_key(use->types.names[use->keyed].key, buf, sizeof(buf)), true);
}

bool iron_lir_type_use_runs(IronLIR_TypeUse *use, const IronLIR_Func *fn) {
    char key[512];
    const char *name = fn->dispatch_of ? fn->dispatch_of : fn->name;
    /* (a name that is cut is not compared) */
    if (strlen(name) + 1 >= sizeof(key)) return true;
    reach_key(name, key, sizeof(key));
    size_t kl = strlen(key);
    bool declared = false, code = false;
    for (size_t i = 1; i + 1 < kl; i++) {
        if (key[i] != '_') continue;
        const char *method = key + i + 1;
        bool runs = shgeti(use->types.methods, method) >= 0;
        for (size_t h = 0; h < sizeof(k_hook_methods) / sizeof(k_hook_methods[0]); h++)
            if (strcmp(method, k_hook_methods[h]) == 0) runs = true;
        code = code || runs;
        key[i] = '\0';
        bool used = runs && shgeti(use->used, key) >= 0;
        declared = declared || shgeti(use->declared, key) >= 0;
        key[i] = '_';
        if (used) return true;
    }
    return code && !declared;
}

void iron_lir_type_use_free(IronLIR_TypeUse *use) {
    if (!use) return;
    shfree(use->types.names);
    hmfree(use->types.seen);
    shfree(use->types.methods);
    shfree(use->used);
    shfree(use->declared);
    free(use);
}
