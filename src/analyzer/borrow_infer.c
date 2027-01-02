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
#include "analyzer/caps.h"
#include "analyzer/borrow_handles.h"
#include "analyzer/generics.h"
#include "analyzer/borrow_loans.h"
#include "analyzer/borrow_operands.h"
#include "analyzer/scope.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/borrow_tensors.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/borrow_turn_locks.h"
#include "hir/stdlib_origin.h"
#include "vendor/stb_ds.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    const Iron_Node  *decl;
    Iron_Node        *body;      /* NULL: nothing to infer from */
    int              *callees;   /* stb_ds */
    int              *callers;   /* stb_ds */
    const Iron_Node **sigs;      /* stb_ds: interface signatures the method implements */
    const Iron_Node  *template;
    bool              symbolic;
    bool              queued;
    bool              visited;
} InferNode;

typedef struct {
    Iron_BorrowSummaries *table;
    InferNode            *nodes;   /* stb_ds */
    struct { const Iron_Node *key; int value; } *index;
    int                   cur;
    bool                  blocks;  /* the program has `drop` or `copy` blocks */
    bool                  turns;   /* it has a parallel `for` */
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

static bool edge_visit(Iron_Visitor *v, Iron_Node *n) {
    Infer *x = (Infer *)v->ctx;
    if (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel) x->turns = true;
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

/* Does the function call itself, through others or not? */
static bool calls_itself(const Infer *x, int node) {
    char *met = calloc((size_t)arrlen(x->nodes) + 1, 1);
    int *work = NULL;
    bool found = false;
    arrput(work, node);
    while (met && !found && arrlen(work) > 0) {
        const InferNode *n = &x->nodes[arrpop(work)];
        for (int i = 0; !found && i < (int)arrlen(n->callees); i++) {
            int to = n->callees[i];
            /* (Every expression of a type with a `drop` block has an edge
             * to the block, those in the block itself too.) */
            const Iron_Node *d = x->nodes[to].decl;
            if (d->kind == IRON_NODE_METHOD_DECL &&
                (((const Iron_MethodDecl *)d)->is_drop || ((const Iron_MethodDecl *)d)->is_copy))
                continue;
            found = to == node;
            if (met[to]) continue;
            met[to] = 1;
            arrput(work, to);
        }
    }
    arrfree(work);
    free(met);
    return found;
}

/* Where the functions touch globals with no lock (#3811), read by the rule
 * for the turns of a parallel `for`. Which functions use a lock first, to
 * the end: it takes places away from the second question, whose facts only
 * grow once the first is settled. */
static void lock_facts(Infer *x, Iron_Program *program, const int *order,
                       const _Atomic bool *cancel_flag) {
    if (!x->turns) return;
    Iron_MethodIndex *methods = iron_lock_method_index(program);
    /* A call through an interface runs an implementation (calls_itself). */
    for (int i = 0; i < (int)arrlen(x->nodes); i++)
        for (int k = 0; k < (int)arrlen(x->nodes[i].sigs); k++) {
            int sig = node_of(x, x->nodes[i].sigs[k]);
            if (sig >= 0) arrput(x->nodes[sig].callees, i);
        }
    for (int pass = 0; pass < 2; pass++) {
        for (bool grew = true; grew;) {
            grew = false;
            for (int k = 0; k < (int)arrlen(order); k++) {
                if (cancel_flag && atomic_load(cancel_flag)) break;
                InferNode *n = &x->nodes[order[k]];
                Iron_BorrowSummary *own = iron_borrow_summary_mut(x->table, n->decl);
                if (!own) continue;
                if (n->body && !n->symbolic) {
                    iron_borrow_summaries_set_caller(x->table, n->decl);
                    /* Recursion is a loop: it may wait for the lock. */
                    if (pass == 0 && own->locks && !own->by_hand && calls_itself(x, order[k])) {
                        own->by_hand = true;
                        grew = true;
                    }
                    grew |= pass == 0 ? iron_lock_uses_infer(n->decl, n->body, x->table, methods, own)
                                      : iron_lock_open_infer(n->decl, n->body, x->table, methods, own);
                }
                for (int i = 0; i < (int)arrlen(n->sigs); i++)
                    grew |= iron_lock_facts_join(iron_borrow_summary_mut(x->table, n->sigs[i]), own);
            }
        }
    }
    iron_borrow_summaries_set_caller(x->table, NULL);
    iron_method_index_free(methods);
}

/* Iron_BorrowSummary.passes. The capabilities say that it does no more than ask
 * a clock or for a random number. The log writes a line, which orders nothing
 * either. `AtomicNative` has none, and does order (iron_borrow_callee_foreign). */
static bool passes_by(const Iron_Node *d, const char *type, bool steady, bool stated, uint8_t caps) {
    if (d->kind != IRON_NODE_METHOD_DECL || !type || !stated || strcmp(type, "AtomicNative") == 0) return false;
    const Iron_MethodDecl *m = (const Iron_MethodDecl *)d;
    if (!steady && (caps & ~(IRON_CAP_PANIC | IRON_CAP_TIME | IRON_CAP_RANDOM)) && !(strcmp(type, "Log") == 0 && caps == IRON_CAP_IO)) return false;
    /* (what it is given and gives must be plain values, which a call shows) */
    for (int i = 0; i < m->param_count; i++)
        if (!m->params[i] || m->params[i]->kind != IRON_NODE_PARAM || ((const Iron_Param *)m->params[i])->is_var) return false;
    return true;
}

/* A function of the standard library with no Iron body does the same when it
 * is given the same, unless it says that it reads a clock, a file or the
 * like: its own `//iron:caps` line, or those of the blocks of its type. */
static void steady_natives(const Iron_Program *program, Iron_BorrowSummaries *table) {
    struct { char *key; uint8_t value; } *types = NULL;
    const uint8_t fine = IRON_CAP_PANIC;
    int total = program->decl_count + program->prelude_decl_count;
    uint8_t caps;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        const char *name = d && d->kind == IRON_NODE_OBJECT_DECL ? ((const Iron_ObjectDecl *)d)->name : NULL;
        if (!name || !iron_origin_may_declare_summary(d->span.filename) || !iron_caps_stated(d, &caps)) continue;
        ptrdiff_t at = shgeti(types, name);
        shput(types, name, (uint8_t)(caps | (at < 0 ? 0 : types[at].value)));
    }
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || (d->kind != IRON_NODE_FUNC_DECL && d->kind != IRON_NODE_METHOD_DECL) ||
            !iron_borrow_decl_is_foreign(d) || !iron_origin_may_declare_summary(d->span.filename) ||
            iron_origin_is_library_stub(d->span.filename))
            continue;
        const char *type = d->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)d)->type_name : NULL;
        ptrdiff_t at = type ? shgeti(types, type) : -1;
        const bool own = iron_caps_stated(d, &caps);
        const bool stated = own || at >= 0;
        if (!own && at >= 0) caps = types[at].value;
        bool steady = own ? !(caps & ~fine) : at >= 0 && !(caps & ~fine);
        Iron_BorrowSummary *s = iron_borrow_summary_mut(table, d);
        if (s && steady) s->steady = true;
        if (s && passes_by(d, type, steady, stated, caps)) s->passes = true;
    }
    shfree(types);
}

void iron_borrow_summaries_infer(Iron_Program *program, Iron_BorrowSummaries *table,
                                 Iron_Arena *arena, const _Atomic bool *cancel_flag) {
    if (!program || !table) return;
    Infer x;
    memset(&x, 0, sizeof(x));
    x.table = table;
    x.blocks = iron_borrow_operand_any_blocks();
    int total = program->decl_count + program->prelude_decl_count;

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
            iron_borrow_own_fields_infer(x.nodes[i].decl, program, table, s, arena, true);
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
    bool handles = iron_borrow_handles_matter(program);
    const bool tensors = handles && iron_tensors_in(program);
    if (handles) steady_natives(program, table);
    while (arrlen(queue) > 0) {
        if (cancel_flag && atomic_load(cancel_flag)) break;
        int at = arrpop(queue);
        x.nodes[at].queued = false;
        Iron_Arena scratch = iron_arena_create(32 * 1024);
        iron_borrow_summaries_set_caller(table, x.nodes[at].decl);
        bool changed = !x.nodes[at].symbolic && iron_borrow_loans_infer(x.nodes[at].decl, program, table, arena, &scratch,
                                               cancel_flag);
        if (!x.nodes[at].symbolic)
            changed |= iron_borrow_own_fields_infer(x.nodes[at].decl, program, table,
                                                    iron_borrow_summary_mut(table, x.nodes[at].decl), arena, false);
        if (handles && !x.nodes[at].symbolic)
            changed |= iron_borrow_handles_infer(x.nodes[at].decl, table,
                                                 iron_borrow_summary_mut(table, x.nodes[at].decl), arena);
        if (x.nodes[at].template)
            changed |= iron_borrow_summary_join(iron_borrow_summary_mut(table, x.nodes[at].decl),
                                                iron_borrow_summary_of(table, x.nodes[at].template), arena);
        changed |= iron_borrow_task_infer(x.nodes[at].decl, x.nodes[at].body, program, table, arena,
                                          x.nodes[at].symbolic, cancel_flag);
        if (!x.nodes[at].symbolic)
            changed |= iron_borrow_task_objects_infer(x.nodes[at].decl, program, table, arena, cancel_flag, tensors);
        iron_arena_free(&scratch);
        iron_borrow_summaries_set_caller(table, NULL);
        if (!changed) continue;
        join_sigs(&x, at, arena, &queue);
        for (int k = 0; k < (int)arrlen(x.nodes[at].callers); k++)
            enqueue(&x, &queue, x.nodes[at].callers[k]);
    }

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
    lock_facts(&x, program, order, cancel_flag);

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
    hmfree(x.index);
}
