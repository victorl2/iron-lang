/* lir_reach.c -- drop the functions a program cannot call (#1123).
 * See lir_reach.h for the roots and the edges. */
#include "lir/lir_reach.h"
#include "util/arena.h"
#include "vendor/stb_ds.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* The names the emitter calls without a call instruction in the LIR: the
 * drop and copy glue calls a type's drop / copy / clone method, the hash
 * tables call hash and equals, string conversion to_string. */
static const char *const k_hook_methods[] = {
    "drop", "copy", "clone", "hash", "equals", "to_string",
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

    char buf[512];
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
        bool root = f->is_extern || f->block_count == 0 ||
                    strcmp(f->name, "main") == 0 || strcmp(f->name, "Iron_main") == 0 ||
                    reach_is_lifted(f->name) ||
                    (opts && opts->archive && (!f->from_stdlib || f->public_api));
        if (!root) {
            const char *key = reach_key(f->name, buf, sizeof(buf));
            for (ptrdiff_t h = 0; h < arrlen(hooks) && !root; h++)
                root = reach_ends_with_method(key, hooks[h]) || strcmp(key, hooks[h]) == 0;
        }
        if (root) reach_mark_index(&rc, fi);
    }
    for (int t = 0; t < module->test_count; t++)
        reach_mark_decl_name(&rc, module->test_funcs[t]);

    while (arrlen(rc.work) > 0) {
        int fi = arrpop(rc.work);
        reach_scan_func(&rc, module->funcs[fi]);
    }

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

    for (ptrdiff_t i = 0; i < shlen(rc.by_name); i++) arrfree(rc.by_name[i].value);
    shfree(rc.by_name);
    arrfree(hooks);
    arrfree(rc.work);
    free(rc.live);
    return removed;
}
