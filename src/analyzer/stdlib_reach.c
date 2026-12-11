/* stdlib_reach.c -- analyze only the standard library a program can reach
 * (#1288). See stdlib_reach.h. */
#include "analyzer/stdlib_reach.h"
#include "hir/stdlib_origin.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { char *key; int *value; } NameList;   /* name -> decl indices */
typedef struct { char *key; int value; } NameSet;

static _Thread_local bool g_requested;
static _Thread_local int  g_elided;      /* bodies set aside by this analysis */
static _Thread_local bool g_void;        /* an elided function was reached */
static _Thread_local int  g_fallbacks;

void iron_stdlib_elide_request(bool on) { g_requested = on; }
bool iron_stdlib_elide_requested(void) { return g_requested; }

void iron_stdlib_elide_begin(void) {
    g_elided = 0;
    g_void = false;
}

bool iron_stdlib_elided_any(void) { return g_elided > 0; }
int iron_stdlib_elided_count(void) { return g_elided; }

static bool env_on(const char *name) {
    const char *e = getenv(name);
    return e && e[0] && strcmp(e, "0") != 0;
}

static bool trace_on(void) { return env_on("IRON_STDLIB_TRACE"); }

bool iron_decl_body_elided(const Iron_Node *d) {
    if (!d) return false;
    if (d->kind == IRON_NODE_FUNC_DECL) return ((const Iron_FuncDecl *)d)->body_elided;
    if (d->kind == IRON_NODE_METHOD_DECL) return ((const Iron_MethodDecl *)d)->body_elided;
    return false;
}

void iron_decl_set_body_elided(Iron_Node *d) {
    if (!d) return;
    if (d->kind == IRON_NODE_FUNC_DECL) ((Iron_FuncDecl *)d)->body_elided = true;
    else if (d->kind == IRON_NODE_METHOD_DECL) ((Iron_MethodDecl *)d)->body_elided = true;
}

static const char *decl_label(const Iron_Node *d, char *buf, size_t n) {
    if (d && d->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *m = (const Iron_MethodDecl *)d;
        snprintf(buf, n, "%s.%s", m->type_name ? m->type_name : "?",
                 m->method_name ? m->method_name : "?");
    } else if (d && d->kind == IRON_NODE_FUNC_DECL) {
        snprintf(buf, n, "%s", ((const Iron_FuncDecl *)d)->name ? ((const Iron_FuncDecl *)d)->name : "?");
    } else {
        snprintf(buf, n, "?");
    }
    return buf;
}

void iron_stdlib_elide_reached(const Iron_Node *from, const Iron_Node *to) {
    if (!g_void && trace_on()) {
        char a[256], b[256];
        fprintf(stderr, "stdlib-elide: %s reaches elided %s: analyzed again whole\n",
                decl_label(from, a, sizeof(a)), decl_label(to, b, sizeof(b)));
    }
    g_void = true;
}

bool iron_stdlib_elide_void(void) { return g_void; }

void iron_stdlib_elide_fell_back(void) { g_fallbacks++; }
int iron_stdlib_elide_fallbacks(void) { return g_fallbacks; }

/* ── The closure ─────────────────────────────────────────────────────────── */

typedef struct {
    Iron_Program *program;
    NameSet  *func_names;    /* identifiers seen */
    NameSet  *method_names;  /* method call and field names seen */
    NameSet  *type_names;    /* types reached */
    NameSet  *iface_names;   /* names of interface methods */
    NameList *iface_of;      /* interface method name -> interface decls */
    NameList *implementors;  /* interface name -> its standard library implementors */
    NameSet  *dispatched;    /* implementors of a reached interface */
    NameSet  *all_funcs;     /* names of every free function */
    NameList *funcs;         /* candidate free functions by name */
    NameList *methods;       /* candidate methods by name */
    NameList *type_methods;  /* candidate methods by type */
    NameList *types;         /* standard library object and enum declarations */
    int      *queue;         /* stb_ds: decls to walk */
    bool     *kept;
    bool     *dispatch_only; /* kept only as an implementor's interface method */
    const char *dispatch_type;  /* walking a method kept only for dispatch: its type */
} Reach;

static void keep(Reach *r, int i) {
    if (r->kept[i]) {
        /* Kept for a call through an interface, and now reached directly:
         * walk it again, this time reaching its type. */
        if (r->dispatch_only[i]) {
            r->dispatch_only[i] = false;
            arrput(r->queue, i);
        }
        return;
    }
    r->kept[i] = true;
    arrput(r->queue, i);
}

static bool is_hook(const char *m) {
    static const char *const hooks[] = { "drop", "copy", "clone", "hash", "equals", "to_string",
                                         "init", NULL };
    for (int i = 0; hooks[i]; i++)
        if (strcmp(m, hooks[i]) == 0) return true;
    return false;
}

static void reach_interface(Reach *r, const char *name);
static bool is_stdlib(const Iron_Node *d);

static void reach_type(Reach *r, const char *name) {
    if (!name || !*name || shgeti(r->type_names, name) >= 0) return;
    /* A method kept for a call through an interface does not reach the
     * rest of its own type (its constructors, its `self`): if it calls
     * another method of its type, that one is elided, the borrow checker's
     * call graph sees it reached, and the analysis runs again whole. */
    if (r->dispatch_type && strcmp(r->dispatch_type, name) == 0) return;
    shput(r->type_names, (char *)name, 1);
    reach_interface(r, name);
    ptrdiff_t t = shgeti(r->types, name);
    if (t >= 0)
        for (ptrdiff_t k = 0; k < arrlen(r->types[t].value); k++) keep(r, r->types[t].value[k]);
    ptrdiff_t m = shgeti(r->type_methods, name);
    if (m < 0) return;
    for (ptrdiff_t k = 0; k < arrlen(r->type_methods[m].value); k++) {
        int i = r->type_methods[m].value[k];
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)r->program->decls[i];
        const char *mn = md->method_name;
        if (md->is_init || md->is_drop || md->is_copy || is_hook(mn) ||
            shgeti(r->method_names, mn) >= 0)
            keep(r, i);
    }
}

/* A call through a value of interface I runs the method of every
 * implementor: a reached interface reaches, in each of its standard library
 * implementors, the methods of its own that the program calls. The
 * implementors' other methods (constructors, option packs) stay unreached:
 * no value of an implementor the program does not name can exist. */
static void reach_dispatch(Reach *r, const char *type, const char *method) {
    ptrdiff_t m = shgeti(r->type_methods, type);
    if (m < 0) return;
    for (ptrdiff_t k = 0; k < arrlen(r->type_methods[m].value); k++) {
        int i = r->type_methods[m].value[k];
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)r->program->decls[i];
        if (!md->method_name || shgeti(r->iface_names, md->method_name) < 0) continue;
        if (r->kept[i]) continue;
        if (method ? strcmp(md->method_name, method) == 0
                   : shgeti(r->method_names, md->method_name) >= 0) {
            keep(r, i);
            r->dispatch_only[i] = true;
        }
    }
}

static void reach_interface(Reach *r, const char *name) {
    ptrdiff_t t = shgeti(r->implementors, name);
    if (t < 0) return;
    for (ptrdiff_t k = 0; k < arrlen(r->implementors[t].value); k++) {
        const Iron_ObjectDecl *o = (const Iron_ObjectDecl *)r->program->decls[r->implementors[t].value[k]];
        if (shgeti(r->dispatched, o->name) >= 0) continue;
        shput(r->dispatched, (char *)o->name, 1);
        reach_dispatch(r, o->name, NULL);
    }
}

static void reach_method(Reach *r, const char *name) {
    if (!name || !*name || shgeti(r->method_names, name) >= 0) return;
    shput(r->method_names, (char *)name, 1);
    ptrdiff_t m = shgeti(r->methods, name);
    if (m < 0) return;
    for (ptrdiff_t k = 0; k < arrlen(r->methods[m].value); k++) {
        int i = r->methods[m].value[k];
        const char *tn = ((const Iron_MethodDecl *)r->program->decls[i])->type_name;
        /* A method of a builtin type (no declaration of its own) is there
         * whatever the program names. */
        if (!tn || shgeti(r->type_names, tn) >= 0 || shgeti(r->types, tn) < 0) keep(r, i);
    }
    if (shgeti(r->iface_names, name) >= 0)
        for (ptrdiff_t k = 0; k < shlen(r->dispatched); k++) reach_dispatch(r, r->dispatched[k].key, name);
}

/* The parameters of a method, its receiver left out. */
static int method_arity(const Iron_MethodDecl *m) {
    return m->param_count - (m->is_receiver_form ? 1 : 0);
}

/* The parameters interface `id` gives its method `name`, or -1. */
static int interface_arity(const Iron_InterfaceDecl *id, const char *name) {
    for (int i = 0; i < id->method_count; i++) {
        const Iron_Node *s = id->method_sigs[i];
        if (s && s->kind == IRON_NODE_FUNC_DECL && ((const Iron_FuncDecl *)s)->name &&
            strcmp(((const Iron_FuncDecl *)s)->name, name) == 0)
            return ((const Iron_FuncDecl *)s)->param_count;
    }
    return -1;
}

/* Whether every interface declaring method `name` with m's number of
 * parameters is one `type` declares it implements. Otherwise the method
 * may satisfy an interface by its shape alone (a constraint), and a call
 * through that interface is not followed here: the method stays a root.
 * A method with another number of parameters cannot satisfy that
 * interface's (MlLayer.forward(x) and MlFunction.forward(ctx, inputs)). */
static bool implements_all(Reach *r, const Iron_MethodDecl *m) {
    const char *type = m->type_name;
    const char *name = m->method_name;
    ptrdiff_t f = shgeti(r->iface_of, name);
    ptrdiff_t t = shgeti(r->types, type);
    if (f < 0 || t < 0) return false;
    const Iron_ObjectDecl *o = NULL;
    for (ptrdiff_t k = 0; k < arrlen(r->types[t].value) && !o; k++) {
        const Iron_Node *d = r->program->decls[r->types[t].value[k]];
        if (d->kind == IRON_NODE_OBJECT_DECL) o = (const Iron_ObjectDecl *)d;
    }
    if (!o) return false;
    for (ptrdiff_t k = 0; k < arrlen(r->iface_of[f].value); k++) {
        const Iron_InterfaceDecl *id = (const Iron_InterfaceDecl *)r->program->decls[r->iface_of[f].value[k]];
        if (interface_arity(id, name) != method_arity(m)) continue;
        bool found = false;
        for (int j = 0; j < o->implements_count && !found; j++)
            found = o->implements_names[j] && id->name && strcmp(o->implements_names[j], id->name) == 0;
        if (!found) return false;
    }
    return true;
}

static void reach_ident(Reach *r, const char *name) {
    if (!name || !*name) return;
    reach_type(r, name);
    if (shgeti(r->func_names, name) >= 0) return;
    shput(r->func_names, (char *)name, 1);
    ptrdiff_t f = shgeti(r->funcs, name);
    if (f >= 0)
        for (ptrdiff_t k = 0; k < arrlen(r->funcs[f].value); k++) keep(r, r->funcs[f].value[k]);
}

/* A type annotation and every type written inside it (the walker follows
 * only its generic arguments). */
static void reach_annotation(Reach *r, const Iron_Node *n, int depth) {
    if (!n || n->kind != IRON_NODE_TYPE_ANNOTATION || depth > 64) return;
    const Iron_TypeAnnotation *a = (const Iron_TypeAnnotation *)n;
    reach_type(r, a->name);
    for (int i = 0; i < a->generic_arg_count; i++) reach_annotation(r, a->generic_args[i], depth + 1);
    for (int i = 0; i < a->tuple_elem_count; i++) reach_annotation(r, a->tuple_elems[i], depth + 1);
    for (int i = 0; i < a->func_param_count; i++) reach_annotation(r, a->func_params[i], depth + 1);
    reach_annotation(r, a->func_return, depth + 1);
    reach_annotation(r, a->pointer_pointee, depth + 1);
    reach_annotation(r, a->weak_rc_inner, depth + 1);
    reach_annotation(r, a->rc_inner, depth + 1);
    reach_annotation(r, a->array_elem_ann, depth + 1);
}

static bool collect_visit(Iron_Visitor *v, Iron_Node *n) {
    Reach *r = (Reach *)v->ctx;
    Iron_NodeKind k = n->kind;
    if (k == IRON_NODE_IDENT) {
        reach_ident(r, ((Iron_Ident *)n)->name);
    } else if (k == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        reach_method(r, mc->method);
        /* `x.m[T](...)`: the walker does not visit a call's type arguments. */
        for (int i = 0; i < mc->generic_arg_count; i++) reach_annotation(r, mc->generic_args[i], 0);
    } else if (k == IRON_NODE_IS) {
        reach_type(r, ((Iron_IsExpr *)n)->type_name);
    } else if (k == IRON_NODE_FIELD_ACCESS) {
        reach_method(r, ((Iron_FieldAccess *)n)->field);
    } else if (k == IRON_NODE_CONSTRUCT) {
        reach_type(r, ((Iron_ConstructExpr *)n)->type_name);
    } else if (k == IRON_NODE_ENUM_CONSTRUCT) {
        reach_type(r, ((Iron_EnumConstruct *)n)->enum_name);
    } else if (k == IRON_NODE_PATTERN) {
        reach_type(r, ((Iron_Pattern *)n)->enum_name);
    } else if (k == IRON_NODE_TYPE_ANNOTATION) {
        reach_annotation(r, n, 0);
    } else if (k == IRON_NODE_OBJECT_DECL) {
        Iron_ObjectDecl *o = (Iron_ObjectDecl *)n;
        /* A standard library patch (an interface's default bodies copied
         * into an implementor among them) adds methods, each a candidate
         * of its own: it does not use the type it patches. */
        if (o->is_patch && is_stdlib(n)) return true;
        reach_type(r, o->name);
        reach_type(r, o->extends_name);
        for (int i = 0; i < o->implements_count; i++) reach_type(r, o->implements_names[i]);
    } else if (k == IRON_NODE_METHOD_DECL) {
        reach_type(r, ((Iron_MethodDecl *)n)->type_name);
    } else if (k == IRON_NODE_ENUM_DECL) {
        reach_type(r, ((Iron_EnumDecl *)n)->name);
    } else if (k == IRON_NODE_INTERFACE_DECL && is_stdlib(n)) {
        /* A standard library interface's default bodies are templates: the
         * copies in its implementors are candidates of their own, walked
         * when kept. Its signatures name what it uses. */
        Iron_InterfaceDecl *id = (Iron_InterfaceDecl *)n;
        for (int i = 0; i < id->method_count; i++) {
            Iron_Node *sn = id->method_sigs[i];
            if (!sn || sn->kind != IRON_NODE_FUNC_DECL) continue;
            Iron_FuncDecl *f = (Iron_FuncDecl *)sn;
            for (int j = 0; j < f->param_count; j++) iron_ast_walk(f->params[j], v);
            if (f->return_type) iron_ast_walk(f->return_type, v);
        }
        return false;
    }
    return true;
}

/* Does a body write a lambda or take a function's value (a function named
 * other than as the callee of a call)? */
typedef struct {
    Reach            *r;
    const Iron_Node **callees;   /* stb_ds */
    bool              found;
} ValueScan;

static bool value_visit(Iron_Visitor *v, Iron_Node *n) {
    ValueScan *s = (ValueScan *)v->ctx;
    if (s->found) return false;
    if (n->kind == IRON_NODE_LAMBDA) {
        s->found = true;
    } else if (n->kind == IRON_NODE_CALL) {
        arrput(s->callees, ((Iron_CallExpr *)n)->callee);
    } else if (n->kind == IRON_NODE_IDENT) {
        const char *name = ((Iron_Ident *)n)->name;
        if (name && shgeti(s->r->all_funcs, name) >= 0) {
            bool callee = false;
            for (ptrdiff_t i = arrlen(s->callees) - 1; i >= 0 && !callee; i--)
                callee = s->callees[i] == n;
            if (!callee) s->found = true;
        }
    }
    return !s->found;
}

static bool takes_values(Reach *r, Iron_Node *body) {
    ValueScan s = { r, NULL, false };
    Iron_Visitor v = { &s, value_visit, NULL };
    iron_ast_walk(body, &v);
    arrfree(s.callees);
    return s.found;
}

static void list_add(NameList **l, const char *name, int i) {
    ptrdiff_t at = shgeti(*l, name);
    if (at < 0) {
        int *x = NULL;
        arrput(x, i);
        shput(*l, (char *)name, x);
    } else {
        arrput((*l)[at].value, i);
    }
}

static void list_free(NameList **l) {
    for (ptrdiff_t i = 0; i < shlen(*l); i++) arrfree((*l)[i].value);
    shfree(*l);
}

static Iron_Node **body_slot(Iron_Node *d) {
    if (d->kind == IRON_NODE_FUNC_DECL) return &((Iron_FuncDecl *)d)->body;
    if (d->kind == IRON_NODE_METHOD_DECL) return &((Iron_MethodDecl *)d)->body;
    return NULL;
}

static bool has_statements(const Iron_Node *body) {
    return body && body->kind == IRON_NODE_BLOCK && ((const Iron_Block *)body)->stmt_count > 0;
}

static bool is_stdlib(const Iron_Node *d) {
    return iron_stdlib_origin_classify(d->span.filename) == 1;
}

int iron_stdlib_elide_unreached(Iron_Program *program, Iron_Arena *arena) {
    if (!g_requested || !program || env_on("IRON_STDLIB_WHOLE")) return 0;
    bool all = env_on("IRON_STDLIB_ELIDE_ALL");
    int n = program->decl_count;
    if (n <= 0) return 0;
    Reach r;
    memset(&r, 0, sizeof(r));
    r.program = program;
    sh_new_arena(r.func_names);
    sh_new_arena(r.method_names);
    sh_new_arena(r.type_names);
    sh_new_arena(r.iface_names);
    sh_new_arena(r.iface_of);
    sh_new_arena(r.implementors);
    sh_new_arena(r.dispatched);
    sh_new_arena(r.all_funcs);
    sh_new_arena(r.funcs);
    sh_new_arena(r.methods);
    sh_new_arena(r.type_methods);
    sh_new_arena(r.types);
    r.kept = (bool *)calloc((size_t)n, sizeof(bool));
    r.dispatch_only = (bool *)calloc((size_t)n, sizeof(bool));
    if (!r.kept || !r.dispatch_only) {
        free(r.kept);
        free(r.dispatch_only);
        return 0;
    }

    for (int i = 0; i < n; i++) {
        Iron_Node *d = program->decls[i];
        if (!d) continue;
        if (d->kind == IRON_NODE_INTERFACE_DECL) {
            Iron_InterfaceDecl *id = (Iron_InterfaceDecl *)d;
            for (int k = 0; k < id->method_count; k++) {
                Iron_Node *s = id->method_sigs[k];
                if (s && s->kind == IRON_NODE_FUNC_DECL && ((Iron_FuncDecl *)s)->name) {
                    shput(r.iface_names, (char *)((Iron_FuncDecl *)s)->name, 1);
                    list_add(&r.iface_of, ((Iron_FuncDecl *)s)->name, i);
                }
            }
        } else if (d->kind == IRON_NODE_FUNC_DECL && ((Iron_FuncDecl *)d)->name) {
            shput(r.all_funcs, (char *)((Iron_FuncDecl *)d)->name, 1);
        } else if (is_stdlib(d) && d->kind == IRON_NODE_OBJECT_DECL &&
                   !((Iron_ObjectDecl *)d)->is_patch && ((Iron_ObjectDecl *)d)->name) {
            list_add(&r.types, ((Iron_ObjectDecl *)d)->name, i);
            Iron_ObjectDecl *o = (Iron_ObjectDecl *)d;
            for (int k = 0; k < o->implements_count; k++)
                if (o->implements_names[k]) list_add(&r.implementors, o->implements_names[k], i);
        } else if (is_stdlib(d) && d->kind == IRON_NODE_ENUM_DECL && ((Iron_EnumDecl *)d)->name) {
            list_add(&r.types, ((Iron_EnumDecl *)d)->name, i);
        }
    }

    /* The candidates: standard library functions and methods with a body
     * of their own. Everything else is a root. */
    for (int i = 0; i < n; i++) {
        Iron_Node *d = program->decls[i];
        if (!d) continue;
        if (!is_stdlib(d)) { keep(&r, i); continue; }
        if (d->kind == IRON_NODE_OBJECT_DECL && !((Iron_ObjectDecl *)d)->is_patch) continue;
        if (d->kind == IRON_NODE_ENUM_DECL) continue;
        Iron_Node **slot = body_slot(d);
        if (!slot) { keep(&r, i); continue; }
        /* A generic function keeps its body: whether it has one decides
         * whether it is a template or a builtin of the compiler
         * (generics.c, is_user_decl). */
        bool generic = d->kind == IRON_NODE_FUNC_DECL
                           ? ((Iron_FuncDecl *)d)->generic_param_count > 0
                           : ((Iron_MethodDecl *)d)->generic_param_count > 0;
        bool candidate = has_statements(*slot) && !generic;
        if (candidate && !all) candidate = !takes_values(&r, *slot);
        if (candidate && !all && d->kind == IRON_NODE_METHOD_DECL)
            candidate = !((Iron_MethodDecl *)d)->method_name ||
                        shgeti(r.iface_names, ((Iron_MethodDecl *)d)->method_name) < 0 ||
                        (((Iron_MethodDecl *)d)->type_name &&
                         implements_all(&r, (Iron_MethodDecl *)d));
        if (!candidate && !all) { keep(&r, i); continue; }
        if (d->kind == IRON_NODE_FUNC_DECL) {
            const char *name = ((Iron_FuncDecl *)d)->name;
            if (name) list_add(&r.funcs, name, i);
            else keep(&r, i);
        } else {
            Iron_MethodDecl *m = (Iron_MethodDecl *)d;
            if (m->method_name) list_add(&r.methods, m->method_name, i);
            else keep(&r, i);
            if (m->type_name) list_add(&r.type_methods, m->type_name, i);
        }
    }
    /* Types the library patches but does not declare (String, List, Int)
     * are always there. */
    for (ptrdiff_t t = 0; t < shlen(r.type_methods); t++)
        if (shgeti(r.types, r.type_methods[t].key) < 0) reach_type(&r, r.type_methods[t].key);

    Iron_Visitor v = { &r, collect_visit, NULL };
    if (!all) {
        while (arrlen(r.queue) > 0) {
            int i = arrpop(r.queue);
            r.dispatch_type = r.dispatch_only[i]
                                  ? ((Iron_MethodDecl *)program->decls[i])->type_name : NULL;
            iron_ast_walk(program->decls[i], &v);
            r.dispatch_type = NULL;
        }
    }

    int elided = 0, bodies = 0;
    for (int i = 0; i < n; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || !is_stdlib(d)) continue;
        Iron_Node **slot = body_slot(d);
        if (!slot || !has_statements(*slot)) continue;
        bodies++;
        if (r.kept[i] && !all) continue;
        if (d->kind == IRON_NODE_FUNC_DECL ? ((Iron_FuncDecl *)d)->generic_param_count > 0
                                           : ((Iron_MethodDecl *)d)->generic_param_count > 0)
            continue;
        Iron_Block *b = ARENA_ALLOC(arena, Iron_Block);
        if (!b) break;
        memset(b, 0, sizeof(*b));
        b->kind = IRON_NODE_BLOCK;
        b->span = (*slot)->span;
        *slot = (Iron_Node *)b;
        iron_decl_set_body_elided(d);
        elided++;
    }
    g_elided += elided;
    if (trace_on())
        fprintf(stderr, "stdlib-elide: %d of %d standard library bodies elided\n", elided, bodies);

    shfree(r.func_names);
    shfree(r.method_names);
    shfree(r.type_names);
    shfree(r.iface_names);
    list_free(&r.iface_of);
    list_free(&r.implementors);
    shfree(r.dispatched);
    shfree(r.all_funcs);
    list_free(&r.funcs);
    list_free(&r.methods);
    list_free(&r.type_methods);
    list_free(&r.types);
    arrfree(r.queue);
    free(r.kept);
    free(r.dispatch_only);
    return elided;
}
