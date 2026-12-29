/* borrow_entry.c — what an entry point can reach that the checker did not
 * establish itself (#3338). borrow_entry.h has what it is for.
 *
 * One walk of the call graph from the entry point, breadth first, so that
 * the path kept for each function is a shortest one; then the same from
 * the initializers of the globals, which run before any entry point.
 * Within a function calls are taken in the order they are written.
 *
 * Callbacks. A call through a function value does not say what it calls,
 * and code without an Iron body (`map` of a list, a C library) may call a
 * function it is given without a call in the tree. So the walk does not
 * start at the call: a function whose value is taken in reached code is
 * reached. Every value reached Iron code can call or hand out was taken
 * there, and one that only unreached code takes is left out. */

#include "analyzer/borrow_entry.h"
#include "analyzer/borrow_alloc.h"
#include "analyzer/borrow_elide.h"
#include "hir/stdlib_origin.h"
#include "vendor/stb_ds.h"

#include <stdlib.h>
#include <string.h>

static _Thread_local bool        g_requested;
static _Thread_local const char *g_name;

void iron_borrow_entry_request(bool on, const char *name) {
    g_requested = on;
    g_name = on ? name : NULL;
}

bool iron_borrow_entry_requested(void) { return g_requested; }

const char *iron_borrow_origin_name(Iron_BorrowOrigin origin) {
    switch (origin) {
        case IRON_BORROW_ORIGIN_INFERRED:   return "inferred";
        case IRON_BORROW_ORIGIN_FAILED:     return "failed_rule";
        case IRON_BORROW_ORIGIN_INCOMPLETE: return "incomplete_analysis";
        case IRON_BORROW_ORIGIN_CONTRACT:   return "generated_contract";
        case IRON_BORROW_ORIGIN_DECLARED:   return "trusted_declaration";
        case IRON_BORROW_ORIGIN_MISSING:    return "missing_summary";
        case IRON_BORROW_ORIGIN_COUNT:      break;
    }
    return "?";
}

static const char *via_name(Iron_BorrowVia via) {
    switch (via) {
        case IRON_BORROW_VIA_CALL:      return "call";
        case IRON_BORROW_VIA_INTERFACE: return "interface";
        case IRON_BORROW_VIA_VALUE:     return "value";
        case IRON_BORROW_VIA_INSERTED:  return "inserted";
    }
    return "?";
}

static const char *open_name(Iron_BorrowUnresolvedKind kind) {
    switch (kind) {
        case IRON_BORROW_UNRESOLVED_VALUE:        return "function_value";
        case IRON_BORROW_UNRESOLVED_INTERFACE:    return "interface";
        case IRON_BORROW_UNRESOLVED_LIBRARY_INIT: return "library_initializers";
    }
    return "?";
}

/* ── The walk ────────────────────────────────────────────────────────────── */

typedef struct {
    const Iron_BorrowGraph *g;
    int       *order;     /* stb_ds: the units reached, in order */
    bool      *seen;
    bool      *from_init; /* reached from an initializer only */
    int       *parent;    /* -1 at a root */
    const Iron_BorrowEdge **edge;
} Walk;

static void walk_add(Walk *w, int unit, int parent, const Iron_BorrowEdge *edge, bool from_init) {
    if (w->seen[unit]) return;
    w->seen[unit] = true;
    w->parent[unit] = parent;
    w->edge[unit] = edge;
    w->from_init[unit] = from_init;
    arrput(w->order, unit);
}

static void walk_from(Walk *w, int head, bool from_init) {
    for (; head < (int)arrlen(w->order); head++) {
        int at = w->order[head];
        for (int i = 0; i < (int)arrlen(w->g->edges[at]); i++) {
            const Iron_BorrowEdge *e = &w->g->edges[at][i];
            walk_add(w, e->to, at, e, from_init);
        }
    }
}

static int find_entry(const Iron_BorrowResult *result, const char *name) {
    int best = -1;
    for (int u = 0; u < result->count; u++) {
        const Iron_BorrowFunc *f = &result->funcs[u];
        if (!f->name || strcmp(f->name, name) != 0) continue;
        if (best < 0 || f->group < result->funcs[best].group) best = u;
    }
    return best;
}

/* The path from the root to `unit`, then `builtin` when it is not NULL. */
static void make_path(const Walk *w, int unit, const char *builtin, Iron_Span builtin_at,
                      Iron_Arena *arena, Iron_BorrowAssumption *a) {
    int n = builtin ? 1 : 0;
    for (int at = unit; at >= 0; at = w->parent[at]) n++;
    a->path = BORROW_ARRAY(arena, Iron_BorrowEntryStep, (size_t)n);
    memset(a->path, 0, sizeof(*a->path) * (size_t)n);
    a->path_count = n;
    int k = n - 1;
    if (builtin) {
        Iron_BorrowEntryStep *s = &a->path[k--];
        s->name = builtin;
        s->stamp = IRON_BORROW_STAMP_FOREIGN;
        s->origin = IRON_BORROW_ORIGIN_DECLARED;
        s->via = IRON_BORROW_VIA_CALL;
        s->call = builtin_at;
    }
    for (int at = unit; at >= 0; at = w->parent[at], k--) {
        const Iron_BorrowFunc *f = &w->g->units[at];
        Iron_BorrowEntryStep *s = &a->path[k];
        s->name = f->name;
        s->file = f->file;
        s->line = f->line;
        s->stamp = f->stamp;
        s->origin = f->origin;
        if (w->edge[at]) {
            s->via = w->edge[at]->via;
            s->call = w->edge[at]->at;
        }
    }
}

static int cmp_text(const char *a, const char *b) { return strcmp(a ? a : "", b ? b : ""); }

static int cmp_assumptions(const void *a, const void *b) {
    const Iron_BorrowAssumption *x = (const Iron_BorrowAssumption *)a;
    const Iron_BorrowAssumption *y = (const Iron_BorrowAssumption *)b;
    int c = cmp_text(x->name, y->name);
    if (!c) c = (int)y->builtin - (int)x->builtin;
    if (!c && x->fn && y->fn) {
        c = cmp_text(x->fn->file, y->fn->file);
        if (!c && x->fn->line != y->fn->line) c = x->fn->line < y->fn->line ? -1 : 1;
    }
    return c;
}

static int cmp_unresolved(const void *a, const void *b) {
    const Iron_BorrowUnresolved *x = (const Iron_BorrowUnresolved *)a;
    const Iron_BorrowUnresolved *y = (const Iron_BorrowUnresolved *)b;
    int c = cmp_text(x->at.filename, y->at.filename);
    if (!c && x->at.line != y->at.line) c = x->at.line < y->at.line ? -1 : 1;
    if (!c && x->at.col != y->at.col) c = x->at.col < y->at.col ? -1 : 1;
    if (!c) c = cmp_text(x->in ? x->in->name : "", y->in ? y->in->name : "");
    return c ? c : (int)x->kind - (int)y->kind;
}

static int cmp_names(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* What the open call may call, each name once. */
static void candidates_of(const Walk *w, const Iron_BorrowOpenCall *c, Iron_Arena *arena,
                          Iron_BorrowUnresolved *out) {
    const Iron_BorrowGraph *g = w->g;
    const char **names = NULL;
    if (c->kind == IRON_BORROW_UNRESOLVED_INTERFACE) {
        for (int i = 0; i < c->target_count; i++) arrput(names, g->units[c->targets[i]].name);
    } else {
        for (int k = 0; k < (int)arrlen(w->order); k++) {
            int u = w->order[k];
            for (int i = 0; i < (int)arrlen(g->edges[u]); i++) {
                const Iron_BorrowEdge *e = &g->edges[u][i];
                if (e->via == IRON_BORROW_VIA_VALUE && g->arity[e->to] == c->arity)
                    arrput(names, g->units[e->to].name);
            }
            for (int i = 0; i < (int)arrlen(g->lambdas[u]); i++) {
                if (g->lambdas[u][i] != c->arity) continue;
                char buf[560];
                snprintf(buf, sizeof(buf), "lambda in %s", g->units[u].name);
                const char *name = iron_arena_strdup(arena, buf, strlen(buf));
                if (!name) iron_oom_abort("borrow entry candidates");
                arrput(names, name);
                break;
            }
        }
    }
    int n = (int)arrlen(names);
    if (n > 0) {
        qsort(names, (size_t)n, sizeof(*names), cmp_names);
        out->candidates = BORROW_ARRAY(arena, const char *, (size_t)n);
        for (int i = 0; i < n; i++)
            if (i == 0 || strcmp(names[i - 1], names[i]) != 0)
                out->candidates[out->candidate_count++] = names[i];
    }
    arrfree(names);
}

static bool is_initializer(const Iron_BorrowFunc *f) {
    return f->decl && (f->decl->kind == IRON_NODE_VAL_DECL || f->decl->kind == IRON_NODE_VAR_DECL);
}

void iron_borrow_entry_build(const Iron_Program *program, Iron_BorrowResult *result,
                             const Iron_BorrowGraph *graph, Iron_Arena *arena) {
    result->entry = NULL;
    int root = find_entry(result, g_name ? g_name : "main");
    if (root < 0) return;

    size_t count = (size_t)graph->unit_count;
    Walk w;
    memset(&w, 0, sizeof(w));
    w.g = graph;
    w.seen = BORROW_ARRAY(arena, bool, count);
    w.from_init = BORROW_ARRAY(arena, bool, count);
    w.parent = BORROW_ARRAY(arena, int, count);
    w.edge = BORROW_ARRAY(arena, const Iron_BorrowEdge *, count);
    memset(w.seen, 0, sizeof(bool) * count);
    walk_add(&w, root, -1, NULL, false);
    walk_from(&w, 0, false);
    int first = (int)arrlen(w.order);
    for (int u = 0; u < result->count; u++)
        if (is_initializer(&result->funcs[u])) walk_add(&w, u, -1, NULL, true);
    walk_from(&w, first, true);

    Iron_BorrowEntry *entry = BORROW_ARRAY(arena, Iron_BorrowEntry, 1);
    memset(entry, 0, sizeof(*entry));
    entry->fn = &result->funcs[root];
    entry->name = entry->fn->name;

    Iron_BorrowAssumption *found = NULL;
    Iron_BorrowUnresolved *open = NULL;
    struct { const char *key; bool value; } *builtins = NULL;
    for (int k = 0; k < (int)arrlen(w.order); k++) {
        int u = w.order[k];
        const Iron_BorrowFunc *f = &graph->units[u];
        entry->reached[f->origin]++;
        if (f->origin != IRON_BORROW_ORIGIN_INFERRED) {
            Iron_BorrowAssumption a;
            memset(&a, 0, sizeof(a));
            /* The result's own entry: what later passes add to it (the
             * reason of a vouch) is read when the report is printed. */
            a.fn = u < result->count ? &result->funcs[u] : f;
            a.name = f->name;
            a.origin = f->origin;
            a.from_initializer = w.from_init[u];
            make_path(&w, u, NULL, (Iron_Span){0}, arena, &a);
            arrput(found, a);
        }
        for (int i = 0; i < (int)arrlen(graph->builtins[u]); i++) {
            const char *name = graph->builtins[u][i];
            if (shgeti(builtins, name) >= 0) continue;
            shput(builtins, name, true);
            entry->reached[IRON_BORROW_ORIGIN_DECLARED]++;
            Iron_BorrowAssumption a;
            memset(&a, 0, sizeof(a));
            a.name = name;
            a.origin = IRON_BORROW_ORIGIN_DECLARED;
            a.builtin = true;
            a.from_initializer = w.from_init[u];
            make_path(&w, u, name, graph->builtin_at[u][i], arena, &a);
            arrput(found, a);
        }
        for (int i = 0; i < (int)arrlen(graph->open[u]); i++) {
            const Iron_BorrowOpenCall *c = &graph->open[u][i];
            Iron_BorrowUnresolved un;
            memset(&un, 0, sizeof(un));
            un.kind = c->kind;
            un.in = u < result->count ? &result->funcs[u] : f;
            un.at = c->at;
            candidates_of(&w, c, arena, &un);
            arrput(open, un);
        }
    }
    shfree(builtins);

    /* The initializers of a library's globals run too, and its stub says
     * only that there are some. */
    for (int i = 0; i < program->decl_count + program->prelude_decl_count; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_FUNC_DECL ||
            !iron_origin_is_stub_library_init(d->span.filename, ((const Iron_FuncDecl *)d)->name))
            continue;
        Iron_BorrowUnresolved un;
        memset(&un, 0, sizeof(un));
        un.kind = IRON_BORROW_UNRESOLVED_LIBRARY_INIT;
        un.at = d->span;
        arrput(open, un);
    }

    int n = (int)arrlen(found);
    if (n > 0) {
        qsort(found, (size_t)n, sizeof(*found), cmp_assumptions);
        entry->assumptions = BORROW_ARRAY(arena, Iron_BorrowAssumption, (size_t)n);
        memcpy(entry->assumptions, found, sizeof(*found) * (size_t)n);
        entry->assumption_count = n;
    }
    n = (int)arrlen(open);
    if (n > 0) {
        qsort(open, (size_t)n, sizeof(*open), cmp_unresolved);
        entry->unresolved = BORROW_ARRAY(arena, Iron_BorrowUnresolved, (size_t)n);
        memcpy(entry->unresolved, open, sizeof(*open) * (size_t)n);
        entry->unresolved_count = n;
    }
    arrfree(found);
    arrfree(open);
    arrfree(w.order);
    result->entry = entry;
}

/* ── JSON ────────────────────────────────────────────────────────────────── */

static const char *kind_of(const Iron_BorrowAssumption *a) {
    if (a->builtin) return "runtime";
    const Iron_Node *d = a->fn->decl;
    if (d && d->kind == IRON_NODE_OBJECT_DECL) return "library_block";
    if (a->fn->library) return "library";
    if (a->fn->stamp != IRON_BORROW_STAMP_FOREIGN)
        return is_initializer(a->fn) ? "initializer" : "function";
    return d && d->kind == IRON_NODE_FUNC_DECL && ((const Iron_FuncDecl *)d)->is_extern
               ? "extern" : "runtime";
}

static void json_place(FILE *out, const char *file, uint32_t line) {
    fputs("\"file\": ", out);
    if (file) iron_borrow_json_string(out, file);
    else fputs("null", out);
    if (file) fprintf(out, ", \"line\": %u", (unsigned)line);
    else fputs(", \"line\": null", out);
}

static void json_assumption(FILE *out, const Iron_BorrowAssumption *a) {
    const Iron_BorrowFunc *f = a->fn;
    fputs("{\"name\": ", out);
    iron_borrow_json_string(out, a->name);
    fprintf(out, ", \"kind\": \"%s\", \"group\": \"%s\", ", kind_of(a),
            f ? iron_borrow_group_name(f->group) : "stdlib");
    json_place(out, f ? f->file : NULL, f ? f->line : 0);
    fprintf(out, ", \"stamp\": \"%s\", \"origin\": \"%s\", \"summary\": ",
            iron_borrow_stamp_name(f ? f->stamp : IRON_BORROW_STAMP_FOREIGN),
            iron_borrow_origin_name(a->origin));
    iron_borrow_json_string(out, f && f->summary ? f->summary : "none");
    if (f && f->library) fprintf(out, ", \"full\": %s", f->full ? "true" : "false");
    if (f && f->origin == IRON_BORROW_ORIGIN_FAILED && f->reason_code) {
        fprintf(out, ", \"reason\": {\"code\": \"E%04d\", \"line\": %u, \"message\": ",
                f->reason_code, (unsigned)f->reason_span.line);
        iron_borrow_json_string(out, f->reason_message);
        fputc('}', out);
    }
    if (f && f->vouch_reason) {
        fputs(", \"vouch\": ", out);
        if (f->vouch_reason[0]) iron_borrow_json_string(out, f->vouch_reason);
        else fputs("null", out);
    }
    fprintf(out, ", \"from\": \"%s\", \"path\": [", a->from_initializer ? "initializer" : "entry");
    for (int i = 0; i < a->path_count; i++) {
        const Iron_BorrowEntryStep *s = &a->path[i];
        fputs(i ? ",\n        {\"name\": " : "\n        {\"name\": ", out);
        iron_borrow_json_string(out, s->name);
        fputs(", ", out);
        json_place(out, s->file, s->line);
        fprintf(out, ", \"stamp\": \"%s\", \"origin\": \"%s\"", iron_borrow_stamp_name(s->stamp),
                iron_borrow_origin_name(s->origin));
        if (i > 0) {
            fputs(", \"call\": {", out);
            json_place(out, s->call.filename ? s->call.filename : "", s->call.line);
            fprintf(out, ", \"column\": %u, \"via\": \"%s\"}", (unsigned)s->call.col,
                    via_name(s->via));
        }
        fputc('}', out);
    }
    fputs("]}", out);
}

void iron_borrow_entry_json(FILE *out, const Iron_BorrowResult *result) {
    const Iron_BorrowEntry *e = result ? result->entry : NULL;
    if (!e) {
        fputs("null", out);
        return;
    }
    fputs("{\"name\": ", out);
    iron_borrow_json_string(out, e->name);
    fputs(", ", out);
    json_place(out, e->fn->file, e->fn->line);
    fprintf(out, ", \"stamp\": \"%s\", \"fully_verified\": %s,\n    \"reached\": {",
            iron_borrow_stamp_name(e->fn->stamp), e->fn->fully_verified ? "true" : "false");
    for (int i = 0; i < IRON_BORROW_ORIGIN_COUNT; i++)
        fprintf(out, "%s\"%s\": %d", i ? ", " : "", iron_borrow_origin_name((Iron_BorrowOrigin)i),
                e->reached[i]);
    fputs("},\n    \"assumptions\": [", out);
    for (int i = 0; i < e->assumption_count; i++) {
        fputs(i ? ",\n      " : "\n      ", out);
        json_assumption(out, &e->assumptions[i]);
    }
    fputs("],\n    \"unresolved\": [", out);
    for (int i = 0; i < e->unresolved_count; i++) {
        const Iron_BorrowUnresolved *u = &e->unresolved[i];
        fprintf(out, "%s{\"kind\": \"%s\", \"in\": ", i ? ",\n      " : "\n      ",
                open_name(u->kind));
        if (u->in) iron_borrow_json_string(out, u->in->name);
        else fputs("null", out);
        fputs(", ", out);
        json_place(out, u->at.filename ? u->at.filename : "", u->at.line);
        fprintf(out, ", \"column\": %u, \"candidates\": [", (unsigned)u->at.col);
        for (int k = 0; k < u->candidate_count; k++) {
            if (k) fputs(", ", out);
            iron_borrow_json_string(out, u->candidates[k]);
        }
        fputs("]}", out);
    }
    fputs("]}", out);
}

/* ── Text ────────────────────────────────────────────────────────────────── */

/* One word for a function on a path, or NULL for one the checker passed. */
static const char *step_word(Iron_BorrowStamp stamp, Iron_BorrowOrigin origin) {
    switch (origin) {
        case IRON_BORROW_ORIGIN_INFERRED:   return NULL;
        case IRON_BORROW_ORIGIN_FAILED:     return "unverified";
        case IRON_BORROW_ORIGIN_INCOMPLETE: return "not finished";
        case IRON_BORROW_ORIGIN_CONTRACT:   return "library";
        case IRON_BORROW_ORIGIN_MISSING:    return "assumed";
        case IRON_BORROW_ORIGIN_DECLARED:
            return stamp == IRON_BORROW_STAMP_VOUCHED ? "vouched" : "declared";
        case IRON_BORROW_ORIGIN_COUNT:      break;
    }
    return NULL;
}

/* The standard library's own declarations are one count: they are the same
 * for every program that calls them, and the JSON form names them. */
static bool listed(const Iron_BorrowAssumption *a) {
    return !a->builtin && a->fn->group != IRON_BORROW_GROUP_STDLIB;
}

void iron_borrow_entry_text(FILE *out, const Iron_BorrowResult *result) {
    const Iron_BorrowEntry *e = result ? result->entry : NULL;
    if (!e) return;
    int shown = 0, width = 4, vouched = 0, foreign = 0, other = 0;
    for (int i = 0; i < e->assumption_count; i++) {
        const Iron_BorrowAssumption *a = &e->assumptions[i];
        if (listed(a)) {
            int w = (int)strlen(a->name);
            if (w > width) width = w;
            shown++;
        } else if (a->builtin || a->fn->stamp == IRON_BORROW_STAMP_FOREIGN) {
            foreign++;
        } else if (a->fn->stamp == IRON_BORROW_STAMP_VOUCHED) {
            vouched++;
        } else {
            other++;
        }
    }
    if (width > 48) width = 48;
    fprintf(out, "entry point %s: reaches %d function%s the checker takes on trust or did not "
                 "verify\n", e->name, shown, shown == 1 ? "" : "s");
    for (int i = 0; i < e->assumption_count; i++) {
        const Iron_BorrowAssumption *a = &e->assumptions[i];
        if (!listed(a)) continue;
        fprintf(out, "  %-12s  %-*s  %s:%u\n", step_word(a->fn->stamp, a->origin), width, a->name,
                a->fn->file, (unsigned)a->fn->line);
        fprintf(out, "    %s", a->from_initializer ? "before it: " : "");
        for (int k = 0; k < a->path_count; k++) {
            const Iron_BorrowEntryStep *s = &a->path[k];
            const char *word = step_word(s->stamp, s->origin);
            fprintf(out, "%s%s", k ? " -> " : "", s->name);
            if (word) fprintf(out, " (%s)", word);
            if (k == 0) continue;
            fprintf(out, " at %s:%u", s->call.filename ? s->call.filename : "?",
                    (unsigned)s->call.line);
            if (s->via == IRON_BORROW_VIA_INTERFACE) fputs(" through an interface", out);
            else if (s->via == IRON_BORROW_VIA_VALUE) fputs(" as a function value", out);
            else if (s->via == IRON_BORROW_VIA_INSERTED) fputs(" inserted by the compiler", out);
        }
        fputc('\n', out);
    }
    for (int i = 0; i < e->unresolved_count; i++) {
        const Iron_BorrowUnresolved *u = &e->unresolved[i];
        if (u->in && u->in->group == IRON_BORROW_GROUP_STDLIB) continue;
        if (u->kind == IRON_BORROW_UNRESOLVED_LIBRARY_INIT) {
            fprintf(out, "  unresolved    the initializers of the globals of the library %s: its "
                         "stub does not say what they reach\n", u->at.filename);
            continue;
        }
        fprintf(out, "  unresolved    %s:%u: a call through %s in %s", u->at.filename,
                (unsigned)u->at.line,
                u->kind == IRON_BORROW_UNRESOLVED_VALUE ? "a function value" : "an interface",
                u->in->name);
        for (int k = 0; k < u->candidate_count; k++)
            fprintf(out, "%s%s", k ? ", " : ": may be ", u->candidates[k]);
        if (u->candidate_count == 0) fputs(": nothing in the program says what it calls", out);
        fputc('\n', out);
    }
    if (foreign + vouched + other > 0)
        fprintf(out, "  and in the standard library: %d functions without an Iron body, %d vouched, "
                     "%d not verified (--report-borrow=json names them)\n",
                foreign, vouched, other);
}
