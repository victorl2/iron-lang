/* W0620 for a name that holds a failure nobody looks at (#3274).
 * See unread_result.h.
 *
 * A read is any mention of the binding other than the target of a plain
 * assignment (`r = f()`), wherever it stands: a branch, a closure, a task,
 * a deferred block, a string. Which mentions run is not asked: the warning
 * is for a name that no code reads at all.
 *
 * What is not reported: a parameter (its caller gave the value), the
 * variable of a `for` and a name of a pattern (the list or the subject
 * still holds the value), and a top-level binding. */
#include "analyzer/unread_result.h"
#include "analyzer/generics.h"
#include "analyzer/scope.h"
#include "analyzer/stdlib_reach.h"
#include "analyzer/typecheck.h"
#include "analyzer/types.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    const Iron_Node *decl;
    const char      *name;
    const Iron_Type *type;
    Iron_Span        span;
    bool             answers;    /* a list of them: what the tasks of a TaskGroup answered */
    bool             read;
} Held;

typedef struct {
    Iron_Visitor base;
    Held        *held;       /* stb_ds: of every function so far */
    ptrdiff_t    first;      /* the first of the function being walked */
    bool         broken;     /* the function has a part that did not parse */
} Walk;

static void hold(Walk *w, const Iron_Node *decl, const char *name, const Iron_Type *type,
                 Iron_Span span) {
    /* `_` drops the value on purpose; `__match_N` is not in the source. */
    if (!name || strcmp(name, "_") == 0 || iron_is_match_result_name(name)) return;
    if (!iron_type_carries_result(type)) return;
    Held h = { decl, name, type, span, false, false };
    arrput(w->held, h);
}

/* `val answers = g.race(tasks)` (#3348). */
static void hold_answers(Walk *w, const Iron_Node *decl, const char *name, const Iron_Node *init,
                         Iron_Span span) {
    ptrdiff_t before = arrlen(w->held);
    hold(w, decl, name, iron_task_group_answer(init), span);
    if (arrlen(w->held) > before) w->held[before].answers = true;
}

/* `val name`, without the value. */
static Iron_Span name_span(Iron_Span s, const char *name) {
    if (!name) return s;
    s.end_line = s.line;
    s.end_col = s.col + 3 + (uint32_t)strlen(name);
    return s;
}

static void read_name(Walk *w, const Iron_Ident *id) {
    const Iron_Node *decl = id->resolved_sym ? id->resolved_sym->decl_node : NULL;
    for (ptrdiff_t i = w->first; i < arrlen(w->held); i++) {
        Held *h = &w->held[i];
        if ((!decl || h->decl == decl) && id->name && strcmp(h->name, id->name) == 0)
            h->read = true;
    }
}

static bool visit(Iron_Visitor *v, Iron_Node *n) {
    Walk *w = (Walk *)v;
    switch ((int)n->kind) {
        case IRON_NODE_VAL_DECL: {
            const Iron_ValDecl *vd = (const Iron_ValDecl *)n;
            const Iron_Type *t = vd->declared_type;
            if (vd->binding_count == 0) {
                hold(w, n, vd->name, t, name_span(vd->span, vd->name));
                hold_answers(w, n, vd->name, vd->init, name_span(vd->span, vd->name));
            } else if (t && t->kind == IRON_TYPE_TUPLE) {
                for (int i = 0; i < vd->binding_count && i < t->tuple.elem_count; i++)
                    hold(w, n, vd->binding_names[i], t->tuple.elem_types[i], vd->span);
            }
            return true;
        }
        case IRON_NODE_VAR_DECL: {
            const Iron_VarDecl *vd = (const Iron_VarDecl *)n;
            hold(w, n, vd->name, vd->declared_type, name_span(vd->span, vd->name));
            hold_answers(w, n, vd->name, vd->init, name_span(vd->span, vd->name));
            return true;
        }
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *as = (Iron_AssignStmt *)n;
            if (as->op != (Iron_OpKind)IRON_TOK_ASSIGN || !as->target ||
                as->target->kind != IRON_NODE_IDENT)
                return true;
            /* The old value is replaced unread. */
            iron_ast_walk(as->value, v);
            return false;
        }
        case IRON_NODE_IDENT:
            read_name(w, (const Iron_Ident *)n);
            return false;
        case IRON_NODE_ERROR:
            w->broken = true;
            return false;
        default:
            return true;
    }
}

static void walk_function(Walk *w, Iron_Node *body) {
    if (!body) return;
    w->first = arrlen(w->held);
    w->broken = false;
    iron_ast_walk(body, &w->base);
    /* The part that did not parse may be the one that reads the name (an
     * editor analyzes a function while it is being written). */
    for (ptrdiff_t i = w->first; w->broken && i < arrlen(w->held); i++) w->held[i].read = true;
}

static void report(const Held *h, Iron_Arena *arena, Iron_DiagList *diags) {
    bool task = h->type->kind == IRON_TYPE_OBJECT;
    char msg[512];
    if (task)
        snprintf(msg, sizeof(msg),
                 "the task '%s' is never awaited, so the '%s' it returns is not used",
                 h->name, iron_type_to_string(h->type->object.elem, arena));
    else if (h->answers)
        snprintf(msg, sizeof(msg),
                 "'%s' is never read, so the answers it holds are not used, and each is a '%s'",
                 h->name, iron_type_to_string(h->type, arena));
    else
        snprintf(msg, sizeof(msg), "'%s' is never read, so the '%s' it holds is not used",
                 h->name, iron_type_to_string(h->type, arena));
    const char *text = iron_generics_prettify(msg, arena);
    if (!text) text = msg;
    text = iron_arena_strdup(arena, text, strlen(text));
    iron_diag_emit(diags, arena, IRON_DIAG_WARNING, IRON_WARN_RESULT_DISCARDED, h->span,
                   text ? text : "a Result is not used",
                   task ? IRON_HELP_TASK_RESULT_LOST : IRON_HELP_RESULT_LOST);
}

void iron_unread_result_check(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags,
                              const _Atomic bool *cancel_flag) {
    if (!program) return;
    Walk w;
    memset(&w, 0, sizeof(w));
    w.base.visit_node = visit;
    for (int i = 0; i < program->decl_count; i++) {
        if (cancel_flag && atomic_load_explicit(cancel_flag, memory_order_relaxed)) {
            arrfree(w.held);
            return;
        }
        Iron_Node *d = program->decls[i];
        if (!d || iron_decl_body_elided(d)) continue;
        if (d->kind == IRON_NODE_FUNC_DECL)
            walk_function(&w, ((Iron_FuncDecl *)d)->body);
        else if (d->kind == IRON_NODE_METHOD_DECL)
            walk_function(&w, ((Iron_MethodDecl *)d)->body);
        else if (d->kind == IRON_NODE_VAL_DECL)      /* a lambda in a global */
            walk_function(&w, ((Iron_ValDecl *)d)->init);
        else if (d->kind == IRON_NODE_VAR_DECL)
            walk_function(&w, ((Iron_VarDecl *)d)->init);
    }

    /* The instances of a generic function, and the copies of a default
     * method, share the place in the source. One warning for a place, and
     * none when some instance reads the name: a `comptime match` leaves
     * each instance its own arm. */
    struct { char *key; ptrdiff_t value; } *places = NULL;
    sh_new_arena(places);
    char key[1200];
    for (int pass = 0; pass < 2; pass++) {
        for (ptrdiff_t i = 0; i < arrlen(w.held); i++) {
            Held *h = &w.held[i];
            snprintf(key, sizeof(key), "%u:%u:%s:%s", (unsigned)h->span.line, (unsigned)h->span.col,
                     h->name, h->span.filename ? h->span.filename : "");
            ptrdiff_t at = shgeti(places, key);
            if (pass == 0) {
                if (at < 0) shput(places, key, i);
                else if (h->read) w.held[places[at].value].read = true;
            } else if (at >= 0 && places[at].value == i && !h->read) {
                report(h, arena, diags);
            }
        }
    }
    shfree(places);
    arrfree(w.held);
}
