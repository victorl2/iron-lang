/* borrow_infer.c — inferred function summaries (#964).
 *
 * Every function and method with an Iron body gets a summary, whatever its
 * stamp: a caller is checked against what its callees do with what they
 * are given, and never against their bodies. One function is summarized by
 * the loan analysis with its parameters as origins
 * (iron_borrow_loans_infer). This file is the fixed point around it, in
 * the style of effects.c: callees first, and a function is analyzed again
 * when the summary of something it calls changed, which is how recursion
 * settles. A call through an interface reads the join of the summaries of
 * the methods that implement it.
 *
 * Facts are only ever added and there are finitely many, so it ends. */

#include "analyzer/borrow.h"
#include "analyzer/borrow_handles.h"
#include "analyzer/generics.h"
#include "analyzer/borrow_loans.h"
#include "analyzer/borrow_operands.h"
#include "analyzer/scope.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/borrow_stub.h"
#include "hir/stdlib_origin.h"
#include "vendor/stb_ds.h"

#include <string.h>

typedef struct {
    const Iron_Node  *decl;
    Iron_Node        *body;      /* NULL: nothing to infer from */
    int              *callees;   /* stb_ds */
    int              *callers;   /* stb_ds */
    const Iron_Node **sigs;      /* stb_ds: interface signatures the method implements */
    const Iron_Node  *template;
    bool              symbolic;
    bool              lambda;    /* the code of a lambda: read for borrow_handles.c alone */
    bool              queued;
    bool              visited;
} InferNode;

typedef struct {
    Iron_BorrowSummaries *table;
    InferNode            *nodes;   /* stb_ds */
    struct { const Iron_Node *key; int value; } *index;
    int                   cur;
    bool                  blocks;  /* the program has `drop` or `copy` blocks */
    bool                  functions;   /* iron_borrow_functions_read was asked */
    struct { const Iron_Type *key; const Iron_Node **value; } *by_type;   /* stb_ds */
    struct { const Iron_Type *key; int value; } *typed;                   /* stb_ds: the last node that met it */
} Infer;

static int node_of(Infer *x, const Iron_Node *decl) {
    ptrdiff_t at = decl ? hmgeti(x->index, decl) : -1;
    return at >= 0 ? x->index[at].value : -1;
}

static void add_node(Infer *x, const Iron_Node *decl, Iron_Node *body) {
    InferNode n;
    memset(&n, 0, sizeof(n));
    n.decl = decl;
    n.body = body;
    hmput(x->index, decl, (int)arrlen(x->nodes));
    arrput(x->nodes, n);
}

static void add_edge(Infer *x, const Iron_Node *callee) {
    int to = node_of(x, callee);
    if (to < 0) return;
    int *callees = x->nodes[x->cur].callees;
    for (int i = 0; i < (int)arrlen(callees); i++)
        if (callees[i] == to) return;
    arrput(x->nodes[x->cur].callees, to);
    arrput(x->nodes[to].callers, x->cur);
}

static void function_edges(Infer *x, const Iron_Type *t) {
    if (!t || !x->functions) return;
    ptrdiff_t at = hmgeti(x->typed, t);
    if (at >= 0 && x->typed[at].value == x->cur) return;
    hmput(x->typed, t, x->cur);
    ptrdiff_t had = hmgeti(x->by_type, t);
    if (had < 0) {
        const Iron_Node **fns = NULL;
        (void)iron_borrow_functions_of_type(x->table, t, &fns);
        hmput(x->by_type, t, fns);
        had = hmgeti(x->by_type, t);
    }
    for (ptrdiff_t i = 0; i < arrlen(x->by_type[had].value); i++) add_edge(x, x->by_type[had].value[i]);
}

static bool edge_visit(Iron_Visitor *v, Iron_Node *n) {
    Infer *x = (Infer *)v->ctx;
    /* A function named as a value, and the `drop` and `copy` blocks a
     * value may run: the function takes over what they do to globals
     * (fn_value_effects and block_effects in borrow_loans.c), so it is
     * read again when their summaries grow. Without the edge the summary
     * depended on the order of the declarations (#1756). */
    if (n->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
        if (sym && sym->sym_kind == IRON_SYM_FUNCTION && sym->decl_node) add_edge(x, sym->decl_node);
        /* And a global that holds functions: the function may run them. */
        add_edge(x, iron_borrow_global_code(x->table, n));
    }
    /* A value that may be any function of its type (#4022). */
    if (n->kind >= IRON_NODE_INT_LIT && n->kind <= IRON_NODE_AWAIT) function_edges(x, ((const Iron_ExprNode *)n)->resolved_type);
    if (x->blocks) {
        const Iron_Node **blocks = NULL;
        iron_borrow_blocks_at(n, NULL, &blocks);
        for (int i = 0; i < (int)arrlen(blocks); i++) add_edge(x, blocks[i]);
        arrfree(blocks);
    }
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_Node *callee = iron_borrow_callee_of(x->table, n);
        if (!callee && n->kind == IRON_NODE_CALL) {
            /* `T(a, b)`: the type's `init`. */
            const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
            if (!ce->desugared && ce->callee && ce->callee->kind == IRON_NODE_IDENT) {
                const Iron_Ident *id = (const Iron_Ident *)ce->callee;
                callee = iron_borrow_init_decl(x->table, id->name, ce->arg_count);
            }
        }
        add_edge(x, callee);
        /* `s.add(k)`: the `hash` and `equals` of the key. */
        const Iron_Node *keys[2];
        if (iron_borrow_key_methods(x->table, n, keys))
            for (int i = 0; i < 2; i++) add_edge(x, keys[i]);
    } else if (n->kind == IRON_NODE_CONSTRUCT) {
        const Iron_ConstructExpr *ce = (const Iron_ConstructExpr *)n;
        if (!ce->desugared && ce->type_name)
            add_edge(x, iron_borrow_init_decl(x->table, ce->type_name, ce->arg_count));
    }
    return true;
}

/* Callees before callers, as far as the call graph allows. */
static void post_order(Infer *x, int root, int **order) {
    typedef struct { int node; int next; } Frame;
    Frame *stack = NULL;
    x->nodes[root].visited = true;
    Frame first = { root, 0 };
    arrput(stack, first);
    while (arrlen(stack) > 0) {
        Frame *top = &stack[arrlen(stack) - 1];
        InferNode *n = &x->nodes[top->node];
        if (top->next < (int)arrlen(n->callees)) {
            int to = n->callees[top->next++];
            if (!x->nodes[to].visited) {
                x->nodes[to].visited = true;
                Frame f = { to, 0 };
                arrput(stack, f);
            }
        } else {
            arrput(*order, top->node);
            (void)arrpop(stack);
        }
    }
    arrfree(stack);
}

static void enqueue(Infer *x, int **queue, int node) {
    if (x->nodes[node].queued || !x->nodes[node].body) return;
    x->nodes[node].queued = true;
    arrput(*queue, node);
}

/* The method's summary joins the one of each interface signature it
 * implements; whoever calls through the interface is analyzed again when
 * that changes. */
static bool join_sigs(Infer *x, int node, Iron_Arena *arena, int **queue) {
    bool joined = false;
    InferNode *n = &x->nodes[node];
    const Iron_BorrowSummary *own = iron_borrow_summary_of(x->table, n->decl);
    for (int i = 0; own && i < (int)arrlen(n->sigs); i++) {
        Iron_BorrowSummary *sig = iron_borrow_summary_mut(x->table, n->sigs[i]);
        if (!sig || !iron_borrow_summary_join(sig, own, arena)) continue;
        joined = true;
        int at = node_of(x, n->sigs[i]);
        if (at < 0 || !queue) continue;
        for (int k = 0; k < (int)arrlen(x->nodes[at].callers); k++)
            enqueue(x, queue, x->nodes[at].callers[k]);
    }
    return joined;
}

void iron_borrow_summaries_infer(Iron_Program *program, Iron_BorrowSummaries *table,
                                 Iron_Arena *arena, const _Atomic bool *cancel_flag) {
    if (!program || !table) return;
    Infer x;
    memset(&x, 0, sizeof(x));
    x.table = table;
    x.blocks = iron_borrow_operand_any_blocks();
    int total = program->decl_count + program->prelude_decl_count;
    bool handles = iron_borrow_handles_matter(program) || iron_borrow_channel_sends_matter(program);
    if (handles) iron_borrow_functions_read(table, program, arena);
    x.functions = handles;

    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d) continue;
        if (d->kind == IRON_NODE_FUNC_DECL || d->kind == IRON_NODE_METHOD_DECL) {
            Iron_Node *body = d->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)d)->body
                                                             : ((const Iron_MethodDecl *)d)->body;
            const Iron_BorrowSummary *s = iron_borrow_summary_of(table, d);
            bool infer = body && s && !s->declared && !iron_borrow_decl_is_foreign(d);
            add_node(&x, d, infer ? body : NULL);
        } else if (d->kind == IRON_NODE_INTERFACE_DECL) {
            const Iron_InterfaceDecl *id = (const Iron_InterfaceDecl *)d;
            for (int m = 0; m < id->method_count; m++)
                if (id->method_sigs[m] && iron_borrow_summary_of(table, id->method_sigs[m]))
                    add_node(&x, id->method_sigs[m], NULL);
        }
    }

    int codes = 0;
    const Iron_Node *const *code = iron_borrow_global_codes(table, &codes);
    for (int i = 0; i < codes; i++) add_node(&x, code[i], ((const Iron_FuncDecl *)code[i])->body);
    int lambdas = 0;
    const Iron_Node *const *lambda = iron_borrow_lambda_codes(table, &lambdas);
    for (int i = 0; i < lambdas; i++) {
        add_node(&x, lambda[i], ((const Iron_FuncDecl *)lambda[i])->body);
        x.nodes[arrlen(x.nodes) - 1].symbolic = x.nodes[arrlen(x.nodes) - 1].lambda = true;
    }
    for (int i = 0; i < program->generic_template_count; i++) {
        Iron_Node *d = program->generic_templates[i];
        const Iron_BorrowSummary *s = iron_borrow_summary_of(table, d);
        if (!s) continue;
        Iron_Node *body = d->kind == IRON_NODE_FUNC_DECL ? ((Iron_FuncDecl *)d)->body :
                                                         ((Iron_MethodDecl *)d)->body;
        add_node(&x, d, s->declared ? NULL : body);
        x.nodes[arrlen(x.nodes) - 1].symbolic = true;
    }
    /* Which signatures each method implements, and whether those are all the
     * methods a call of the signature can run. */
    bool whole = iron_borrow_whole_program(program);
    for (int i = 0; whole && i < program->decl_count; i++) {
        const Iron_InterfaceDecl *id = (const Iron_InterfaceDecl *)program->decls[i];
        if (!id || id->kind != IRON_NODE_INTERFACE_DECL || !id->name ||
            iron_stdlib_origin_classify(id->span.filename) != 0 ||
            iron_borrow_is_library_stub(id->span.filename))
            continue;
        for (int m = 0; m < id->method_count; m++) {
            Iron_BorrowSummary *s = id->method_sigs[m]
                                        ? iron_borrow_summary_mut(table, id->method_sigs[m]) : NULL;
            if (s && !s->declared) s->all_in_view = true;
        }
    }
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
                    int impl = name ? node_of(&x, iron_borrow_method_decl(table, od->name, name))
                                    : -1;
                    if (impl >= 0 && node_of(&x, sig) >= 0) arrput(x.nodes[impl].sigs, sig);
                    if (impl >= 0 && x.nodes[impl].body && !od->is_patch) continue;
                    Iron_BorrowSummary *s = sig ? iron_borrow_summary_mut(table, sig) : NULL;
                    if (s) s->all_in_view = false;
                }
            }
        }
    }

    /* The call graph. */
    Iron_Visitor edges = { &x, edge_visit, NULL };
    for (int i = 0; i < (int)arrlen(x.nodes); i++) {
        if (!x.nodes[i].body) continue;
        x.cur = i;
        iron_ast_walk(x.nodes[i].body, &edges);
        const Iron_Node *d = x.nodes[i].decl;
        const char *name = d->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)d)->name :
                                                           ((const Iron_MethodDecl *)d)->method_name;
        x.nodes[i].template = iron_generics_instance_of(name, NULL, NULL);
        if (x.nodes[i].template) add_edge(&x, x.nodes[i].template);
    }

    int *order = NULL, *queue = NULL;
    for (int i = 0; i < (int)arrlen(x.nodes); i++)
        if (x.nodes[i].body && !x.nodes[i].symbolic) {
            iron_borrow_summaries_set_caller(table, x.nodes[i].decl);
            Iron_BorrowSummary *s = iron_borrow_summary_mut(table, x.nodes[i].decl);
            iron_borrow_handle_replacement(x.nodes[i].decl, s);
            s->calls_field = iron_borrow_forwarded_field(x.nodes[i].decl, table);
            iron_borrow_list_operations(x.nodes[i].decl, s, table);
        }
    for (int i = 0; i < (int)arrlen(x.nodes); i++)
        if (!x.nodes[i].visited) post_order(&x, i, &order);

    /* A helper that forwards a guard, or an integer formula that calls
     * another, reads its callee's fact: callees first. */
    for (int k = 0; k < (int)arrlen(order); k++) {
        InferNode *n = &x.nodes[order[k]];
        if (n->body && !n->symbolic) {
            iron_borrow_summaries_set_caller(table, n->decl);
            Iron_BorrowSummary *s = iron_borrow_summary_mut(table, n->decl);
            s->integer_function = iron_borrow_integer_function(n->decl, table);
            iron_borrow_guard_setter(n->decl, s, table);
        }
    }

    /* When each function calls the functions it is given: read off the
     * body and off the summaries of the callees it hands them to, callees
     * first, until no fact is added (the facts only grow). A function
     * that hands its parameter to a method of an interface reads the
     * signature, which states what its implementations do once they are
     * joined into it: joined here, in the same loop. */
    for (bool changed = true; changed;) {
        changed = false;
        for (int k = 0; k < (int)arrlen(order); k++) {
            int i = order[k];
            iron_borrow_summaries_set_caller(table, x.nodes[i].body ? x.nodes[i].decl : NULL);
            if (x.nodes[i].body && !x.nodes[i].symbolic &&
                iron_borrow_call_order_infer(x.nodes[i].decl,
                                             iron_borrow_summary_mut(table, x.nodes[i].decl), table))
                changed = true;
            iron_borrow_summaries_set_caller(table, NULL);
            if (join_sigs(&x, i, arena, NULL)) changed = true;
        }
    }

    /* A setter that replaces all its receiver held: read off the body too. */
    for (int i = 0; i < (int)arrlen(x.nodes); i++)
        if (x.nodes[i].body && !x.nodes[i].symbolic &&
            (iron_borrow_summaries_set_caller(table, x.nodes[i].decl), true))
            iron_borrow_replaces_infer(x.nodes[i].decl,
                                       iron_borrow_summary_mut(table, x.nodes[i].decl), program);

    /* What is declared, or default, is known from the start. */
    iron_borrow_summaries_set_caller(table, NULL);
    for (int i = 0; i < (int)arrlen(x.nodes); i++) join_sigs(&x, i, arena, NULL);

    /* Pop callees first on the initial walk. Only pending nodes occupy
     * the worklist. Each revisit follows growth in a finite set of facts. */
    for (ptrdiff_t i = arrlen(order); i > 0; i--) enqueue(&x, &queue, order[i - 1]);
    bool items = iron_borrow_items_matter(program);
    while (arrlen(queue) > 0) {
        if (cancel_flag && atomic_load(cancel_flag)) break;
        int at = arrpop(queue);
        x.nodes[at].queued = false;
        Iron_Arena scratch = iron_arena_create(32 * 1024);
        iron_borrow_summaries_set_caller(table, x.nodes[at].decl);
        bool changed = !x.nodes[at].symbolic && iron_borrow_loans_infer(x.nodes[at].decl, program, table, arena, &scratch,
                                               cancel_flag);
        if (handles && (!x.nodes[at].symbolic || x.nodes[at].lambda))
            changed |= iron_borrow_handles_infer(x.nodes[at].decl, table,
                                                 iron_borrow_summary_mut(table, x.nodes[at].decl), arena);
        if (items && !x.nodes[at].symbolic) {
            Iron_BorrowSummary *own = iron_borrow_summary_mut(table, x.nodes[at].decl);
            bool took = !own || own->takes_items;
            changed |= iron_borrow_items_infer(x.nodes[at].decl, program, table, own, arena);
            /* It may be the function that a value nothing names is: no edge
             * leads to those that run one. */
            for (int k = 0; !took && own->takes_items && k < (int)arrlen(x.nodes); k++) {
                const Iron_BorrowSummary *s = iron_borrow_summary_of(table, x.nodes[k].decl);
                if (s && s->asks_items) enqueue(&x, &queue, k);
            }
        }
        if (x.nodes[at].template)
            changed |= iron_borrow_summary_join(iron_borrow_summary_mut(table, x.nodes[at].decl),
                                                iron_borrow_summary_of(table, x.nodes[at].template), arena);
        if (!x.nodes[at].lambda) changed |= iron_borrow_task_infer(x.nodes[at].decl, x.nodes[at].body, table, arena, x.nodes[at].symbolic);
        if (!x.nodes[at].symbolic) {
            changed |= iron_borrow_task_objects_infer(x.nodes[at].decl, program, table, arena, cancel_flag);
            changed |= iron_borrow_beside_infer(x.nodes[at].decl, program, table, arena, cancel_flag);
        }
        iron_arena_free(&scratch);
        iron_borrow_summaries_set_caller(table, NULL);
        if (!changed) continue;
        join_sigs(&x, at, arena, &queue);
        for (int k = 0; k < (int)arrlen(x.nodes[at].callers); k++)
            enqueue(&x, &queue, x.nodes[at].callers[k]);
    }

    iron_borrow_threads_forget();

    /* A function whose turn never came (a cancelled run) has a
     * summary that may lack facts, and so has every function that reads
     * it: whoever calls it, and whoever calls through an interface
     * signature it implements. */
    int *work = NULL;
    for (int i = 0; i < (int)arrlen(x.nodes); i++) {
        Iron_BorrowSummary *s = iron_borrow_summary_mut(table, x.nodes[i].decl);
        if (s && x.nodes[i].queued) s->incomplete = true;
        x.nodes[i].visited = s && s->incomplete;
        if (x.nodes[i].visited) arrput(work, i);
    }
    while (arrlen(work) > 0) {
        int at = arrpop(work);
        for (int k = 0; k < (int)arrlen(x.nodes[at].sigs); k++) {
            int sig = node_of(&x, x.nodes[at].sigs[k]);
            if (sig < 0 || x.nodes[sig].visited) continue;
            x.nodes[sig].visited = true;
            arrput(work, sig);
        }
        for (int k = 0; k < (int)arrlen(x.nodes[at].callers); k++) {
            int caller = x.nodes[at].callers[k];
            if (x.nodes[caller].visited) continue;
            x.nodes[caller].visited = true;
            arrput(work, caller);
        }
    }
    for (int i = 0; i < (int)arrlen(x.nodes); i++) {
        Iron_BorrowSummary *s = iron_borrow_summary_mut(table, x.nodes[i].decl);
        if (s && x.nodes[i].visited) s->incomplete = true;
    }
    arrfree(work);

    /* Definite effects belong to a concrete callee. A different interface
     * implementation can leave its parameter live. */
    for (int k = 0; k < (int)arrlen(order); k++) {
        InferNode *n = &x.nodes[order[k]];
        if (n->body && !n->symbolic && (iron_borrow_summaries_set_caller(table, n->decl), true)) {
            iron_borrow_resource_exit(n->decl, iron_borrow_summary_mut(table, n->decl), table, cancel_flag);
            /* Reads what its callees keep of an argument, which the loop
             * above has settled. */
            iron_borrow_takes_infer(n->decl, iron_borrow_summary_mut(table, n->decl), table, arena,
                                    cancel_flag);
        }
    }
    iron_borrow_summaries_set_caller(table, NULL);
    arrfree(order);
    arrfree(queue);
    for (int i = 0; i < (int)arrlen(x.nodes); i++) {
        arrfree(x.nodes[i].callees);
        arrfree(x.nodes[i].callers);
        arrfree(x.nodes[i].sigs);
    }
    arrfree(x.nodes);
    for (ptrdiff_t i = 0; i < hmlen(x.by_type); i++) arrfree(x.by_type[i].value);
    hmfree(x.by_type);
    hmfree(x.typed);
    hmfree(x.index);
}
