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
 * Not followed: calls the compiler inserts (a `drop` or `copy` block, a
 * `to_string()` in an interpolation, an operator method).
 *
 * Nothing here is cached: it reads only stamps and is one walk of each
 * body. E0381 is not a property of the function's own body, so it does not
 * change its stamp and is not part of a stored result (borrow_cache.h). */

#include "analyzer/borrow.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "vendor/stb_ds.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    const Iron_Node *call;
    int             *targets;    /* stb_ds: units */
    int              value_arity; /* >= 0: through a function value of that many parameters */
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
} Reach;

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

static bool reach_visit(Iron_Visitor *v, Iron_Node *n) {
    Reach *x = (Reach *)v->ctx;
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) {
        Site s = { n, NULL, -1 };
        const Iron_Node *callee = iron_borrow_callee_of(x->table, n);
        if (n->kind == IRON_NODE_CALL) {
            const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
            bool ident = ce->callee && ce->callee->kind == IRON_NODE_IDENT;
            if (callee) hmput(x->callee_ids, ce->callee, true);
            if (!callee && !ce->desugared && !ce->is_primitive_cast && ce->callee) {
                const Iron_Symbol *sym = ident ? ((const Iron_Ident *)ce->callee)->resolved_sym : NULL;
                if (sym && sym->sym_kind == IRON_SYM_TYPE) {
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
            Site s = { n, NULL, -1 };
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
static void report_strict(Iron_BorrowResult *r, const Site *s, int target, const int *next,
                          Iron_Arena *arena, Iron_DiagList *diags) {
    const Iron_BorrowFunc *funcs = r->funcs;
    int end = target, steps = 1;
    while (next[end] >= 0) { end = next[end]; steps++; }
    const Iron_BorrowFunc *bad = &funcs[end];

    char msg[768], label[768], related[640];
    bool inside = bad->library && bad->stamp != IRON_BORROW_STAMP_UNVERIFIED;
    if (inside && end == target)
        snprintf(msg, sizeof(msg),
                 "`%s` is a library function that can reach code that is not verified, and "
                 "this function is checked as strict", bad->name);
    else if (inside)
        snprintf(msg, sizeof(msg),
                 "`%s` can reach the library function `%s`, which can reach code that is not "
                 "verified", funcs[target].name, bad->name);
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
    if (bad->library)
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
    collect_impls(&x, program);

    Iron_Visitor walk = { &x, reach_visit, NULL };
    for (int u = 0; u < count; u++) {
        if (funcs[u].stamp == IRON_BORROW_STAMP_FOREIGN) continue;
        Iron_Node *body = unit_body(funcs[u].decl);
        if (!body) continue;
        x.cur = u;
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
        for (int u = 0; u < count; u++) seeds[u] = reaches_unverified(&funcs[u]);
        distances(count, callers, seeds, NULL, dist, next);
        for (int u = 0; u < count; u++) {
            Iron_BorrowFunc *f = &funcs[u];
            f->fully_verified = f->stamp == IRON_BORROW_STAMP_VERIFIED && dist[u] == INT_MAX;
            f->unverified_path = (f->stamp == IRON_BORROW_STAMP_VERIFIED && dist[u] != INT_MAX &&
                                  !f->library)
                                     ? path_text(funcs, u, next, arena) : NULL;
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
            seeds[u] = funcs[u].library
                           ? reaches_unverified(&funcs[u])
                           : funcs[u].stamp == IRON_BORROW_STAMP_UNVERIFIED &&
                             funcs[u].enforcement.mode == IRON_BORROW_OFF;
            strict[u] = funcs[u].enforcement.mode == IRON_BORROW_STRICT &&
                        !funcs[u].enforcement.vouched && !funcs[u].library &&
                        funcs[u].stamp != IRON_BORROW_STAMP_FOREIGN;
            any_silent = any_silent || seeds[u];
            any_strict = any_strict || strict[u];
        }
        if (any_strict && any_silent) {
            distances(count, callers, seeds, strict, dist, next);
            for (int u = 0; u < count; u++) {
                if (!strict[u]) continue;
                for (int i = 0; i < (int)arrlen(x.sites[u]); i++) {
                    int t = nearest(&x.sites[u][i], dist);
                    if (t >= 0) report_strict(result, &x.sites[u][i], t, next, arena, diags);
                }
            }
        }

        /* The foreign boundary of the package: what its code reaches that
         * has no Iron body. */
        int *stack = NULL;
        memset(seeds, 0, (size_t)count);
        for (int u = 0; u < count; u++) {
            if (funcs[u].group != IRON_BORROW_GROUP_PACKAGE ||
                funcs[u].stamp == IRON_BORROW_STAMP_FOREIGN)
                continue;
            seeds[u] = true;
            arrput(stack, u);
        }
        while (arrlen(stack) > 0) {
            int at = arrpop(stack);
            for (int i = 0; i < (int)arrlen(x.sites[at]); i++) {
                const Site *s = &x.sites[at][i];
                for (int k = 0; k < (int)arrlen(s->targets); k++) {
                    int t = s->targets[k];
                    if (seeds[t]) continue;
                    seeds[t] = true;
                    if (funcs[t].stamp != IRON_BORROW_STAMP_FOREIGN) arrput(stack, t);
                    else if (is_runtime_stub(&funcs[t])) result->foreign_runtime++;
                    else result->foreign_extern++;
                }
            }
        }
        arrfree(stack);
    }

    for (int u = 0; u < count; u++) {
        for (int i = 0; i < (int)arrlen(x.sites[u]); i++) arrfree(x.sites[u][i].targets);
        arrfree(x.sites[u]);
        arrfree(callers[u]);
    }
    arrfree(x.sites);
    arrfree(callers);
    arrfree(x.sources);
    for (int i = 0; i < (int)hmlen(x.impls); i++) arrfree(x.impls[i].value);
    hmfree(x.impls);
    hmfree(x.unit_of);
    hmfree(x.callee_ids);
}
