/* B7 summary transfer. The inference and reporting walks use the same
 * callee and argument mapping, including receivers and constructors. */
#include "analyzer/borrow_summary.h"
#include "analyzer/channel_methods.h"
#include "analyzer/borrow.h"
#include "analyzer/borrow_flow.h"
#include "vendor/stb_ds.h"
#include "analyzer/generics.h"
#include "analyzer/thread_safety.h"
#include <stdio.h>
#include <string.h>

typedef struct {
    const Iron_Node *decl;
    const Iron_BorrowSummaries *table;
    Iron_BorrowSummary *own;
    Iron_Arena *arena;
    Iron_BorrowFunc *fn;
    Iron_DiagList *diags;
    int tasks;
    bool symbolic;
    bool changed;
    const Iron_Node **joined; /* stb_ds: starts whose tasks end in here */
    bool inner;               /* the captures of one of those are looked at */
} TaskWalk;

static void named_fact(TaskWalk *w, Iron_TaskFactKind kind, const char *name, Iron_Span at) {
    if (name) w->changed |= iron_borrow_add_task_fact(w->own, kind, name, false, at, w->arena);
}

static void task_type(TaskWalk *w, const Iron_Type *t, Iron_Span at) {
    if (!t) return;
    if (t->kind == IRON_TYPE_INTERFACE && t->interface.decl)
        named_fact(w, IRON_TASK_INTERFACE, t->interface.decl->name, at);
    if (t->kind == IRON_TYPE_GENERIC_PARAM)
        named_fact(w, IRON_TASK_TYPE, t->generic_param.name, at);
}

static void field_fact(TaskWalk *w, const Iron_FieldAccess *fa, Iron_Span at) {
    const char *owner = NULL;
    const Iron_Field *field = iron_thread_field(fa, &owner);
    if (!field || !owner) return;
    size_t len = strlen(owner) + strlen(field->name) + 2;
    char *name = iron_arena_alloc(w->arena, len, 1);
    if (!name) iron_oom_abort("field task fact");
    snprintf(name, len, "%s.%s", owner, field->name);
    named_fact(w, IRON_TASK_FIELD, name, at);
    task_type(w, field->resolved_type, at);
}

/* Definitions reaching one use of a mutable binding. The ordinary flow
 * engine handles overwrites, branches, loops, and deferred assignments. */
typedef struct {
    const Iron_Node *binding;
    const Iron_Node *use;
    const Iron_Node **values;
    size_t bytes;
    unsigned char *reaching;
    Iron_DefinitionReads **reads;   /* every read of the binding, too (NULL: `use` alone) */
} Definitions;

static const Iron_Node *definition(Definitions *d, Iron_Node *n) {
    if (n == d->binding) return ((Iron_VarDecl *)n)->init;
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_AssignStmt *a = (const Iron_AssignStmt *)n;
        if (iron_flow_ident_binding(a->target).decl == d->binding) return a->value;
    }
    return NULL;
}

static bool collect_definitions(Iron_Visitor *v, Iron_Node *n) {
    Definitions *d = v->ctx;
    const Iron_Node *value = definition(d, n);
    if (value) arrput(d->values, value);
    return true;
}

static void defs_init(Iron_Flow *f, void *state) {
    Definitions *d = iron_flow_ctx(f);
    memset(state, 0, d->bytes);
}

static void defs_copy(Iron_Flow *f, void *dst, const void *src) {
    Definitions *d = iron_flow_ctx(f);
    memcpy(dst, src, d->bytes);
}

static bool defs_join(Iron_Flow *f, void *dst, const void *src) {
    Definitions *d = iron_flow_ctx(f);
    unsigned char *out = dst;
    const unsigned char *in = src;
    bool changed = false;
    for (size_t i = 0; i < d->bytes; i++) {
        changed |= (in[i] & ~out[i]) != 0;
        out[i] |= in[i];
    }
    return changed;
}

static void defs_store(Definitions *d, unsigned char *state, const Iron_Node *value) {
    if (iron_flow_ident_binding(value).decl == d->binding) return;
    memset(state, 0, d->bytes);
    for (ptrdiff_t i = 0; i < arrlen(d->values); i++)
        if (d->values[i] == value) { state[i / 8] |= (unsigned char)(1u << (i % 8)); break; }
}

static void defs_declare(Iron_Flow *f, void *state, Iron_FlowBinding binding, const Iron_Node *init) {
    Definitions *d = iron_flow_ctx(f);
    if (binding.decl == d->binding) defs_store(d, state, init);
}

static void defs_node(Iron_Flow *f, void *state, Iron_Node *n) {
    Definitions *d = iron_flow_ctx(f);
    if (n == d->use && iron_flow_final(f)) defs_join(f, d->reaching, state);
    if (d->reads && iron_flow_final(f) &&
        (n == d->use || (n->kind == IRON_NODE_IDENT && iron_flow_ident_binding(n).decl == d->binding))) {
        const unsigned char *in = state;
        ptrdiff_t at = hmgeti(*d->reads, n);
        int *values = at >= 0 ? (*d->reads)[at].value : NULL;
        for (int i = 0; i < (int)arrlen(d->values); i++) {
            if (!(in[i / 8] & (1u << (i % 8)))) continue;
            bool have = false;
            for (int k = 0; at >= 0 && k < (int)arrlen(values) && !have; k++) have = values[k] == i;
            if (!have) arrput(values, i);
        }
        hmput(*d->reads, n, values);
    }
    const Iron_Node *value = definition(d, n);
    if (value && n->kind == IRON_NODE_ASSIGN) defs_store(d, state, value);
}

static Iron_FlowClosureAction defs_closure(Iron_Flow *f, void *state, Iron_Node *n,
                                            Iron_FlowClosureKind kind) {
    defs_node(f, state, n);
    return kind == IRON_FLOW_CLOSURE_PARALLEL_FOR ? IRON_FLOW_CLOSURE_INLINE : IRON_FLOW_CLOSURE_SKIP;
}

/* An stb_ds array owned by the caller. */
static const Iron_Node **reaching_values(const Iron_Node *root, const Iron_Node *binding,
                                         const Iron_Node *use) {
    Definitions d = { .binding = binding, .use = use };
    Iron_Visitor collect = { &d, collect_definitions, NULL };
    iron_ast_walk((Iron_Node *)root, &collect);
    const Iron_Node **out = NULL;
    if (arrlen(d.values)) {
        d.bytes = ((size_t)arrlen(d.values) + 7) / 8;
        Iron_Arena scratch = iron_arena_create(4096);
        d.reaching = iron_arena_alloc(&scratch, d.bytes, 1);
        if (!d.reaching) iron_oom_abort("task value definitions");
        memset(d.reaching, 0, d.bytes);
        Iron_FlowClient flow = { &d, d.bytes, defs_init, defs_copy, defs_join, defs_declare,
                                 defs_node, defs_node, NULL, defs_closure, NULL, NULL, NULL };
        if (iron_flow_run(&flow, (Iron_Node *)root, &scratch, NULL)) {
            for (ptrdiff_t i = 0; i < arrlen(d.values); i++)
                if (d.reaching[i / 8] & (1u << (i % 8))) arrput(out, d.values[i]);
        }
        iron_arena_free(&scratch);
    }
    arrfree(d.values);
    return out;
}

void iron_borrow_definition_reads(const Iron_Node *root, const Iron_Node *binding,
                                  const Iron_Node *also, const Iron_Node ***values,
                                  Iron_DefinitionReads **reads) {
    Definitions d = { .binding = binding, .use = also, .reads = reads };
    Iron_Visitor collect = { &d, collect_definitions, NULL };
    iron_ast_walk((Iron_Node *)root, &collect);
    if (arrlen(d.values)) {
        d.bytes = ((size_t)arrlen(d.values) + 7) / 8;
        Iron_Arena scratch = iron_arena_create(4096);
        d.reaching = iron_arena_alloc(&scratch, d.bytes, 1);
        if (!d.reaching) iron_oom_abort("value definitions");
        memset(d.reaching, 0, d.bytes);
        Iron_FlowClient flow = { &d, d.bytes, defs_init, defs_copy, defs_join, defs_declare,
                                 defs_node, defs_node, NULL, defs_closure, NULL, NULL, NULL };
        if (!iron_flow_run(&flow, (Iron_Node *)root, &scratch, NULL)) {
            for (int i = 0; i < (int)hmlen(*reads); i++) arrfree((*reads)[i].value);
            hmfree(*reads);
            *reads = NULL;
        }
        iron_arena_free(&scratch);
    }
    *values = d.values;
}

static void given_value(TaskWalk *w, const Iron_Node *arg, Iron_Span at, unsigned depth);

/* Only the enclosing declaration's parameters can appear as task(T) in its summary. */
static void symbolic_type(TaskWalk *w, const char *name, Iron_Span at) {
    if (!name) return;
    const Iron_FuncDecl *fd = w->decl->kind == IRON_NODE_FUNC_DECL ? (const Iron_FuncDecl *)w->decl : NULL;
    const Iron_MethodDecl *md = fd ? NULL : (const Iron_MethodDecl *)w->decl;
    Iron_Node **params = fd ? fd->generic_params : md->generic_params;
    int count = fd ? fd->generic_param_count : md->generic_param_count;
    for (int i = 0; i < count; i++) {
        const char *gp = ((const Iron_Ident *)params[i])->name;
        if (strcmp(name, gp) == 0) named_fact(w, IRON_TASK_TYPE, gp, at);
    }
}

static void given_binding(TaskWalk *w, const Iron_Symbol *sym, const Iron_Node *use, Iron_Span at, unsigned depth) {
    if (!sym || !sym->decl_node || depth > 128) return;
    const Iron_Node *d = sym->decl_node;
    if (w->symbolic) {
        const Iron_Node *ann = d->kind == IRON_NODE_PARAM ? ((const Iron_Param *)d)->type_ann :
                               d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->type_ann :
                               d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->type_ann : NULL;
        if (ann && ann->kind == IRON_NODE_TYPE_ANNOTATION)
            symbolic_type(w, ((const Iron_TypeAnnotation *)ann)->name, at);
    }
    task_type(w, sym->type, at);
    if (d->kind == IRON_NODE_VAR_DECL) {
        const Iron_Node **values = reaching_values(w->decl, d, use);
        for (ptrdiff_t i = 0; i < arrlen(values); i++) given_value(w, values[i], at, depth + 1);
        arrfree(values);
        return;
    }
    if (d->kind == IRON_NODE_VAL_DECL) {
        given_value(w, ((const Iron_ValDecl *)d)->init, at, depth + 1);
        return;
    }
    if (d->kind != IRON_NODE_PARAM) return;
    task_type(w, ((const Iron_Param *)d)->resolved_type, at);
    /* The task is over when the call returns: for the caller the call is a
     * use of the handle, no more (iron_borrow_joined_tasks, #1840). */
    if (w->inner && iron_borrow_joined_param(w->decl, d)) return;
    const Iron_FuncDecl *fd = w->decl->kind == IRON_NODE_FUNC_DECL ? (const Iron_FuncDecl *)w->decl : NULL;
    const Iron_MethodDecl *md = fd ? NULL : (const Iron_MethodDecl *)w->decl;
    Iron_Node **params = fd ? fd->params : md->params;
    for (int i = 0; i < (fd ? fd->param_count : md->param_count); i++) {
        if (params[i] != d) continue;
        int slot = iron_borrow_summary_slot(w->own, w->decl, i);
        if (slot >= 0 && slot < w->own->param_count && !w->own->params[slot].task.line) {
            w->own->params[slot].task = at;
            w->changed = true;
        }
        break;
    }
}

static void given_value(TaskWalk *w, const Iron_Node *arg, Iron_Span at, unsigned depth) {
    if (!arg || depth > 128) return;
    if (arg->kind == IRON_NODE_SPAWN) return; /* handle, not the task's result */
    task_type(w, ((const Iron_ExprNode *)arg)->resolved_type, at);
    if (arg->kind == IRON_NODE_IDENT)
        given_binding(w, ((const Iron_Ident *)arg)->resolved_sym, arg, at, depth + 1);
    else if (arg->kind == IRON_NODE_FIELD_ACCESS)
        field_fact(w, (const Iron_FieldAccess *)arg, at);
    else if (arg->kind == IRON_NODE_LAMBDA) {
        const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)arg;
        bool inner = w->inner;
        w->inner = false;
        for (int i = 0; i < le->capture_count; i++) given_binding(w, le->captures[i].sym, arg, at, depth + 1);
        w->inner = inner;
    }
}

static bool unsafe_argument(TaskWalk *w, const Iron_Node *arg, char *why, size_t size, unsigned depth) {
    if (depth > 128 || !arg) return false;
    if (arg->kind == IRON_NODE_IDENT) {
        const Iron_Ident *id = (const Iron_Ident *)arg;
        const Iron_Symbol *sym = id->resolved_sym;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        if (d && id->resolved_type && (id->resolved_type->kind == IRON_TYPE_FUNC ||
                                       id->resolved_type->kind == IRON_TYPE_INTERFACE)) {
            /* A function the caller gave is passed on: the summary says
             * `task(parameter)`, and each call is checked with the closure
             * it passes. */
            if (d->kind == IRON_NODE_PARAM && id->resolved_type->kind == IRON_TYPE_FUNC) return false;
            if (d->kind == IRON_NODE_VAL_DECL)
                return unsafe_argument(w, ((const Iron_ValDecl *)d)->init, why, size, depth + 1);
            if (d->kind == IRON_NODE_VAR_DECL) {
                bool bad = false;
                const Iron_Node **values = reaching_values(w->decl, d, arg);
                for (ptrdiff_t i = 0; i < arrlen(values) && !bad; i++)
                    bad = unsafe_argument(w, values[i], why, size, depth + 1);
                arrfree(values);
                return bad;
            }
        }
    }
    return iron_thread_unsafe_value(arg, false, w->arena, why, size);
}

static void report_arg(TaskWalk *w, const Iron_Node *arg, const char *param,
                       const Iron_Node *callee, Iron_Span at, const char *why) {
    const Iron_MethodDecl *md = callee->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)callee : NULL;
    const char *name = md ? md->method_name : ((const Iron_FuncDecl *)callee)->name;
    Iron_Node *tmpl = iron_generics_instance_of(name, NULL, NULL);
    if (tmpl && tmpl->kind == IRON_NODE_FUNC_DECL) name = ((Iron_FuncDecl *)tmpl)->name;
    if (tmpl && tmpl->kind == IRON_NODE_METHOD_DECL) name = ((Iron_MethodDecl *)tmpl)->method_name;
    char msg[768];
    snprintf(msg, sizeof(msg), "`%s` is given to a task by `%s%s%s` (line %u); %s",
             param, md && md->type_name ? md->type_name : "", md ? "." : "", name, at.line, why);
    iron_borrow_violation_labeled(w->fn, w->arena, w->diags, IRON_ERR_BORROW_NOT_SENDABLE,
                                  arg->span, msg, "given here", at, "reaches a task here", NULL);
}

/* Map a callee's type parameter back through a caller's argument annotation.
 * For example, worker(make: func() -> T) called with a func() -> U records
 * task(U) in the forwarding template, even without explicit type arguments. */
static void match_task_type(TaskWalk *w, const Iron_Node *formal, const Iron_Node *actual,
                            const Iron_TaskFact *fact) {
    if (!formal || formal->kind != IRON_NODE_TYPE_ANNOTATION ||
        !actual || actual->kind != IRON_NODE_TYPE_ANNOTATION) return;
    const Iron_TypeAnnotation *f = (const Iron_TypeAnnotation *)formal;
    const Iron_TypeAnnotation *a = (const Iron_TypeAnnotation *)actual;
    if (f->name && strcmp(f->name, fact->name) == 0) symbolic_type(w, a->name, fact->at);
    match_task_type(w, f->func_return, a->func_return, fact);
    for (int i = 0; i < f->func_param_count && i < a->func_param_count; i++)
        match_task_type(w, f->func_params[i], a->func_params[i], fact);
    for (int i = 0; i < f->generic_arg_count && i < a->generic_arg_count; i++)
        match_task_type(w, f->generic_args[i], a->generic_args[i], fact);
}

/* The object is written only through an interface or a function value it
 * holds, and the function and the tasks it starts read its other fields only:
 * those are never written, whatever the caller does (#4169). `slot` is the
 * parameter's place in the summary, where a receiver comes first. */
static bool task_reads_plainly(const Iron_BorrowSummaries *table, const Iron_BorrowSummary *s,
                               const Iron_Node *callee, const Iron_Node *arg, int slot) {
    if (!iron_thread_written_by_value(((const Iron_ExprNode *)arg)->resolved_type)) return false;
    bool func = callee->kind == IRON_NODE_FUNC_DECL;
    if (!func && callee->kind != IRON_NODE_METHOD_DECL) return false;
    int count = func ? ((const Iron_FuncDecl *)callee)->param_count : ((const Iron_MethodDecl *)callee)->param_count;
    Iron_Node **params = func ? ((const Iron_FuncDecl *)callee)->params : ((const Iron_MethodDecl *)callee)->params;
    for (int k = 0; k < count; k++)
        if (iron_borrow_summary_slot(s, callee, k) == slot)
            return iron_borrow_param_plainly_read(table, callee, params[k]);
    return false;
}

static void task_call(TaskWalk *w, Iron_Node *node, Iron_Node *recv, Iron_Node **args, int count) {
    const Iron_Node *callee = iron_borrow_call_target(w->table, node);
    const Iron_BorrowSummary *s = callee ? iron_borrow_summary_of(w->table, callee) : NULL;
    if (!s) return;
    bool reported_arg = false;
    for (int i = 0; i < s->param_count; i++) {
        const Iron_BorrowParamSummary *p = &s->params[i];
        if (!p->task.line) continue;
        int j = i - (s->has_self ? 1 : 0);
        Iron_Node *arg = j < 0 ? recv : j < count ? args[j] : NULL;
        if (!arg) continue;
        if (w->own) given_value(w, arg, p->task, 0);
        else {
            char why[400];
            if (unsafe_argument(w, arg, why, sizeof(why), 0) && !task_reads_plainly(w->table, s, callee, arg, i)) {
                report_arg(w, arg, p->name, callee, p->task, why);
                reported_arg = true;
            }
        }
    }
    for (int i = 0; i < s->task_fact_count; i++) {
        const Iron_TaskFact *fact = &s->task_facts[i];
        /* What a caller passes on of these depends on what it gives the
         * call (borrow_threads.c, task_starts). */
        if (iron_task_fact_object(fact->kind)) continue;
        if (fact->kind != IRON_TASK_TYPE) {
            if (w->own) named_fact(w, fact->kind, fact->name, fact->at);
            continue;
        }
        if (reported_arg) continue;
        /* A monomorph carries the concrete arguments of the call. */
        const char *name = callee->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)callee)->name :
                           ((const Iron_MethodDecl *)callee)->method_name;
        Iron_Type **types = NULL;
        int n = 0;
        Iron_Node *tmpl = iron_generics_instance_of(name, &types, &n);
        if (!tmpl) {
            if (!w->symbolic || node->kind != IRON_NODE_CALL || callee->kind != IRON_NODE_FUNC_DECL) continue;
            const Iron_Node *target = ((const Iron_CallExpr *)node)->callee;
            const Iron_FuncDecl *fn = (const Iron_FuncDecl *)callee;
            if (!target || target->kind != IRON_NODE_INDEX) {
                for (int j = 0; j < count && j < fn->param_count; j++) {
                    if (!args[j] || args[j]->kind != IRON_NODE_IDENT) continue;
                    const Iron_Symbol *sym = ((const Iron_Ident *)args[j])->resolved_sym;
                    const Iron_Node *d = sym ? sym->decl_node : NULL;
                    if (d && d->kind == IRON_NODE_PARAM)
                        match_task_type(w, ((const Iron_Param *)fn->params[j])->type_ann,
                                        ((const Iron_Param *)d)->type_ann, fact);
                }
                continue;
            }
            const Iron_IndexExpr *ix = (const Iron_IndexExpr *)target;
            int count = ix->type_args ? ix->type_arg_count : 1;
            for (int k = 0; k < count && k < fn->generic_param_count; k++) {
                const Iron_Ident *gp = (const Iron_Ident *)fn->generic_params[k];
                const Iron_Node *actual = ix->type_args ? ix->type_args[k] : ix->index;
                if (actual && actual->kind == IRON_NODE_IDENT && strcmp(gp->name, fact->name) == 0)
                    symbolic_type(w, ((const Iron_Ident *)actual)->name, fact->at);
            }
            continue;
        }
        Iron_Node **gps = tmpl->kind == IRON_NODE_FUNC_DECL ? ((Iron_FuncDecl *)tmpl)->generic_params :
                          tmpl->kind == IRON_NODE_METHOD_DECL ? ((Iron_MethodDecl *)tmpl)->generic_params : NULL;
        for (int k = 0; gps && k < n; k++) {
            const Iron_Ident *gp = (const Iron_Ident *)gps[k];
            if (strcmp(gp->name, fact->name) != 0) continue;
            if (w->own) task_type(w, types[k], fact->at);
            else {
                Iron_ThreadPart part;
                if (!iron_thread_unsafe_type(types[k], false, false, &part)) continue;
                char why[400];
                iron_describe_thread_part(w->arena, &part, why, sizeof(why));
                report_arg(w, node, gp->name, callee, fact->at, why);
            }
        }
    }
}

/* Is an argument of the call refused by iron_borrow_task_calls: given to a
 * task by the callee, and of a type no two threads may share? */
bool iron_borrow_task_arg_refused(const Iron_BorrowSummaries *table, const Iron_Node *n) {
    const Iron_Node *callee = iron_borrow_call_target(table, n);
    const Iron_BorrowSummary *s = callee ? iron_borrow_summary_of(table, callee) : NULL;
    const Iron_Node *recv = NULL;
    Iron_Node *const *args = NULL;
    int count = 0;
    if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *m = (const Iron_MethodCallExpr *)n;
        recv = m->object; args = m->args; count = m->arg_count;
    } else if (n->kind == IRON_NODE_CALL) {
        args = ((const Iron_CallExpr *)n)->args; count = ((const Iron_CallExpr *)n)->arg_count;
    } else if (n->kind == IRON_NODE_CONSTRUCT) {
        args = ((const Iron_ConstructExpr *)n)->args; count = ((const Iron_ConstructExpr *)n)->arg_count;
    }
    for (int i = 0; s && i < s->param_count; i++) {
        if (!s->params[i].task.line) continue;
        int j = i - (s->has_self ? 1 : 0);
        const Iron_Node *arg = j < 0 ? recv : j < count ? args[j] : NULL;
        Iron_ThreadPart part;
        if (arg && iron_thread_unsafe_type(((const Iron_ExprNode *)arg)->resolved_type, false, false, &part) &&
            !task_reads_plainly(table, s, callee, arg, i))
            return true;
    }
    return false;
}

static bool task_visit(Iron_Visitor *v, Iron_Node *n) {
    TaskWalk *w = v->ctx;
    if (n->kind == IRON_NODE_METHOD_CALL) {
        Iron_MethodCallExpr *m = (Iron_MethodCallExpr *)n;
        if (w->own && m->object && m->method) {
            const Iron_Type *t = ((Iron_ExprNode *)m->object)->resolved_type;
            if (m->arg_count && t && t->kind == IRON_TYPE_OBJECT && t->object.decl &&
                strcmp(t->object.decl->name, "Channel") == 0 && iron_channel_sends(m->method))
                given_value(w, m->args[0], n->span, 0);
            if (w->tasks) {
                Iron_FieldAccess fa = { .object = m->object, .field = m->method };
                field_fact(w, &fa, n->span);
            }
        }
        task_call(w, n, m->object, m->args, m->arg_count);
    } else if (n->kind == IRON_NODE_CALL) {
        Iron_CallExpr *c = (Iron_CallExpr *)n;
        task_call(w, n, NULL, c->args, c->arg_count);
    } else if (n->kind == IRON_NODE_CONSTRUCT) {
        Iron_ConstructExpr *c = (Iron_ConstructExpr *)n;
        task_call(w, n, NULL, c->args, c->arg_count);
    }
    if (!w->own) return true;
    const Iron_CaptureEntry *caps = NULL;
    int count = 0;
    if (n->kind == IRON_NODE_SPAWN) {
        Iron_SpawnStmt *s = (Iron_SpawnStmt *)n;
        caps = s->captures; count = s->capture_count;
        w->tasks++;
    } else if (n->kind == IRON_NODE_FOR && ((Iron_ForStmt *)n)->is_parallel) {
        Iron_ForStmt *f = (Iron_ForStmt *)n;
        caps = f->pfor_captures; count = f->pfor_capture_count;
        w->tasks++;
    } else if (w->tasks && n->kind == IRON_NODE_FIELD_ACCESS) {
        field_fact(w, (const Iron_FieldAccess *)n, n->span);
    }
    for (ptrdiff_t i = 0; count && i < arrlen(w->joined); i++) w->inner |= w->joined[i] == n;
    for (int i = 0; i < count; i++) {
        task_type(w, caps[i].type, n->span);
        given_binding(w, caps[i].sym, n, n->span, 0);
    }
    w->inner = false;
    return true;
}

static void task_post(Iron_Visitor *v, Iron_Node *n) {
    TaskWalk *w = v->ctx;
    if (w->own && (n->kind == IRON_NODE_SPAWN ||
        (n->kind == IRON_NODE_FOR && ((Iron_ForStmt *)n)->is_parallel))) w->tasks--;
}

static bool starts_task_visit(Iron_Visitor *v, Iron_Node *n) {
    bool *found = v->ctx;
    if (n->kind == IRON_NODE_SPAWN || (n->kind == IRON_NODE_FOR && ((Iron_ForStmt *)n)->is_parallel))
        *found = true;
    return !*found;
}

bool iron_borrow_task_infer(const Iron_Node *decl, Iron_Node *body, Iron_Program *program,
                            Iron_BorrowSummaries *table, Iron_Arena *arena, bool symbolic,
                            const _Atomic bool *cancel_flag) {
    TaskWalk w = { .symbolic = symbolic, .decl = decl, .table = table, .arena = arena, .own = iron_borrow_summary_mut(table, decl) };
    bool starts = false;
    Iron_Visitor look = { &starts, starts_task_visit, NULL };
    if (!symbolic) iron_ast_walk(body, &look);
    if (starts) w.joined = iron_borrow_joined_tasks(decl, program, table, arena, cancel_flag);
    Iron_Visitor visitor = { &w, task_visit, task_post };
    iron_ast_walk(body, &visitor);
    arrfree(w.joined);
    return w.changed;
}

void iron_borrow_task_calls(Iron_BorrowFunc *fn, const Iron_BorrowSummaries *table,
                            Iron_Arena *arena, Iron_DiagList *diags) {
    TaskWalk w = { .decl = fn->decl, .fn = fn, .table = table, .arena = arena, .diags = diags };
    Iron_Visitor visitor = { &w, task_visit, NULL };
    iron_ast_walk((Iron_Node *)fn->decl, &visitor);
}

/* ── `detaches`: a task awaited on every way out ─────────────────────────── */

/* Manual 6.9.9: a function `detaches` when it starts a task it does not
 * await. A spawn with a `val` handle is awaited when, on every way out of
 * the body it is written in (the function's, a lambda's or a task's),
 * `await` of that handle has run since the spawn last ran. Everything
 * else keeps the task: an `await` in a closure (it runs at a time this
 * does not follow), any other use of the handle (`take()`, passing it,
 * copying it, returning it), a `var` handle, and a spawn reached again
 * while its earlier task may still run, whose handle is then gone. */
typedef struct {
    const Iron_Node *spawn;
    const Iron_Node *handle;    /* the `val` that holds the handle */
    const Iron_Node **awaited;  /* stb_ds: identifiers that are `await`ed */
    bool other_use;
    bool running_at_exit;
} AwaitWalk;

typedef struct {
    bool running;   /* the task may be running, and its handle can await it */
    bool lost;      /* a task of this spawn may be running with no handle left */
} AwaitState;

static bool is_handle(const AwaitWalk *w, const Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_IDENT) return false;
    const Iron_Node *d = iron_flow_ident_binding(n).decl;
    return d && (d == w->handle || d == w->spawn);
}

static bool await_scan(Iron_Visitor *v, Iron_Node *n) {
    AwaitWalk *w = v->ctx;
    if (n->kind == IRON_NODE_AWAIT && is_handle(w, ((Iron_AwaitExpr *)n)->handle))
        arrput(w->awaited, ((Iron_AwaitExpr *)n)->handle);
    if (n->kind == IRON_NODE_IDENT && is_handle(w, n)) {
        bool awaited = false;
        for (ptrdiff_t i = 0; i < arrlen(w->awaited); i++)
            if (w->awaited[i] == n) { awaited = true; break; }
        if (!awaited) w->other_use = true;
    }
    return !w->other_use;
}

static void await_init(Iron_Flow *f, void *state) {
    (void)f;
    memset(state, 0, sizeof(AwaitState));
}

static void await_copy(Iron_Flow *f, void *dst, const void *src) {
    (void)f;
    memcpy(dst, src, sizeof(AwaitState));
}

static bool await_join(Iron_Flow *f, void *dst, const void *src) {
    (void)f;
    AwaitState *d = dst;
    const AwaitState *s = src;
    bool changed = (s->running && !d->running) || (s->lost && !d->lost);
    d->running |= s->running;
    d->lost |= s->lost;
    return changed;
}

static void await_node(Iron_Flow *f, void *state, Iron_Node *n) {
    AwaitWalk *w = iron_flow_ctx(f);
    AwaitState *s = state;
    if (n == w->spawn) {
        if (s->running) s->lost = true;
        s->running = true;
    } else if (n->kind == IRON_NODE_AWAIT && is_handle(w, ((Iron_AwaitExpr *)n)->handle)) {
        s->running = false;
    }
}

static Iron_FlowClosureAction await_closure(Iron_Flow *f, void *state, Iron_Node *n,
                                             Iron_FlowClosureKind kind) {
    (void)f;
    (void)state;
    (void)n;
    /* The turns of a parallel `for` are over at the statement after it. */
    return kind == IRON_FLOW_CLOSURE_PARALLEL_FOR ? IRON_FLOW_CLOSURE_INLINE : IRON_FLOW_CLOSURE_SKIP;
}

static void await_exit(Iron_Flow *f, const void *state) {
    AwaitWalk *w = iron_flow_ctx(f);
    const AwaitState *s = state;
    w->running_at_exit = s->running || s->lost;
}

bool iron_borrow_task_awaited(Iron_Node *root, const Iron_Node *spawn, const Iron_Node *handle,
                              const _Atomic bool *cancel_flag) {
    if (!root || !spawn || spawn->kind != IRON_NODE_SPAWN || !((const Iron_SpawnStmt *)spawn)->handle_name ||
        !handle || handle->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)handle)->init != spawn)
        return false;
    AwaitWalk w = { .spawn = spawn, .handle = handle };
    Iron_Visitor scan = { &w, await_scan, NULL };
    iron_ast_walk(root, &scan);
    arrfree(w.awaited);
    if (w.other_use) return false;
    Iron_FlowClient client = { &w, sizeof(AwaitState), await_init, await_copy, await_join,
                               NULL, await_node, await_node, NULL, await_closure, await_exit, NULL, NULL };
    Iron_Arena scratch = iron_arena_create(4096);
    bool ok = iron_flow_run(&client, root, &scratch, cancel_flag);
    iron_arena_free(&scratch);
    return ok && !w.running_at_exit;
}
