/* Interface default-body monomorphisation. See iface_defaults.h. */

#include "analyzer/iface_defaults.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>

static Iron_InterfaceDecl *find_interface(Iron_Program *program, int limit,
                                          const char *name) {
    for (int i = 0; i < limit; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_INTERFACE_DECL) continue;
        Iron_InterfaceDecl *idecl = (Iron_InterfaceDecl *)d;
        if (idecl->name && strcmp(idecl->name, name) == 0) return idecl;
    }
    return NULL;
}

/* "Type.method" for every method declaration: whether an implementor
 * defines a method itself (a scan of every declaration per implementor and
 * method cost as much as the rest of a check for a module with dozens of
 * implementors). */
typedef struct { char *key; int value; } MethodSet;

static void method_key(char *buf, size_t n, const char *type_name, const char *method_name) {
    snprintf(buf, n, "%s.%s", type_name, method_name);
}

static void methods_add_from(MethodSet **set, Iron_Program *program, int from) {
    char key[512];
    for (int m = from; m < program->decl_count; m++) {
        Iron_Node *d = program->decls[m];
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        Iron_MethodDecl *md = (Iron_MethodDecl *)d;
        if (!md->type_name || !md->method_name) continue;
        method_key(key, sizeof(key), md->type_name, md->method_name);
        if (shgeti(*set, key) < 0) shput(*set, key, 1);
    }
}

static bool has_method(MethodSet *set, const char *type_name, const char *method_name) {
    char key[512];
    method_key(key, sizeof(key), type_name, method_name);
    return shgeti(set, key) >= 0;
}

/* Append `patch object <type> { <the default method> }` to the program:
 * the patch declaration and the method, as the parser makes them for that
 * source (iron_parse_patch_decl), with the method's parameters, return
 * type and body a copy of the default's. Nodes live in the caller's arena;
 * spans are the default's own, in the interface's file. */
static void synthesize_one(Iron_Program *program, Iron_Arena *arena,
                           const char *type_name, Iron_FuncDecl *sig) {
    /* The default as a declaration: parameters, return type and body. The
     * copy is compiler-generated code for a type that opted in with `impl`:
     * it may use the generated-code forms (#455). */
    Iron_FuncDecl *copy = (Iron_FuncDecl *)iron_ast_clone(arena, (Iron_Node *)sig, true);
    if (!copy) return;
    Iron_Span at = sig->span;
    /* Where the parser puts the receiver: the `func` keyword. */
    Iron_Span func_kw = iron_span_make(at.filename, at.line, at.col, at.line, at.col + 3);

    Iron_ObjectDecl *patch = ARENA_ALLOC(arena, Iron_ObjectDecl);
    Iron_MethodDecl *m = ARENA_ALLOC(arena, Iron_MethodDecl);
    if (!patch || !m) iron_oom_abort("iface_defaults.c:synthesize_one");
    patch->kind = IRON_NODE_OBJECT_DECL;
    patch->span = at;
    patch->name = type_name;
    patch->is_patch = true;
    patch->target_type_name = type_name;

    Iron_Node **params = copy->params;
    int param_count = copy->param_count;
    if (!sig->is_static) {
        Iron_Param *self = ARENA_ALLOC(arena, Iron_Param);
        Iron_TypeAnnotation *self_type = ARENA_ALLOC(arena, Iron_TypeAnnotation);
        if (!self || !self_type) iron_oom_abort("iface_defaults.c:synthesize_one self");
        self_type->kind = IRON_NODE_TYPE_ANNOTATION;
        self_type->span = func_kw;
        self_type->name = type_name;
        self->kind = IRON_NODE_PARAM;
        self->span = func_kw;
        self->name = "self";
        self->type_ann = (Iron_Node *)self_type;
        /* Mutating unless readonly or pure, as for a method of a patch. */
        self->is_mut_receiver = !(sig->is_readonly || sig->is_pure);
        params = (Iron_Node **)iron_arena_arr_new(arena, (size_t)param_count + 1,
                                                  sizeof(Iron_Node *));
        if (!params) iron_oom_abort("iface_defaults.c:synthesize_one params");
        params[0] = (Iron_Node *)self;
        for (int i = 0; i < param_count; i++) params[i + 1] = copy->params[i];
        param_count++;
    }

    m->kind = IRON_NODE_METHOD_DECL;
    m->span = at;
    m->type_name = type_name;
    m->method_name = sig->name;
    m->params = params;
    m->param_count = param_count;
    m->return_type = copy->return_type;
    m->body = copy->body;
    m->is_receiver_form = true;
    m->is_readonly = sig->is_readonly;
    m->is_pure = sig->is_pure;
    m->is_static = sig->is_static;
    m->is_fusible = sig->is_fusible;
    m->hints = sig->hints;
    m->doc_comment = sig->doc_comment;
    m->directives = sig->directives;
    m->directive_count = sig->directive_count;
    m->is_patch_member = true;
    m->is_iface_default = true;
    m->token_hash = sig->token_hash;

    arrput(program->decls, (Iron_Node *)patch);
    arrput(program->decls, (Iron_Node *)m);
    program->decl_count += 2;
}

void iron_iface_synthesize_defaults(Iron_Program *program, Iron_Arena *arena,
                                    Iron_DiagList *diags) {
    (void)diags;
    if (!program || !program->decls) return;
    /* Snapshot: only user-written declarations are candidates; the decls we
     * append are never implementors or interfaces themselves. */
    int limit = program->decl_count;
    MethodSet *methods = NULL;
    sh_new_strdup(methods);
    methods_add_from(&methods, program, 0);
    for (int i = 0; i < limit; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
        if (!od->name || od->implements_count == 0 || !od->implements_names) continue;
        for (int j = 0; j < od->implements_count; j++) {
            const char *iface_name = od->implements_names[j];
            if (!iface_name) continue;
            Iron_InterfaceDecl *idecl = find_interface(program, limit, iface_name);
            if (!idecl) continue;
            for (int k = 0; k < idecl->method_count; k++) {
                Iron_Node *sig_node = idecl->method_sigs[k];
                if (!sig_node || sig_node->kind != IRON_NODE_FUNC_DECL) continue;
                Iron_FuncDecl *sig = (Iron_FuncDecl *)sig_node;
                if (!sig->body || !sig->name) continue;
                if (has_method(methods, od->name, sig->name)) continue;
                int before = program->decl_count;
                synthesize_one(program, arena, od->name, sig);
                methods_add_from(&methods, program, before);
            }
        }
    }
    shfree(methods);
}
