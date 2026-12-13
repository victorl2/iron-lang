#include "analyzer/iface_collect.h"
#include "hir/stdlib_origin.h"
#include "vendor/stb_ds.h"
#include <string.h>
#include <stdlib.h>

/* The interface registry (Iron_IfaceRegistry) is built once per analysis
 * and held in Iron_AnalyzeResult.iface_registry. Its stb_ds map and each
 * entry's `impls` array live on the heap; nothing changes them after
 * iron_iface_collect returns, so the arena frees them, with the map pointer
 * as the hook's context. The LSP analyzes once per edit in one process,
 * where leaving them to process exit grew memory without bound. */

static void iface_registry_free(void *ctx) {
    Iron_IfaceRegistry reg = { .map = ctx, .arena = NULL };
    for (int i = 0; i < shlen(reg.map); i++) {
        arrfree(reg.map[i].value.impls);
    }
    shfree(reg.map);
}

/* ── Comparator for sorting implementors alphabetically ─────────────────── */

static int cmp_impl_by_name(const void *a, const void *b) {
    const Iron_IfaceImpl *ia = (const Iron_IfaceImpl *)a;
    const Iron_IfaceImpl *ib = (const Iron_IfaceImpl *)b;
    return strcmp(ia->type_name, ib->type_name);
}

/* ── Build the interface registry ───────────────────────────────────────── */

Iron_IfaceRegistry iron_iface_collect(Iron_Program *program, Iron_Arena *arena) {
    Iron_IfaceRegistry reg = { .map = NULL, .arena = arena };
    sh_new_arena(reg.map);

    /* Pass 1: register all interfaces */
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *decl = program->decls[i];
        if (decl->kind != IRON_NODE_INTERFACE_DECL) continue;
        Iron_InterfaceDecl *iface = (Iron_InterfaceDecl *)decl;

        Iron_IfaceEntry entry = {
            .iface_name  = iface->name,
            .iface_decl  = iface,
            .iface_type  = NULL,
            .impls       = NULL,
            .impl_count  = 0,
            .alive_count = 0,
        };
        shput(reg.map, iface->name, entry);
    }

    /* Pass 2: scan all object declarations for `impl` clauses */
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *decl = program->decls[i];
        if (decl->kind != IRON_NODE_OBJECT_DECL) continue;
        Iron_ObjectDecl *obj = (Iron_ObjectDecl *)decl;

        for (int j = 0; j < obj->implements_count; j++) {
            const char *iface_name = obj->implements_names[j];
            int idx = shgeti(reg.map, iface_name);
            if (idx < 0) continue;  /* an unknown name is E0202 (check_interface_names) */

            Iron_IfaceImpl impl = {
                .type_name = obj->name,
                .tag       = 0,  /* assigned after sorting */
                .decl      = obj,
                .type      = NULL,
                .is_alive  = true,  /* assume alive until dead elimination */
            };
            arrput(reg.map[idx].value.impls, impl);
            reg.map[idx].value.impl_count++;
        }
    }

    /* Pass 3: sort implementors alphabetically and assign canonical tags */
    for (int i = 0; i < shlen(reg.map); i++) {
        Iron_IfaceEntry *entry = &reg.map[i].value;
        if (entry->impl_count > 1) {
            qsort(entry->impls, (size_t)entry->impl_count,
                  sizeof(Iron_IfaceImpl), cmp_impl_by_name);
        }
        for (int j = 0; j < entry->impl_count; j++) {
            entry->impls[j].tag = j;
        }
        entry->alive_count = entry->impl_count;
    }

    (void)iron_arena_on_free(arena, iface_registry_free, reg.map);
    return reg;
}

/* ── Lookup ─────────────────────────────────────────────────────────────── */

Iron_IfaceEntry *iron_iface_lookup(Iron_IfaceRegistry *reg, const char *iface_name) {
    int idx = shgeti(reg->map, iface_name);
    if (idx < 0) return NULL;
    return &reg->map[idx].value;
}

/* ── Dead implementor elimination ───────────────────────────────────────── */

/* The names of the types the program constructs (`T(...)` or a
 * construct expression), collected in one walk: an implementor nothing
 * constructs is dead. (One walk of the whole program per implementor cost
 * as much as the rest of a check once a module declares dozens.) */
typedef struct { char *key; int value; } InstSet;

static bool inst_collect_visit(Iron_Visitor *v, Iron_Node *node) {
    InstSet **set = (InstSet **)v->ctx;
    const char *name = NULL;
    if (node->kind == IRON_NODE_CONSTRUCT) {
        name = ((Iron_ConstructExpr *)node)->type_name;
    } else if (node->kind == IRON_NODE_CALL) {
        /* Iron uses Call(FuncRef("TypeName"), args) for object
         * construction (e.g., Circle(10)). */
        Iron_CallExpr *call = (Iron_CallExpr *)node;
        if (call->callee && call->callee->kind == IRON_NODE_IDENT)
            name = ((Iron_Ident *)call->callee)->name;
    }
    if (name && shgeti(*set, name) < 0) shput(*set, name, 1);
    return true;
}

void iron_iface_eliminate_dead(Iron_IfaceRegistry *reg, Iron_Program *program) {
    InstSet *made = NULL;
    sh_new_strdup(made);
    Iron_Visitor vis = { .ctx = &made, .visit_node = inst_collect_visit, .post_visit = NULL };
    iron_ast_walk((Iron_Node *)program, &vis);
    for (int i = 0; i < shlen(reg->map); i++) {
        Iron_IfaceEntry *entry = &reg->map[i].value;
        int alive = 0;
        for (int j = 0; j < entry->impl_count; j++) {
            Iron_IfaceImpl *impl = &entry->impls[j];
            impl->is_alive = impl->type_name && shgeti(made, impl->type_name) >= 0;
            if (impl->is_alive) alive++;
        }
        entry->alive_count = alive;
    }
    shfree(made);
}

void iron_iface_fix_library_abi(Iron_IfaceRegistry *reg, bool archive) {
    for (int i = 0; i < shlen(reg->map); i++) {
        Iron_IfaceEntry *entry = &reg->map[i].value;
        if (archive || (entry->iface_decl &&
                        iron_origin_is_library_stub(entry->iface_decl->span.filename)))
            entry->library_abi = true;
        int alive = 0;
        for (int j = 0; j < entry->impl_count; j++) {
            Iron_IfaceImpl *impl = &entry->impls[j];
            if (!impl->is_alive && impl->decl && impl->decl->generic_param_count == 0 &&
                (archive || iron_origin_is_library_stub(impl->decl->span.filename)))
                impl->is_alive = true;
            if (impl->is_alive) alive++;
        }
        entry->alive_count = alive;
    }
}

int iron_iface_alive_count(Iron_IfaceEntry *entry) {
    return entry->alive_count;
}

int iron_iface_count(Iron_IfaceRegistry *reg) {
    return (int)shlen(reg->map);
}
