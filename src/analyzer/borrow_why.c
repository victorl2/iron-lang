/* borrow_why.c — where a function's summary comes from, and the printed
 * forms of borrow_why.h. The live loans at a line are read off the loan
 * rule's own state (iron_borrow_why, borrow_loans.c). */

#include "analyzer/borrow_why.h"
#include "analyzer/diag_json.h"
#include "analyzer/borrow_summary.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>

/* ── The derivation of a summary ─────────────────────────────────────────── */

typedef struct {
    Iron_BorrowSummaries *table;
    Iron_Arena           *arena;
    Iron_WhySummaryItem  *items;   /* stb_ds */
    const Iron_Node     **seen;    /* stb_ds: functions already explained */
} Derive;

static const char *fmt(Iron_Arena *a, const char *f, const char *x, const char *y) {
    char buf[320];
    snprintf(buf, sizeof(buf), f, x ? x : "?", y ? y : "?");
    return iron_arena_strdup(a, buf, strlen(buf));
}

static const char *func_label(Iron_Arena *a, const Iron_Node *d) {
    if (d && d->kind == IRON_NODE_FUNC_DECL) return ((const Iron_FuncDecl *)d)->name;
    if (d && d->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *m = (const Iron_MethodDecl *)d;
        return fmt(a, "%s.%s", m->type_name, m->method_name);
    }
    return "?";
}

/* The call of the body that the statement at `at` makes, the smallest one
 * that starts on its line. */
typedef struct { Iron_Span at; const Iron_Node *best; } CallScan;

static bool call_visit(Iron_Visitor *v, Iron_Node *n) {
    CallScan *cs = (CallScan *)v->ctx;
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL) return true;
    uint32_t el = n->span.end_line ? n->span.end_line : n->span.line;
    if (n->span.line > cs->at.line || el < cs->at.line) return true;
    if (!cs->best || (n->span.line >= cs->best->span.line && n->span.col >= cs->best->span.col))
        cs->best = n;
    return true;
}

static const char *const FACT_NAME[IRON_BORROW_FACT_COUNT] = {
    "result", "param", "escapes", "restructures", "resets", "stale",
};

static bool has_fact(const Iron_BorrowParamSummary *p, int f) {
    switch (f) {
    case IRON_BORROW_FACT_TO_RESULT: return p->to_result;
    case IRON_BORROW_FACT_TO_PARAM: return p->to_param != 0;
    case IRON_BORROW_FACT_ESCAPES: return p->escapes;
    case IRON_BORROW_FACT_RESTRUCTURES: return p->restructures;
    case IRON_BORROW_FACT_RESETS: return p->resets;
    case IRON_BORROW_FACT_STALE: return p->stale;
    default: return false;
    }
}

static const char *fact_text(Iron_Arena *a, const Iron_BorrowSummary *s, int slot, int f) {
    const Iron_BorrowParamSummary *p = &s->params[slot];
    switch (f) {
    case IRON_BORROW_FACT_TO_RESULT: return fmt(a, "%s>result%s", p->name, "");
    case IRON_BORROW_FACT_TO_PARAM:
        for (int j = 0; j < s->param_count && j < 64; j++)
            if ((p->to_param >> j) & 1u) return fmt(a, "%s>%s", p->name, s->params[j].name);
        return fmt(a, "%s>?%s", p->name, "");
    case IRON_BORROW_FACT_ESCAPES: return fmt(a, "escapes(%s)%s", p->name, "");
    case IRON_BORROW_FACT_RESTRUCTURES: return fmt(a, "restructures(%s)%s", p->name, "");
    case IRON_BORROW_FACT_RESETS: return fmt(a, "resets(%s)%s", p->name, "");
    default: return fmt(a, "stale(%s)%s", p->name, "");
    }
}

static void derive(Derive *d, const Iron_Node *decl, int only_fact, int only_slot, int depth);

/* Does `e` name `name`? */
typedef struct { const char *name; bool found; } NameScan;

static bool name_visit(Iron_Visitor *v, Iron_Node *n) {
    NameScan *ns = (NameScan *)v->ctx;
    if (n->kind == IRON_NODE_IDENT && ((Iron_Ident *)n)->name &&
        strcmp(((Iron_Ident *)n)->name, ns->name) == 0)
        ns->found = true;
    return !ns->found;
}

static bool names(Iron_Node *e, const char *name) {
    NameScan ns = { name, false };
    Iron_Visitor v = { &ns, name_visit, NULL };
    if (e && name) iron_ast_walk(e, &v);
    return ns.found;
}

/* The callee's slot the call passes `param` in: the receiver, or the
 * argument that names it; -1 when none does alone. */
static int arg_slot_of(Iron_BorrowSummaries *table, const Iron_Node *call, const Iron_Node *callee,
                       const char *param) {
    const Iron_BorrowSummary *s = iron_borrow_summary_of(table, callee);
    if (!s || !param) return -1;
    Iron_Node **args;
    int argc;
    if (call->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
        if (names(mc->object, param)) return iron_borrow_summary_self_slot(s);
        args = mc->args;
        argc = mc->arg_count;
    } else {
        args = ((const Iron_CallExpr *)call)->args;
        argc = ((const Iron_CallExpr *)call)->arg_count;
    }
    int slot = -1;
    for (int i = 0; i < argc; i++) {
        if (!names(args[i], param)) continue;
        if (slot >= 0) return -1;
        slot = iron_borrow_summary_slot(s, callee, i);
    }
    return slot;
}

static void derive_body(Derive *d, const Iron_Node *decl, int only_fact, int only_slot, int depth);

/* The callers being explained, so that recursion stops. */
static void derive(Derive *d, const Iron_Node *decl, int only_fact, int only_slot, int depth) {
    for (int i = 0; i < (int)arrlen(d->seen); i++)
        if (d->seen[i] == decl) return;
    arrput(d->seen, decl);
    derive_body(d, decl, only_fact, only_slot, depth);
    (void)arrpop(d->seen);
}

static void derive_body(Derive *d, const Iron_Node *decl, int only_fact, int only_slot, int depth) {
    const Iron_BorrowSummary *s = iron_borrow_summary_of(d->table, decl);
    if (!s || depth > 8) return;
    const char *fname = func_label(d->arena, decl);
    for (int slot = 0; slot < s->param_count; slot++) {
        if (only_slot >= 0 && slot != only_slot) continue;
        const Iron_BorrowParamSummary *p = &s->params[slot];
        for (int f = 0; f < IRON_BORROW_FACT_COUNT; f++) {
            if (!has_fact(p, f) || (only_fact >= 0 && f != only_fact)) continue;
            Iron_WhySummaryItem it = { p->name, FACT_NAME[f], fact_text(d->arena, s, slot, f),
                                       fname, p->cause[f], depth };
            arrput(d->items, it);
            /* Added by a call: the callee's summary says the same. */
            if (p->cause[f].line == 0 || s->declared) continue;
            CallScan cs = { p->cause[f], NULL };
            Iron_Visitor v = { &cs, call_visit, NULL };
            iron_ast_walk((Iron_Node *)decl, &v);
            const Iron_Node *callee = cs.best ? iron_borrow_callee_of(d->table, cs.best) : NULL;
            if (callee && callee != decl)
                derive(d, callee, f, arg_slot_of(d->table, cs.best, callee, p->name), depth + 1);
        }
        if (p->task.line && only_fact < 0) {
            Iron_WhySummaryItem it = { p->name, "task", fmt(d->arena, "task(%s)%s", p->name, ""),
                                       fname, p->task, depth };
            arrput(d->items, it);
        }
    }
    if (only_fact >= 0) return;
    for (int i = 0; i < s->read_global_count; i++) {
        const Iron_BorrowGlobal *g = &s->read_globals[i];
        Iron_WhySummaryItem it = { NULL, "reads-global", fmt(d->arena, "globals(r: %s)%s", g->name, ""),
                                   g->in ? g->in : fname, iron_span_make(NULL, 0, 0, 0, 0), depth };
        arrput(d->items, it);
    }
    for (int i = 0; i < s->written_global_count; i++) {
        const Iron_BorrowGlobal *g = &s->written_globals[i];
        Iron_WhySummaryItem it = { NULL, "writes-global", fmt(d->arena, "globals(w: %s)%s", g->name, ""),
                                   g->in ? g->in : fname, iron_span_make(NULL, 0, 0, 0, 0), depth };
        arrput(d->items, it);
    }
    if (s->detaches) {
        Iron_WhySummaryItem it = { NULL, "detaches", "detaches", fname,
                                   iron_span_make(NULL, 0, 0, 0, 0), depth };
        arrput(d->items, it);
    }
    if (s->main_thread) {
        Iron_WhySummaryItem it = { NULL, "main-thread", "main-thread", s->main_thread,
                                   iron_span_make(NULL, 0, 0, 0, 0), depth };
        arrput(d->items, it);
    }
    if (s->unfollowed_call) {
        Iron_WhySummaryItem it = { NULL, "calls-unfollowed", "calls-unfollowed", s->unfollowed_call,
                                   iron_span_make(NULL, 0, 0, 0, 0), depth };
        arrput(d->items, it);
    }
}

bool iron_borrow_why_summary(Iron_Program *program, Iron_BorrowResult *result, const char *name,
                             Iron_Arena *arena, Iron_BorrowWhySummary *out) {
    (void)program;
    memset(out, 0, sizeof(*out));
    if (!result || !name) return false;
    const Iron_BorrowFunc *fn = NULL;
    for (int i = 0; i < result->count && !fn; i++)
        if (result->funcs[i].name && strcmp(result->funcs[i].name, name) == 0) fn = &result->funcs[i];
    if (!fn || !fn->decl) return false;
    const Iron_BorrowSummary *s = iron_borrow_summary_of(result->summaries, fn->decl);
    out->function = fn->name;
    out->summary = s ? iron_borrow_summary_text(s, arena) : "none";
    out->declared = s && s->declared;
    if (s && s->declared) out->hint = s->hint_span;
    Derive d = { result->summaries, arena, NULL, NULL };
    derive(&d, fn->decl, -1, -1, 0);
    int n = (int)arrlen(d.items);
    out->items = (Iron_WhySummaryItem *)iron_arena_alloc(
        arena, sizeof(Iron_WhySummaryItem) * (size_t)(n ? n : 1), _Alignof(Iron_WhySummaryItem));
    if (n) memcpy(out->items, d.items, sizeof(Iron_WhySummaryItem) * (size_t)n);
    out->count = n;
    arrfree(d.items);
    arrfree(d.seen);
    return true;
}

/* ── Printing ────────────────────────────────────────────────────────────── */

static void span_or_null(FILE *out, Iron_Span s) {
    if (s.line == 0) fputs("null", out);
    else iron_json_span(out, s, NULL);
}

static void str_or_null(FILE *out, const char *s) {
    if (s) iron_json_string(out, s);
    else fputs("null", out);
}

static void diags_at(FILE *out, const Iron_BorrowWhy *w, const Iron_DiagList *diags) {
    fputs("\"diagnostics\": [", out);
    int n = 0;
    for (int i = 0; diags && i < diags->count; i++) {
        const Iron_Diagnostic *d = &diags->items[i];
        if (d->span.line != w->at.line) continue;
        fputs(n++ ? ",\n    " : "\n    ", out);
        fputc('{', out);
        iron_diag_json_fields(out, d, NULL);
        fputc('}', out);
    }
    fputs(n ? "\n  ]" : "]", out);
}

void iron_borrow_why_json(FILE *out, const Iron_BorrowWhy *w, const Iron_DiagList *diags) {
    fputs("{\n  \"version\": 1,\n  \"at\": ", out);
    iron_json_span(out, w->at, NULL);
    fputs(",\n  \"function\": ", out);
    str_or_null(out, w->function);
    fprintf(out, ",\n  \"incomplete\": %s,\n  \"loans\": [", w->incomplete ? "true" : "false");
    for (int i = 0; i < w->count; i++) {
        const Iron_WhyLoan *l = &w->loans[i];
        fputs(i ? ",\n    {" : "\n    {", out);
        fputs("\"carrier\": ", out);
        iron_json_string(out, l->carrier);
        fputs(", \"name\": ", out);
        iron_json_string(out, l->name);
        fprintf(out, ", \"whole\": %s", l->whole ? "true" : "false");
        fputs(", \"decl\": ", out);
        span_or_null(out, l->decl);
        fputs(", \"created\": ", out);
        span_or_null(out, l->created);
        fputs(", \"origins\": [", out);
        for (int k = 0; k < l->origin_count; k++) {
            const Iron_WhyOrigin *o = &l->origins[k];
            fputs(k ? ", {\"name\": " : "{\"name\": ", out);
            str_or_null(out, o->name);
            fputs(", \"kind\": ", out);
            iron_json_string(out, o->kind);
            fputs(", \"decl\": ", out);
            span_or_null(out, o->decl);
            fputc('}', out);
        }
        fputs("], \"live\": ", out);
        iron_json_string(out, l->live);
        fputs(", \"live_at\": ", out);
        span_or_null(out, l->live_at);
        fputs(", \"through\": ", out);
        if (l->callee) {
            fputs("{\"callee\": ", out);
            iron_json_string(out, l->callee);
            fputs(", \"says\": ", out);
            str_or_null(out, l->via);
            fputs(", \"cause\": ", out);
            span_or_null(out, l->cause);
            fputc('}', out);
        } else {
            fputs("null", out);
        }
        fputc('}', out);
    }
    fputs(w->count ? "\n  ],\n  " : "],\n  ", out);
    diags_at(out, w, diags);
    fputs("\n}\n", out);
}

static const char *base(const char *f) {
    const char *s = f ? strrchr(f, '/') : NULL;
    return s ? s + 1 : (f ? f : "");
}

static const char *LIVE_TEXT(const char *live) {
    if (strcmp(live, "use") == 0) return "read again at";
    if (strcmp(live, "defer") == 0) return "read by a deferred statement at";
    return "its `drop` block runs at";
}

void iron_borrow_why_text(FILE *out, const Iron_BorrowWhy *w, const Iron_DiagList *diags) {
    if (!w->function) {
        fprintf(out, "%s:%u: not in an analyzed function\n", base(w->at.filename),
                (unsigned)w->at.line);
        return;
    }
    fprintf(out, "%s:%u, in `%s`: %d live loan%s after this line%s\n", base(w->at.filename),
            (unsigned)w->at.line, w->function, w->count, w->count == 1 ? "" : "s",
            w->incomplete ? " (the analysis did not finish: there may be more)" : "");
    for (int i = 0; i < w->count; i++) {
        const Iron_WhyLoan *l = &w->loans[i];
        fprintf(out, "  %s `%s` (line %u%s) borrows from", l->carrier, l->name,
                (unsigned)l->decl.line, l->whole ? ", followed as a whole" : "");
        for (int k = 0; k < l->origin_count; k++)
            fprintf(out, "%s %s `%s`%s", k ? "," : "", l->origins[k].kind,
                    l->origins[k].name ? l->origins[k].name : "?",
                    l->origins[k].decl.line ? "" : "");
        fputc('\n', out);
        fprintf(out, "    since line %u", (unsigned)l->created.line);
        if (l->callee) fprintf(out, ", through `%s`: %s", l->callee, l->via ? l->via : "");
        fputc('\n', out);
        fprintf(out, "    live: %s line %u\n", LIVE_TEXT(l->live), (unsigned)l->live_at.line);
    }
    for (int i = 0; diags && i < diags->count; i++) {
        const Iron_Diagnostic *d = &diags->items[i];
        if (d->span.line != w->at.line || !d->steps) continue;
        fprintf(out, "  %s: %s\n", d->code ? "error" : "note", d->message);
        for (int k = 0; k < d->step_count; k++)
            fprintf(out, "    %-8s line %u%s%s\n", d->steps[k].role, (unsigned)d->steps[k].span.line,
                    d->steps[k].label ? ": " : "", d->steps[k].label ? d->steps[k].label : "");
    }
}

void iron_borrow_why_summary_json(FILE *out, const Iron_BorrowWhySummary *s) {
    fputs("{\n  \"version\": 1,\n  \"function\": ", out);
    iron_json_string(out, s->function);
    fputs(",\n  \"summary\": ", out);
    iron_json_string(out, s->summary);
    fprintf(out, ",\n  \"declared\": %s,\n  \"hint\": ", s->declared ? "true" : "false");
    span_or_null(out, s->hint);
    fputs(",\n  \"items\": [", out);
    for (int i = 0; i < s->count; i++) {
        const Iron_WhySummaryItem *it = &s->items[i];
        fputs(i ? ",\n    {" : "\n    {", out);
        fputs("\"param\": ", out);
        str_or_null(out, it->param);
        fputs(", \"fact\": ", out);
        iron_json_string(out, it->fact);
        fputs(", \"text\": ", out);
        iron_json_string(out, it->text);
        fputs(", \"function\": ", out);
        iron_json_string(out, it->function);
        fputs(", \"at\": ", out);
        span_or_null(out, it->at);
        fprintf(out, ", \"depth\": %d}", it->depth);
    }
    fputs(s->count ? "\n  ]\n}\n" : "]\n}\n", out);
}

void iron_borrow_why_summary_text(FILE *out, const Iron_BorrowWhySummary *s) {
    fprintf(out, "`%s`: %s%s\n", s->function, s->summary,
            s->declared ? " (declared by //iron:summary)" : "");
    for (int i = 0; i < s->count; i++) {
        const Iron_WhySummaryItem *it = &s->items[i];
        fprintf(out, "%*s%s", 2 + 2 * it->depth, "", it->text);
        if (it->depth) fprintf(out, " in `%s`", it->function);
        if (it->at.line) fprintf(out, ": %s:%u", base(it->at.filename), (unsigned)it->at.line);
        else if (strcmp(it->function, s->function) != 0 && !it->depth)
            fprintf(out, ": through `%s`", it->function);
        fputc('\n', out);
    }
}
