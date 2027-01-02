#include "analyzer/library.h"
#include "analyzer/generics.h"
#include "hir/stdlib_origin.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>

/* Check the written API before instantiation: even an unused template goes
 * into the stub, and the types substituted by a caller are not part of the
 * declaration. Private fields, bodies and implementations may use private
 * types. The stub still needs those declarations for layout and code. */
typedef struct {
    bool hidden;
    Iron_ObjectDecl *object;
} LibraryTypeInfo;

typedef struct {
    char *key;
    LibraryTypeInfo value;
} LibraryType;

typedef struct {
    LibraryType *types;
    Iron_Arena *arena;
    Iron_DiagList *diags;
    Iron_Node **outer, **params;
    int outer_count, param_count;
} LibrarySignature;

static bool signature_param(Iron_Node **params, int count, const char *name) {
    for (int i = 0; i < count; i++) {
        Iron_Node *p = params[i];
        if (p && p->kind == IRON_NODE_IDENT && !strcmp(((Iron_Ident *)p)->name, name))
            return true;
    }
    return false;
}

static void signature_error(Iron_Arena *arena, Iron_DiagList *diags,
                            const char *name, Iron_Span at) {
    if (!name) return;
    char msg[512];
    snprintf(msg, sizeof(msg), "public library signature names private type '%s'", name);
    iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_CROSS_MODULE_PRIVATE, at,
                   iron_arena_strdup(arena, msg, strlen(msg)),
                   "mark the type `pub` or use a public type in the signature");
}

static void signature_name(LibrarySignature *s, const char *name, Iron_Span at) {
    if (!name || !shget(s->types, name).hidden ||
        signature_param(s->params, s->param_count, name) ||
        signature_param(s->outer, s->outer_count, name)) return;
    signature_error(s->arena, s->diags, name, at);
}

static void signature_type(LibrarySignature *s, Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_TYPE_ANNOTATION) return;
    Iron_TypeAnnotation *t = (Iron_TypeAnnotation *)n;
    if (!t->array_elem_ann && !t->is_func && !t->is_tuple && !t->is_pointer &&
        !t->is_rc && !t->is_weak_rc && !t->is_self_type)
        signature_name(s, t->name, t->span);
    for (int i = 0; i < t->generic_arg_count; i++) signature_type(s, t->generic_args[i]);
    for (int i = 0; i < t->func_param_count; i++) signature_type(s, t->func_params[i]);
    for (int i = 0; i < t->tuple_elem_count; i++) signature_type(s, t->tuple_elems[i]);
    signature_type(s, t->func_return);
    signature_type(s, t->pointer_pointee);
    signature_type(s, t->rc_inner);
    signature_type(s, t->weak_rc_inner);
    signature_type(s, t->array_elem_ann);
}

static void signature_bounds(LibrarySignature *s, Iron_Node **params, int count) {
    for (int i = 0; i < count; i++) {
        if (params[i]->kind != IRON_NODE_IDENT) continue;
        Iron_Ident *p = (Iron_Ident *)params[i];
        signature_name(s, p->constraint_name, p->span);
    }
}

static void signature_call(LibrarySignature *s, Iron_Node **params, int count, Iron_Node *ret) {
    signature_bounds(s, s->params, s->param_count);
    for (int i = 0; i < count; i++)
        signature_type(s, ((Iron_Param *)params[i])->type_ann);
    signature_type(s, ret);
}

/* Declared by another library's stub or by the standard library, whose
 * types every program has whether they say `pub` or not (#2540). */
static bool not_of_this_library(Iron_Span at) {
    return iron_origin_is_library_stub(at.filename) || iron_stdlib_origin_classify(at.filename) == 1;
}

/* The stub states nothing of what a function sends on a channel, or of the
 * lock it takes, so a program could go on using an object the library sent
 * (#2540, #4005). Until it does, the library's own source cannot name them. */
void iron_check_library_tokens(const Iron_Token *tokens, int count, Iron_Arena *arena,
                               Iron_DiagList *diags) {
    static const char *const names[] = { "Channel", "Mutex", "RWLock" };
    for (int i = 0; i < count; i++) {
        const Iron_Token *t = &tokens[i];
        if (t->kind != IRON_TOK_IDENTIFIER || !t->value ||
            iron_stdlib_origin_classify(t->filename) == 1) continue;
        for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); k++) {
            if (strcmp(t->value, names[k]) != 0) continue;
            char msg[160];
            snprintf(msg, sizeof(msg), "a library cannot use '%s' yet", names[k]);
            Iron_Span at = { .filename = t->filename, .line = t->line, .col = t->col,
                             .end_line = t->line, .end_col = t->col + t->len };
            iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_TYPE_MISMATCH, at,
                           iron_arena_strdup(arena, msg, strlen(msg)),
                           "the library's stub cannot say which objects it hands to another "
                           "thread: keep this part in the program that uses the library");
        }
    }
}

void iron_check_library_signatures(Iron_Program *prog, Iron_Arena *arena, Iron_DiagList *diags) {
    LibraryType *types = NULL;
    for (int i = 0; i < prog->decl_count; i++) {
        Iron_Node *d = prog->decls[i];
        if (!d || iron_stdlib_origin_classify(d->span.filename) == 1) continue;
        if (d->kind == IRON_NODE_OBJECT_DECL) {
            Iron_ObjectDecl *o = (Iron_ObjectDecl *)d;
            if (!o->is_patch) shput(types, o->name, ((LibraryTypeInfo){ !o->is_pub, o }));
        } else if (d->kind == IRON_NODE_ENUM_DECL) {
            Iron_EnumDecl *e = (Iron_EnumDecl *)d;
            shput(types, e->name, ((LibraryTypeInfo){ !e->is_pub, NULL }));
        } else if (d->kind == IRON_NODE_INTERFACE_DECL) {
            Iron_InterfaceDecl *in = (Iron_InterfaceDecl *)d;
            shput(types, in->name, ((LibraryTypeInfo){ !in->is_pub, NULL }));
        }
    }
    if (!types) return;
    for (int i = 0; i < prog->decl_count; i++) {
        Iron_Node *d = prog->decls[i];
        if (!d || not_of_this_library(d->span)) continue;
        LibrarySignature s = { .types = types, .arena = arena, .diags = diags };
        if (d->kind == IRON_NODE_FUNC_DECL) {
            Iron_FuncDecl *f = (Iron_FuncDecl *)d;
            if (!f->is_pub) continue;
            s.params = f->generic_params;
            s.param_count = f->generic_param_count;
            signature_call(&s, f->params, f->param_count, f->return_type);
        } else if (d->kind == IRON_NODE_METHOD_DECL) {
            Iron_MethodDecl *m = (Iron_MethodDecl *)d;
            if (!m->is_pub || m->is_synth_accessor || !m->type_name) continue;
            Iron_ObjectDecl *o = shget(types, m->type_name).object;
            if (!o || !o->is_pub || iron_origin_is_library_stub(o->span.filename)) continue;
            s.outer = o->generic_params;
            s.outer_count = o->generic_param_count;
            s.params = m->generic_params;
            s.param_count = m->generic_param_count;
            signature_call(&s, m->params, m->param_count, m->return_type);
        } else if (d->kind == IRON_NODE_INTERFACE_DECL) {
            Iron_InterfaceDecl *in = (Iron_InterfaceDecl *)d;
            if (!in->is_pub) continue;
            for (int j = 0; j < in->method_count; j++) {
                Iron_FuncDecl *f = (Iron_FuncDecl *)in->method_sigs[j];
                s.params = f->generic_params;
                s.param_count = f->generic_param_count;
                signature_call(&s, f->params, f->param_count, f->return_type);
            }
        } else if (d->kind == IRON_NODE_OBJECT_DECL) {
            Iron_ObjectDecl *o = (Iron_ObjectDecl *)d;
            if (!o->is_pub || o->is_patch) continue;
            s.outer = o->generic_params;
            s.outer_count = o->generic_param_count;
            signature_bounds(&s, s.outer, s.outer_count);
            for (int j = 0; j < o->field_count; j++) {
                Iron_Field *field = (Iron_Field *)o->fields[j];
                if (field->is_pub) signature_type(&s, field->type_ann);
            }
        } else if (d->kind == IRON_NODE_ENUM_DECL) {
            Iron_EnumDecl *e = (Iron_EnumDecl *)d;
            if (!e->is_pub) continue;
            s.outer = e->generic_params;
            s.outer_count = e->generic_param_count;
            signature_bounds(&s, s.outer, s.outer_count);
            for (int j = 0; j < e->variant_count; j++) {
                Iron_EnumVariant *v = (Iron_EnumVariant *)e->variants[j];
                for (int k = 0; k < v->payload_count; k++)
                    signature_type(&s, v->payload_type_anns[k]);
            }
        } else if (d->kind == IRON_NODE_VAL_DECL) {
            Iron_ValDecl *v = (Iron_ValDecl *)d;
            if (v->is_pub) signature_type(&s, v->type_ann);
        } else if (d->kind == IRON_NODE_VAR_DECL) {
            Iron_VarDecl *v = (Iron_VarDecl *)d;
            if (v->is_pub) signature_type(&s, v->type_ann);
        }
    }
    shfree(types);
}

/* The stub gives an inferred global an explicit type. Inspect only the
 * parts of that type a caller sees, never the fields of a named object. */
static const char *private_global_type(const Iron_Type *t) {
    if (!t) return NULL;
    Iron_Type **parts = NULL;
    int count = 0;
    switch (t->kind) {
    case IRON_TYPE_OBJECT: {
        Iron_ObjectDecl *o = t->object.decl;
        if (o && o->name) {
            Iron_Node *base = iron_generics_instance_of(o->name, &parts, &count);
            if (base && base->kind == IRON_NODE_OBJECT_DECL) o = (Iron_ObjectDecl *)base;
            if (!o->is_pub && iron_stdlib_origin_classify(o->span.filename) != 1) return o->name;
        }
        const char *hidden = private_global_type(t->object.elem);
        if (hidden) return hidden;
        hidden = private_global_type(t->object.elem2);
        if (hidden) return hidden;
        break;
    }
    case IRON_TYPE_INTERFACE:
        return t->interface.decl && !t->interface.decl->is_pub &&
               iron_stdlib_origin_classify(t->interface.decl->span.filename) != 1
                   ? t->interface.decl->name : NULL;
    case IRON_TYPE_ENUM:
        if (t->enu.decl && !t->enu.decl->is_pub &&
            iron_stdlib_origin_classify(t->enu.decl->span.filename) != 1) return t->enu.decl->name;
        parts = t->enu.type_args;
        count = t->enu.type_arg_count;
        break;
    case IRON_TYPE_TUPLE:
        parts = t->tuple.elem_types;
        count = t->tuple.elem_count;
        break;
    case IRON_TYPE_FUNC: {
        const char *hidden = private_global_type(t->func.return_type);
        if (hidden) return hidden;
        parts = t->func.param_types;
        count = t->func.param_count;
        break;
    }
    case IRON_TYPE_NULLABLE: return private_global_type(t->nullable.inner);
    case IRON_TYPE_RC:       return private_global_type(t->rc.inner);
    case IRON_TYPE_WEAK_RC:  return private_global_type(t->weak_rc.inner);
    case IRON_TYPE_PTR:      return private_global_type(t->ptr.pointee);
    case IRON_TYPE_ARRAY:    return private_global_type(t->array.elem);
    case IRON_TYPE_VIEW:     return private_global_type(t->view.elem);
    case IRON_TYPE_INT: case IRON_TYPE_INT8: case IRON_TYPE_INT16:
    case IRON_TYPE_INT32: case IRON_TYPE_INT64: case IRON_TYPE_UINT:
    case IRON_TYPE_UINT8: case IRON_TYPE_UINT16: case IRON_TYPE_UINT32:
    case IRON_TYPE_UINT64: case IRON_TYPE_FLOAT: case IRON_TYPE_FLOAT32:
    case IRON_TYPE_FLOAT64: case IRON_TYPE_BOOL: case IRON_TYPE_STRING:
    case IRON_TYPE_SIMD: case IRON_TYPE_GENERIC_PARAM: case IRON_TYPE_VOID:
    case IRON_TYPE_NULL: case IRON_TYPE_ERROR:
        return NULL;
    }
    for (int i = 0; i < count; i++) {
        const char *hidden = private_global_type(parts[i]);
        if (hidden) return hidden;
    }
    return NULL;
}

void iron_check_library_globals(Iron_Program *prog, Iron_Arena *arena, Iron_DiagList *diags) {
    for (int i = 0; i < prog->decl_count; i++) {
        Iron_Node *d = prog->decls[i];
        if (!d || not_of_this_library(d->span)) continue;
        if (d->kind == IRON_NODE_VAL_DECL) {
            Iron_ValDecl *v = (Iron_ValDecl *)d;
            if (!v->is_pub || v->type_ann) continue;
            Iron_Type *t = v->declared_type;
            if (v->binding_count && t && t->kind == IRON_TYPE_TUPLE) {
                for (int j = 0; j < v->binding_count && j < t->tuple.elem_count; j++)
                    if (v->binding_names[j])
                        signature_error(arena, diags, private_global_type(t->tuple.elem_types[j]), d->span);
            } else {
                signature_error(arena, diags, private_global_type(t), d->span);
            }
        } else if (d->kind == IRON_NODE_VAR_DECL) {
            Iron_VarDecl *v = (Iron_VarDecl *)d;
            if (v->is_pub && !v->type_ann)
                signature_error(arena, diags, private_global_type(v->declared_type), d->span);
        }
    }
}

void iron_check_library_interface(Iron_Arena *arena, Iron_DiagList *diags) {
    int version = 0;
    const char *file;
    for (int i = 0; (file = iron_stub_generated_get(i, &version)) != NULL; i++) {
        if (version == IRON_LIBRARY_INTERFACE_VERSION) continue;
        char states[64], msg[512];
        if (version) snprintf(states, sizeof(states), "states version %d of", version);
        else snprintf(states, sizeof(states), "does not state the version of");
        snprintf(msg, sizeof(msg),
                 "`%s` %s the C interface of its library, and this compiler has version %d: "
                 "calls into the library would pass and read values differently on the two sides",
                 file, states, IRON_LIBRARY_INTERFACE_VERSION);
        iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_LIBRARY_VERSION,
                       iron_span_make(iron_arena_strdup(arena, file, strlen(file)), 1, 1, 1, 1),
                       iron_arena_strdup(arena, msg, strlen(msg)),
                       version > IRON_LIBRARY_INTERFACE_VERSION
                           ? "build the program with the compiler that built the library, or build the "
                             "library again with this one"
                           : "build the library again with this compiler");
    }
}
