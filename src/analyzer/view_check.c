/* view_check.c: the borrow rules of View[T], ViewMut[T] and Bytes (manual
 * 2.15). See view_check.h.
 *
 * E0369, a view escapes:
 *   - a view type inside another type (a field, a global, a list or Map
 *     element, a nullable, a tuple, an rc or pointer target, the payload
 *     of an enum), wherever it is written: declarations, parameters,
 *     results, literals;
 *   - a function returning a view without exactly one view, String or list
 *     parameter, or returning a view not derived from that parameter. A
 *     lambda is a function here (#2640), in a body or in the initializer
 *     of a global.
 *   (Closures and spawns capturing a view are reported by capture.c.)
 *
 * E0370, the source of a live view:
 *   - is not borrowable: a temporary (a call result, a list literal) or a
 *     list or String reached through an rc, heap or pointer handle;
 *   - is resized (push, pop, insert, remove, clear, take, spare), reassigned,
 *     passed to a `var` parameter or changed by a mutating method, while a
 *     view of it is live. A view is live from its creation to its last use
 *     in execution order, including later iterations and deferred uses. */

#include "analyzer/view_check.h"
#include "analyzer/check_reuse.h"
#include "analyzer/borrow_builtins.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/borrow_operands.h"
#include "analyzer/borrow_summary.h"
#include "hir/stdlib_origin.h"
#include "analyzer/intrinsics.h"
#include "analyzer/method_index.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

struct OutPair;

typedef struct {
    Iron_Program  *program;
    Iron_Arena    *arena;
    Iron_DiagList *diags;
    const _Atomic bool *cancel;
    Iron_MethodIndex *methods;   /* built on first use */
    const Iron_ViewLive *live;   /* set: iron_view_live(), nothing is reported */
    /* What a function leaves in its `var` view parameters, read from its
     * body the first time a call asks (callee_outs). While a body is read
     * for this, nothing is reported (quiet). */
    struct { const Iron_Node *key; struct OutPair *value; } *outs;
    void       **memo;           /* set: where `outs` is kept between questions */
    /* The bodies asked for since the first request that is still open,
     * with what the readings so far found for each (a function that calls
     * itself, functions that call each other). `outs_cycle`: one of them
     * was asked for again meanwhile. */
    struct { const Iron_Node *key; struct OutPair *value; } *outs_work;
    int outs_depth;
    bool outs_cycle;
    int quiet;
    /* The `heap` bindings a view was refused of: their `free` is not
     * reported a second time as a change under that view (#3012). */
    struct { const Iron_Node *key; bool value; } *heap_refused;
} ViewCtx;

/* A function may leave in its `var` view parameter `dst` a view of its
 * parameter `src`; `part`: of something stored under it. `src` is `dst`
 * itself: the function may read the view the caller's variable holds, or
 * leave it there (#2823), with `part` also one of something under it (`m =
 * m[0].subs.view_mut()`, #2906). Without that pair the function assigns `dst` on
 * every way to its end before anything reads it, so the call replaces
 * what the variable holds and does not read it. */
#define OUT_SITES_EXACT 32

typedef struct OutPair { const Iron_Node *dst, *src; bool part; } OutPair;
/* The same at a call, in arguments. `take`: `src` is a String or a list
 * reached through a name binding (collect_name_take), and `written` is
 * its place as the code wrote it, rooted at the binding (#2823). */
typedef struct {
    Iron_Node *dst, *src;
    bool part;
    int take;
    const Iron_FlowPlace *written;
} OutArg;

static void report(ViewCtx *ctx, int code, Iron_Span span, const char *msg, const char *help) {
    if (ctx->live || ctx->quiet) return;
    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR, code, span,
                   iron_arena_strdup(ctx->arena, msg, strlen(msg)), help);
}

static Iron_Type *expr_type(Iron_Node *n) {
    if (!n) return NULL;
    switch ((int)n->kind) {
        case IRON_NODE_PARAM: return ((Iron_Param *)n)->resolved_type;
        case IRON_NODE_FIELD: return ((Iron_Field *)n)->resolved_type;
        case IRON_NODE_VAL_DECL: return ((Iron_ValDecl *)n)->declared_type;
        case IRON_NODE_VAR_DECL: return ((Iron_VarDecl *)n)->declared_type;
        case IRON_NODE_INT_LIT: case IRON_NODE_FLOAT_LIT: case IRON_NODE_STRING_LIT:
        case IRON_NODE_INTERP_STRING: case IRON_NODE_BOOL_LIT: case IRON_NODE_NULL_LIT:
        case IRON_NODE_IDENT: case IRON_NODE_BINARY: case IRON_NODE_UNARY:
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_FIELD_ACCESS:
        case IRON_NODE_INDEX: case IRON_NODE_SLICE: case IRON_NODE_LAMBDA:
        case IRON_NODE_HEAP: case IRON_NODE_RC: case IRON_NODE_COMPTIME:
        case IRON_NODE_IS: case IRON_NODE_CONSTRUCT: case IRON_NODE_ARRAY_LIT:
        case IRON_NODE_AWAIT: case IRON_NODE_ENUM_CONSTRUCT:
            return ((Iron_ExprNode *)n)->resolved_type;
        default:
            return NULL;
    }
}

static bool is_view(const Iron_Type *t) { return t && t->kind == IRON_TYPE_VIEW; }

/* A view anywhere inside t, below the top level (t itself may be a view). */
static bool nested_view(const Iron_Type *t, int depth) {
    if (!t || depth > 24) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_VIEW:     return depth > 0 || nested_view(t->view.elem, depth + 1);
        case IRON_TYPE_NULLABLE: return nested_view(t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY:    return nested_view(t->array.elem, depth + 1);
        case IRON_TYPE_RC:       return nested_view(t->rc.inner, depth + 1);
        case IRON_TYPE_WEAK_RC:  return nested_view(t->weak_rc.inner, depth + 1);
        case IRON_TYPE_PTR:      return nested_view(t->ptr.pointee, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (nested_view(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_OBJECT:
            return nested_view(t->object.elem, depth + 1) || nested_view(t->object.elem2, depth + 1);
        case IRON_TYPE_ENUM:
            for (int i = 0; i < t->enu.type_arg_count; i++)
                if (nested_view(t->enu.type_args[i], depth + 1)) return true;
            return false;
        default:
            return false;
    }
}

static void check_type_pos(ViewCtx *ctx, const Iron_Type *t, Iron_Span span, const char *where) {
    if (!nested_view(t, 0)) return;
    char msg[320];
    snprintf(msg, sizeof(msg), "a view cannot be stored in %s ('%s')", where,
             iron_type_to_string(t, ctx->arena));
    report(ctx, IRON_ERR_VIEW_ESCAPE, span, msg,
           "a view only borrows its source for the block it lives in: keep the source "
           "(a list or String) and the start and end positions instead");
}

/* ── Roots ─────────────────────────────────────────────────────────────── */

/* ROOT_HEAP: a binding made with `heap`. Its type is the type of the value,
 * so the binding is known by its initializer (#3012). */
typedef enum { ROOT_NONE, ROOT_SYM, ROOT_STATIC, ROOT_TEMP, ROOT_HANDLE, ROOT_HEAP } RootKind;
static bool is_view_producer(int id) {
    switch (id) {
        case IRON_INTR_STRING_BYTES: case IRON_INTR_LIST_VIEW: case IRON_INTR_LIST_VIEW_MUT:
        case IRON_INTR_LIST_SPARE: case IRON_INTR_VIEW_SLICE: case IRON_INTR_VIEW_AS_READ:
        case IRON_INTR_SB_SPARE: case IRON_INTR_SB_BYTES:
            return true;
        default:
            return false;
    }
}

/* The `heap` expression that made the value `decl` names, or NULL. A `var`
 * that is given another `heap` value later was made with one (`free` and
 * E0212 ask the same). */
static const Iron_HeapExpr *heap_value(const Iron_Node *decl) {
    const Iron_Node *init = NULL;
    if (decl && decl->kind == IRON_NODE_VAL_DECL) {
        if (((const Iron_ValDecl *)decl)->binding_count == 0) init = ((const Iron_ValDecl *)decl)->init;
    } else if (decl && decl->kind == IRON_NODE_VAR_DECL) {
        init = ((const Iron_VarDecl *)decl)->init;
    }
    return init && init->kind == IRON_NODE_HEAP ? (const Iron_HeapExpr *)init : NULL;
}

/* The binding a place (a variable, a field or element path) lives in. */
static RootKind place_root(Iron_Node *e) {
    if (!e) return ROOT_NONE;
    switch ((int)e->kind) {
        case IRON_NODE_IDENT:
            return heap_value(iron_flow_ident_binding(e).decl) ? ROOT_HEAP : ROOT_SYM;
        case IRON_NODE_FIELD_ACCESS: {
            Iron_FieldAccess *fa = (Iron_FieldAccess *)e;
            Iron_Type *ot = expr_type(fa->object);
            if (ot && (ot->kind == IRON_TYPE_RC || ot->kind == IRON_TYPE_PTR ||
                       ot->kind == IRON_TYPE_WEAK_RC)) {
                return ROOT_HANDLE;
            }
            return place_root(fa->object);
        }
        case IRON_NODE_INDEX:
            return place_root(((Iron_IndexExpr *)e)->object);
        case IRON_NODE_STRING_LIT:
            return ROOT_STATIC;
        default:
            return ROOT_TEMP;
    }
}

static Iron_MethodDecl *find_method(ViewCtx *ctx, const char *type_name, const char *name);

/* The declaration a method call runs, as iron_borrow_callee_of() finds it
 * (this check runs before the summaries are made). NULL: not known. */
static const Iron_Node *method_of(ViewCtx *ctx, const Iron_MethodCallExpr *mc) {
    if (!ctx || !ctx->program || !mc->object || !mc->method || mc->intrinsic) return NULL;
    const Iron_Type *t = expr_type(mc->object);
    if (mc->object->kind == IRON_NODE_IDENT) {
        const Iron_Ident *id = (const Iron_Ident *)mc->object;
        if (id->resolved_sym && id->resolved_sym->sym_kind == IRON_SYM_TYPE)
            return (const Iron_Node *)find_method(ctx, id->name, mc->method);
    }
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    if (t && t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t) return NULL;
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name)
        return (const Iron_Node *)find_method(ctx, t->object.decl->name, mc->method);
    if (t->kind == IRON_TYPE_INTERFACE) return iron_borrow_interface_signature(t, mc->method);
    if (iron_type_make_primitive(t->kind))
        return (const Iron_Node *)find_method(ctx, iron_type_to_string(t, NULL), mc->method);
    if (t->kind == IRON_TYPE_ARRAY) return (const Iron_Node *)find_method(ctx, "__Array", mc->method);
    return NULL;
}

/* The source a view-typed expression borrows. */
static Iron_Node *view_source(ViewCtx *ctx, Iron_Node *e) {
    if (!e) return NULL;
    Iron_Node **args;
    const Iron_Node *method = NULL;
    if (e->kind == IRON_NODE_METHOD_CALL) {
        Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)e;
        if (is_view_producer(mc->intrinsic) || mc->intrinsic == IRON_INTR_VIEW_BLOCKS)
            return mc->object;
        args = mc->args;
        method = method_of(ctx, mc);
        if (iron_method_lends_receiver(method)) return mc->object;
    } else if (e->kind == IRON_NODE_CALL) {
        args = ((Iron_CallExpr *)e)->args;
    } else {
        return NULL;
    }
    /* A view result borrows the one view, list or String argument, counted
     * as the declaration of the callee was (#2681). */
    int at;
    return iron_borrow_view_result_sources(e, method, &at, 1) == 1 ? args[at] : NULL;
}

/* For escape and borrowability checks on the declared source. Reassignments
 * and aliases of a live view are tracked separately by the flow below. */
static RootKind root_of_view(ViewCtx *ctx, Iron_Node *e) {
    if (e && e->kind == IRON_NODE_IDENT) return place_root(e);
    Iron_Node *src = view_source(ctx, e);
    return is_view(expr_type(src)) ? root_of_view(ctx, src) : place_root(src);
}

/* Is the root of a source not borrowable for a view that outlives the
 * expression? Reports E0370 when so. */
static bool user_call(const Iron_Node *n);

/* A call that returns a view of a list or a String it was given as a
 * temporary (`f(make_list())`, `f(xs.copy())`, `f(a + b)`): the temporary
 * is given back when the call returns, before the view can be read, so
 * the call is the error wherever it is written, also where its result is
 * indexed or handed on in the same expression (#2695). A view of a
 * temporary given as the argument (`f(make_list().view())`) lives to the
 * end of the statement, as when it is read directly. */
static bool call_of_temporary(ViewCtx *ctx, Iron_Node *call) {
    if (!call || !user_call(call) || !is_view(expr_type(call))) return false;
    Iron_Node *src = view_source(ctx, call);
    return src && !is_view(expr_type(src)) && place_root(src) == ROOT_TEMP;
}

static void check_call_source(ViewCtx *ctx, Iron_Node *call) {
    if (!call_of_temporary(ctx, call)) return;
    report(ctx, IRON_ERR_VIEW_SOURCE, call->span,
           "a view cannot borrow a temporary value: it is freed at the end of the statement",
           "bind the value to a variable first (`val s = make()`, then `s.bytes()`)");
}

static void refuse_heap(ViewCtx *ctx, Iron_Node *src) {
    Iron_FlowPlace place;
    if (ctx->live || ctx->quiet || !iron_flow_place_of(src, &place)) return;
    hmput(ctx->heap_refused, place.root.decl, true);
}

static void check_borrowable(ViewCtx *ctx, Iron_Node *producer) {
    RootKind r = root_of_view(ctx, producer);
    /* (Reported at the call itself.) */
    if (call_of_temporary(ctx, producer)) return;
    if (r == ROOT_TEMP) {
        report(ctx, IRON_ERR_VIEW_SOURCE, producer->span,
               "a view cannot borrow a temporary value: it is freed at the end of the statement",
               "bind the value to a variable first (`val s = make()`, then `s.bytes()`)");
    }
    if (r == ROOT_HEAP) {
        Iron_Node *src = producer;
        while (src && is_view(expr_type(src))) src = view_source(ctx, src);
        refuse_heap(ctx, src);
    }
    if (r == ROOT_HANDLE || r == ROOT_HEAP) {
        report(ctx, IRON_ERR_VIEW_SOURCE, producer->span,
               "a view cannot borrow a list or String reached through a shared, heap or pointer "
               "handle: another owner could change or free it",
               "copy it into a local first (`val s = p.name`, or `p.items.copy()`)");
    }
}

static Iron_MethodDecl *find_method(ViewCtx *ctx, const char *type_name, const char *name) {
    if (!type_name || !name) return NULL;
    if (!ctx->methods)
        ctx->methods = iron_method_index_new(ctx->program->decls, ctx->program->decl_count);
    return iron_method_index_find(ctx->methods, type_name, name, NULL);
}

/* Each flow slot holds the possible values of a view binding or expression.
 * A fact pairs the place borrowed at a producer with a change that reached
 * this value (NULL for the original value). Keeping the pair together at
 * joins avoids attributing one branch's change to another branch's borrow.
 * A change only becomes an error if one of its values is subsequently read. */
typedef struct {
    Iron_Node *site;
    Iron_FlowPlace place;
    const char *what;
    bool reported;
    /* The change is made through a view (`m[i].f = v`, `m.slice(a, b)[i]
     * = v`): `through` is the view expression that is indexed, and
     * `under[0..under_depth)` the steps from what it is a view of to the
     * place changed, the element first. What the view is a view of is
     * known where the change happens (#2403). */
    Iron_Node *through;
    const char *under[IRON_FLOW_PLACE_MAX];
    int under_depth;
    bool under_truncated;
    /* Not a change of the source: the block the source is declared in was
     * left, so the source was given back (#2710). `site` is where the
     * view was taken, and the error is written there. */
    bool ended;
    /* `return x`: only a view that can be written through is held to it */
    bool writable_only;
    /* The view `through` is given to a function that may write through
     * it: any element may be replaced (#2436). `call` is the call. */
    bool given;
    const Iron_Node *call;
    /* For the other reader: no expression but an end (#3130). */
    const Iron_ViewEnd *end;
} Change;

/* The end of something that runs a `drop` block, for the other reader
 * (Iron_ViewLive.may_end). */
typedef struct {
    Change change;       /* stands for the end; `change.end` is `end` */
    Iron_ViewEnd end;
} End;

/* A binding of the function with such an end. The state of the flow has two
 * bits for each: the binding may hold a value (`bit`), and another holder
 * of what it refers to may have ended since it was made (`bit` + 1), so
 * that it may hold the last reference. */
typedef struct {
    const Iron_Node *decl;
    const char *name;    /* NULL: the parts of a tuple that have no name */
    Iron_ViewEndKind kind;
    End *owned;          /* what ends with it for certain; NULL: runs nothing */
    End *late;           /* the same and what others hold too; NULL: nothing more */
    int bit;
    /* A lambda or a task names it: what they do to it has no event here. */
    bool shared;
} Owner;

typedef struct Fact {
    Iron_Node *origin;
    Iron_FlowPlace source;
    Change *change;
    /* The value came out of a call that was given this one: a view of the
     * source or of something stored under it (Iron_ViewLive). */
    bool part;
    /* Set, with `part`, when the value was taken through such a view
     * (`m[0].kids.view_mut()` with `m = rows_mut(l)`): source.path[0..gap - 1)
     * is what the call was given, steps nobody here knows follow, and then
     * the rest of the path, from the element of that view on, whose type is
     * `gap_elem` (#2906). */
    int gap;
    const Iron_Type *gap_elem;
    struct Fact *next;
    /* A view taken through a name binding (collect_name_take): the place
     * as the code wrote it, rooted at the binding. A change that names
     * the list through the binding is a change of the source too. One
     * for each origin. */
    const Iron_FlowPlace *written;
    /* iron_flow_arena_depth() of the arena it is in (fact_new); 0 too for
     * one that is in no arena of the flow. See view_rehome(). */
    int home;
    /* For the other reader: the call that has taken the address of an
     * element reached through this value, or been lent one, and has not
     * returned (lend_view, #2821). An event that reaches the value now
     * runs under a pointer into what the view reads, which nothing pins. */
    const Iron_Node *lent_to;
    /* For the other reader: the value was taken through the binding of an
     * arm of the `match` on `arm` (its subject; of the outermost one, when
     * what is matched is itself such a binding), and `past`: that arm has
     * ended since (#3089). */
    const Iron_Node *arm;
    bool past;
} Fact;

typedef struct { const Iron_Node *origin, *call; Iron_Span at; } ThroughTold;
typedef struct { const Iron_Node *arm; bool past; } ArmOf;

typedef struct { const Iron_Node *view, *place; } InElement;

typedef struct {
    Iron_Node *key;
    void *state;
    size_t epoch;
    bool final;
} Settled;

typedef struct {
    ViewCtx *ctx;
    struct { const Iron_Node *key; Fact value; } *slots;
    struct { Iron_Node *key; Change *value; } *changes;
    Iron_Node **closures;
    Iron_Node **arena_blocks;   /* the `in a { }` blocks met so far (heap_loop) */
    /* The parameter a lambda's returned view must come from, for each
     * lambda that returns a view and has exactly one source (#2640). */
    struct { Iron_Node *key; Iron_Param *value; } *lambda_sources;
    struct { Iron_Node *key; Iron_Node **value; } *invocations;
    /* For a call: the view variables it is given for a `var` parameter,
     * each with an argument the callee may leave a view of in it (#2690). */
    struct { Iron_Node *key; OutArg *value; } *view_outs;
    /* A view variable written as the argument of a `var` parameter: 1
     * when the one function the call runs always assigns the parameter
     * before it reads it (the argument is not read and the variable holds
     * only what the call leaves, #2823), 2 otherwise. */
    struct { const Iron_Node *key; int value; } *out_assigned;
    /* The number of such pairs in the body, and for each list or String
     * variable given in one the first argument that names it. A value is
     * known by the argument it is a view of, so a body with many calls
     * that are each given several views beside several lists holds a
     * value per call and argument in every variable, and each call copies
     * them all from one variable to the next (#2696: 12 GB for a ring of
     * 12 functions with 8 views and 12 lists). Past OUT_SITES_EXACT pairs
     * the first argument that names a variable stands for the others. */
    int out_sites;
    const Fact **batch;   /* scratch of insert_facts() callers */
    struct { const Iron_Node *key; Iron_Node *value; } *out_first;
    /* Set while the body is read for callee_outs(): what it finds. */
    OutPair **collect;
    Iron_Param *result_source;
    /* In the run of a lambda that returns a view: for each view binding
     * declared outside the lambda (one it borrows from the function
     * around it), the value that stands for it, by slot; NULL elsewhere
     * and in every other run. */
    Fact **outside;
    bool var_view_params;   /* some function or lambda here has a `var` view parameter */
    bool in_callback;
    /* The lambdas being read where they are called, outermost first: a
     * global bound to a lambda that calls itself (a program that is E0345)
     * is not read again inside its own body (#2639). */
    Iron_Node **invoking;
    /* Fixed points of callees of this invocation, in its own arena. */
    Settled *settled;
    struct { Iron_Node *key; bool value; } *empty_calls;
    size_t epoch;
    const char *fname;
    struct { Iron_Node *key; bool value; } *bad_returns;
    /* The bindings a view value of this function may be a view of, and
     * for each place a view is taken the Change that stands for the end
     * of its source's block (#2710). */
    struct { const Iron_Node *key; bool value; } *source_roots;
    struct { Iron_Node *key; Change *value; } *ends;
    /* The subject of the `match` each pattern is an arm of. */
    struct { const Iron_Node *key; Iron_Node *value; } *pattern_subjects;
    /* For the other reader: what the view a `for` loop is over may be a
     * view of, by the arms it was taken in (Fact.arm): the loop variable is
     * an element of it. (stb_ds arrays) */
    struct { const Iron_Node *key; ArmOf *value; } *loop_arms;
    /* The patterns that are inside another pattern. */
    struct { const Iron_Node *key; bool value; } *nested_patterns;
    /* A view taken of a name binding or of a part of one
     * (collect_name_take): 1 of a list read where it is, 2 of a value of
     * the round or the arm. */
    struct { Iron_Node *key; int value; } *name_takes;
    /* The slots that hold the places of a name binding and not a view: the
     * binding, its uses and the steps from it. Reading one is no read of
     * a view (what a change of the list does to the loop variable is not
     * a rule of this file). */
    struct { const Iron_Node *key; bool value; } *name_nodes;
    /* A view is assigned to a variable, here or by a call that is given
     * the variable for a `var` parameter (view_outs, #2823): the two ways
     * a view value is still held after the block of its source was left. */
    bool assigns_view;
    /* For the other reader: the view expressions that are no name and
     * that a call borrows an element through (`use(xs.view()[0])`). Their
     * value stays until that call has run (held_view). */
    struct { const Iron_Node *key; bool value; } *kept;
    /* The call whose borrowed element is being read (view_expr). */
    const Iron_Node *holder;
    /* For the other reader: a place reached through a view that a call
     * borrows until it returns (held_views) -> the outermost such call.
     * `marking` is that call while the places are collected. */
    struct { const Iron_Node *key; const Iron_Node *value; } *lent_places;
    const Iron_Node *marking;
    /* For the other reader: the arguments lent for a view their call hands
     * out (Iron_ViewLive.lends): 1 for a place of its own, 2 for one that is
     * reached through a view. */
    struct { const Iron_Node *key; int value; } *lent_args;
    /* The views a change through a view was reported for, with the line
     * of the change (read_view). */
    ThroughTold *through_told;
    /* The tasks whose block was read at an `await` inside a body that is
     * being read where it runs, since the outermost such body was entered
     * (await_runs). */
    const Iron_Node **await_read;
    /* For the other reader. While the operands of a call are looked at, the
     * ones that lie in the bytes of an element of a view, each with that
     * view (held_views_of; NULL: not asked for). While `holder` is set, the
     * first of them that is reached through the view being read. */
    InElement **in_elements;
    const Iron_Node *in_element;
    /* The bindings whose end runs a block, and for each full expression
     * that was met the end of its temporaries (NULL: none runs a block). */
    struct { const Iron_Node *key; Owner **value; } *owners;   /* by declaration */
    int owner_count;
    struct { const Iron_Node *key; bool value; } *in_closures;
    /* The patterns and the loops that copy out a value with a `copy` block. */
    struct { const Iron_Node *key; bool value; } *copied_out;
    /* By expression: what ends with it, with the call it is, and with the
     * `for` or the `match` entered with it. */
    struct { const Iron_Node *key; End *value; } *temporaries, *given_ends, *entered_ends;
    bool tasks;   /* a task of the function may end what a binding refers to at any time */
} FnCtx;

/* The view a place is reached through: the object of the index step
 * nearest the root whose object is a view (`m` in `m[i].f.g`, the call in
 * `m.slice(a, b)[i]`). A view is stored in nothing, so there is at most
 * one. Fills the steps from the view's source to the place. */
static Iron_Node *place_through_view(Iron_Node *place, Change *c) {
    const char *steps[64];
    int n = 0;
    for (Iron_Node *e = place; e && (e->kind == IRON_NODE_FIELD_ACCESS ||
                                     e->kind == IRON_NODE_INDEX); ) {
        if (n == 64) return NULL;
        if (e->kind == IRON_NODE_FIELD_ACCESS) {
            steps[n++] = ((Iron_FieldAccess *)e)->field;
            e = ((Iron_FieldAccess *)e)->object;
            continue;
        }
        steps[n++] = IRON_FLOW_ELEMENTS;
        e = ((Iron_IndexExpr *)e)->object;
        if (is_view(expr_type(e))) {
            c->under_truncated = n > IRON_FLOW_PLACE_MAX;
            c->under_depth = c->under_truncated ? IRON_FLOW_PLACE_MAX : n;
            for (int i = 0; i < c->under_depth; i++) c->under[i] = steps[n - 1 - i];
            return e;
        }
    }
    return NULL;
}

static void add_change_kind(FnCtx *f, Iron_Node *event, Iron_Node *at, Iron_Node *place,
                            const char *what, bool writable_only) {
    Change change = { .site = at, .writable_only = writable_only };
    /* The other reader asks about each event itself. */
    if (f->ctx->live) return;
    change.through = place_through_view(place, &change);
    if (!iron_flow_place_of(place, &change.place)) {
        /* (`xs.view_mut()[0].f = v`: the message names the place by its
         * source when it has no binding at its root.) */
        if (!change.through) return;
        Iron_Node *src = change.through;
        while (src && !iron_flow_place_of(src, &change.place)) src = view_source(f->ctx, src);
        if (!src) return;
    }
    change.what = iron_arena_strdup(f->ctx->arena, what, strlen(what));
    Change *changes = hmget(f->changes, event);
    arrput(changes, change);
    hmput(f->changes, event, changes);
}

static void add_change(FnCtx *f, Iron_Node *event, Iron_Node *at, Iron_Node *place,
                       const char *what) {
    add_change_kind(f, event, at, place, what, false);
}

/* A view cannot be captured, but a called closure can change the source of
 * an outer view. Its effects belong at the call, after argument evaluation. */
static Iron_Node *known_lambda(Iron_Node *expr) {
    /* (Also by a second name: `val r = l`, `r(v, q)`, #2677.) */
    for (int step = 0; step < 16 && expr && expr->kind == IRON_NODE_IDENT; step++) {
        const Iron_Node *decl = iron_flow_ident_binding(expr).decl;
        if (!decl || decl->kind != IRON_NODE_VAL_DECL) break;
        expr = ((Iron_ValDecl *)decl)->init;
    }
    return expr && expr->kind == IRON_NODE_LAMBDA ? expr : NULL;
}

static void collect_invocations(FnCtx *f, Iron_Node *call, Iron_Node *callee,
                                Iron_Node *decl, Iron_Node **args, int count, int first) {
    Iron_Node **bodies = NULL;
    Iron_Node *lambda = known_lambda(callee);
    if (lambda) arrput(bodies, lambda);
    Iron_BorrowSummary *summary = NULL;
    for (int i = 0; decl && i < count; i++) {
        lambda = known_lambda(args[i]);
        if (!lambda) continue;
        if (!summary) {
            summary = iron_borrow_summary_default(decl, f->ctx->arena);
            iron_borrow_call_order_infer(decl, summary, NULL);
        }
        int slot = iron_borrow_summary_slot(summary, decl, first + i);
        if (iron_borrow_summary_param(summary, slot)->calls) arrput(bodies, lambda);
    }
    if (bodies) hmput(f->invocations, call, bodies);
}

static bool view_source_type(const Iron_Type *t) {
    return t && (t->kind == IRON_TYPE_VIEW || t->kind == IRON_TYPE_STRING ||
                 t->kind == IRON_TYPE_ARRAY);
}

static OutPair *callee_outs(ViewCtx *ctx, const Iron_Node *decl, bool *known);
static bool collect_projection(FnCtx *f, Iron_Node *n);
static int collect_name_take(FnCtx *f, Iron_Node *source);

/* The arguments of `call` that `decl` takes as `var` parameters: each is
 * changed by the call. A view variable among them may hold, after the
 * call, a view of another argument: of those the body of the callee
 * assigns it from when the body can be read (callee_outs), else of every
 * view, String or list argument whose type can hold what such a view is
 * a view of (a method called through an interface, whose implementors are
 * not read; a generic function). */
static void var_arguments(FnCtx *f, Iron_Node *call, const Iron_Node *decl, Iron_Node **params,
                          int param_count, int first, Iron_Node **args, int count, bool sole) {
    for (int i = 0; i < count && first + i < param_count; i++) {
        Iron_Param *p = (Iron_Param *)params[first + i];
        if (!p || p->kind != IRON_NODE_PARAM || !p->is_var) continue;
        /* `place.take()` on an optional place is such a call (#1473). */
        bool take = call->kind == IRON_NODE_CALL && ((Iron_CallExpr *)call)->callee &&
                    ((Iron_CallExpr *)call)->callee->kind == IRON_NODE_IDENT &&
                    ((Iron_Ident *)((Iron_CallExpr *)call)->callee)->result_method &&
                    strcmp(((Iron_Ident *)((Iron_CallExpr *)call)->callee)->result_method,
                           "take") == 0;
        Iron_Type *dt = expr_type(args[i]);
        /* A view variable is given another view by the callee, as by an
         * assignment: no source changes, and a view of what the variable
         * was a view of stays good. */
        if (!is_view(dt))
            add_change(f, call, args[i], args[i], take ? "take() from" : "pass to a var parameter");
        if (!is_view(dt) || args[i]->kind != IRON_NODE_IDENT) continue;
        bool known = false;
        OutPair *pairs = callee_outs(f->ctx, decl, &known);
        /* Does this function, the only one the call may run, assign the
         * parameter before it reads it, whichever way it goes? */
        bool keeps = !known || !sole;
        for (ptrdiff_t k = 0; !keeps && k < arrlen(pairs); k++)
            keeps = pairs[k].dst == (const Iron_Node *)p && pairs[k].src == (const Iron_Node *)p;
        if (keeps || hmgeti(f->out_assigned, (const Iron_Node *)args[i]) < 0)
            hmput(f->out_assigned, (const Iron_Node *)args[i], keeps ? 2 : 1);
        for (int j = 0; j < count && first + j < param_count; j++) {
            Iron_Param *q = (Iron_Param *)params[first + j];
            Iron_Type *at = expr_type(args[j]);
            if (!q || q->kind != IRON_NODE_PARAM || !view_source_type(at)) continue;
            OutArg out = { .dst = args[i], .src = args[j] };
            if (known) {
                bool found = false;
                for (ptrdiff_t k = 0; k < arrlen(pairs); k++) {
                    if (pairs[k].dst != (const Iron_Node *)p || pairs[k].src != (const Iron_Node *)q)
                        continue;
                    /* (What the variable held it may hold anyway.) */
                    if (j == i && !pairs[k].part) continue;
                    found = true;
                    out.part = out.part || pairs[k].part;
                }
                if (!found) continue;
            } else {
                Iron_Type *qt = q->resolved_type;
                if (qt && qt->kind != IRON_TYPE_GENERIC_PARAM && !view_source_type(qt)) continue;
                if (!iron_borrow_view_source_in(at, dt)) continue;
                out.part = iron_borrow_part_yields(at, dt);
                if (j == i && !out.part) continue;
            }
            OutArg *outs = hmget(f->view_outs, call);
            bool have = false;
            for (ptrdiff_t k = 0; k < arrlen(outs); k++) {
                if (outs[k].dst != out.dst || outs[k].src != out.src) continue;
                outs[k].part = outs[k].part || out.part;
                have = true;
            }
            if (!have) {
                arrput(outs, out);
                hmput(f->view_outs, call, outs);
                f->out_sites++;
                if (is_view(at)) continue;
                /* The variable may hold a view of this argument when the
                 * block of the argument is left (view_scope_exit, #2823).
                 * An argument reached through the variable of a loop or
                 * the binding of a match arm is what a view taken of it
                 * there is a view of: a list read where it is, or a value
                 * of the round or the arm (collect_name_take). */
                Iron_FlowPlace given;
                if (iron_flow_place_of(args[j], &given) && given.root.decl) {
                    hmput(f->source_roots, given.root.decl, true);
                    int take = f->ctx->live ? 0 : collect_name_take(f, args[j]);
                    if (take) {
                        Iron_FlowPlace *written = ARENA_ALLOC(f->ctx->arena, Iron_FlowPlace);
                        if (!written) iron_oom_abort("view flow");
                        *written = given;
                        outs = hmget(f->view_outs, call);
                        outs[arrlen(outs) - 1].take = take;
                        outs[arrlen(outs) - 1].written = written;
                        continue;
                    }
                }
                /* `r[0]`, `r[1].tags` with `r` a view: a place under what
                 * `r` is a view of, as the flow knows it at the call. */
                collect_projection(f, args[j]);
                const Iron_Node *named = args[j]->kind == IRON_NODE_IDENT
                    ? iron_flow_ident_binding(args[j]).decl : NULL;
                if (named && hmgeti(f->out_first, named) < 0) hmput(f->out_first, named, args[j]);
            }
        }
    }
}

/* A call that may leave in a view variable a view of one of its arguments
 * (view_outs): that argument must be something a view that outlives the
 * statement can borrow, as the value of `r = <view>` must (#2690). */
static void check_out_sources(FnCtx *f, Iron_Node *call) {
    OutArg *outs = hmlen(f->view_outs) ? hmget(f->view_outs, call) : NULL;
    for (ptrdiff_t k = 0; k < arrlen(outs); k++) {
        bool seen = false;
        for (ptrdiff_t e = 0; e < k; e++) seen = seen || outs[e].src == outs[k].src;
        if (seen) continue;
        Iron_Node *src = outs[k].src;
        if (is_view(expr_type(src))) {
            check_borrowable(f->ctx, src);
        } else if (place_root(src) == ROOT_TEMP) {
            report(f->ctx, IRON_ERR_VIEW_SOURCE, src->span,
                   "a view cannot borrow a temporary value: it is freed at the end of the statement",
                   "bind the value to a variable first (`val s = make()`, then `s.bytes()`)");
        } else if (place_root(src) == ROOT_HANDLE || place_root(src) == ROOT_HEAP) {
            /* (As check_borrowable() for the view taken where the call is
             * written, #2823.) */
            if (place_root(src) == ROOT_HEAP) refuse_heap(f->ctx, src);
            report(f->ctx, IRON_ERR_VIEW_SOURCE, src->span,
                   "a view cannot borrow a list or String reached through a shared, heap or pointer "
                   "handle: another owner could change or free it",
                   "copy it into a local first (`val s = p.name`, or `p.items.copy()`)");
        }
    }
}

/* The declarations a call, a method call or an `init` may run whose
 * parameters this check can read: a named function, a method (also
 * through a `shared` handle), the signature of an interface method, the
 * inits of a type that take as many arguments. */
typedef struct { const Iron_Node *decl; Iron_Node **params; int count, first; } Callee;

static int add_inits(ViewCtx *ctx, const char *type_name, int argc, Callee *out, int max) {
    if (!type_name || !ctx->program) return 0;
    if (!ctx->methods)
        ctx->methods = iron_method_index_new(ctx->program->decls, ctx->program->decl_count);
    int count = 0, n = 0;
    Iron_MethodDecl **inits = iron_method_index_inits(ctx->methods, type_name, &count);
    for (int i = 0; i < count && n < max; i++) {
        Iron_MethodDecl *md = inits[i];
        int first = md ? iron_method_recv_count(md) : 0;
        if (!md || md->param_count - first != argc) continue;
        out[n++] = (Callee){ (const Iron_Node *)md, md->params, md->param_count, first };
    }
    return n;
}

static int callees_of(ViewCtx *ctx, Iron_Node *n, Callee *out, int max, Iron_Node ***args,
                      int *argc) {
    *args = NULL;
    *argc = 0;
    if (n->kind == IRON_NODE_CALL) {
        Iron_CallExpr *ce = (Iron_CallExpr *)n;
        *args = ce->args;
        *argc = ce->arg_count;
        if (ce->desugared || ce->is_primitive_cast) return 0;
        Iron_Node *target = ce->callee;
        if (target && target->kind == IRON_NODE_INDEX) target = ((Iron_IndexExpr *)target)->object;
        if (!target || target->kind != IRON_NODE_IDENT) return 0;
        Iron_Symbol *sym = ((Iron_Ident *)target)->resolved_sym;
        if (sym && sym->decl_node && sym->decl_node->kind == IRON_NODE_FUNC_DECL) {
            Iron_FuncDecl *fd = (Iron_FuncDecl *)sym->decl_node;
            out[0] = (Callee){ sym->decl_node, fd->params, fd->param_count, 0 };
            return 1;
        }
        if (sym && sym->sym_kind == IRON_SYM_TYPE) return add_inits(ctx, sym->name, *argc, out, max);
        return 0;
    }
    if (n->kind == IRON_NODE_CONSTRUCT) {
        Iron_ConstructExpr *ce = (Iron_ConstructExpr *)n;
        *args = ce->args;
        *argc = ce->arg_count;
        return ce->desugared ? 0 : add_inits(ctx, ce->type_name, *argc, out, max);
    }
    if (n->kind != IRON_NODE_METHOD_CALL) return 0;
    Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
    *args = mc->args;
    *argc = mc->arg_count;
    const Iron_Node *m = method_of(ctx, mc);
    if (m && m->kind == IRON_NODE_METHOD_DECL) {
        Iron_MethodDecl *md = (Iron_MethodDecl *)m;
        out[0] = (Callee){ m, md->params, md->param_count, iron_method_recv_count(md) };
        return 1;
    }
    if (m && m->kind == IRON_NODE_FUNC_DECL) {
        /* The signature of an interface method. No body is named: the
         * one the signature may carry is the default, and an implementor
         * has its own. */
        Iron_FuncDecl *fd = (Iron_FuncDecl *)m;
        if (fd->param_count < *argc) return 0;
        out[0] = (Callee){ NULL, fd->params, fd->param_count, fd->param_count - *argc };
        return 1;
    }
    return 0;
}

/* A writable view given to a function, which may assign an element or a
 * part of one through it, as a list given to a `var` parameter may be
 * changed: the views of an element or of a part of one end at the call
 * (#2436). What the function does is not looked at, as for a `var`
 * parameter; a view of the list itself (the view given, a slice of it)
 * stays good, as it does under a write that is a statement. */
static void add_view_given(FnCtx *f, Iron_Node *call, Iron_Node *view) {
    if (f->ctx->live) return;
    Change change = { .site = view, .through = view, .given = true, .call = call };
    change.under[0] = IRON_FLOW_ELEMENTS;
    change.under_depth = 1;
    Iron_Node *src = view;
    while (src && !iron_flow_place_of(src, &change.place)) src = view_source(f->ctx, src);
    change.what = "give";
    Change *changes = hmget(f->changes, call);
    arrput(changes, change);
    hmput(f->changes, call, changes);
}

/* The type of the field of function type that `o.f(...)` calls, when the
 * object is reached as a method's receiver is (method_of). */
static const Iron_Type *field_function(const Iron_MethodCallExpr *mc) {
    const Iron_Type *t = mc->object ? expr_type(mc->object) : NULL;
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    if (t && t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    for (int i = 0; od && i < od->field_count; i++) {
        const Iron_Field *fd = (const Iron_Field *)od->fields[i];
        if (fd && fd->kind == IRON_NODE_FIELD && fd->name && fd->resolved_type &&
            fd->resolved_type->kind == IRON_TYPE_FUNC && strcmp(fd->name, mc->method) == 0)
            return fd->resolved_type;
    }
    return NULL;
}

/* The arguments of a call that are writable views given as such. A `View`
 * parameter is lent the read-only form, which nothing is written through;
 * the parameter is read from the declarations the call may run, or from
 * the type of the function value called. When neither is known (a
 * function kept in a field and called as a method) the view is given. */
static void view_mut_arguments(FnCtx *f, Iron_Node *n, const Callee *cs, int k, Iron_Node **args,
                               int argc) {
    const Iron_Type *ft = NULL;
    if (n->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
        if (ce->is_primitive_cast) return;
        ft = ce->callee ? expr_type(ce->callee) : NULL;
        if (ft && ft->kind != IRON_TYPE_FUNC) ft = NULL;
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        /* The methods of the language that take a view read it. */
        if (mc->intrinsic) return;
        /* `o.f(m)` with `f` a field of function type: the field is called. */
        if (k == 0 && mc->method && !method_of(f->ctx, mc)) ft = field_function(mc);
    }
    for (int i = 0; i < argc; i++) {
        const Iron_Type *at = args[i] ? expr_type(args[i]) : NULL;
        if (!is_view(at) || !at->view.is_mut) continue;
        bool read_only = k > 0 || ft;
        for (int c = 0; c < k && read_only; c++) {
            const Iron_Param *p = cs[c].first + i < cs[c].count
                ? (const Iron_Param *)cs[c].params[cs[c].first + i] : NULL;
            const Iron_Type *pt = p && p->kind == IRON_NODE_PARAM ? p->resolved_type : NULL;
            read_only = is_view(pt) && !pt->view.is_mut;
        }
        if (k == 0 && ft) {
            const Iron_Type *pt = i < ft->func.param_count ? ft->func.param_types[i] : NULL;
            read_only = is_view(pt) && !pt->view.is_mut;
        }
        if (!read_only) add_view_given(f, n, args[i]);
    }
}

static void call_var_arguments(FnCtx *f, Iron_Node *n) {
    Callee cs[8];
    Iron_Node **args;
    int argc, k = callees_of(f->ctx, n, cs, 8, &args, &argc);
    view_mut_arguments(f, n, cs, k, args, argc);
    for (int i = 0; i < k; i++)
        var_arguments(f, n, cs[i].decl, cs[i].params, cs[i].count, cs[i].first, args, argc,
                      k == 1);
    if (k) check_out_sources(f, n);
}

static void collect_changes(FnCtx *f, Iron_Node *n) {
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ||
        n->kind == IRON_NODE_CONSTRUCT)
        call_var_arguments(f, n);
    switch ((int)n->kind) {
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *as = (Iron_AssignStmt *)n;
            Iron_Type *tt = expr_type(as->target);
            bool scalar = tt && (iron_type_is_numeric(tt) || tt->kind == IRON_TYPE_BOOL);
            /* An element of a view of numbers is no view's source. */
            bool view_scalar = false;
            if (scalar && as->target && as->target->kind == IRON_NODE_INDEX)
                view_scalar = is_view(expr_type(((Iron_IndexExpr *)as->target)->object));
            if (as->target && !is_view(tt) && !view_scalar &&
                (as->target->kind == IRON_NODE_INDEX || !scalar)) {
                add_change(f, n, n, as->target, "assign to");
            }
            break;
        }
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
            Iron_Type *rt = expr_type(mc->object);
            const char *m = mc->method ? mc->method : "";
            bool mutates = false;
            if (mc->take_rejected) {
                /* Reported already; it moves nothing. */
            } else if (mc->moves_binding || mc->moves_place) {
                /* The value moves out of the place (#1473). */
                mutates = true;
            } else if (mc->intrinsic) {
                switch (mc->intrinsic) {
                    case IRON_INTR_LIST_SPARE: case IRON_INTR_LIST_COMMIT:
                    case IRON_INTR_SB_PUSH_BYTE:
                    case IRON_INTR_SB_PUSH_BYTES: case IRON_INTR_SB_PUSH_STR:
                    case IRON_INTR_SB_PUSH_INT: case IRON_INTR_SB_PUSH_UINT:
                    case IRON_INTR_SB_SPARE: case IRON_INTR_SB_RESERVE:
                    case IRON_INTR_SB_FINISH: case IRON_INTR_SB_CLEAR:
                        mutates = true;
                        break;
                    default:
                        break;
                }
            } else if (rt && rt->kind == IRON_TYPE_ARRAY) {
                /* Every change of the one table of list methods (#2745: a
                 * list kept here lacked two of them). `view_mut`, `spare`
                 * and `commit` are intrinsics, taken above: a writable view
                 * alone does not end the other views (manual 2.3.1). The
                 * last four are names an extension of a list may have. */
                mutates = iron_list_method_changes(m) ||
                          strcmp(m, "append") == 0 || strcmp(m, "extend") == 0 ||
                          strcmp(m, "truncate") == 0 || strcmp(m, "resize") == 0;
            } else if (rt && rt->kind == IRON_TYPE_OBJECT && rt->object.decl &&
                       rt->object.decl->name) {
                Iron_MethodDecl *md = find_method(f->ctx, rt->object.decl->name, m);
                mutates = md && !md->is_static && !md->is_readonly && !md->is_pure;
                if (md) {
                    int first = iron_method_recv_count(md);
                    collect_invocations(f, n, NULL, (Iron_Node *)md, mc->args, mc->arg_count, first);
                }
            }
            if (mutates) {
                char what[96];
                snprintf(what, sizeof(what), "call %s() on", m);
                add_change(f, n, n, mc->object, what);
            }
            /* A method with no body to read (a list stage of the runtime:
             * `forEach`, `map`, `filter`, `reduce`; a method called
             * through an interface) runs the lambdas it is given: what
             * they change and read, they change and read at the call. */
            if (hmgeti(f->invocations, n) < 0 && !mc->intrinsic) {
                const Iron_Node *target = method_of(f->ctx, mc);
                const Iron_Node *body = !target ? NULL
                    : target->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)target)->body
                    : target->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)target)->body
                    : NULL;
                bool read = body && (body->kind != IRON_NODE_BLOCK ||
                                     ((const Iron_Block *)body)->stmt_count > 0) &&
                            target->kind == IRON_NODE_METHOD_DECL;
                Iron_Node **bodies = NULL;
                for (int i = 0; !read && i < mc->arg_count; i++) {
                    Iron_Node *lambda = known_lambda(mc->args[i]);
                    if (lambda) arrput(bodies, lambda);
                }
                if (bodies) hmput(f->invocations, n, bodies);
            }
            break;
        }
        case IRON_NODE_CALL: {
            Iron_CallExpr *ce = (Iron_CallExpr *)n;
            Iron_FuncDecl *fd = NULL;
            if (ce->callee && ce->callee->kind == IRON_NODE_IDENT) {
                Iron_Symbol *s = ((Iron_Ident *)ce->callee)->resolved_sym;
                if (s && s->decl_node && s->decl_node->kind == IRON_NODE_FUNC_DECL)
                    fd = (Iron_FuncDecl *)s->decl_node;
            }
            collect_invocations(f, n, ce->callee, (Iron_Node *)fd, ce->args, ce->arg_count, 0);
            break;
        }
        case IRON_NODE_FREE:
            /* A view that is kept is not taken of a `heap` value at all
             * (check_borrowable); a loop over one may run while the value
             * is there, and its body may free it (#3012). */
            add_change(f, n, n, ((Iron_FreeStmt *)n)->expr, "free");
            break;
        case IRON_NODE_RETURN: {
            /* `return x` of a local gives the value to the caller, as
             * `x.take()` gives it to a binding. The only code of this
             * function that runs afterwards is a deferred statement, and
             * one that writes through a view of `x` wrote into what the
             * caller was given, or into the local the value had left
             * (#2743). A read-only view reads the same bytes either way. */
            Iron_Node *value = ((Iron_ReturnStmt *)n)->value;
            if (!value || value->kind != IRON_NODE_IDENT || is_view(expr_type(value))) break;
            Iron_Symbol *sym = ((Iron_Ident *)value)->resolved_sym;
            Iron_Node *d = sym ? sym->decl_node : NULL;
            if (!sym || sym->sym_kind != IRON_SYM_VARIABLE || !d) break;
            if (d->kind == IRON_NODE_VAR_DECL ? ((Iron_VarDecl *)d)->is_global
                : d->kind == IRON_NODE_VAL_DECL ? ((Iron_ValDecl *)d)->is_global : true)
                break;
            add_change_kind(f, n, value, value, "return", true);
            break;
        }
        default:
            break;
    }
}

/* A call of a function, a method or a function value that returns a view
 * (not one of the operations that make a view of their receiver). */
static bool user_call(const Iron_Node *n) {
    if (n->kind == IRON_NODE_CALL) return true;
    return n->kind == IRON_NODE_METHOD_CALL &&
           !is_view_producer(((const Iron_MethodCallExpr *)n)->intrinsic) &&
           ((const Iron_MethodCallExpr *)n)->intrinsic != IRON_INTR_VIEW_BLOCKS;
}

static bool view_slot(Iron_Node *n) {
    return is_view(expr_type(n)) ||
           (n && n->kind == IRON_NODE_METHOD_CALL &&
            ((Iron_MethodCallExpr *)n)->intrinsic == IRON_INTR_VIEW_BLOCKS);
}

static Iron_Node *place_parent(Iron_Node *n) {
    if (n && n->kind == IRON_NODE_INDEX) return ((Iron_IndexExpr *)n)->object;
    if (n && n->kind == IRON_NODE_FIELD_ACCESS) return ((Iron_FieldAccess *)n)->object;
    return NULL;
}

/* A source such as rows[i].items can itself be reached through a view.
 * Keep the intermediate values so their place can be built from the
 * source of rows on this path, including when rows has been rebound. */
static bool collect_projection(FnCtx *f, Iron_Node *n) {
    if (view_slot(n)) return true;
    Iron_Node *parent = place_parent(n);
    if (!parent || !collect_projection(f, parent)) return false;
    Fact origin = { .origin = n };
    hmput(f->slots, n, origin);
    return true;
}

/* The operands of a call: the receiver of a method call, then the
 * arguments. Returns how many, at most `max`. */
static int call_operands(Iron_Node *n, Iron_Node ***args, Iron_Node **receiver) {
    *receiver = NULL;
    *args = NULL;
    if (n->kind == IRON_NODE_METHOD_CALL) {
        Iron_MethodCallExpr *m = (Iron_MethodCallExpr *)n;
        *receiver = m->object;
        *args = m->args;
        return m->arg_count;
    }
    if (n->kind == IRON_NODE_CALL) {
        *args = ((Iron_CallExpr *)n)->args;
        return ((Iron_CallExpr *)n)->arg_count;
    }
    if (n->kind == IRON_NODE_CONSTRUCT) {
        *args = ((Iron_ConstructExpr *)n)->args;
        return ((Iron_ConstructExpr *)n)->arg_count;
    }
    return 0;
}

/* May a value of type `t` hold a checked pointer its maker was given: a
 * pointer, or something that can keep one (an object with such a field, a
 * list, a tuple, an optional, an enum; a function value and an interface
 * value, whose contents the type does not show)? */
static bool carries_pointer(const Iron_Type *t, int depth) {
    if (!t) return false;
    if (depth > 6) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_PTR:
            return !t->ptr.is_unchecked;
        case IRON_TYPE_FUNC: case IRON_TYPE_INTERFACE: case IRON_TYPE_GENERIC_PARAM:
            return true;
        case IRON_TYPE_NULLABLE:
            return carries_pointer(t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY:
            return carries_pointer(t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (carries_pointer(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types) return false;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                Iron_EnumVariant *ev = (Iron_EnumVariant *)t->enu.decl->variants[v];
                for (int k = 0; ev && k < ev->payload_count; k++)
                    if (carries_pointer(t->enu.variant_payload_types[v][k], depth + 1)) return true;
            }
            return false;
        case IRON_TYPE_OBJECT: {
            if (carries_pointer(t->object.elem, depth + 1) ||
                carries_pointer(t->object.elem2, depth + 1))
                return true;
            const Iron_ObjectDecl *od = t->object.decl;
            for (int i = 0; od && i < od->field_count; i++) {
                const Iron_Field *fd = (const Iron_Field *)od->fields[i];
                if (fd && carries_pointer(fd->resolved_type, depth + 1)) return true;
            }
            return false;
        }
        default:
            return false;
    }
}

/* For the other reader (#2747): the views the operand `operand` of the call
 * `call` is reached through (`v` in `use(v[0].note)`), when the call
 * borrows the operand until it returns. The pointer the callee has is into
 * what the view is a view of, so the view is in use until then.
 *
 * What stands for a borrowed operand:
 *   - a place whose address is taken (`taken`: an implicit address is a
 *     pointer whoever receives it), or one the client says the call
 *     borrows (a `var` parameter, a receiver);
 *   - a call whose result can hold a pointer, or a part of such a result
 *     (`use(first(v[0]))`, `use(mk(v[0]).p)`): the result may be the
 *     pointer that call was given, for the operands the client says it
 *     carries;
 *   - a list or tuple literal and an enum value written as the operand,
 *     which hold what their elements hold (`take([v[0], v[1]])`).
 * Appended to `out` (stb_ds). */
static bool span_within(Iron_Span in, Iron_Span out);
static void held_views_of(FnCtx *f, Iron_Node *call, Iron_Node *operand, Iron_Node *place,
                          bool taken, Iron_Node ***out, int depth);

static void held_views(FnCtx *f, Iron_Node *call, Iron_Node *operand, Iron_Node ***out,
                       int depth) {
    const Iron_ViewLive *live = f->ctx->live;
    if (!live || !live->holds || !operand || depth > 4096) return;
    Iron_Node *place = operand;
    bool taken = false;
    if (place->kind == IRON_NODE_UNARY &&
        ((Iron_UnaryExpr *)place)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) {
        place = ((Iron_UnaryExpr *)place)->operand;
        taken = true;
    }
    /* `heap e` and `shared e` hold what `e` holds (`use(heap Keep(v[0]))`). */
    while (place && (place->kind == IRON_NODE_HEAP || place->kind == IRON_NODE_RC))
        place = place->kind == IRON_NODE_HEAP ? ((Iron_HeapExpr *)place)->inner
                                              : ((Iron_RcExpr *)place)->inner;
    if (!place) return;
    /* A String or a number that is not given by address is read out of
     * what holds the pointer before anything else runs
     * (`first(v[0]).note.contains(text(grow(xs)))`): the views are held
     * for the checker as they were, and no place is noted (#2821). */
    const Iron_Node *marking = f->marking;
    if (marking && depth == 0 && !taken) {
        const Iron_Type *ot = expr_type(operand);
        int how = live->holds(live->ctx, call, operand);
        /* (A receiver that is a pointer is read through: `first(v[0])
         * .contains(s)` with a `*String`. A pointer that is an argument
         * is the pointer.) */
        if (how == 1 && ot && ot->kind == IRON_TYPE_PTR) ot = ot->ptr.pointee;
        if (ot && (ot->kind == IRON_TYPE_STRING || ot->kind == IRON_TYPE_BOOL ||
                   iron_type_is_numeric(ot)) &&
            how != 2)
            f->marking = NULL;
    }
    held_views_of(f, call, operand, place, taken, out, depth);
    f->marking = marking;
}

static const Iron_Node *receiver_of(Iron_Node *call) {
    Iron_Node **args, *receiver;
    call_operands(call, &args, &receiver);
    return receiver;
}

/* Does `place`, reached through `view`, lie in the bytes of the element: the
 * element, a field of it, or an element of an array of fixed size or of a
 * bounded vector in it? The buffer of a list and what is behind a handle
 * would go along with the element. */
static bool lies_in_element(const Iron_Node *place, const Iron_Node *view) {
    for (;;) {
        bool field = place->kind == IRON_NODE_FIELD_ACCESS;
        if (!field && place->kind != IRON_NODE_INDEX) return false;
        const Iron_Node *of = field ? ((const Iron_FieldAccess *)place)->object
                                    : ((const Iron_IndexExpr *)place)->object;
        if (of == view) return true;
        const Iron_Type *t = expr_type((Iron_Node *)of);
        if (!t || (field ? t->kind != IRON_TYPE_OBJECT
                         : t->kind != IRON_TYPE_ARRAY || t->array.size < 0))
            return false;
        place = of;
    }
}

static void held_views_of(FnCtx *f, Iron_Node *call, Iron_Node *operand, Iron_Node *place,
                          bool taken, Iron_Node ***out, int depth) {
    const Iron_ViewLive *live = f->ctx->live;
    /* A part of the result of a call, or of a literal, is what the whole
     * holds. */
    Iron_Node *root = place;
    while (root && (root->kind == IRON_NODE_INDEX || root->kind == IRON_NODE_FIELD_ACCESS))
        root = place_parent(root);
    if (root && root != place && !is_view(expr_type(root)) &&
        (root->kind == IRON_NODE_CALL || root->kind == IRON_NODE_METHOD_CALL ||
         root->kind == IRON_NODE_CONSTRUCT || root->kind == IRON_NODE_ARRAY_LIT ||
         root->kind == IRON_NODE_ENUM_CONSTRUCT)) {
        Change through = { 0 };
        if (!place_through_view(place, &through)) place = root;
    }
    if (place->kind == IRON_NODE_CALL || place->kind == IRON_NODE_METHOD_CALL ||
        place->kind == IRON_NODE_CONSTRUCT) {
        if (!carries_pointer(expr_type(place), 0)) return;
        Iron_Node **args, *receiver;
        int count = call_operands(place, &args, &receiver);
        for (int i = -1; i < count; i++) {
            Iron_Node *given = i < 0 ? receiver : args[i];
            if (!given) continue;
            if (live->carries && !live->carries(live->ctx, place, given)) continue;
            held_views(f, place, given, out, depth + 1);
        }
        return;
    }
    if (place->kind == IRON_NODE_ARRAY_LIT || place->kind == IRON_NODE_ENUM_CONSTRUCT) {
        if (!carries_pointer(expr_type(place), 0)) return;
        Iron_Node **elems = place->kind == IRON_NODE_ARRAY_LIT
                                ? ((Iron_ArrayLit *)place)->elements
                                : ((Iron_EnumConstruct *)place)->args;
        int count = place->kind == IRON_NODE_ARRAY_LIT ? ((Iron_ArrayLit *)place)->element_count
                                                       : ((Iron_EnumConstruct *)place)->arg_count;
        for (int i = 0; i < count; i++) held_views(f, call, elems[i], out, depth + 1);
        return;
    }
    if (place->kind != IRON_NODE_INDEX && place->kind != IRON_NODE_FIELD_ACCESS) return;
    Change steps = { 0 };
    Iron_Node *view = place_through_view(place, &steps);
    if (!view) return;
    /* (An element of a literal that is read by value is a copy: it is no
     * operand of `call`, and the client says no.) */
    int how = taken ? 2 : live->holds(live->ctx, call, operand);
    if (!how) return;
    if (f->marking && how == 2) {
        /* The outermost call that holds it: the pointer lives until that
         * one has run (`use(first(v[0]), grow())`). */
        ptrdiff_t at = hmgeti(f->lent_places, (const Iron_Node *)place);
        if (at < 0 || span_within(f->lent_places[at].value->span, f->marking->span))
            hmput(f->lent_places, (const Iron_Node *)place, f->marking);
    }
    if (f->in_elements && lies_in_element(place, view)) {
        /* (A number and a String given by value were read before, and a
         * method that is not certain to be given the address of its
         * receiver reads a copy.) */
        const Iron_Type *t = expr_type(place);
        InElement at = { view, place };
        bool read_out = operand == receiver_of(call) ||
                        (t && (t->kind == IRON_TYPE_STRING || t->kind == IRON_TYPE_BOOL ||
                               iron_type_is_numeric(t)));
        if (how == 2 || !read_out)
            arrput(*f->in_elements, at);
    }
    for (ptrdiff_t i = 0; i < arrlen(*out); i++)
        if ((*out)[i] == view) return;
    arrput(*out, view);
}

/* The rules of E0369 on a signature, of a named function, a method or a
 * lambda (#2640): no view inside a parameter or a result type, and a
 * returned view has exactly one view, String or list parameter to come
 * from. `fname` is NULL for a lambda; `types` (may be NULL) gives the
 * parameter types where a lambda leaves them to be inferred. Returns the
 * parameter the result comes from, NULL when no view is returned or the
 * signature is an error. */
static Iron_Param *check_signature(ViewCtx *ctx, const Iron_Node *decl, const char *fname, Iron_Node **params, int pcount,
                                   int first_param, Iron_Type **types, Iron_Type *ret_t,
                                   Iron_Node *ret_ann, Iron_Span span) {
    for (int i = 0; i < pcount; i++) {
        if (!params[i] || params[i]->kind != IRON_NODE_PARAM) continue;
        Iron_Param *p = (Iron_Param *)params[i];
        check_type_pos(ctx, types ? types[i] : p->resolved_type, p->span, "a parameter type");
    }
    check_type_pos(ctx, ret_t, ret_ann ? ret_ann->span : span, "a result type");
    if (!is_view(ret_t)) return NULL;
    /* (The library's own, and the native functions those are made of.) */
    if (decl && decl->kind == IRON_NODE_METHOD_DECL &&
        (((const Iron_MethodDecl *)decl)->hints & IRON_HINT_LENDS))
        return NULL;
    int n = 0; Iron_Param *src = NULL;
    for (int i = first_param; i < pcount; i++) {
        if (!params[i] || params[i]->kind != IRON_NODE_PARAM) continue;
        Iron_Param *p = (Iron_Param *)params[i];
        Iron_Type *pt = types ? types[i] : p->resolved_type;
        if (pt && (pt->kind == IRON_TYPE_VIEW || pt->kind == IRON_TYPE_STRING ||
                   pt->kind == IRON_TYPE_ARRAY)) { n++; src = p; }
    }
    if (n == 1) return src;
    char msg[320];
    if (fname)
        snprintf(msg, sizeof(msg),
                 "'%s' returns a view but has %d view, String or list parameters (it needs exactly one)",
                 fname, n);
    else
        snprintf(msg, sizeof(msg),
                 "a lambda returns a view but has %d view, String or list parameters "
                 "(it needs exactly one)", n);
    report(ctx, IRON_ERR_VIEW_ESCAPE, ret_ann ? ret_ann->span : span, msg,
           "the result can only borrow from a single source; return positions "
           "or a copy instead");
    return NULL;
}

/* A lambda is held to the signature rules as a named function is. A call
 * through a function value gives its result the one view, String or list
 * argument as its source (view_source), whatever function is behind the
 * value, so every function that can be behind one keeps to that. */
static void check_lambda_signature(FnCtx *f, Iron_Node *n) {
    Iron_LambdaExpr *le = (Iron_LambdaExpr *)n;
    Iron_Type *ft = le->resolved_type;
    if (!ft || ft->kind != IRON_TYPE_FUNC) return;
    Iron_Type **types = ft->func.param_count == le->param_count ? ft->func.param_types : NULL;
    Iron_Param *src = check_signature(f->ctx, n, NULL, le->params, le->param_count, 0, types,
                                      ft->func.return_type, le->return_type, le->span);
    if (src) hmput(f->lambda_sources, n, src);
}

/* Two bindings are names for a value that sits somewhere else, not values
 * of the block they are declared in (#2710): the variable of a `for` loop
 * over a list, an array, a bounded vector or a view names the element,
 * and a binding of a `match` arm on a place names the payload in the
 * subject. The compiled code reads a growable list where it is when it is
 * reached from the binding through plain objects and growable lists only
 * (`r.items`, `row` of a list of lists, `r.legs[0].fills`): a view of
 * such a list is a view of the element in its list, or of the subject. It
 * may be kept past the loop or the arm, it ends with the block of that
 * list or subject, and a change that names it is E0370. Everything else
 * may be a copy made for the round or the arm, which is released at its
 * end: the bytes of a String and an array of fixed size or a bounded
 * vector (they sit in the copy of the element), and whatever is reached
 * through an enum, an optional or an interface value, a binding of such
 * a type included (the compiled code copies those in depth, lists too).
 * A view of that ends with the round or the arm. So does every view
 * taken through a binding of an arm whose subject is itself reached
 * through a name (a `match` on the loop variable): the compiled code
 * copies such a subject in more positions than a rule can name.
 *
 * Such a binding has a slot, as a view binding has: the values in it are
 * the places it may be a name for, set where it is declared
 * (name_value). */
static bool is_name_binding(FnCtx *f, Iron_FlowBinding b) {
    if (!b.decl) return false;
    if (b.decl->kind == IRON_NODE_FOR) {
        const Iron_ForStmt *fs = (const Iron_ForStmt *)b.decl;
        return !fs->var_name2 && !fs->is_comptime;
    }
    return b.decl->kind == IRON_NODE_PATTERN && hmgeti(f->pattern_subjects, b.decl) >= 0;
}

static bool growable_list(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_ARRAY && t->array.size < 0;
}

static bool plain_type(const Iron_Type *t) {
    return t && (t->kind == IRON_TYPE_OBJECT || growable_list(t));
}

static const Iron_Type *declared_path(FnCtx *f, Iron_Node *e, int depth);

/* The type the binding `b` was declared with. The variable of a loop has
 * the element type of a growable list that is itself reached plainly; a
 * binding of a match arm the type of the payload in the declaration of
 * the enum, when the subject is reached plainly and the binding is not
 * inside a nested pattern or boxed. NULL when it is not known that way. */
static const Iron_Type *binding_declared(FnCtx *f, Iron_FlowBinding b, int depth) {
    if (!b.decl) return NULL;
    switch ((int)b.decl->kind) {
        case IRON_NODE_VAL_DECL: return ((const Iron_ValDecl *)b.decl)->declared_type;
        case IRON_NODE_VAR_DECL: return ((const Iron_VarDecl *)b.decl)->declared_type;
        case IRON_NODE_PARAM:    return ((const Iron_Param *)b.decl)->resolved_type;
        case IRON_NODE_FOR: {
            const Iron_ForStmt *fs = (const Iron_ForStmt *)b.decl;
            if (fs->var_name2 || fs->is_comptime) return NULL;
            /* the elements of a view are where its facts say they are */
            const Iron_Type *vt = expr_type(fs->iterable);
            if (is_view(vt)) return vt->view.elem;
            const Iron_Type *it = declared_path(f, fs->iterable, depth + 1);
            return growable_list(it) ? it->array.elem : NULL;
        }
        case IRON_NODE_PATTERN: {
            const Iron_Pattern *p = (const Iron_Pattern *)b.decl;
            ptrdiff_t at = hmgeti(f->pattern_subjects, b.decl);
            if (at < 0 || !b.name || hmgeti(f->nested_patterns, b.decl) >= 0) return NULL;
            const Iron_Type *st = declared_path(f, f->pattern_subjects[at].value, depth + 1);
            if (!st || st->kind != IRON_TYPE_ENUM || !st->enu.decl ||
                !st->enu.variant_payload_types || !p->variant_name) return NULL;
            const Iron_EnumDecl *ed = st->enu.decl;
            for (int v = 0; v < ed->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[v];
                if (!ev || !ev->name || strcmp(ev->name, p->variant_name) != 0) continue;
                if (!st->enu.variant_payload_types[v]) return NULL;
                for (int i = 0; i < p->binding_count && i < ev->payload_count; i++) {
                    if (!p->binding_names[i] || strcmp(p->binding_names[i], b.name) != 0) continue;
                    if (ev->payload_is_boxed && ev->payload_is_boxed[i]) return NULL;
                    if (st->enu.payload_is_boxed && st->enu.payload_is_boxed[v] &&
                        st->enu.payload_is_boxed[v][i]) return NULL;
                    return st->enu.variant_payload_types[v][i];
                }
                return NULL;
            }
            return NULL;
        }
        default: return NULL;
    }
}

/* The type `e` was declared with, when `e` is a binding or a part of one
 * reached through fields of plain objects and elements of growable lists
 * only: nothing on the way is copied in depth. NULL otherwise. The types
 * are the declared ones: a binding or a field of optional type that a
 * null check narrowed is still an optional the compiled code copies. */
static const Iron_Type *declared_path(FnCtx *f, Iron_Node *e, int depth) {
    if (!e || depth > 64) return NULL;
    if (e->kind == IRON_NODE_IDENT)
        return binding_declared(f, iron_flow_ident_binding(e), depth);
    if (e->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)e;
        const Iron_Type *pt = declared_path(f, fa->object, depth + 1);
        if (!pt || pt->kind != IRON_TYPE_OBJECT || !pt->object.decl) return NULL;
        const Iron_ObjectDecl *od = pt->object.decl;
        for (int i = 0; i < od->field_count; i++) {
            const Iron_Field *fd = (const Iron_Field *)od->fields[i];
            if (fd && fd->kind == IRON_NODE_FIELD && fd->name && strcmp(fd->name, fa->field) == 0)
                return fd->resolved_type;
        }
        return NULL;
    }
    if (e->kind == IRON_NODE_INDEX) {
        const Iron_Type *pt = declared_path(f, ((const Iron_IndexExpr *)e)->object, depth + 1);
        return growable_list(pt) ? pt->array.elem : NULL;
    }
    return NULL;
}

/* declared_path() of a plain object or a growable list. */
static const Iron_Type *plain_path(FnCtx *f, Iron_Node *e) {
    const Iron_Type *t = declared_path(f, e, 0);
    return plain_type(t) ? t : NULL;
}

/* `source`, what a view is taken of, is a name binding or a part of one:
 * gives the binding, its use and every step to the source a slot, and
 * says whether the view is of a list read where it is (1) or of a value
 * of the round or the arm (2). 0 when `source` is no such place. */
static int collect_name_take(FnCtx *f, Iron_Node *source) {
    Iron_Node *e = source;
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX)) e = place_parent(e);
    if (!e || e->kind != IRON_NODE_IDENT) return 0;
    Iron_FlowBinding b = iron_flow_ident_binding(e);
    if (!is_name_binding(f, b)) return 0;
    /* The binding, and the name bindings what it names is a part of (the
     * variable of the loop around this one, of the loop the match is in). */
    for (int guard = 0; guard < 64 && is_name_binding(f, b); guard++) {
        if (hmgeti(f->slots, b.decl) < 0) {
            Fact origin = { .origin = (Iron_Node *)b.decl };
            hmput(f->slots, b.decl, origin);
        }
        hmput(f->name_nodes, b.decl, true);
        Iron_Node *of = b.decl->kind == IRON_NODE_FOR ? ((const Iron_ForStmt *)b.decl)->iterable
                                                      : hmget(f->pattern_subjects, b.decl);
        while (of && (of->kind == IRON_NODE_FIELD_ACCESS || of->kind == IRON_NODE_INDEX))
            of = place_parent(of);
        if (!of || of->kind != IRON_NODE_IDENT) break;
        b = iron_flow_ident_binding(of);
    }
    for (e = source; e; e = place_parent(e)) {
        if (hmgeti(f->slots, (const Iron_Node *)e) < 0) {
            Fact origin = { .origin = e };
            hmput(f->slots, (const Iron_Node *)e, origin);
        }
        hmput(f->name_nodes, (const Iron_Node *)e, true);
    }
    return growable_list(plain_path(f, source)) ? 1 : 2;
}

static void pattern_subjects(FnCtx *f, Iron_Node *pattern, Iron_Node *subject, bool nested) {
    if (!pattern || pattern->kind != IRON_NODE_PATTERN) return;
    hmput(f->pattern_subjects, (const Iron_Node *)pattern, subject);
    if (nested) hmput(f->nested_patterns, (const Iron_Node *)pattern, true);
    Iron_Pattern *p = (Iron_Pattern *)pattern;
    for (ptrdiff_t i = 0; i < arrlen(p->nested_patterns); i++)
        pattern_subjects(f, p->nested_patterns[i], subject, true);
}

/* Whether evaluating the index `e` may run code of the program: anything
 * but names, literals, fields and arithmetic of these. */
static bool index_runs(const Iron_Node *e, int depth) {
    if (!e) return false;
    if (depth > 32) return true;
    switch ((int)e->kind) {
        case IRON_NODE_IDENT:
        case IRON_NODE_INT_LIT:
            return false;
        case IRON_NODE_FIELD_ACCESS:
            return index_runs(((const Iron_FieldAccess *)e)->object, depth + 1);
        case IRON_NODE_INDEX:
            return index_runs(((const Iron_IndexExpr *)e)->object, depth + 1) ||
                   index_runs(((const Iron_IndexExpr *)e)->index, depth + 1);
        case IRON_NODE_UNARY:
            return index_runs(((const Iron_UnaryExpr *)e)->operand, depth + 1);
        case IRON_NODE_BINARY:
            return index_runs(((const Iron_BinaryExpr *)e)->left, depth + 1) ||
                   index_runs(((const Iron_BinaryExpr *)e)->right, depth + 1);
        default:
            return true;
    }
}

/* The array the subscript or the slice `n` works in, when it is an array of
 * fixed size or a bounded vector in an element reached through a view and
 * the index or a bound may run code (#2999). Such an array keeps its
 * elements in itself and is read, or its element is given by address, where
 * it lies once the index has run (hir_to_lir.c, inline_array_read_after):
 * the subscript holds the address of the array while the index runs, as a
 * call holds the address of an element while its later operands run
 * (#2821). A list keeps its elements elsewhere and its buffer is pinned.
 * NULL for any other expression. `*view` is the view. */
static Iron_Node *subscript_holds(Iron_Node *n, Iron_Node **view) {
    Iron_Node *array;
    if (n->kind == IRON_NODE_INDEX) {
        Iron_IndexExpr *ix = (Iron_IndexExpr *)n;
        if (!index_runs(ix->index, 0)) return NULL;
        array = ix->object;
    } else if (n->kind == IRON_NODE_SLICE) {
        Iron_SliceExpr *sl = (Iron_SliceExpr *)n;
        if (!index_runs(sl->start, 0) && !index_runs(sl->end, 0)) return NULL;
        array = sl->object;
    } else {
        return NULL;
    }
    const Iron_Type *t = array ? expr_type(array) : NULL;
    if (!t || t->kind != IRON_TYPE_ARRAY || (t->array.size < 0 && !t->array.is_bounded)) return NULL;
    Change steps = { 0 };
    *view = place_through_view(array, &steps);
    return *view ? array : NULL;
}

/* A loop over a view of a list or a String of a `heap` value, which may
 * run: the view is read by the loop alone, the value can be freed only by
 * a `free` in this function, and one that the loop reaches is a change of
 * the source (collect_changes). A value in an arena is ended by a reset
 * too, which any function may make: there the loop may run only when what
 * it reads is in no cell of the arena, which are the elements of a
 * growable list (#3012). */
static bool heap_loop(FnCtx *f, Iron_Node *iterable) {
    if (root_of_view(f->ctx, iterable) != ROOT_HEAP) return false;
    Iron_Node *src = iterable;
    while (src && is_view(expr_type(src))) src = view_source(f->ctx, src);
    Iron_FlowPlace place;
    if (!iron_flow_place_of(src, &place)) return false;
    const Iron_HeapExpr *he = heap_value(place.root.decl);
    bool arena = he && he->arena_expr;
    for (ptrdiff_t i = 0; he && !arena && i < arrlen(f->arena_blocks); i++)
        arena = span_within(he->span, f->arena_blocks[i]->span);
    return he && (!arena || growable_list(expr_type(src)));
}

static bool collect_views(Iron_Visitor *v, Iron_Node *n) {
    FnCtx *f = v->ctx;
    if (f->ctx->live && f->ctx->live->holds) {
        Iron_Node *view = NULL, *array = subscript_holds(n, &view);
        if (array) {
            /* (A call around it that holds a larger part is asked for its
             * own place; this one is the subscript's.) */
            ptrdiff_t at = hmgeti(f->lent_places, (const Iron_Node *)array);
            if (at < 0 || span_within(f->lent_places[at].value->span, n->span))
                hmput(f->lent_places, (const Iron_Node *)array, n);
            if (view->kind != IRON_NODE_IDENT) hmput(f->kept, view, true);
        }
    }
    if (view_slot(n)) {
        Fact origin = { .origin = n };
        if (n->kind == IRON_NODE_PARAM) {
            origin.source.root = (Iron_FlowBinding){ n, ((Iron_Param *)n)->name };
            if (((Iron_Param *)n)->is_var) f->var_view_params = true;
        } else {
            Iron_Node *source = view_source(f->ctx, n);
            origin.part = user_call(n) &&
                          (!source || iron_borrow_part_yields(expr_type(source), expr_type(n)));
            check_call_source(f->ctx, n);
            /* (The other reader names views by where they are taken.) */
            int take = source && !f->ctx->live ? collect_name_take(f, source) : 0;
            if (take) hmput(f->name_takes, n, take);
            else if (source) collect_projection(f, source);
            iron_flow_place_of(source, &origin.source);
        }
        if (origin.source.root.decl) hmput(f->source_roots, origin.source.root.decl, true);
        hmput(f->slots, n, origin);
        if (n->kind == IRON_NODE_VAL_DECL)
            check_borrowable(f->ctx, ((Iron_ValDecl *)n)->init);
        if (n->kind == IRON_NODE_VAR_DECL)
            check_borrowable(f->ctx, ((Iron_VarDecl *)n)->init);
    }
    if (n->kind == IRON_NODE_ASSIGN && is_view(expr_type(((Iron_AssignStmt *)n)->target))) {
        check_borrowable(f->ctx, ((Iron_AssignStmt *)n)->value);
        f->assigns_view = true;
    }
    if (n->kind == IRON_NODE_IN_ARENA) arrput(f->arena_blocks, n);
    if (n->kind == IRON_NODE_FOR && view_slot(((Iron_ForStmt *)n)->iterable) &&
        !heap_loop(f, ((Iron_ForStmt *)n)->iterable))
        check_borrowable(f->ctx, ((Iron_ForStmt *)n)->iterable);
    /* For the other reader: a loop over a list reached through a view
     * (`for s in r[0].subs`), whose variable is an element of it. */
    if (n->kind == IRON_NODE_FOR && f->ctx->live && f->ctx->live->element &&
        ((Iron_ForStmt *)n)->iterable && !view_slot(((Iron_ForStmt *)n)->iterable))
        collect_projection(f, ((Iron_ForStmt *)n)->iterable);
    /* A view that is returned outlives the statement as a bound one does.
     * What is behind a handle in the parameter is not the parameter's to
     * lend: the caller holds the view against its argument, and another
     * owner of the object changes the list (`return l[0].tags.view()` with
     * `l: [shared P]`). */
    if (n->kind == IRON_NODE_RETURN && ((Iron_ReturnStmt *)n)->value &&
        is_view(expr_type(((Iron_ReturnStmt *)n)->value)) &&
        ((Iron_ReturnStmt *)n)->value->kind != IRON_NODE_IDENT &&
        root_of_view(f->ctx, ((Iron_ReturnStmt *)n)->value) == ROOT_HANDLE)
        check_borrowable(f->ctx, ((Iron_ReturnStmt *)n)->value);
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN)
        arrput(f->closures, n);
    if (n->kind == IRON_NODE_LAMBDA) check_lambda_signature(f, n);
    if (f->ctx->live && f->ctx->live->holds &&
        (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ||
         n->kind == IRON_NODE_CONSTRUCT)) {
        Iron_Node **args, *receiver, **views = NULL;
        int count = call_operands(n, &args, &receiver);
        f->marking = n;
        InElement *lying = NULL;
        f->in_elements = &lying;
        for (int i = -1; i < count; i++) held_views(f, n, i < 0 ? receiver : args[i], &views, 0);
        f->in_elements = NULL;
        f->marking = NULL;
        if (arrlen(lying) && f->ctx->live->in_element) *f->ctx->live->in_element = true;
        arrfree(lying);
        for (ptrdiff_t i = 0; i < arrlen(views); i++)
            if (views[i]->kind != IRON_NODE_IDENT) hmput(f->kept, views[i], true);
        arrfree(views);
        for (int i = 0; f->ctx->live->lends && i < count; i++) {
            Change steps = { 0 };
            if (!args[i] || is_view(expr_type(args[i]))) continue;
            bool through = place_through_view(args[i], &steps) != NULL;
            if (!f->ctx->live->lends(f->ctx->live->ctx, n, args[i], through)) continue;
            if (through) {
                if (!collect_projection(f, args[i])) continue;
            } else if (hmgeti(f->slots, (const Iron_Node *)args[i]) < 0) {
                Fact origin = { .origin = args[i] };
                hmput(f->slots, args[i], origin);
            }
            hmput(f->lent_args, (const Iron_Node *)args[i], through ? 2 : 1);
        }
    }
    /* The target of an assignment that is reached through a view with no
     * name (`xs.view_mut()[0].f = e`): the view is read when the value is
     * stored (view_stmt). */
    if (n->kind == IRON_NODE_ASSIGN) {
        Iron_Node *target = ((Iron_AssignStmt *)n)->target;
        Change steps = { 0 };
        Iron_Node *view = target && target->kind == IRON_NODE_FIELD_ACCESS
                              ? place_through_view(target, &steps) : NULL;
        if (!view && target && target->kind == IRON_NODE_INDEX &&
            !is_view(expr_type(((Iron_IndexExpr *)target)->object)))
            view = place_through_view(target, &steps);
        if (view && view->kind != IRON_NODE_IDENT) hmput(f->kept, view, true);
    }
    return true;
}

static bool changes_visit(Iron_Visitor *v, Iron_Node *n) {
    collect_changes(v->ctx, n);
    return true;
}

static Fact **slot(FnCtx *f, Fact **state, const Iron_Node *n) {
    ptrdiff_t i = hmgeti(f->slots, n);
    return i < 0 ? NULL : &state[i];
}

static bool same_fact(const Fact *p, const Fact *fact) {
    return p->origin == fact->origin && p->change == fact->change && p->part == fact->part &&
           p->lent_to == fact->lent_to && p->arm == fact->arm && p->past == fact->past &&
           p->source.depth == fact->source.depth && p->gap == fact->gap &&
           p->gap_elem == fact->gap_elem &&
           iron_flow_place_is_prefix(&p->source, &fact->source);
}

/* The value `p` is now of a part of what it was of: one step further.
 * `through`: the type of the view that is indexed, if it is one. */
static void fact_step(Fact *p, const char *step, const Iron_Type *through) {
    if (p->part && !p->gap) {
        p->gap = p->source.depth + 1;
        p->gap_elem = is_view(through) ? through->view.elem : NULL;
    }
    if (p->source.depth == IRON_FLOW_PLACE_MAX) p->source.truncated = true;
    else p->source.path[p->source.depth++] = step;
}

/* The value `p` came out of a call that was given it: with `part` it may be
 * one of anything under it, so of anything under what is known of it. */
static void fact_part(Fact *p, bool part) {
    if (!part) return;
    p->part = true;
    if (!p->gap) return;
    p->source.depth = p->gap - 1;
    p->source.truncated = false;
    p->gap = 0;
    p->gap_elem = NULL;
}

/* A copy of `from` in the arena of the flow. */
static Fact *fact_new(Iron_Flow *flow, const Fact *from) {
    Fact *p = ARENA_ALLOC(iron_flow_arena(flow), Fact);
    if (!p) iron_oom_abort("view flow");
    *p = *from;
    p->home = iron_flow_arena_depth(flow);
    return p;
}

/* Sets are immutable so branch states and copied views can share them. */
static bool insert_fact(Iron_Flow *flow, Fact **set, const Fact *fact) {
    for (Fact *p = *set; p; p = p->next)
        if (same_fact(p, fact)) return false;
    Fact *p = fact_new(flow, fact);
    FnCtx *f = iron_flow_ctx(flow);
    if (f->ctx->live && fact->change && *set && !(*set)->change) {
        /* For the other reader every event that may change a value marks
         * it, and a value is asked about at every expression: the values
         * no event has reached stay at the front, where ask_source()
         * stops. The front is copied, since sets are shared. */
        Fact *head = NULL, **tail = &head;
        Fact *q = *set;
        for (; q && !q->change; q = q->next) {
            Fact *copy = fact_new(flow, q);
            *tail = copy;
            tail = &copy->next;
        }
        p->next = q;
        *tail = p;
        *set = head;
        return true;
    }
    p->next = *set;
    *set = p;
    return true;
}

/* insert_fact() for each of `count` values. For the other reader a value
 * an event has reached goes behind the ones none has, which copies those:
 * here they are copied once for all the values, not once for each (a
 * variable that many calls may assign holds hundreds). */
static bool insert_facts(Iron_Flow *flow, Fact **set, const Fact **facts, size_t count) {
    FnCtx *f = iron_flow_ctx(flow);
    bool changed = false;
    if (!f->ctx->live || !*set || (*set)->change) {
        for (size_t i = 0; i < count; i++) changed |= insert_fact(flow, set, facts[i]);
        return changed;
    }
    Fact *reached = NULL, **end = &reached;
    for (size_t i = 0; i < count; i++) {
        if (!facts[i]->change) continue;
        bool have = false;
        for (Fact *p = *set; p && !have; p = p->next) have = same_fact(p, facts[i]);
        for (Fact *p = reached; p && !have; p = p->next) have = same_fact(p, facts[i]);
        if (have) continue;
        Fact *p = fact_new(flow, facts[i]);
        p->next = NULL;
        *end = p;
        end = &p->next;
    }
    if (reached) {
        Fact *head = NULL, **tail = &head;
        Fact *q = *set;
        for (; q && !q->change; q = q->next) {
            Fact *copy = fact_new(flow, q);
            *tail = copy;
            tail = &copy->next;
        }
        *end = q;
        *tail = reached;
        *set = head;
        changed = true;
    }
    for (size_t i = 0; i < count; i++)
        if (!facts[i]->change) changed |= insert_fact(flow, set, facts[i]);
    return changed;
}

static size_t slot_count(Iron_Flow *flow) {
    FnCtx *f = iron_flow_ctx(flow);
    return hmlenu(f->slots) + 1; /* final slot: returned value during unwind */
}

static void view_rehome(Iron_Flow *flow, void *s, int from);

/* The bits of the owners follow the slots in the state. */
static size_t owner_words(const FnCtx *f) { return ((size_t)f->owner_count * 2 + 63) / 64; }

static uint64_t *owner_bits(Iron_Flow *flow, void *s) {
    return (uint64_t *)((Fact **)s + slot_count(flow));
}

static void owner_set(Iron_Flow *flow, void *s, int bit, bool on) {
    uint64_t *word = owner_bits(flow, s) + bit / 64, mask = (uint64_t)1 << (bit % 64);
    if (on) *word |= mask;
    else *word &= ~mask;
}

static bool owner_has(Iron_Flow *flow, void *s, int bit) {
    return owner_bits(flow, s)[bit / 64] >> (bit % 64) & 1;
}

static void owner_holds(Iron_Flow *flow, void *s, const Owner *o, bool holds) {
    owner_set(flow, s, o->bit, holds || o->shared);
}

/* Something runs that may end other holders of what the bindings refer to. */
static void owners_late(Iron_Flow *flow, void *s) {
    size_t words = owner_words(iron_flow_ctx(flow));
    uint64_t *bits = words ? owner_bits(flow, s) : NULL;
    for (size_t i = 0; i < words; i++) bits[i] |= UINT64_C(0xaaaaaaaaaaaaaaaa);
}

static void view_init(Iron_Flow *flow, void *s) {
    iron_flow_set_rehome(flow, view_rehome);
    memset(s, 0, slot_count(flow) * sizeof(Fact *) +
                 owner_words(iron_flow_ctx(flow)) * sizeof(uint64_t));
    FnCtx *f = iron_flow_ctx(flow);
    if (f->outside) memcpy(s, f->outside, hmlenu(f->slots) * sizeof(Fact *));
}

static void view_copy(Iron_Flow *flow, void *dst, const void *src) {
    memcpy(dst, src, slot_count(flow) * sizeof(Fact *) +
                     owner_words(iron_flow_ctx(flow)) * sizeof(uint64_t));
}

/* The values two sets share: sets are built in front of older ones, so what
 * they have in common is the end of both. NULL: nothing. */
static const Fact *shared_end(const Fact *a, const Fact *b) {
    size_t more = 0, less = 0;
    for (const Fact *p = a; p; p = p->next) more++;
    for (const Fact *p = b; p; p = p->next) less++;
    for (; more > less; more--) a = a->next;
    for (; less > more; less--) b = b->next;
    while (a != b) {
        a = a->next;
        b = b->next;
    }
    return a;
}

static bool view_join(Iron_Flow *flow, void *dst, const void *src) {
    Fact **to = dst;
    Fact *const *from = src;
    bool changed = false;
    for (size_t i = 0; i < slot_count(flow); i++) {
        if (!from[i] || to[i] == from[i]) continue;
        if (!to[i]) {
            to[i] = from[i];
            changed = true;
        } else {
            FnCtx *f = iron_flow_ctx(flow);
            arrsetlen(f->batch, 0);
            const Fact *same = shared_end(from[i], to[i]);
            for (Fact *p = from[i]; p != same; p = p->next) arrput(f->batch, p);
            changed |= insert_facts(flow, &to[i], f->batch, arrlenu(f->batch));
        }
    }
    size_t words = owner_words(iron_flow_ctx(flow));
    uint64_t *bits = words ? owner_bits(flow, dst) : NULL;
    const uint64_t *more = words ? (const uint64_t *)(from + slot_count(flow)) : NULL;
    for (size_t i = 0; i < words; i++) {
        changed |= (more[i] & ~bits[i]) != 0;
        bits[i] |= more[i];
    }
    return changed;
}

/* Iron_FlowRehome: a lambda was read where it is called, with an
 * arena of its own (depth `from`) that is freed after this. Sets are
 * immutable and a value of an older arena cannot refer to a newer one, so
 * the values of that arena are at the front of each set: they are copied
 * into the arena now in force, once each, so that sets which shared them
 * still do. */
static void view_rehome(Iron_Flow *flow, void *s, int from) {
    Fact **state = s;
    struct { Fact *key; Fact *value; } *moved = NULL;
    for (size_t i = 0; i < slot_count(flow); i++) {
        Fact **link = &state[i];
        while (*link && (*link)->home == from) {
            ptrdiff_t at = hmgeti(moved, *link);
            if (at >= 0) { *link = moved[at].value; break; }
            Fact *copy = fact_new(flow, *link);
            hmput(moved, *link, copy);
            *link = copy;
            link = &copy->next;
        }
    }
    hmfree(moved);
}

static bool span_within(Iron_Span in, Iron_Span out) {
    if (in.line < out.line || (in.line == out.line && in.col < out.col)) return false;
    return in.end_line < out.end_line || (in.end_line == out.end_line && in.end_col <= out.end_col);
}

static bool span_after(Iron_Span in, Iron_Span out) {
    return in.line > out.end_line || (in.line == out.end_line && in.col >= out.end_col);
}

/* For the other reader (#2821). `to` set: the call `to` takes the address
 * of an element reached through the view whose values are `set`, or is
 * lent one, here: the values no event has reached are marked, and those a
 * call inside this one holds are held by this one from here; a call
 * around this one that holds them already keeps them. `to` NULL: the call `from` has
 * returned, and its marks are taken off. Sets are immutable and the
 * values no event has reached stay at the front, so the set is copied in
 * its order. */
static bool lends(const Fact *p, const Iron_Node *from, const Iron_Node *to) {
    if (!to) return p->lent_to == from;
    if (!p->lent_to) return !p->change;
    /* A call inside `to` holds it: `to` returns after that one, and takes
     * the mark over (`two(pick(v[0], v[1]), grow())`, where `pick` holds
     * `v[0]` and `two` the `v[1]` it was returned). */
    return p->lent_to != to && span_within(p->lent_to->span, to->span);
}

static void lend_view(Iron_Flow *flow, Fact **set, const Iron_Node *from, const Iron_Node *to) {
    if (!set) return;
    bool any = false;
    for (Fact *p = *set; p && !any; p = p->next) any = lends(p, from, to);
    if (!any) return;
    Fact *head = NULL, **tail = &head;
    for (Fact *p = *set; p; p = p->next) {
        Fact copy = *p;
        if (lends(p, from, to)) copy.lent_to = to;
        bool have = false;
        for (Fact *q = head; q && !have; q = q->next) have = same_fact(q, &copy);
        if (have) continue;
        Fact *q = fact_new(flow, &copy);
        q->next = NULL;
        *tail = q;
        tail = &q->next;
    }
    *set = head;
}

/* While a body is read for callee_outs(): the view the caller's variable
 * holds when the function starts is read, or is still in the parameter
 * when the function returns (view_exit reads it). */
static void collect_kept(FnCtx *f, const Iron_Node *param) {
    for (ptrdiff_t i = 0; i < arrlen(*f->collect); i++)
        if ((*f->collect)[i].dst == param && (*f->collect)[i].src == param) return;
    OutPair pair = { param, param, false };
    arrput(*f->collect, pair);
}

static bool var_view_param(const Iron_Node *d) {
    return d && d->kind == IRON_NODE_PARAM && ((const Iron_Param *)d)->is_var &&
           is_view(((const Iron_Param *)d)->resolved_type);
}

static void read_view(Iron_Flow *flow, Fact **value, const Iron_Node *reader) {
    if (!value || !iron_flow_final(flow)) return;
    FnCtx *f = iron_flow_ctx(flow);
    if (f->collect)
        for (Fact *p = *value; p; p = p->next)
            if (var_view_param(p->source.root.decl)) collect_kept(f, p->source.root.decl);
    for (Fact *p = *value; p; p = p->next) {
        Change *c = p->change;
        if (!c || c->reported) continue;
        if (f->ctx->live) {
            bool held = (c->end ? c->end->at : c->site) == f->holder;
            bool under = p->lent_to != NULL, copied = f->holder != NULL && !p->lent_to;
            /* (An argument written after the operand runs while the call
             * holds its address as well.) */
            bool in_element = !c->end && f->in_element &&
                              (held || (span_within(c->site->span, f->holder->span) &&
                                        span_after(c->site->span, f->in_element->span)));
            if (c->end)
                f->ctx->live->live_end(f->ctx->live->ctx, c->end, p->origin, p->part, held, under,
                                       p->past, copied);
            else
                f->ctx->live->live(f->ctx->live->ctx, c->site, p->origin, p->part,
                                   in_element ? 2 : held ? 1 : 0, under, p->past, copied);
            continue;
        }
        if (c->site->kind == IRON_NODE_FREE && hmlen(f->ctx->heap_refused) &&
            hmgeti(f->ctx->heap_refused, c->place.root.decl) >= 0) {
            c->reported = true;
            continue;
        }
        char msg[320];
        if (c->ended) {
            /* The view was kept in a variable of a block around the one
             * its source is declared in, and is read after that block
             * gave the source back. */
            const char *name = c->place.root.name ? c->place.root.name : "?";
            const Iron_Node *d = c->place.root.decl;
            char ended[160], when[48] = "", help[400];
            if (d && d->kind == IRON_NODE_FOR)
                snprintf(ended, sizeof(ended), "the round of the loop that '%s' is the variable of",
                         name);
            else if (d && d->kind == IRON_NODE_PATTERN)
                snprintf(ended, sizeof(ended), "the match arm that binds '%s'", name);
            else if (d && d->kind == IRON_NODE_PARAM)
                snprintf(ended, sizeof(ended), "the function '%s' is a parameter of", name);
            else
                snprintf(ended, sizeof(ended), "the block '%s' is declared in", name);
            if (reader && reader->span.line)
                snprintf(when, sizeof(when), " at line %u", reader->span.line);
            snprintf(msg, sizeof(msg), "this view of '%s' is read%s, after %s has ended", name,
                     when, ended);
            if (d && d->kind == IRON_NODE_FOR)
                snprintf(help, sizeof(help),
                         "a view lives no longer than what it is a view of, and '%s' may be a copy "
                         "of the element made for the round: take the view of the element where "
                         "it is (`xs[i]`, with the list declared around the variable that keeps "
                         "the view), or keep a copy (to_list(), to_string())", name);
            else if (d && d->kind == IRON_NODE_PATTERN)
                snprintf(help, sizeof(help),
                         "a view lives no longer than what it is a view of, and '%s' may be a copy "
                         "of the payload made for the arm: read what is needed in the arm, or "
                         "keep a copy (to_list(), to_string())", name);
            else
                snprintf(help, sizeof(help),
                         "a view lives no longer than what it is a view of: declare '%s' in the "
                         "block of the variable that keeps the view (or in one around it), or "
                         "keep a copy (to_list(), to_string())", name);
            report(f->ctx, IRON_ERR_VIEW_ESCAPE, c->site->span, msg,
                   iron_arena_strdup(f->ctx->arena, help, strlen(help)));
            c->reported = true;
            continue;
        }
        /* One error for a statement that ends a view twice through a
         * view: `tail(m)[0] = x` gives `m` and assigns through the
         * result, `two(m, m)` gives it twice (the one change is written
         * inside the other). */
        if (c->through) {
            bool told = false;
            for (ptrdiff_t k = 0; k < arrlen(f->through_told) && !told; k++)
                told = f->through_told[k].origin == p->origin &&
                       ((c->call && c->call == f->through_told[k].call) ||
                        span_within(c->site->span, f->through_told[k].at) ||
                        span_within(f->through_told[k].at, c->site->span));
            if (told) {
                c->reported = true;
                continue;
            }
            ThroughTold one = { p->origin, c->call, c->site->span };
            arrput(f->through_told, one);
        }
        if (c->given)
            snprintf(msg, sizeof(msg),
                     "cannot give a writable view of '%s' to a function while a view of a part "
                     "of an element is in use (view taken at line %u)",
                     c->place.root.name ? c->place.root.name : "?", p->origin->span.line);
        else if (c->through)
            snprintf(msg, sizeof(msg),
                     "cannot %s a part of '%s' while a view of that part is in use "
                     "(view taken at line %u)",
                     c->what, c->place.root.name, p->origin->span.line);
        else
            snprintf(msg, sizeof(msg),
                     c->writable_only
                         ? "cannot %s '%s' while a writable view of it is in use (view taken at line %u)"
                         : "cannot %s '%s' while a view of it is in use (view taken at line %u)",
                     c->what, c->place.root.name, p->origin->span.line);
        /* A change in the block of a task (#2843). */
        bool in_task = false;
        for (ptrdiff_t k = 0; !in_task && k < arrlen(f->closures); k++)
            in_task = f->closures[k]->kind == IRON_NODE_SPAWN &&
                      span_within(c->site->span, f->closures[k]->span);
        report(f->ctx, IRON_ERR_VIEW_SOURCE, c->site->span, msg,
               c->writable_only
                   ? "a deferred statement runs after the return has read its value: write "
                     "through the view before the return"
                   : in_task
                   ? "the block of a task may run from its `spawn` until the task is awaited: "
                     "finish using the view before the `spawn`, or take it after the `await`"
                   : c->given
                   ? "the function may replace any element through the view: finish using the "
                     "view of the part first or take it again after the call, or give a "
                     "read-only view (`as_view()`, a `View` parameter) when the function only "
                     "reads"
                   : "finish using the view first, or take it again after this change");
        c->reported = true;
    }
}

/* For the other reader: every view value made so far that `n` may change
 * the source of, as its client says. One Change stands for the event. */
static void ask_source(Iron_Flow *flow, Fact **state, Iron_Node *n) {
    FnCtx *f = iron_flow_ctx(flow);
    const Iron_ViewLive *live = f->ctx->live;
    Change *event = NULL;
    for (size_t i = 0; i < slot_count(flow); i++) {
        /* The values no event has reached are at the front (insert_fact). */
        for (Fact *p = state[i]; p && !p->change; p = p->next) {
            if (!live->may_change(live->ctx, n, p->origin, p->part)) continue;
            if (!event) {
                Change *made = hmget(f->changes, n);
                if (!made) {
                    Change one = { .site = n };
                    arrput(made, one);
                    hmput(f->changes, n, made);
                }
                event = &made[0];
            }
            Fact marked = *p;
            marked.change = event;
            insert_fact(flow, &state[i], &marked);
        }
    }
}

/* What a view that a change goes through may be a view of. `known` is -1
 * when that is `place`. A view that came out of a call that was given
 * place.path[0..known) (Fact.part) may be one of something stored anywhere
 * under that: the steps from `past` on follow some place under it (#2906).
 * `elem`: the type of the elements of that view. */
typedef struct {
    Iron_FlowPlace   place;
    int              known, past;
    const Iron_Type *elem;
} ThroughSource;

static void through_part(ThroughSource *t, const Iron_Type *view) {
    if (t->known < 0) t->known = t->place.depth;
    t->past = t->place.depth;
    t->elem = is_view(view) ? view->view.elem : NULL;
}

static void through_step(ThroughSource *t, const char *const *steps, int count, bool truncated) {
    for (int d = 0; d < count; d++) {
        if (t->place.depth == IRON_FLOW_PLACE_MAX) { t->place.truncated = true; break; }
        t->place.path[t->place.depth++] = steps[d];
    }
    if (truncated) t->place.truncated = true;
}

/* For the other reader: the end `e`, for every view value made so far as
 * ask_source() does for an expression. */
static void ask_end(Iron_Flow *flow, Fact **state, End *e) {
    FnCtx *f = iron_flow_ctx(flow);
    for (size_t i = 0; i < slot_count(flow); i++) {
        if (!state[i] || state[i]->change) continue;
        Fact *marked = NULL;   /* stb_ds */
        for (Fact *p = state[i]; p && !p->change; p = p->next) {
            arrput(marked, *p);
            arrlast(marked).change = &e->change;
        }
        arrsetlen(f->batch, 0);
        for (ptrdiff_t k = 0; k < arrlen(marked); k++) arrput(f->batch, &marked[k]);
        insert_facts(flow, &state[i], f->batch, arrlenu(f->batch));
        arrfree(marked);
    }
    owners_late(flow, state);
}

/* The end that runs `blocks`; NULL when they change nothing a view may be
 * of. */
static End *end_new(FnCtx *f, Iron_ViewEndKind kind, const Iron_Node *at, const char *name,
                    const Iron_Node *const *blocks) {
    if (arrlen(blocks) == 0) return NULL;
    int count = 0;
    End *e = ARENA_ALLOC(f->ctx->arena, End);
    const Iron_Node **kept =
        (const Iron_Node **)iron_arena_alloc(f->ctx->arena, sizeof(*kept) * arrlenu(blocks),
                                             _Alignof(const Iron_Node *));
    if (!e || !kept) iron_oom_abort("view flow");
    memset(e, 0, sizeof(*e));
    for (ptrdiff_t i = 0; i < arrlen(blocks); i++) {
        bool have = false;
        for (int k = 0; k < count && !have; k++) have = kept[k] == blocks[i];
        if (!have) kept[count++] = blocks[i];
    }
    e->end = (Iron_ViewEnd){ .kind = kind, .at = at, .name = name, .blocks = kept,
                             .block_count = count };
    e->change.end = &e->end;
    return f->ctx->live->may_end(f->ctx->live->ctx, &e->end) ? e : NULL;
}

static Owner *owner_of(FnCtx *f, Iron_FlowBinding b) {
    ptrdiff_t at = f->owner_count && b.decl ? hmgeti(f->owners, b.decl) : -1;
    for (ptrdiff_t i = 0; at >= 0 && i < arrlen(f->owners[at].value); i++) {
        Iron_FlowBinding one = { b.decl, f->owners[at].value[i]->name };
        if (iron_flow_binding_eq(one, b)) return f->owners[at].value[i];
    }
    return NULL;
}

/* Takes the lists of `blocks`. */
static void add_owner(FnCtx *f, Iron_ViewEndKind kind, const Iron_Node *decl, const char *name,
                      Iron_EndBlocks *blocks) {
    Iron_FlowBinding b = { decl, name };
    const char *shown = name ? name : "_";
    End *owned = end_new(f, kind, decl, shown, blocks->owned), *late = NULL;
    if (arrlen(blocks->late) > 0) {
        for (ptrdiff_t i = 0; i < arrlen(blocks->owned); i++)
            arrput(blocks->late, blocks->owned[i]);
        late = end_new(f, kind, decl, shown, blocks->late);
    }
    arrfree(blocks->owned);
    arrfree(blocks->late);
    *blocks = (Iron_EndBlocks){ NULL, NULL };
    if ((!owned && !late) || owner_of(f, b)) return;
    Owner *o = ARENA_ALLOC(f->ctx->arena, Owner);
    if (!o) iron_oom_abort("view flow");
    *o = (Owner){ .decl = decl, .name = name, .kind = kind, .owned = owned, .late = late,
                  .bit = 2 * f->owner_count++ };
    ptrdiff_t at = hmgeti(f->owners, decl);
    Owner **named = at < 0 ? NULL : f->owners[at].value;
    arrput(named, o);
    hmput(f->owners, decl, named);
}

/* Is `e` a value that ends without a block: no value, or nothing in it? */
static bool holds_nothing(const Iron_Node *e) {
    return !e || e->kind == IRON_NODE_NULL_LIT ||
           (e->kind == IRON_NODE_ARRAY_LIT && !((const Iron_ArrayLit *)e)->size &&
            ((const Iron_ArrayLit *)e)->element_count == 0);
}

/* The binding whose value the call `n` moves out or ends: `x.take()`, and
 * `xs.clear()` of a list, a map or a set, which are empty after both. */
static const Iron_Node *emptied(const Iron_Node *n) {
    if (n->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_MethodCallExpr *m = (const Iron_MethodCallExpr *)n;
    if (!m->object || m->object->kind != IRON_NODE_IDENT || !m->method || m->arg_count) return NULL;
    if (m->moves_binding) return m->object;
    if (strcmp(m->method, "take") != 0 && strcmp(m->method, "clear") != 0) return NULL;
    const Iron_Type *t = expr_type(m->object);
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (growable_list(t)) return m->object;
    const char *type = t && t->kind == IRON_TYPE_OBJECT && t->object.decl ? t->object.decl->name : NULL;
    return type && (strcmp(type, "Map") == 0 || strcmp(type, "Set") == 0) ? m->object : NULL;
}

/* The binding an operand is, or is a part of. */
static const Iron_Node *operand_root(const Iron_Node *e) {
    while (e && e->kind != IRON_NODE_IDENT)
        e = e->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)e)->object
          : e->kind == IRON_NODE_INDEX        ? ((const Iron_IndexExpr *)e)->object
          : e->kind == IRON_NODE_UNARY        ? ((const Iron_UnaryExpr *)e)->operand
                                              : NULL;
    return e;
}

/* A call that ends nothing but its operands: an operation of the language
 * or of a collection that only reads. */
static bool only_reads(const Iron_Node *n) {
    static const char *const READS[] = {
        "len", "get", "has", "contains", "is_empty", "view", "view_mut", "as_view", "slice",
        "bytes", "keys", "values", "capacity", "first", "last", "index_of", "lock",
        "to_string", "to_int", "to_float"
    };
    if (n->kind == IRON_NODE_CALL) {
        const Iron_Node *callee = ((const Iron_CallExpr *)n)->callee;
        const char *name = callee && callee->kind == IRON_NODE_IDENT
                               ? ((const Iron_Ident *)callee)->name : NULL;
        return name && !iron_flow_ident_binding(callee).decl &&
               (strcmp(name, "println") == 0 || strcmp(name, "print") == 0 ||
                strcmp(name, "len") == 0 || strcmp(name, "range") == 0);
    }
    if (n->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *m = (const Iron_MethodCallExpr *)n;
    if (is_view_producer(m->intrinsic)) return true;
    const Iron_Type *t = m->object ? expr_type(m->object) : NULL;
    if (!t || !m->method) return false;
    const char *type = t->kind == IRON_TYPE_OBJECT && t->object.decl ? t->object.decl->name : NULL;
    if (t->kind == IRON_TYPE_OBJECT &&
        !(type && (strcmp(type, "Map") == 0 || strcmp(type, "Set") == 0)))
        return false;
    if (t->kind != IRON_TYPE_OBJECT && t->kind != IRON_TYPE_ARRAY && t->kind != IRON_TYPE_STRING &&
        t->kind != IRON_TYPE_VIEW)
        return false;
    for (size_t i = 0; i < sizeof(READS) / sizeof(READS[0]); i++)
        if (strcmp(m->method, READS[i]) == 0) return true;
    return false;
}

/* What an expression does to the values the bindings hold: a binding that
 * is named may be given one there (`xs.push(d)`, `fill(xs)` with a `var`
 * parameter), by a call that runs after what its operands did (`xs.push(
 * f(xs.take()))`). */
static void owner_expr(Iron_Flow *flow, void *s, Iron_Node *n) {
    FnCtx *f = iron_flow_ctx(flow);
    if (!f->owner_count) return;
    Iron_Node **args, *receiver;
    int count = 0;
    const Iron_Node *empty = emptied(n);
    /* A `copy` block may end the other holder of a handle. */
    if (iron_borrow_copies_at(n)) owners_late(flow, s);
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ||
        n->kind == IRON_NODE_CONSTRUCT || n->kind == IRON_NODE_AWAIT) {
        if (!only_reads(n)) owners_late(flow, s);
        count = call_operands(n, &args, &receiver);
        for (int i = -1; i < count; i++) {
            const Iron_Node *root = operand_root(i < 0 ? receiver : args[i]);
            Owner *o = root ? owner_of(f, iron_flow_ident_binding(root)) : NULL;
            if (o) owner_holds(flow, s, o, true);
        }
    }
    if (!empty && n->kind != IRON_NODE_IDENT) return;
    Owner *o = owner_of(f, iron_flow_ident_binding(empty ? empty : n));
    if (o) owner_holds(flow, s, o, !empty);
}

/* The end of the temporaries of `n` that end with it (`which`), made the
 * first time it is met; NULL when they run nothing. `stmt`: the `for` or the
 * `match` that was entered with `n`. */
static End *temporaries_end(FnCtx *f, const Iron_Node *stmt, const Iron_Node *n,
                            Iron_Temporaries which) {
    bool call = which == IRON_TEMPORARIES_CALL, left = which == IRON_TEMPORARIES_ENTERED;
    ptrdiff_t at = call ? hmgeti(f->given_ends, n)
                 : left ? hmgeti(f->entered_ends, n) : hmgeti(f->temporaries, n);
    if (at >= 0)
        return call ? f->given_ends[at].value
             : left ? f->entered_ends[at].value : f->temporaries[at].value;
    const Iron_Node **blocks = NULL;
    iron_borrow_blocks_of_temporaries(n, which, &blocks);
    if (left && stmt->kind == IRON_NODE_MATCH) iron_borrow_blocks_of_match_sources(n, &blocks);
    if (call || left) f->ctx->live->kept(f->ctx->live->ctx, left ? stmt : n, &blocks);
    End *e = end_new(f, call ? IRON_VIEW_END_ARGUMENT
                      : left ? IRON_VIEW_END_LEFT : IRON_VIEW_END_TEMPORARY, n, NULL, blocks);
    arrfree(blocks);
    if (call) hmput(f->given_ends, n, e);
    else if (left) hmput(f->entered_ends, n, e);
    else hmput(f->temporaries, n, e);
    return e;
}

/* What a view expression is a view of here: the sources of the values its
 * binding may hold, or the place it is taken of. Appended to `out`
 * (stb_ds). */
static ThroughSource *through_sources(FnCtx *f, Fact **state, Iron_Node *view, ThroughSource *out) {
    ptrdiff_t from = arrlen(out);
    const Iron_Type *vt = expr_type(view);
    /* The view came out of a call that may have returned one of a part. */
    bool part = false;
    for (int guard = 0; view && guard < 64; guard++) {
        if (view->kind == IRON_NODE_IDENT) {
            Fact **value = slot(f, state, iron_flow_ident_binding(view).decl);
            for (Fact *p = value ? *value : NULL; p; p = p->next) {
                ThroughSource t = { p->source, -1, 0, NULL };
                if (p->gap) {
                    t.known = t.past = p->gap - 1;
                    t.elem = p->gap_elem;
                } else if (p->part) {
                    through_part(&t, vt);
                }
                bool seen = false;
                for (ptrdiff_t k = from; k < arrlen(out) && !seen; k++)
                    seen = out[k].known == t.known && out[k].past == t.past && out[k].place.depth == t.place.depth &&
                           out[k].place.truncated == t.place.truncated &&
                           iron_flow_place_is_prefix(&out[k].place, &t.place);
                if (!seen) arrput(out, t);
            }
            break;
        }
        Iron_Node *src = view_source(f->ctx, view);
        if (!src) break;
        if (user_call(view) && iron_borrow_part_yields(expr_type(src), expr_type(view))) part = true;
        if (!is_view(expr_type(src))) {
            /* `m[0].items.view_mut()` with `m` a view: a place under what
             * `m` is a view of here, and no place of the binding `m`
             * (#2436). */
            Change steps = { 0 };
            Iron_Node *inner = place_through_view(src, &steps);
            if (inner) {
                out = through_sources(f, state, inner, out);
                for (ptrdiff_t k = from; k < arrlen(out); k++)
                    through_step(&out[k], steps.under, steps.under_depth, steps.under_truncated);
                break;
            }
            ThroughSource t = { .known = -1 };
            if (iron_flow_place_of(src, &t.place)) arrput(out, t);
            break;
        }
        view = src;
    }
    for (ptrdiff_t k = from; part && k < arrlen(out); k++) through_part(&out[k], vt);
    return out;
}

/* The type the root of a place was declared with, or the type of what it
 * was bound to; NULL when neither says it. */
static const Iron_Type *root_type(FnCtx *f, Iron_FlowBinding b) {
    const Iron_Type *t = binding_declared(f, b, 0);
    if (t || !b.decl) return t;
    if (b.decl->kind == IRON_NODE_VAL_DECL && ((Iron_ValDecl *)b.decl)->binding_count == 0)
        return ((Iron_ValDecl *)b.decl)->init ? expr_type(((Iron_ValDecl *)b.decl)->init) : NULL;
    if (b.decl->kind == IRON_NODE_VAR_DECL)
        return ((Iron_VarDecl *)b.decl)->init ? expr_type(((Iron_VarDecl *)b.decl)->init) : NULL;
    return NULL;
}

/* Is `source`, what a view is of, the place that is changed through `t`, or a
 * part of it (`part`: the view may be one of anything under `source`)? With
 * a view that came out of a call the place is any that starts with what the
 * call was given and goes on, after steps nobody here knows, with the ones
 * from the element of the view on: not one in a list whose elements are of
 * another type than the view's. */
static bool through_hits(FnCtx *f, const ThroughSource *t, const Iron_FlowPlace *source,
                         bool part) {
    if (iron_flow_place_is_prefix(&t->place, source)) return true;
    if (t->known < 0) return false;
    Iron_FlowPlace may = t->place;
    may.depth = t->known;
    if (!iron_flow_place_is_prefix(&may, source)) return false;
    /* (Everything under a path that is too long to say.) */
    if (source->truncated) return true;
    int steps = t->place.depth - t->past;
    const Iron_Type *root = root_type(f, source->root);
    /* The list of the view the change goes through is under what the other
     * view may be of anything in. */
    if (part && iron_borrow_may_hold_elements(root, source->path, source->depth,
                                              IRON_FLOW_ELEMENTS, t->elem))
        return true;
    for (int cut = t->known; cut < source->depth && (part || cut + steps <= source->depth); cut++) {
        if (steps > 0 && iron_borrow_other_elements(root, source->path, cut, IRON_FLOW_ELEMENTS,
                                                    t->elem))
            continue;
        may = *source;
        may.depth = cut;
        for (int i = 0; i < steps && may.depth < IRON_FLOW_PLACE_MAX; i++)
            may.path[may.depth++] = t->place.path[t->past + i];
        if (iron_flow_place_is_prefix(&may, source) ||
            (part && iron_flow_place_is_prefix(source, &may)))
            return true;
    }
    return false;
}

static bool same_steps(const char *const *a, const char *const *b, int n) {
    for (int i = 0; i < n; i++)
        if (a[i] != b[i] && (a[i] == IRON_FLOW_ELEMENTS || b[i] == IRON_FLOW_ELEMENTS ||
                             strcmp(a[i], b[i]) != 0))
            return false;
    return true;
}

/* The same for a value that was taken through a view that came out of a call
 * (Fact.gap): what it is of has steps nobody here knows, too. `under`: a
 * change of something under what the value is of counts as well. */
static bool gap_hits(FnCtx *f, const ThroughSource *t, bool under, const Fact *p) {
    const Iron_FlowPlace *at = &t->place;
    Iron_FlowPlace base = p->source, given = *at;
    base.depth = p->gap - 1;
    base.truncated = false;
    if (t->known >= 0) {
        given.depth = t->known;
        given.truncated = false;
    }
    if (iron_flow_place_is_prefix(&given, &base)) {
        if (t->known < 0) return true;
    } else if (!iron_flow_place_is_prefix(&base, &given)) {
        return false;
    }
    if (at->truncated || p->source.truncated) return true;
    const char *const *rest = p->source.path + base.depth;
    int r = p->source.depth - base.depth;
    if (t->known < 0) {
        const Iron_Type *root = root_type(f, at->root);
        for (int cut = base.depth; cut < at->depth; cut++) {
            int n = at->depth - cut;
            if (iron_borrow_other_elements(root, at->path, cut, IRON_FLOW_ELEMENTS, p->gap_elem))
                continue;
            if ((n <= r || under) && same_steps(at->path + cut, rest, n < r ? n : r)) return true;
        }
        return iron_borrow_may_hold_elements(root, at->path, at->depth, IRON_FLOW_ELEMENTS,
                                             p->gap_elem);
    }
    /* Both: one list, or either one somewhere in the elements of the other. */
    const char *const *steps = at->path + t->past;
    int n = at->depth - t->past;
    if (n == 0) return true;
    if (!iron_borrow_elements_differ(t->elem, p->gap_elem) && n <= r && same_steps(steps, rest, n))
        return true;
    if (iron_borrow_may_hold_elements(t->elem, steps + 1, n - 1, IRON_FLOW_ELEMENTS, p->gap_elem))
        return true;
    for (int j = 1; j + n <= r; j++)
        if (same_steps(steps, rest + j, n) &&
            !iron_borrow_other_elements(p->gap_elem, rest + 1, j - 1, IRON_FLOW_ELEMENTS, t->elem))
            return true;
    return false;
}

/* A change made through a view replaces a value where it sits: the views
 * of that value, or of a part of it, are views of what the change ended.
 * A view of the list around it (the view the change goes through, a slice
 * of it) is not affected. */
static void change_through_view(Iron_Flow *flow, Fact **state, Change *c) {
    FnCtx *f = iron_flow_ctx(flow);
    ThroughSource *changed = through_sources(f, state, c->through, NULL);
    for (ptrdiff_t k = 0; k < arrlen(changed); k++)
        through_step(&changed[k], c->under, c->under_depth, c->under_truncated);
    /* The values of the view the change goes through: that view stays
     * good, also when it came out of a call (`set(back(m))`). */
    const Iron_Node *own_at = c->through->kind == IRON_NODE_IDENT
        ? iron_flow_ident_binding(c->through).decl : c->through;
    Fact **own = slot(f, state, own_at);
    for (size_t i = 0; i < slot_count(flow) && arrlen(changed); i++) {
        for (Fact *p = state[i]; p; p = p->next) {
            if (p->change) continue;
            bool hit = false;
            /* A view that came out of a call that was given the list (or
             * a view of it) may be a view of something stored under any
             * element: `first_items(gs)` (#2436; Fact.part). */
            for (ptrdiff_t k = 0; k < arrlen(changed) && !hit; k++)
                hit = p->gap ? gap_hits(f, &changed[k], false, p)
                             : through_hits(f, &changed[k], &p->source, p->part) ||
                                   (p->part &&
                                    iron_flow_place_is_prefix(&p->source, &changed[k].place));
            if (!hit) continue;
            bool is_own = false;
            for (Fact *o = p->part && own ? *own : NULL; o && !is_own; o = o->next)
                is_own = !o->change && same_fact(o, p);
            if (is_own) continue;
            Fact marked = *p;
            marked.change = c;
            insert_fact(flow, &state[i], &marked);
        }
    }
    arrfree(changed);
}

static void change_source(Iron_Flow *flow, Fact **state, Iron_Node *n) {
    FnCtx *f = iron_flow_ctx(flow);
    if (f->ctx->live) return;
    Change *changes = hmget(f->changes, n);
    for (ptrdiff_t j = 0; j < arrlen(changes); j++) {
        if (changes[j].through) {
            change_through_view(flow, state, &changes[j]);
            continue;
        }
        for (size_t i = 0; i < slot_count(flow); i++) {
            for (Fact *p = state[i]; p; p = p->next) {
                ThroughSource named = { changes[j].place, -1, 0, NULL };
                if (p->change ||
                    (!(p->gap ? gap_hits(f, &named, true, p)
                              : iron_flow_place_overlaps(&changes[j].place, &p->source)) &&
                     !(p->written && iron_flow_place_overlaps(&changes[j].place, p->written))))
                    continue;
                if (changes[j].writable_only) {
                    const Iron_Type *vt = p->origin ? expr_type(p->origin) : NULL;
                    if (!is_view(vt) || !vt->view.is_mut) continue;
                }
                Fact marked = *p;
                marked.change = &changes[j];
                insert_fact(flow, &state[i], &marked);
            }
        }
    }
}

/* Keep an evaluated receiver or argument until its consumer runs: a later
 * argument can change its source in between. */
static void consume(Iron_Flow *flow, Fact **state, Iron_Node *event, Iron_Node *operand) {
    FnCtx *f = iron_flow_ctx(flow);
    /* (One lent for the view the call hands out is read when the call
     * returns: lent_args_read.) */
    if (hmlen(f->lent_args) && hmgeti(f->lent_args, (const Iron_Node *)operand) >= 0) return;
    Fact **value = slot(f, state, operand);
    if (value) {
        /* Each value is in the set as it was made, at the front, however
         * many events have marked it since (insert_fact). */
        if (f->ctx->live && iron_flow_final(flow))
            for (Fact *p = *value; p && !p->change; p = p->next)
                f->ctx->live->given(f->ctx->live->ctx, event, operand, p->origin, p->part,
                                    p->past);
        if (hmgeti(f->name_nodes, (const Iron_Node *)operand) < 0) read_view(flow, value, event);
        *value = NULL;
    }
}

/* The arguments of the call `n` that are lent for the view it hands out are
 * read when it returns, after what it changes (Iron_ViewLive.lends). */
static void lent_args_read(Iron_Flow *flow, Fact **state, Iron_Node *n) {
    FnCtx *f = iron_flow_ctx(flow);
    if (!hmlen(f->lent_args)) return;
    Iron_Node **args, *receiver;
    int count = call_operands(n, &args, &receiver);
    for (int i = 0; i < count; i++) {
        if (hmgeti(f->lent_args, (const Iron_Node *)args[i]) < 0) continue;
        Fact **value = slot(f, state, args[i]);
        if (!value) continue;
        f->holder = n;
        read_view(flow, value, n);
        f->holder = NULL;
        *value = NULL;
    }
}

/* Does a view that a function leaves in a `var` view parameter come from
 * a view, a String or a list parameter (or from nothing that can end)? */
static bool out_from_parameter(FnCtx *f, const Fact *p) {
    const Iron_Node *root = p->source.root.decl;
    const Iron_Type *rt = root && root->kind == IRON_NODE_PARAM
                              ? ((const Iron_Param *)root)->resolved_type : NULL;
    if (view_source_type(rt)) return true;
    return is_view(expr_type(p->origin)) && root_of_view(f->ctx, p->origin) == ROOT_STATIC;
}

/* While a body is read for callee_outs(): `dst`, a `var` view parameter,
 * is left a view of the parameter this value is rooted at. */
static void collect_out(FnCtx *f, const Iron_Node *dst, const Fact *p) {
    const Iron_Node *root = p->source.root.decl;
    if (!root || root->kind != IRON_NODE_PARAM) return;
    bool part = p->part || p->source.depth > 0 || p->source.truncated;
    /* (`dst = dst.slice(..)`: what it was a view of.) */
    if (root == dst && !part) return;
    OutPair pair = { dst, root, part };
    arrput(*f->collect, pair);
}

static void report_out(FnCtx *f, const Iron_Node *decl, Iron_Span span) {
    char msg[320];
    snprintf(msg, sizeof(msg),
             "a view assigned to the `var` parameter '%s' must be a view of a view, String or list "
             "parameter",
             ((const Iron_Param *)decl)->name ? ((const Iron_Param *)decl)->name : "?");
    report(f->ctx, IRON_ERR_VIEW_ESCAPE, span, msg,
           "the caller's variable keeps the view after the call, and takes it for a view of "
           "an argument: assign (a slice of) such a parameter or a view of it, or return "
           "positions or a copy instead");
}

/* For the other reader: is a value of the view `from` (a declaration or an
 * expression) that an event has reached passed over where another view is
 * taken through it? Each value is in the set as it was made too
 * (insert_fact), and that one gives the new view. `from` is read there, and
 * the event is told of for it (read_view). The new view was taken after the
 * event, which is no change under it (#2889). A name binding is a name for
 * its places and is not read as a view is: what has reached it goes on to
 * what is taken through it. */
static bool taken_after(FnCtx *f, const Fact *p, const Iron_Node *from) {
    return p->change && f->ctx->live && hmgeti(f->name_nodes, from) < 0;
}

/* A call that is given a view variable for a `var` parameter: the callee
 * may assign it (`dst = src`, `dst = l.view()`, `dst = l[0].bytes()`), and
 * only a view of what it was given as a view, a String or a list
 * parameter (E0369, var_param_assign). So after the call the variable may
 * be, beside what it was, a view of each argument var_arguments() found
 * for it, or of a part of one (#2690). When the variable is itself a
 * `var` view parameter of this function, what the call leaves in it
 * leaves this function too, as an assignment would. */
/* The values the arguments of the call `n` hold, for each pair of
 * f->view_outs: read before the call takes its arguments (a view written
 * as an argument is a value of the call alone). One stb_ds array per
 * pair, in an stb_ds array; NULL when the call has no pair. */
static Fact **view_outs_given(Iron_Flow *flow, Fact **state, Iron_Node *n) {
    FnCtx *f = iron_flow_ctx(flow);
    OutArg *outs = hmlen(f->view_outs) ? hmget(f->view_outs, n) : NULL;
    Fact **all = NULL;
    for (ptrdiff_t k = 0; k < arrlen(outs); k++) {
        Fact *given = NULL;
        Fact **value = slot(f, state, outs[k].src);
        /* An argument that is lent until the call returns is no view, and
         * what the variable is left with is one of its own (view_expr). */
        if (value && hmlen(f->lent_args) && hmget(f->lent_args, (const Iron_Node *)outs[k].src) == 1)
            value = NULL;
        if (outs[k].take) {
            /* A list read where it is: a view of the places the binding
             * names, as they were named (view_expr). Else a value of the
             * round or the arm, which ends with it. */
            for (Fact *p = outs[k].take == 1 && value ? *value : NULL; p; p = p->next) {
                if (p->change) continue;
                Fact taken = *p;
                taken.origin = outs[k].src;
                fact_part(&taken, outs[k].part);
                taken.written = outs[k].written;
                arrput(given, taken);
            }
            if (!given) {
                Fact of = { .origin = outs[k].src, .part = outs[k].part };
                of.source = *outs[k].written;
                arrput(given, of);
            }
        } else if (is_view(expr_type(outs[k].src)) || value) {
            const Iron_Node *from = outs[k].src->kind == IRON_NODE_IDENT
                                        ? iron_flow_ident_binding(outs[k].src).decl : outs[k].src;
            for (Fact *p = value ? *value : NULL; p; p = p->next) {
                if (taken_after(f, p, from)) continue;
                Fact through = *p;
                fact_part(&through, outs[k].part);
                arrput(given, through);
            }
        } else {
            Fact of = { .origin = outs[k].src, .part = outs[k].part };
            if (f->out_sites > OUT_SITES_EXACT && outs[k].src->kind == IRON_NODE_IDENT) {
                Iron_Node *first = hmget(f->out_first, iron_flow_ident_binding(outs[k].src).decl);
                if (first) of.origin = first;
            }
            if (iron_flow_place_of(outs[k].src, &of.source)) arrput(given, of);
        }
        /* That view goes on after the call: its origin is not held for the
         * call alone. */
        if (arrlen(given)) f->epoch++;
        for (ptrdiff_t g = 0; f->ctx->live && f->ctx->live->left && g < arrlen(given); g++)
            f->ctx->live->left(f->ctx->live->ctx, given[g].origin);
        arrput(all, given);
    }
    return all;
}

static void view_outs(Iron_Flow *flow, Fact **state, Iron_Node *n, Fact **all) {
    FnCtx *f = iron_flow_ctx(flow);
    OutArg *outs = hmlen(f->view_outs) ? hmget(f->view_outs, n) : NULL;
    bool judged = !f->in_callback && iron_flow_final(flow) && (f->collect || !f->ctx->live);
    if (hmlen(f->out_assigned)) {
        /* What the function always assigns holds nothing it held. */
        Iron_Node **args, *receiver;
        int count = call_operands(n, &args, &receiver);
        for (int i = 0; i < count; i++) {
            if (!args[i] || args[i]->kind != IRON_NODE_IDENT ||
                hmget(f->out_assigned, (const Iron_Node *)args[i]) != 1) continue;
            Fact **held = slot(f, state, iron_flow_ident_binding(args[i]).decl);
            if (held) *held = NULL;
        }
    }
    for (ptrdiff_t k = 0; k < arrlen(outs) && k < arrlen(all); k++) {
        const Iron_Node *decl = iron_flow_ident_binding(outs[k].dst).decl;
        Fact **dst = slot(f, state, decl);
        Fact *given = all[k];
        bool var_param = decl && decl->kind == IRON_NODE_PARAM && ((const Iron_Param *)decl)->is_var;
        bool bad = false;
        arrsetlen(f->batch, 0);
        /* (A lambda or a task that gives a view variable of the function
         * around it is an error already, check_outer_assigns: one error.) */
        if (hmlen(f->bad_returns) && hmget(f->bad_returns, outs[k].dst)) dst = NULL;
        for (ptrdiff_t g = 0; dst && g < arrlen(given); g++) {
            const Fact *p = &given[g];
            arrput(f->batch, p);
            if (!judged || !var_param) continue;
            if (f->collect) collect_out(f, decl, p);
            else if (!out_from_parameter(f, p)) bad = true;
        }
        if (dst) insert_facts(flow, dst, f->batch, arrlenu(f->batch));
        arrfree(given);
        if (bad && !hmget(f->bad_returns, outs[k].src)) {
            report_out(f, decl, outs[k].src->span);
            hmput(f->bad_returns, outs[k].src, true);
        }
    }
    arrfree(all);
}

/* For the other reader: the values the view binding named at `name` may
 * hold here (each value is in the set as it was made). */
static void tell_named(FnCtx *f, Fact **state, Iron_Node *name) {
    const Iron_ViewLive *live = f->ctx->live;
    if (!live || !live->named || !name || name->kind != IRON_NODE_IDENT) return;
    Fact **value = slot(f, state, iron_flow_ident_binding(name).decl);
    for (Fact *p = value ? *value : NULL; p; p = p->next)
        if (!p->change) live->named(live->ctx, name, p->origin, p->part);
}

/* A nested body has its own invocation stack entry and scratch arena.
 * No comparison with a sibling may outlive that arena. */
static void read_callback(Iron_Flow *flow, void *state, Iron_Node *body) {
    FnCtx *f = iron_flow_ctx(flow);
    if (!arrlen(f->invoking)) arrsetlen(f->await_read, 0);
    bool nested = f->in_callback;
    f->in_callback = true;
    arrput(f->invoking, body);
    Settled *outer = f->settled;
    f->settled = NULL;
    iron_flow_invoke_lambda(flow, state, body);
    hmfree(f->settled);
    f->settled = outer;
    (void)arrpop(f->invoking);
    f->in_callback = nested;
}

/* The block of a task may run from its `spawn` on, beside the code that
 * follows: what it changes is changed at the `spawn` for every view the
 * function holds, as what a lambda changes is changed where it is called
 * (#2843). A captured `var`, a part of it and a global are the starter's
 * own places in the block. The block has run when its handle is awaited:
 * a view that was taken while the task could run is held to the same
 * changes there (await_runs). */
static void task_block_runs(Iron_Flow *flow, void *s, Iron_Node *spawn) {
    FnCtx *f = iron_flow_ctx(flow);
    f->epoch++;  /* task and await history is not part of the slot state */
    for (ptrdiff_t k = 0; k < arrlen(f->invoking); k++)
        if (f->invoking[k] == spawn) return;
    read_callback(flow, s, spawn);
}

/* `await h` with `h` the handle of a `spawn` of this function (`val h =
 * spawn(...) { ... }`, or a `var`: a task it was assigned since is
 * another one, and the first may still run), also under another name
 * it was moved to: the task whose block has run by now. A handle that came from somewhere else (a parameter, an
 * element of a list of handles, the result of a call) names no block
 * here.
 *
 * Not for a task started in a lambda or a block that is being read where
 * it runs: the views taken between that `spawn` and this `await` are
 * views of that lambda or block, which is read by itself as well, and
 * there its own `await` reads the block again. Reading it here too would
 * read the innermost block of a nest of tasks twice for every level
 * around it. A task of the function that is awaited in a lambda or in
 * another task (`run(func() { await h })`) is read. */
static void await_runs(Iron_Flow *flow, void *s, Iron_Node *await) {
    FnCtx *f = iron_flow_ctx(flow);
    const Iron_Node *decl = ((Iron_AwaitExpr *)await)->handle;
    /* (Also the handle moved to another name: `await h.take()`, `val u =
     * h.take()`, `await u`.) */
    for (int step = 0; step < 16 && decl && decl->kind != IRON_NODE_SPAWN; step++) {
        if (decl->kind == IRON_NODE_METHOD_CALL) {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)decl;
            decl = mc->method && strcmp(mc->method, "take") == 0 && mc->arg_count == 0
                       ? mc->object : NULL;
        } else if (decl->kind == IRON_NODE_IDENT) {
            decl = iron_flow_ident_binding(decl).decl;
            if (decl && decl->kind == IRON_NODE_VAL_DECL) decl = ((const Iron_ValDecl *)decl)->init;
            else if (decl && decl->kind == IRON_NODE_VAR_DECL)
                decl = ((const Iron_VarDecl *)decl)->init;
            else if (decl && decl->kind != IRON_NODE_SPAWN) decl = NULL;
        } else {
            decl = NULL;
        }
    }
    if (!decl || decl->kind != IRON_NODE_SPAWN) return;
    for (ptrdiff_t k = 0; k < arrlen(f->invoking); k++)
        if (span_within(decl->span, f->invoking[k]->span)) return;
    /* Inside a body that is read where it runs, once for a task: the
     * views of the function were all taken before that body was entered,
     * and the first reading ended those the block changes on some way
     * through the body, which is what the state that leaves the body
     * says of a second one. A block that awaits an earlier task twice,
     * in a chain of such blocks, was otherwise read 2^n times. */
    if (arrlen(f->invoking)) {
        for (ptrdiff_t k = 0; k < arrlen(f->await_read); k++)
            if (f->await_read[k] == decl) return;
        arrput(f->await_read, decl);
    }
    task_block_runs(flow, s, (Iron_Node *)decl);
}

/* The subject of the outermost `match` a view of `place` is read through:
 * `place` is rooted at the binding of an arm, or at the variable of a loop
 * over (a part of) one. NULL when it is not. `*root` is where the way up
 * ends. */
static const Iron_Node *arm_of_place(FnCtx *f, Iron_FlowPlace place, const Iron_Node **root) {
    const Iron_Node *arm = NULL;
    *root = place.root.decl;
    for (int guard = 0; *root && guard < 64; guard++) {
        Iron_Node *of = NULL;
        if ((*root)->kind == IRON_NODE_PATTERN) {
            of = hmget(f->pattern_subjects, *root);
            if (of) arm = of;
        } else if ((*root)->kind == IRON_NODE_FOR) {
            of = ((Iron_ForStmt *)*root)->iterable;
            if (of && is_view(expr_type(of))) return arm;
        }
        Iron_FlowPlace up;
        if (!of || !iron_flow_place_of(of, &up)) return arm;
        *root = up.root.decl;
    }
    return arm;
}

/* For the other reader: the value a view is where it is taken (`made`), once
 * for each arm the view it is taken through may come from. */
static Fact *taken_in_arm(Iron_Flow *flow, Fact **state, Fact *made) {
    FnCtx *f = iron_flow_ctx(flow);
    const Iron_Node *root;
    Fact one = *made;
    one.arm = arm_of_place(f, made->source, &root);
    if (one.arm || !root) {
        if (!one.arm) return made;
        one.next = NULL;
        return fact_new(flow, &one);
    }
    /* A part of an element of a view (`keep[0].names.view()`), or of the
     * variable of a loop over one: what that view is. */
    Fact *set = NULL;
    if (root->kind == IRON_NODE_FOR) {
        ArmOf *arms = hmget(f->loop_arms, root);
        for (ptrdiff_t i = 0; i < arrlen(arms); i++) {
            one.arm = arms[i].arm;
            one.past = arms[i].past;
            insert_fact(flow, &set, &one);
        }
    } else {
        Fact **value = slot(f, state, root);
        for (Fact *p = value ? *value : NULL; p; p = p->next) {
            one.arm = p->arm;
            one.past = p->past;
            insert_fact(flow, &set, &one);
        }
    }
    return set ? set : made;
}

/* Is the subject the same place each time the `match` runs: a binding, or
 * a field in it, with no element and no handle on the way? (The variable
 * of a loop and the binding of an arm are another value each time.) */
static bool same_subject_again(const Iron_Node *subject) {
    Iron_Node *e = (Iron_Node *)subject;
    if (!e || place_root(e) == ROOT_HANDLE) return false;
    for (; e && e->kind == IRON_NODE_FIELD_ACCESS; e = ((Iron_FieldAccess *)e)->object) {}
    if (!e || e->kind != IRON_NODE_IDENT) return false;
    const Iron_Node *d = iron_flow_ident_binding(e).decl;
    return d && (d->kind == IRON_NODE_VAR_DECL || d->kind == IRON_NODE_VAL_DECL ||
                 d->kind == IRON_NODE_PARAM);
}

/* Is `a`, the subject of one `match`, the place `b` that another one (or
 * the same one in a later round) is on? */
static bool same_subject(const Iron_Node *a, const Iron_Node *b) {
    if (a == b) return true;
    Iron_FlowPlace pa, pb;
    return a && same_subject_again(a) && iron_flow_place_of((Iron_Node *)a, &pa) &&
           iron_flow_place_of((Iron_Node *)b, &pb) && !pa.truncated && !pb.truncated &&
           pa.depth == pb.depth && iron_flow_place_is_prefix(&pa, &pb);
}

/* For the other reader: an arm of the `match` on `subject` has ended
 * (`ended`), or starts. What was taken through its binding is `past` once
 * it has ended, whatever has reached it before. An arm that starts, in a
 * later round or of a later `match`, holds the same value again when the
 * subject is the same place and nothing has reached the view since: the view
 * is that arm's from there. */
static bool arm_takes(const Fact *p, const Iron_Node *subject, bool ended) {
    if (ended) return p->arm == subject && !p->past;
    return p->past && !p->change && same_subject(p->arm, subject);
}

static void arm_turns(Iron_Flow *flow, Fact **state, const Iron_Node *subject, bool ended) {
    if (!subject || (!ended && !same_subject_again(subject))) return;
    for (size_t i = 0; i < slot_count(flow); i++) {
        bool any = false;
        for (Fact *p = state[i]; p && !any; p = p->next) any = arm_takes(p, subject, ended);
        if (!any) continue;
        Fact *head = NULL, **tail = &head;
        for (Fact *p = state[i]; p; p = p->next) {
            Fact copy = *p;
            if (arm_takes(p, subject, ended)) {
                copy.arm = subject;
                copy.past = ended;
            }
            bool have = false;
            for (Fact *q = head; q && !have; q = q->next) have = same_fact(q, &copy);
            if (have) continue;
            Fact *q = fact_new(flow, &copy);
            q->next = NULL;
            *tail = q;
            tail = &q->next;
        }
        state[i] = head;
    }
}

/* A call reads a lambda as a loop of zero or more turns. Its outgoing
 * state is the settled head (flow_loop), including the zero-turn path.
 * Reading the same body again from there adds nothing. Without this, two
 * calls to the previous lambda at each level mean 2^depth visits (#2583).
 *
 * Only compare siblings, with the same active bodies and reporting mode.
 * Facts are immutable, so equal slot pointers and owner bits suffice. Keep
 * them only in the caller's arena, after view_rehome. A visit that can
 * change what is known outside the state invalidates earlier answers. */
static void invoke_view_lambda(Iron_Flow *flow, void *state, Iron_Node *body) {
    FnCtx *f = iron_flow_ctx(flow);
    for (ptrdiff_t k = 0; k < arrlen(f->invoking); k++) {
        if (f->invoking[k] == body) {
            f->epoch++;  /* this reading depends on the active chain */
            return;
        }
    }
    /* The flow also checks each closure on its own. With no incoming
     * views, a body that never touches a slot, even in its callees, has
     * no work on those visits. No arena pointers cross between runs. */
    bool empty = !f->owner_count && !f->collect;
    for (size_t i = 0; empty && i < slot_count(flow); i++)
        if (((Fact **)state)[i]) empty = false;
    if (empty && hmgeti(f->empty_calls, body) >= 0) return;
    size_t size = slot_count(flow) * sizeof(Fact *) + owner_words(f) * sizeof(uint64_t);
    bool final = iron_flow_final(flow);
    ptrdiff_t at = hmgeti(f->settled, body);
    void *saved = at < 0 ? NULL : f->settled[at].state;
    if (saved && f->settled[at].epoch == f->epoch && f->settled[at].final == final &&
        memcmp(saved, state, size) == 0)
        return;

    size_t epoch = f->epoch;
    read_callback(flow, state, body);
    if (epoch != f->epoch) return;
    if (empty) {
        hmput(f->empty_calls, body, true);
        return;
    }
    if (!saved) saved = iron_arena_alloc(iron_flow_arena(flow), size, _Alignof(Fact *));
    if (!saved) return;
    memcpy(saved, state, size);
    Settled entry = { body, saved, epoch, final };
    hmputs(f->settled, entry);
}

static void view_expr(Iron_Flow *flow, void *s, Iron_Node *n) {
    FnCtx *f = iron_flow_ctx(flow);
    if (n->kind == IRON_NODE_AWAIT) {
        f->epoch++;
        await_runs(flow, s, n);
    }
    Fact **state = s, **out = slot(f, state, n);
    /* An element can name a new source for the other reader. */
    if (out) f->epoch++;
    Fact *result = NULL;
    if (hmlen(f->lent_places)) {
        /* The address of this place is made now, for a call that holds it
         * until it returns: what runs from here to that return runs under
         * the pointer (the operands written after it, the callee). */
        ptrdiff_t at = hmgeti(f->lent_places, (const Iron_Node *)n);
        Change steps = { 0 };
        Iron_Node *view = at >= 0 ? place_through_view(n, &steps) : NULL;
        if (view)
            lend_view(flow, slot(f, state, view->kind == IRON_NODE_IDENT
                                               ? iron_flow_ident_binding(view).decl : view),
                      NULL, f->lent_places[at].value);
    }
    /* The variable given to a function that assigns it before it reads
     * it: what it holds is not read here. */
    bool replaced = n->kind == IRON_NODE_IDENT && hmlen(f->out_assigned) &&
                    hmget(f->out_assigned, (const Iron_Node *)n) == 1;
    if (replaced) {
        if (out) *out = NULL;
        out = NULL;
    }
    if (out && n->kind == IRON_NODE_IDENT) tell_named(f, state, n);
    if (out) {
        Iron_Node *parent = place_parent(n);
        Iron_Node *src = parent ? parent : view_source(f->ctx, n);
        const Iron_Node *from = n->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(n).decl : src;
        Fact **value = slot(f, state, from);
        /* (The argument itself is no view: the result is one of its own.) */
        if (value && hmlen(f->lent_args) && hmget(f->lent_args, from) == 1) value = NULL;
        if (value) {
            if (hmgeti(f->name_nodes, from) < 0) read_view(flow, value, n);
            if (parent) {
                /* For the other reader: what the view that is indexed may
                 * be here (each value is in the set as it was made). */
                if (f->ctx->live && f->ctx->live->element && n->kind == IRON_NODE_INDEX &&
                    view_slot(parent))
                    for (Fact *p = *value; p; p = p->next)
                        if (!p->change)
                            f->ctx->live->element(f->ctx->live->ctx, n, p->origin, p->part);
                for (Fact *p = *value; p; p = p->next) {
                    if (taken_after(f, p, from)) continue;
                    Fact projected = *p;
                    projected.origin = n;
                    fact_step(&projected, n->kind == IRON_NODE_INDEX
                                              ? IRON_FLOW_ELEMENTS : ((Iron_FieldAccess *)n)->field,
                              expr_type(parent));
                    insert_fact(flow, &result, &projected);
                }
            } else if (user_call(n) && !hmget(f->name_takes, n)) {
                bool part = !src || iron_borrow_part_yields(expr_type(src), expr_type(n));
                for (Fact *p = *value; p; p = p->next) {
                    if (taken_after(f, p, from)) continue;
                    Fact through = *p;
                    fact_part(&through, part);
                    insert_fact(flow, &result, &through);
                }
            } else {
                int take = hmget(f->name_takes, n);
                if (take == 1) {
                    /* A list the element or the payload owns, read where
                     * it is: a view of the places the binding names,
                     * taken here. */
                    for (Fact *p = *value; p; p = p->next) {
                        /* (as the places were named: what has changed
                         * them since is not a change under this view) */
                        if (p->change) continue;
                        Fact taken = *p;
                        taken.origin = n;
                        /* (The result of a call that was given the list:
                         * a view of it or of something under it.) */
                        fact_part(&taken, f->slots[out - state].value.part);
                        taken.written = &f->slots[out - state].value.source;
                        insert_fact(flow, &result, &taken);
                    }
                }
                if (take && !result) {
                    /* A value of the round or the arm (or a binding of
                     * the function around this lambda, whose places are
                     * not known here). */
                    result = &f->slots[out - state].value;
                } else if (!take) {
                    result = *value;
                }
            }
        } else {
            result = &f->slots[out - state].value;
            if (f->ctx->live) result = taken_in_arm(flow, state, result);
        }
    }
    Iron_Node **bodies = hmget(f->invocations, n);
    for (ptrdiff_t i = 0; i < arrlen(bodies); i++)
        invoke_view_lambda(flow, state, bodies[i]);
    change_source(flow, state, n);
    Fact **left = view_outs_given(flow, state, n);
    if (n->kind == IRON_NODE_METHOD_CALL) {
        Iron_MethodCallExpr *m = (Iron_MethodCallExpr *)n;
        consume(flow, state, n, m->object);
        for (int i = 0; i < m->arg_count; i++) consume(flow, state, n, m->args[i]);
    } else if (n->kind == IRON_NODE_CALL) {
        Iron_CallExpr *c = (Iron_CallExpr *)n;
        for (int i = 0; i < c->arg_count; i++) consume(flow, state, n, c->args[i]);
    } else if (n->kind == IRON_NODE_CONSTRUCT && f->ctx->live && iron_flow_final(flow)) {
        /* For the other reader only: what an `init` is given. */
        Iron_ConstructExpr *c = (Iron_ConstructExpr *)n;
        for (int i = 0; i < c->arg_count; i++) {
            Fact **value = slot(f, state, c->args[i]);
            for (Fact *p = value ? *value : NULL; p && !p->change; p = p->next)
                f->ctx->live->given(f->ctx->live->ctx, n, c->args[i], p->origin, p->part,
                                        p->past);
        }
    } else if (place_parent(n)) {
        /* A view a call borrows an element through is read here and stays
         * until that call has run. */
        if (hmlen(f->kept) && hmgeti(f->kept, place_parent(n)) >= 0)
            read_view(flow, slot(f, state, place_parent(n)), n);
        else
            consume(flow, state, n, place_parent(n));
    }
    /* After its operands were read: what a call does to the source of a
     * view it was given is the callee's to answer for. */
    if (f->ctx->live) ask_source(flow, state, n);
    lent_args_read(flow, state, n);
    owner_expr(flow, s, n);
    if (f->ctx->live && f->ctx->live->holds &&
        (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ||
         n->kind == IRON_NODE_CONSTRUCT)) {
        /* An element the call borrows through a view: the callee reads it
         * where the source has it until the call returns, so the view is
         * read after whatever the call does (#2747). */
        Iron_Node **args, *receiver, **views = NULL;
        int count = call_operands(n, &args, &receiver);
        /* A reverse() or a sort() that runs until then leaves another
         * element where an operand in the bytes of one lies (#3081). */
        InElement *lying = NULL;
        f->in_elements = iron_flow_final(flow) ? &lying : NULL;
        for (int i = -1; i < count; i++) held_views(f, n, i < 0 ? receiver : args[i], &views, 0);
        f->in_elements = NULL;
        for (ptrdiff_t i = 0; i < arrlen(views); i++) {
            bool named = views[i]->kind == IRON_NODE_IDENT;
            Fact **value = slot(f, state, named ? iron_flow_ident_binding(views[i]).decl
                                                : views[i]);
            if (!value) continue;
            f->holder = n;
            for (ptrdiff_t k = 0; !f->in_element && k < arrlen(lying); k++)
                if (lying[k].view == views[i]) f->in_element = lying[k].place;
            read_view(flow, value, n);
            f->in_element = NULL;
            f->holder = NULL;
            if (!named) *value = NULL;
            else lend_view(flow, value, n, NULL);
        }
        arrfree(views);
        arrfree(lying);
    }
    if (f->ctx->live && f->ctx->live->holds) {
        /* The array of a subscript is read where it lies when the index
         * has run (#2999). A view with no name may be held by a call
         * around the subscript as well, which ends it. */
        Iron_Node *view = NULL;
        if (subscript_holds(n, &view)) {
            Fact **value = slot(f, state, view->kind == IRON_NODE_IDENT
                                              ? iron_flow_ident_binding(view).decl : view);
            if (value) {
                read_view(flow, value, n);
                lend_view(flow, value, n, NULL);
            }
        }
    }
    /* What the call leaves in the variables given for its `var` view
     * parameters, after what it was given was read and after what it
     * changes: a callee that adds to a list and then leaves a view of it
     * leaves a good one (its own return reads it, view_exit). */
    view_outs(flow, state, n, left);
    if (out) *out = result;
    /* The call returned: what was made for it ends (#3130). */
    if (f->ctx->live && f->ctx->live->may_end &&
        (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ||
         n->kind == IRON_NODE_CONSTRUCT || n->kind == IRON_NODE_BINARY ||
         n->kind == IRON_NODE_INTERP_STRING)) {
        End *e = temporaries_end(f, NULL, n, IRON_TEMPORARIES_CALL);
        if (e) ask_end(flow, state, e);
    }
}

static void bind_view(Iron_Flow *flow, Fact **state, const Iron_Node *decl, const Iron_Node *init) {
    FnCtx *f = iron_flow_ctx(flow);
    Fact **dst = slot(f, state, decl);
    if (!dst) return;
    Fact **value = slot(f, state, init);
    *dst = value ? *value : NULL;
    if (value) *value = NULL;
}

/* The value a name binding stands for by itself, which ends with it. */
static void insert_own_value(Iron_Flow *flow, Fact **set, Iron_FlowBinding b) {
    FnCtx *f = iron_flow_ctx(flow);
    Fact one = { .origin = (Iron_Node *)b.decl };
    one.source.root = b;
    hmput(f->source_roots, b.decl, true);
    insert_fact(flow, set, &one);
}

/* The places a name binding may be a name for, where it is declared: the
 * elements of what the loop is over (`elements`), or the subject of the
 * match. A loop over a view names the elements of what the view is a view
 * of at that moment; a loop or a match over a part of another name or of
 * a view names that part of what the other names. Anything else (a
 * temporary, a list behind a `shared` or pointer handle, which another
 * owner can end) is a value of the loop or of the arm, which ends with
 * it: the binding stands for itself. A place in a `heap` value is held to
 * both: the view ends with the round or the arm, and at a `free` of the
 * value inside it (#3012). */
static Fact *name_value(Iron_Flow *flow, Fact **state, Iron_FlowBinding b, Iron_Node *of,
                        bool elements) {
    FnCtx *f = iron_flow_ctx(flow);
    Fact *set = NULL;
    const Iron_Type *t = expr_type(of);
    bool handle = !t || t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC ||
                  t->kind == IRON_TYPE_PTR || place_root(of) == ROOT_HANDLE;
    const char *steps[IRON_FLOW_PLACE_MAX + 1];
    int n = 0;
    Fact **from = NULL;
    Iron_FlowPlace pl;
    bool of_heap = false;
    bool whole = !elements;   /* which part of the subject the payload is has no name */
    if (handle) {
        /* a value of the loop or the arm */
    } else if (is_view(t)) {
        if (elements) from = slot(f, state, of);
    } else if ((t->kind == IRON_TYPE_ARRAY || !elements) && iron_flow_place_of(of, &pl) &&
               /* a part of another name: a loop over it reads it where it
                * is when nothing on the way is copied in depth; a match
                * on it is taken to read a copy */
               (!is_name_binding(f, pl.root) || (elements && plain_path(f, of)))) {
        for (int i = 0; i < pl.depth; i++) steps[n++] = pl.path[i];
        if (pl.truncated) whole = true;
        from = slot(f, state, pl.root.decl);
        if (!from) {
            Fact one = { .origin = (Iron_Node *)b.decl };
            one.source.root = pl.root;
            if (elements && !whole) steps[n++] = IRON_FLOW_ELEMENTS;
            for (int i = 0; i < n && !one.source.truncated; i++) {
                if (one.source.depth == IRON_FLOW_PLACE_MAX) one.source.truncated = true;
                else one.source.path[one.source.depth++] = steps[i];
            }
            if (whole) one.source.truncated = true;
            hmput(f->source_roots, pl.root.decl, true);
            insert_fact(flow, &set, &one);
            if (heap_value(pl.root.decl)) insert_own_value(flow, &set, b);
            return set;
        }
    }
    if (elements && !whole) steps[n++] = IRON_FLOW_ELEMENTS;
    for (Fact *p = from ? *from : NULL; p; p = p->next) {
        /* (a change of what the view is a view of is reported where the
         * view is read, in the loop header) */
        if (p->change) continue;
        Fact one = *p;
        for (int i = 0; i < n && !one.source.truncated; i++) fact_step(&one, steps[i], t);
        if (whole) one.source.truncated = true;
        insert_fact(flow, &set, &one);
        of_heap = of_heap || heap_value(p->source.root.decl) != NULL;
    }
    if (!set || of_heap) insert_own_value(flow, &set, b);
    return set;
}

/* Does the binding `b` of an arm read the payload where the subject has it?
 * Only an arm with such a binding holds its subject while it runs
 * (match_arm_views_payload in hir_to_lir.c): one that binds a number, a
 * String or nothing does not. */
static bool binding_views_payload(FnCtx *f, Iron_FlowBinding b) {
    const Iron_Pattern *p = (const Iron_Pattern *)b.decl;
    const Iron_Type *t = expr_type(hmget(f->pattern_subjects, b.decl));
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t || t->kind != IRON_TYPE_ENUM || !t->enu.decl || !t->enu.variant_payload_types ||
        !p->variant_name || !b.name || hmget(f->nested_patterns, b.decl))
        return false;
    for (int i = 0; i < t->enu.decl->variant_count; i++) {
        const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[i];
        if (!ev || !ev->name || strcmp(ev->name, p->variant_name) != 0) continue;
        for (int k = 0; k < ev->payload_count && k < p->binding_count; k++) {
            if (!p->binding_names[k] || strcmp(p->binding_names[k], b.name) != 0) continue;
            const Iron_Type *pt = t->enu.variant_payload_types[i]
                                      ? t->enu.variant_payload_types[i][k] : NULL;
            return pt && (iron_type_pattern_views_payload(pt) ||
                          iron_type_enum_has_boxed_payload(pt));
        }
    }
    return false;
}

static void view_declare(Iron_Flow *flow, void *s, Iron_FlowBinding b, const Iron_Node *init) {
    FnCtx *f = iron_flow_ctx(flow);
    if (f->in_callback && slot(f, s, b.decl)) f->epoch++;
    Owner *o = owner_of(f, b);
    if (o) {
        owner_holds(flow, s, o, o->kind != IRON_VIEW_END_LOCAL || !b.name || !holds_nothing(init));
        owner_set(flow, s, o->bit + 1, o->shared || f->tasks);
    }
    if (f->owner_count && hmgeti(f->copied_out, b.decl) >= 0) owners_late(flow, s);
    if (!b.name) return;
    if (b.decl->kind == IRON_NODE_FOR) {
        /* The iterator holds the original value even if the named view is
         * assigned again in the body. Each iteration reads that value. */
        Fact **value = slot(f, s, ((Iron_ForStmt *)b.decl)->iterable);
        if (value) f->epoch++;  /* loop_arms and element origins */
        /* For the other reader: what the view that is looped over may be. */
        if (value && f->ctx->live && f->ctx->live->element)
            for (Fact *p = *value; p; p = p->next)
                if (!p->change)
                    f->ctx->live->element(f->ctx->live->ctx, (Iron_Node *)b.decl, p->origin,
                                          p->part);
        if (value && f->ctx->live && *value) {
            ArmOf *arms = hmget(f->loop_arms, (const Iron_Node *)b.decl);
            for (Fact *p = *value; p; p = p->next) {
                bool known = false;
                for (ptrdiff_t i = 0; i < arrlen(arms) && !known; i++)
                    known = arms[i].arm == p->arm && arms[i].past == p->past;
                ArmOf one = { p->arm, p->past };
                if (!known) arrput(arms, one);
            }
            hmput(f->loop_arms, (const Iron_Node *)b.decl, arms);
        }
        read_view(flow, value, b.decl);
        Fact **name = slot(f, s, b.decl);
        if (name) *name = name_value(flow, s, b, ((Iron_ForStmt *)b.decl)->iterable, true);
    } else if (b.decl->kind == IRON_NODE_PATTERN) {
        Fact **name = slot(f, s, b.decl);
        if (f->ctx->live && binding_views_payload(f, b))
            arm_turns(flow, s, hmget(f->pattern_subjects, b.decl), false);
        if (name) *name = name_value(flow, s, b, hmget(f->pattern_subjects, b.decl), false);
    } else if (b.decl->kind == IRON_NODE_PARAM) {
        ptrdiff_t i = hmgeti(f->slots, b.decl);
        if (i >= 0) ((Fact **)s)[i] = &f->slots[i].value;
    } else {
        bind_view(flow, s, b.decl, init);
    }
}

/* A view assigned to a `var` view parameter leaves the function as a
 * returned view does: the caller's variable holds it after the call. The
 * caller takes it for a view of what it gave the call (view_outs), so it
 * must come from a view, a String or a list parameter of the function
 * (#2690); a view of a local, of a global or of the receiver is E0369, as
 * it is when it is returned. */
static void var_param_assign(Iron_Flow *flow, Fact **state, Iron_AssignStmt *a) {
    FnCtx *f = iron_flow_ctx(flow);
    if ((f->ctx->live && !f->collect) || f->in_callback || !iron_flow_final(flow)) return;
    const Iron_Node *decl = iron_flow_ident_binding(a->target).decl;
    if (!decl || decl->kind != IRON_NODE_PARAM || !((const Iron_Param *)decl)->is_var) return;
    Fact **value = slot(f, state, a->value);
    if (f->collect) {
        for (Fact *p = value ? *value : NULL; p; p = p->next) collect_out(f, decl, p);
        return;
    }
    if (hmget(f->bad_returns, (Iron_Node *)a)) return;
    /* No value: a view of the function around a lambda. */
    bool bad = !value || !*value;
    for (Fact *p = value ? *value : NULL; p && !bad; p = p->next)
        bad = !out_from_parameter(f, p);
    if (!bad) return;
    report_out(f, decl, a->value ? a->value->span : a->span);
    hmput(f->bad_returns, (Iron_Node *)a, true);
}

/* A full expression is over: its temporaries end (#3130). */
static void view_full_expr(Iron_Flow *flow, void *s, Iron_Node *stmt, Iron_Node *expr, bool left) {
    bool kept = stmt->kind == IRON_NODE_VAL_DECL || stmt->kind == IRON_NODE_VAR_DECL ||
                stmt->kind == IRON_NODE_ASSIGN || stmt->kind == IRON_NODE_RETURN ||
                stmt->kind == IRON_NODE_FOR || stmt->kind == IRON_NODE_MATCH;
    End *e = temporaries_end(iron_flow_ctx(flow), stmt, expr,
                             left   ? IRON_TEMPORARIES_ENTERED
                             : kept ? IRON_TEMPORARIES_KEPT : IRON_TEMPORARIES_STATEMENT);
    if (e) ask_end(flow, s, e);
}

static void view_stmt(Iron_Flow *flow, void *s, Iron_Node *n) {
    /* `free o` ends what the value holds. */
    if (n->kind == IRON_NODE_FREE) owners_late(flow, s);
    if (n->kind == IRON_NODE_SPAWN) {
        task_block_runs(flow, s, n);
        return;
    }
    if (n->kind == IRON_NODE_RETURN) {
        FnCtx *f = iron_flow_ctx(flow);
        change_source(flow, s, n);
        if (f->in_callback) return;
        Iron_Node *expr = ((Iron_ReturnStmt *)n)->value;
        Fact **value = slot(f, s, expr);
        ((Fact **)s)[hmlenu(f->slots)] = value ? *value : NULL;
        /* `return d`: the value of a local moves out of it. */
        Owner *o = expr && expr->kind == IRON_NODE_IDENT
            ? owner_of(f, iron_flow_ident_binding(expr)) : NULL;
        if (o) owner_holds(flow, s, o, false);
        /* A view this lambda did not make and was not given: one it
         * borrows from the function around it (a lambda written as an
         * argument may), whose binding has no value in this body. */
        if (f->result_source && !f->fname && value && !*value && iron_flow_final(flow) &&
            !hmget(f->bad_returns, n)) {
            char msg[320];
            snprintf(msg, sizeof(msg),
                     "a lambda returns a view that does not come from its parameter '%s'",
                     f->result_source->name);
            report(f->ctx, IRON_ERR_VIEW_ESCAPE, expr->span, msg,
                   "a returned view must be (a slice of) a view of the one view, String or list "
                   "parameter; return positions or a copy (to_list(), to_string()) otherwise");
            hmput(f->bad_returns, n, true);
        }
        if (f->result_source && value && iron_flow_final(flow)) {
            for (Fact *p = *value; p; p = p->next) {
                if (p->source.root.decl == (Iron_Node *)f->result_source ||
                    root_of_view(f->ctx, p->origin) == ROOT_STATIC) continue;
                if (hmget(f->bad_returns, n)) break;
                /* (One error for a view of a block that ended before the
                 * `return` read it.) */
                Change *end = hmget(f->ends, p->origin);
                if (end && end->reported) continue;
                char msg[320];
                if (f->fname)
                    snprintf(msg, sizeof(msg),
                             "'%s' returns a view that does not come from its parameter '%s'",
                             f->fname, f->result_source->name);
                else
                    snprintf(msg, sizeof(msg),
                             "a lambda returns a view that does not come from its parameter '%s'",
                             f->result_source->name);
                report(f->ctx, IRON_ERR_VIEW_ESCAPE, expr->span, msg,
                       "a returned view must be (a slice of) a view of the one view, String or list "
                       "parameter; return positions or a copy (to_list(), to_string()) otherwise");
                hmput(f->bad_returns, n, true);
                break;
            }
        }
        return;
    }
    if (n->kind == IRON_NODE_FREE) {
        change_source(flow, s, n);
        return;
    }
    if (n->kind != IRON_NODE_ASSIGN) return;
    Iron_AssignStmt *a = (Iron_AssignStmt *)n;
    change_source(flow, s, n);
    if (((FnCtx *)iron_flow_ctx(flow))->ctx->live) {
        ask_source(flow, s, n);
        /* (A view that is replaced ends nothing.) */
        if (!is_view(expr_type(a->target))) owners_late(flow, s);
    }
    if (a->target && a->target->kind == IRON_NODE_IDENT) {
        Owner *o = owner_of(iron_flow_ctx(flow), iron_flow_ident_binding(a->target));
        if (o) owner_holds(flow, s, o, !holds_nothing(a->value));
    }
    if (a->target && a->target->kind == IRON_NODE_IDENT && is_view(expr_type(a->target))) {
        /* (A lambda or a task that assigns a view variable of the function
         * around it is an error already, check_outer_assigns: one error.) */
        FnCtx *f = iron_flow_ctx(flow);
        if (!hmlen(f->bad_returns) || !hmget(f->bad_returns, n)) {
            var_param_assign(flow, s, a);
            bind_view(flow, s, iron_flow_ident_binding(a->target).decl, a->value);
        }
    }
    if (a->target && a->target->kind == IRON_NODE_INDEX) {
        tell_named(iron_flow_ctx(flow), s, ((Iron_IndexExpr *)a->target)->object);
        consume(flow, s, n, ((Iron_IndexExpr *)a->target)->object);
    }
    /* A target deeper under a view (`m[0].f = e`, `m[0].items[0] = e`) is
     * stored where the view points, after `e` was evaluated: the view is
     * read here, as it is for `m[0] = e` (#2747). */
    Change steps = { 0 };
    Iron_Node *through = NULL;
    if (a->target && a->target->kind == IRON_NODE_FIELD_ACCESS)
        through = place_through_view(a->target, &steps);
    else if (a->target && a->target->kind == IRON_NODE_INDEX &&
             !is_view(expr_type(((Iron_IndexExpr *)a->target)->object)))
        through = place_through_view(a->target, &steps);
    if (through) {
        bool named = through->kind == IRON_NODE_IDENT;
        tell_named(iron_flow_ctx(flow), s, through);
        Fact **value = slot(iron_flow_ctx(flow), s,
                            named ? iron_flow_ident_binding(through).decl : through);
        if (value) {
            read_view(flow, value, a->target);
            if (!named) *value = NULL;
        }
    }
}

static Iron_FlowClosureAction view_closure(Iron_Flow *flow, void *s, Iron_Node *n,
                                           Iron_FlowClosureKind kind) {
    (void)flow; (void)s; (void)n;
    return kind == IRON_FLOW_CLOSURE_PARALLEL_FOR ? IRON_FLOW_CLOSURE_INLINE : IRON_FLOW_CLOSURE_SKIP;
}

static void view_exit(Iron_Flow *flow, const void *s) {
    Fact *result = ((Fact *const *)s)[slot_count(flow) - 1];
    read_view(flow, &result, NULL);
    /* What a `var` view parameter holds when the function returns is the
     * caller's from then on: the return reads it (#2696). */
    FnCtx *own = iron_flow_ctx(flow);
    for (size_t i = 0; own->var_view_params && i + 1 < slot_count(flow); i++) {
        const Iron_Node *k = own->slots[i].key;
        if (k->kind != IRON_NODE_PARAM || !((const Iron_Param *)k)->is_var) continue;
        /* (Not what the end of the body marks, #2710: a view of a
         * parameter is the caller's, and a view of a local was E0369
         * where it was assigned.) */
        for (Fact *p = ((Fact *const *)s)[i]; p; p = p->next) {
            if (p->change && p->change->ended) continue;
            Fact one = *p;
            one.next = NULL;
            Fact *held = &one;
            read_view(flow, &held, NULL);
        }
    }
}

/* A block is left and its bindings are given back: every view of one of
 * them, or of a part of one, that a variable of a block around it still
 * holds is a view of nothing from here on, and a read of it is E0369
 * (#2710). The view is marked as a change of its source marks it, so it
 * is an error only where it is read afterwards: a variable that is
 * assigned another view first, or is not read again, holds nothing wrong.
 * The value a `return` carries out is not marked: the rule for a returned
 * view answers for it. */
static void view_scope_exit(Iron_Flow *flow, void *s, const Iron_Node *scope,
                            const Iron_FlowBinding *locals, int count, Iron_FlowExitKind kind) {
    (void)scope; (void)kind;
    FnCtx *f = iron_flow_ctx(flow);
    /* For the other reader: the `drop` blocks of the bindings run now, one
     * after the other (#3130). */
    for (int k = 0; f->owner_count && k < count; k++) {
        const Owner *o = owner_of(f, locals[k]);
        if (!o || !owner_has(flow, s, o->bit)) continue;
        End *e = o->late && owner_has(flow, s, o->bit + 1) ? o->late : o->owned;
        if (e) ask_end(flow, s, e);
    }
    if (!f->assigns_view && !hmlen(f->view_outs)) return;
    if (f->ctx->live) {
        for (int k = 0; k < count; k++)
            if (locals[k].decl && locals[k].decl->kind == IRON_NODE_PATTERN)
                arm_turns(flow, s, hmget(f->pattern_subjects, locals[k].decl), true);
        return;
    }
    bool any = false;
    for (int k = 0; k < count && !any; k++) any = hmgeti(f->source_roots, locals[k].decl) >= 0;
    if (!any) return;
    Fact **state = s;
    for (size_t i = 0; i < hmlenu(f->slots); i++) {
        for (Fact *p = state[i]; p; p = p->next) {
            if (p->change) continue;
            bool gone = false;
            for (int k = 0; k < count && !gone; k++)
                gone = iron_flow_binding_eq(p->source.root, locals[k]);
            if (!gone) continue;
            Change *end = hmget(f->ends, p->origin);
            if (!end) {
                end = ARENA_ALLOC(f->ctx->arena, Change);
                if (!end) iron_oom_abort("view flow");
                memset(end, 0, sizeof(*end));
                end->site = p->origin;
                end->place = p->source;
                end->ended = true;
                hmput(f->ends, p->origin, end);
            }
            Fact marked = *p;
            marked.change = end;
            insert_fact(flow, &state[i], &marked);
        }
    }
}

typedef struct { struct { const Iron_Node *key; bool value; } *own; } OwnBindings;
static bool own_bindings_visit(Iron_Visitor *v, Iron_Node *n) {
    OwnBindings *o = v->ctx;
    if (n->kind == IRON_NODE_VAL_DECL || n->kind == IRON_NODE_VAR_DECL || n->kind == IRON_NODE_PARAM)
        hmput(o->own, n, true);
    return true;
}

/* A lambda written as an argument may borrow a view of the function
 * around it. In the lambda's own run such a binding is declared nowhere,
 * so it would hold no value and a `var` that joins it with the parameter
 * would pass for the parameter alone (#2640). Each view binding declared
 * outside the lambda starts the run with a value of its own, whose source
 * is rooted at the lambda, so a return of it does not come from the
 * parameter. The value carries a change that counts as reported: no
 * change marks it and no read reports it, so E0370 sees what it saw when
 * the binding held nothing (what a lambda does to the source of a view
 * of the function around it is checked at the call, in that function). */
static Change outside_change = { .reported = true };

static void seed_outside(FnCtx *f, Iron_Node *lambda, Iron_Arena *scratch) {
    OwnBindings own = { 0 };
    Iron_Visitor v = { .ctx = &own, .visit_node = own_bindings_visit, .post_visit = NULL };
    iron_ast_walk(lambda, &v);
    size_t n = hmlenu(f->slots);
    f->outside = iron_arena_alloc(scratch, n * sizeof(Fact *), _Alignof(Fact *));
    if (!f->outside) iron_oom_abort("view flow");
    memset(f->outside, 0, n * sizeof(Fact *));
    for (size_t i = 0; i < n; i++) {
        const Iron_Node *k = f->slots[i].key;
        if (k->kind != IRON_NODE_VAL_DECL && k->kind != IRON_NODE_VAR_DECL &&
            k->kind != IRON_NODE_PARAM)
            continue;
        if (hmgeti(own.own, k) >= 0) continue;
        Fact *fact = ARENA_ALLOC(scratch, Fact);
        if (!fact) iron_oom_abort("view flow");
        memset(fact, 0, sizeof(*fact));
        fact->origin = (Iron_Node *)k;
        fact->source.root = (Iron_FlowBinding){ lambda, "" };
        fact->change = &outside_change;
        f->outside[i] = fact;
    }
    hmfree(own.own);
}

static bool subjects_visit(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_MATCH && !((Iron_MatchStmt *)n)->is_comptime) {
        Iron_MatchStmt *m = (Iron_MatchStmt *)n;
        for (int i = 0; i < m->case_count; i++)
            if (m->cases[i] && m->cases[i]->kind == IRON_NODE_MATCH_CASE)
                pattern_subjects(v->ctx, ((Iron_MatchCase *)m->cases[i])->pattern, m->subject, false);
    }
    return true;
}

/* A lambda that assigns a view to a view variable of the function around
 * it lets the view out of its body: a view of a local of the lambda, or
 * the view it was given as its parameter, would be read after the lambda
 * returned (#2680). A lambda bound to a name may not capture a view at
 * all (capture.c); one written as an argument may read it, and may not
 * assign it.
 *
 * Nor may the block of a task (#3014). What it captures by value (an object,
 * an array of fixed size, the subject of a `match`) is a copy the task owns:
 * a view of a part of it, `keep = row.tags.view()`, is a view of that copy,
 * which goes with the task, while the code reads as a view of the starter's
 * `row`, declared where `keep` is. */
typedef struct {
    FnCtx *f;
    const char *who;    /* "a lambda", "a task" */
    const char *assign_help, *give_help;
    struct { const Iron_Node *key; bool value; } *own;
    bool collecting;
} OuterAssign;

static bool outer_assign_visit(Iron_Visitor *v, Iron_Node *n) {
    OuterAssign *o = v->ctx;
    if (o->collecting) {
        if (n->kind == IRON_NODE_VAL_DECL || n->kind == IRON_NODE_VAR_DECL ||
            n->kind == IRON_NODE_PARAM)
            hmput(o->own, (const Iron_Node *)n, true);
        return true;
    }
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ||
        n->kind == IRON_NODE_CONSTRUCT) {
        /* Given to a `var` parameter, the callee assigns it. */
        Callee cs[8];
        Iron_Node **args;
        int argc, k = callees_of(o->f->ctx, n, cs, 8, &args, &argc);
        for (int c = 0; c < k; c++) {
            for (int i = 0; i < argc && cs[c].first + i < cs[c].count; i++) {
                Iron_Param *p = (Iron_Param *)cs[c].params[cs[c].first + i];
                if (!p || p->kind != IRON_NODE_PARAM || !p->is_var) continue;
                if (args[i]->kind != IRON_NODE_IDENT || !is_view(expr_type(args[i]))) continue;
                const Iron_Node *decl = iron_flow_ident_binding(args[i]).decl;
                if (!decl || hmgeti(o->own, decl) >= 0) continue;
                if (hmgeti(o->f->bad_returns, args[i]) >= 0) continue;
                hmput(o->f->bad_returns, args[i], true);
                char msg[320];
                snprintf(msg, sizeof(msg),
                         "%s cannot give '%s', a view variable of the function around it, "
                         "to a `var` parameter",
                         o->who, ((Iron_Ident *)args[i])->name ? ((Iron_Ident *)args[i])->name : "?");
                report(o->f->ctx, IRON_ERR_VIEW_ESCAPE, args[i]->span, msg, o->give_help);
            }
        }
        return true;
    }
    if (n->kind != IRON_NODE_ASSIGN) return true;
    Iron_AssignStmt *a = (Iron_AssignStmt *)n;
    if (!a->target || a->target->kind != IRON_NODE_IDENT || !is_view(expr_type(a->target)))
        return true;
    const Iron_Node *decl = iron_flow_ident_binding(a->target).decl;
    if (!decl || hmgeti(o->own, decl) >= 0) return true;
    /* One error: a closure around this one has reported it, and the flow
     * leaves the variable as it was (view_stmt). */
    if (hmgeti(o->f->bad_returns, n) >= 0) return true;
    hmput(o->f->bad_returns, n, true);
    char msg[320];
    snprintf(msg, sizeof(msg), "%s cannot assign a view to '%s', a variable of the function around it",
             o->who, ((Iron_Ident *)a->target)->name ? ((Iron_Ident *)a->target)->name : "?");
    report(o->f->ctx, IRON_ERR_VIEW_ESCAPE, n->span, msg, o->assign_help);
    return true;
}

static void check_outer_assigns(FnCtx *f, Iron_Node *closure) {
    OuterAssign o = { .f = f, .collecting = true };
    if (closure->kind == IRON_NODE_SPAWN) {
        o.who = "a task";
        o.assign_help = "what the task captured may be a copy that goes with it: take the view "
                        "after the `await`, or keep positions or a copy (to_list(), to_string()) "
                        "in the variable instead";
        o.give_help = "the callee assigns the variable, and what the task captured may be a copy "
                      "that goes with it: make the call after the `await`, or keep positions or a "
                      "copy (to_list(), to_string()) in the variable instead";
    } else {
        o.who = "a lambda";
        o.assign_help = "a view only borrows its source for the block it lives in: keep positions "
                        "or a copy (to_list(), to_string()) in the variable instead";
        o.give_help = "the callee assigns the variable, and a view only borrows its source for "
                      "the block it lives in: keep positions or a copy (to_list(), to_string()) "
                      "in the variable instead";
    }
    Iron_Visitor v = { .ctx = &o, .visit_node = outer_assign_visit, .post_visit = NULL };
    iron_ast_walk(closure, &v);
    o.collecting = false;
    iron_ast_walk(closure, &v);
    hmfree(o.own);
}

static bool closure_names_visit(Iron_Visitor *v, Iron_Node *n) {
    FnCtx *f = v->ctx;
    if (n->kind == IRON_NODE_IDENT) {
        const Iron_Node *decl = iron_flow_ident_binding(n).decl;
        if (var_view_param(decl)) collect_kept(f, decl);
    }
    return true;
}

/* The payloads the pattern `pat` binds, matched against a value of type
 * `t`, a part of `subject`. */
static void pattern_owners(FnCtx *f, const Iron_Node *subject, const Iron_Node *pat,
                           const Iron_Type *t) {
    if (!pat || pat->kind != IRON_NODE_PATTERN) return;
    const Iron_Pattern *p = (const Iron_Pattern *)pat;
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t || t->kind != IRON_TYPE_ENUM || !t->enu.decl || !t->enu.variant_payload_types ||
        !p->variant_name)
        return;
    int v = 0;
    while (v < t->enu.decl->variant_count &&
           (!t->enu.decl->variants[v] ||
            strcmp(((const Iron_EnumVariant *)t->enu.decl->variants[v])->name, p->variant_name) != 0))
        v++;
    if (v == t->enu.decl->variant_count || !t->enu.variant_payload_types[v]) return;
    int count = ((const Iron_EnumVariant *)t->enu.decl->variants[v])->payload_count;
    for (int i = 0; i < p->binding_count && i < count; i++) {
        const Iron_Type *held = t->enu.variant_payload_types[v][i];
        if (p->nested_patterns && i < (int)arrlen(p->nested_patterns) && p->nested_patterns[i]) {
            pattern_owners(f, subject, p->nested_patterns[i], held);
        } else if (p->binding_names && p->binding_names[i]) {
            Iron_EndBlocks blocks = { NULL, NULL };
            const Iron_Node *root = operand_root(subject);
            root = root ? iron_flow_ident_binding(root).decl : NULL;
            iron_borrow_blocks_of_payload(subject, held, root && hmgeti(f->in_closures, root) >= 0,
                                          &blocks);
            if (iron_borrow_copy_block_in(held)) hmput(f->copied_out, pat, true);
            add_owner(f, IRON_VIEW_END_PAYLOAD, pat, p->binding_names[i], &blocks);
        }
    }
}

static bool owners_visit(Iron_Visitor *v, Iron_Node *n) {
    FnCtx *f = v->ctx;
    Iron_EndBlocks blocks = { NULL, NULL };
    if (n->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)n)->is_global) {
        const Iron_ValDecl *d = (const Iron_ValDecl *)n;
        for (int i = 0; i < d->binding_count; i++) {
            if (!d->binding_names[i]) continue;
            iron_borrow_blocks_of_local(n, i, &blocks);
            add_owner(f, IRON_VIEW_END_LOCAL, n, d->binding_names[i], &blocks);
        }
        for (int i = 0; i < d->binding_count; i++)
            if (!d->binding_names[i]) iron_borrow_blocks_of_local(n, i, &blocks);
        if (d->binding_count == 0) iron_borrow_blocks_of_local(n, 0, &blocks);
        add_owner(f, IRON_VIEW_END_LOCAL, n, d->binding_count ? NULL : d->name, &blocks);
    } else if (n->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)n)->is_global) {
        iron_borrow_blocks_of_local(n, 0, &blocks);
        add_owner(f, IRON_VIEW_END_LOCAL, n, ((const Iron_VarDecl *)n)->name, &blocks);
    } else if (n->kind == IRON_NODE_FOR) {
        const Iron_ForStmt *fs = (const Iron_ForStmt *)n;
        if (iron_borrow_copy_block_in(expr_type(fs->iterable))) hmput(f->copied_out, n, true);
        iron_borrow_blocks_of_round(n, false, &blocks);
        add_owner(f, IRON_VIEW_END_ROUND, n, fs->var_name, &blocks);
        if (fs->var_name2) {
            iron_borrow_blocks_of_round(n, true, &blocks);
            add_owner(f, IRON_VIEW_END_ROUND, n, fs->var_name2, &blocks);
        }
    } else if (n->kind == IRON_NODE_MATCH) {
        const Iron_MatchStmt *m = (const Iron_MatchStmt *)n;
        for (int i = 0; i < m->case_count; i++) {
            const Iron_MatchCase *mc = (const Iron_MatchCase *)m->cases[i];
            if (mc && mc->kind == IRON_NODE_MATCH_CASE)
                pattern_owners(f, m->subject, mc->pattern, expr_type(m->subject));
        }
    }
    return true;
}

/* The declarations that a lambda or a task names from around it. */
static bool closure_uses_visit(Iron_Visitor *v, Iron_Node *n) {
    struct { FnCtx *f; Iron_Span in; } *x = v->ctx;
    const Iron_Node *decl = n->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(n).decl : NULL;
    if (decl && !span_within(decl->span, x->in)) hmput(x->f->in_closures, decl, true);
    return true;
}

/* The bindings whose end runs a block, and which of them a lambda or a task
 * around which they are declared names. */
static void find_owners(FnCtx *f, Iron_Node *root) {
    if (!f->ctx->live || !f->ctx->live->may_end || !hmlen(f->slots)) return;
    for (ptrdiff_t i = 0; i < arrlen(f->closures); i++) {
        struct { FnCtx *f; Iron_Span in; } uses = { f, f->closures[i]->span };
        Iron_Visitor names = { &uses, closure_uses_visit, NULL };
        iron_ast_walk(f->closures[i], &names);
        f->tasks |= f->closures[i]->kind == IRON_NODE_SPAWN;
    }
    Iron_Visitor find = { f, owners_visit, NULL };
    iron_ast_walk(root, &find);
    for (ptrdiff_t i = 0; i < hmlen(f->owners); i++)
        for (ptrdiff_t k = 0; k < arrlen(f->owners[i].value); k++)
            f->owners[i].value[k]->shared = hmgeti(f->in_closures, f->owners[i].key) >= 0;
}

static void check_flow(FnCtx *f, Iron_Node *root) {
    Iron_Visitor subjects = { f, subjects_visit, NULL };
    iron_ast_walk(root, &subjects);
    Iron_Visitor views = { f, collect_views, NULL };
    iron_ast_walk(root, &views);
    if (hmlen(f->slots)) {
        Iron_Visitor mutations = { f, changes_visit, NULL };
        iron_ast_walk(root, &mutations);
    }
    find_owners(f, root);
    for (ptrdiff_t i = 0; !f->ctx->live && !f->collect && i < arrlen(f->closures); i++)
        check_outer_assigns(f, f->closures[i]);
    /* A lambda written as an argument may read a view of the function
     * around it, and its body is read on its own: a `var` view parameter
     * that a lambda or a spawn of the body names counts as read. */
    for (ptrdiff_t i = 0; f->collect && i < arrlen(f->closures); i++) {
        Iron_Visitor names = { f, closure_names_visit, NULL };
        iron_ast_walk(f->closures[i], &names);
    }
    if (hmlen(f->changes) || f->result_source || hmlen(f->lambda_sources) || f->assigns_view ||
        f->var_view_params || hmlen(f->view_outs) ||
        (f->ctx->live && hmlen(f->slots))) {
        Iron_Arena scratch = iron_arena_create(4096);
        Iron_FlowClient client = {
            .ctx = f,
            .state_size = (hmlenu(f->slots) + 1) * sizeof(Fact *) + owner_words(f) * sizeof(uint64_t),
            .init = view_init, .copy = view_copy, .join = view_join, .declare = view_declare,
            .expr = view_expr, .stmt = view_stmt, .closure = view_closure, .func_exit = view_exit,
            .scope_exit = view_scope_exit,
            .full_expr = f->ctx->live && f->ctx->live->may_end ? view_full_expr : NULL
        };
        /* Each join only adds (producer, change) pairs to slots. A chain of
         * loop-carried copies can need more passes than an optional rule. */
        for (ptrdiff_t i = -1; i < arrlen(f->closures); i++) {
            Iron_Node *fn = i < 0 ? root : f->closures[i];
            if (i >= 0) {
                /* A lambda answers for its own returned view. */
                f->result_source = hmget(f->lambda_sources, fn);
                f->fname = NULL;
                f->outside = NULL;
                if (f->result_source && !f->ctx->live) seed_outside(f, fn, &scratch);
            }
            bool ok = iron_flow_run_bounded(&client, fn, &scratch, f->ctx->cancel, SIZE_MAX);
            hmfree(f->settled);
            f->settled = NULL;
            if (!ok) {
                if (!f->ctx->cancel || !atomic_load(f->ctx->cancel)) iron_oom_abort("view flow");
                break;
            }
        }
        f->outside = NULL;
        iron_arena_free(&scratch);
    }
    for (ptrdiff_t i = 0; i < hmlen(f->changes); i++) arrfree(f->changes[i].value);
    for (ptrdiff_t i = 0; i < hmlen(f->invocations); i++) arrfree(f->invocations[i].value);
    hmfree(f->invocations);
    hmfree(f->empty_calls);
    arrfree(f->invoking);
    hmfree(f->lambda_sources);
    for (ptrdiff_t i = 0; i < hmlen(f->view_outs); i++) arrfree(f->view_outs[i].value);
    hmfree(f->view_outs);
    hmfree(f->out_assigned);
    hmfree(f->out_first);
    arrfree(f->batch);
    hmfree(f->bad_returns);
    hmfree(f->source_roots);
    hmfree(f->pattern_subjects);
    for (ptrdiff_t i = 0; i < hmlen(f->loop_arms); i++) arrfree(f->loop_arms[i].value);
    hmfree(f->loop_arms);
    hmfree(f->nested_patterns);
    hmfree(f->name_takes);
    hmfree(f->name_nodes);
    hmfree(f->ends);
    hmfree(f->changes);
    hmfree(f->slots);
    hmfree(f->kept);
    hmfree(f->lent_places);
    hmfree(f->lent_args);
    arrfree(f->closures);
    arrfree(f->arena_blocks);
    arrfree(f->through_told);
    arrfree(f->await_read);
    for (ptrdiff_t i = 0; i < hmlen(f->owners); i++) arrfree(f->owners[i].value);
    hmfree(f->owners);
    hmfree(f->temporaries);
    hmfree(f->given_ends);
    hmfree(f->entered_ends);
    hmfree(f->in_closures);
    hmfree(f->copied_out);
}

static bool has_type_param(const Iron_Type *t, int depth) {
    if (!t || depth > 8) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_GENERIC_PARAM: return true;
        case IRON_TYPE_NULLABLE: return has_type_param(t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY: return has_type_param(t->array.elem, depth + 1);
        case IRON_TYPE_VIEW: return has_type_param(t->view.elem, depth + 1);
        default: return false;
    }
}

/* One reading of the body of `decl` for callee_outs(): what it finds is
 * added to the pairs of `decl`. True when that added a pair. */
static bool read_outs(ViewCtx *ctx, const Iron_Node *decl) {
    Iron_Node **params;
    Iron_Node *ret_ann;
    Iron_Type *ret_t;
    int pcount, first = 0;
    Iron_Span span;
    if (decl->kind == IRON_NODE_FUNC_DECL) {
        Iron_FuncDecl *fd = (Iron_FuncDecl *)decl;
        params = fd->params; pcount = fd->param_count;
        ret_t = fd->resolved_return_type; ret_ann = fd->return_type; span = fd->span;
    } else {
        Iron_MethodDecl *md = (Iron_MethodDecl *)decl;
        params = md->params; pcount = md->param_count;
        first = iron_method_recv_count(md);
        ret_t = md->resolved_return_type; ret_ann = md->return_type; span = md->span;
    }
    const Iron_ViewLive *live = ctx->live;
    ctx->live = NULL;
    ctx->quiet++;
    ctx->outs_depth++;
    OutPair *found = NULL;
    FnCtx f = { 0 };
    f.ctx = ctx;
    f.fname = "?";
    f.collect = &found;
    f.result_source = check_signature(ctx, decl, f.fname, params, pcount, first, NULL, ret_t, ret_ann,
                                      span);
    check_flow(&f, (Iron_Node *)decl);
    ctx->outs_depth--;
    ctx->quiet--;
    ctx->live = live;
    /* (The table may have moved while the body was read.) */
    OutPair *pairs = hmget(ctx->outs_work, decl);
    bool grew = false;
    for (ptrdiff_t i = 0; i < arrlen(found); i++) {
        bool have = false;
        for (ptrdiff_t k = 0; !have && k < arrlen(pairs); k++)
            have = pairs[k].dst == found[i].dst && pairs[k].src == found[i].src &&
                   pairs[k].part == found[i].part;
        if (have) continue;
        arrput(pairs, found[i]);
        grew = true;
    }
    arrfree(found);
    if (grew) hmput(ctx->outs_work, decl, pairs);
    return grew;
}

/* What `decl` may leave in its `var` view parameters, as pairs of its
 * parameters, read from its body: the body is run as check_function()
 * runs it, and each assignment to such a parameter and each call that is
 * given one says what its value is rooted at. `*known` is false when the
 * body cannot be read this way: there is none (an extern function, one of
 * a library stub) or it is a generic template; the call then goes by the types
 * (var_arguments), as a call through an interface does. */
/* The answers the caller keeps (Iron_ViewLive.memo) are one table for
 * every question in progress: the flow of a view asks its client, which asks
 * again (iron_view_var_param_keeps) and may add to the table, and so move
 * it. It is taken from the memo before each use and put back after it. */
static void memo_take(ViewCtx *ctx) {
    if (ctx->memo) ctx->outs = *ctx->memo;
}

static void memo_put(ViewCtx *ctx) {
    if (ctx->memo) *ctx->memo = ctx->outs;
}

static OutPair *callee_outs(ViewCtx *ctx, const Iron_Node *decl, bool *known) {
    *known = false;
    if (!decl) return NULL;
    Iron_Node **params, *body;
    int pcount;
    if (decl->kind == IRON_NODE_FUNC_DECL) {
        Iron_FuncDecl *fd = (Iron_FuncDecl *)decl;
        if (fd->generic_param_count > 0) return NULL;
        params = fd->params; pcount = fd->param_count; body = fd->body;
    } else if (decl->kind == IRON_NODE_METHOD_DECL) {
        Iron_MethodDecl *md = (Iron_MethodDecl *)decl;
        if (md->generic_param_count > 0 || md->is_array_extension) return NULL;
        params = md->params; pcount = md->param_count; body = md->body;
    } else {
        return NULL;
    }
    /* (The declaration of a library's function in its stub has a block with
     * nothing in it, which is not its body.) */
    if (!body || iron_origin_is_library_stub(decl->span.filename)) return NULL;
    for (int i = 0; i < pcount; i++) {
        const Iron_Param *p = (const Iron_Param *)params[i];
        if (!p || p->kind != IRON_NODE_PARAM || !p->resolved_type ||
            has_type_param(p->resolved_type, 0))
            return NULL;
    }
    memo_take(ctx);
    ptrdiff_t at = hmgeti(ctx->outs, decl);
    memo_put(ctx);
    if (at >= 0) {
        OutPair *kept = ctx->outs[at].value;
        *known = !(arrlen(kept) == 1 && !kept[0].dst);
        return *known ? kept : NULL;
    }
    /* A function that calls itself, or functions that call each other:
     * the call is given what the readings so far found. Each body is read
     * once when it is first asked for; when the first request returns,
     * the bodies that were asked for while one was being read are read
     * again, all of them, until a round finds nothing new. So a cycle of
     * n functions costs rounds times n readings, not a reading per path
     * through the cycle. */
    at = hmgeti(ctx->outs_work, decl);
    if (at >= 0) {
        ctx->outs_cycle = true;
        *known = true;
        return ctx->outs_work[at].value;
    }
    /* (A chain of calls this deep is read by the types: the reading
     * nests a walk per call.) */
    if (ctx->outs_depth >= 256) return NULL;
    bool top = ctx->outs_depth == 0;
    if (top) ctx->outs_cycle = false;
    hmput(ctx->outs_work, decl, NULL);
    read_outs(ctx, decl);
    if (!top) {
        *known = true;
        return hmget(ctx->outs_work, decl);
    }
    bool settled = !ctx->outs_cycle;
    for (int round = 0; round < 64 && !settled; round++) {
        settled = true;
        ptrdiff_t count = hmlen(ctx->outs_work);
        /* The last one asked for first: what a callee leaves is known
         * before its caller is read. */
        for (ptrdiff_t i = count - 1; i >= 0; i--)
            if (read_outs(ctx, ctx->outs_work[i].key)) settled = false;
        if (hmlen(ctx->outs_work) != count) settled = false;
    }
    /* Not settled: every body of the group goes by the types. What a
     * question in between answered already stays as it is. */
    memo_take(ctx);
    for (ptrdiff_t i = 0; i < hmlen(ctx->outs_work); i++) {
        OutPair *pairs = ctx->outs_work[i].value;
        if (!settled) {
            arrfree(pairs);
            pairs = NULL;
            OutPair none = { 0 };   /* no parameter: not known */
            arrput(pairs, none);
        }
        if (hmgeti(ctx->outs, ctx->outs_work[i].key) >= 0) arrfree(pairs);
        else hmput(ctx->outs, ctx->outs_work[i].key, pairs);
    }
    memo_put(ctx);
    hmfree(ctx->outs_work);
    return callee_outs(ctx, decl, known);
}

static void free_unkept_outs(ViewCtx *ctx) {
    for (ptrdiff_t i = 0; i < hmlen(ctx->outs_work); i++) arrfree(ctx->outs_work[i].value);
    hmfree(ctx->outs_work);
}

static void free_outs(ViewCtx *ctx) {
    free_unkept_outs(ctx);
    for (ptrdiff_t i = 0; i < hmlen(ctx->outs); i++) arrfree(ctx->outs[i].value);
    hmfree(ctx->outs);
}

void iron_view_live_forget(void **memo) {
    if (!memo || !*memo) return;
    ViewCtx ctx = { 0 };
    ctx.outs = *memo;
    free_outs(&ctx);
    *memo = NULL;
}

static void check_function(ViewCtx *ctx, Iron_Node *root, const char *fname, Iron_Node **params, int pcount,
                           int first_param, Iron_Type *ret_t, Iron_Node *ret_ann,
                           Iron_Node *body, Iron_Span span) {
    if (!body) {
        for (int i = 0; i < pcount; i++) {
            if (!params[i] || params[i]->kind != IRON_NODE_PARAM) continue;
            Iron_Param *p = (Iron_Param *)params[i];
            check_type_pos(ctx, p->resolved_type, p->span, "a parameter type");
        }
        check_type_pos(ctx, ret_t, ret_ann ? ret_ann->span : span, "a result type");
        return;
    }
    FnCtx f = { 0 };
    f.ctx = ctx;
    f.fname = fname ? fname : "?";
    f.result_source = check_signature(ctx, root, f.fname, params, pcount, first_param, NULL, ret_t,
                                      ret_ann, span);
    check_flow(&f, root);
}

/* Expression and local types: a view inside a list literal, a tuple, a
 * nullable binding... */
typedef struct {
    ViewCtx *ctx;
    const Iron_Node *said;   /* the initializer of a binding reported just before */
} TypePosCtx;

/* A call whose value is made by the language or a built-in type: a list
 * stage, the constructor of a built-in. The result type of a function or
 * method of the program is reported where it is declared. */
static bool builtin_makes_value(ViewCtx *ctx, Iron_Node *n) {
    if (n->kind == IRON_NODE_CALL) {
        const Iron_Node *callee = ((Iron_CallExpr *)n)->callee;
        if (!callee || callee->kind != IRON_NODE_IDENT) return false;
        const Iron_Symbol *sym = ((const Iron_Ident *)callee)->resolved_sym;
        return !sym || sym->sym_kind == IRON_SYM_TYPE;
    }
    const Iron_Node *decl = method_of(ctx, (Iron_MethodCallExpr *)n);
    if (!decl) return true;
    return decl->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)decl)->type_name &&
           strcmp(((const Iron_MethodDecl *)decl)->type_name, "__Array") == 0;
}

static bool typepos_visit(Iron_Visitor *v, Iron_Node *n) {
    TypePosCtx *tp = v->ctx;
    ViewCtx *ctx = tp->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_VAL_DECL:
        case IRON_NODE_VAR_DECL:
            check_type_pos(ctx, expr_type(n), n->span, "a variable of this type");
            if (nested_view(expr_type(n), 0))
                tp->said = n->kind == IRON_NODE_VAL_DECL ? ((Iron_ValDecl *)n)->init
                                                         : ((Iron_VarDecl *)n)->init;
            break;
        /* A list of views a stage makes (`xss.map(f)` with a function that
         * returns a view), or a Box of one nothing names: no literal is
         * written that has the type (#2641). */
        case IRON_NODE_CALL:
        case IRON_NODE_METHOD_CALL:
            if (n != tp->said && nested_view(expr_type(n), 0) && builtin_makes_value(ctx, n))
                check_type_pos(ctx, expr_type(n), n->span, "this value");
            break;
        /* `heap` of a view has the type of the view, so no type shows that
         * the object on the heap holds it (#2641). */
        case IRON_NODE_HEAP: {
            Iron_Type *it = expr_type(((Iron_HeapExpr *)n)->inner);
            if (n == tp->said || !is_view(it)) break;
            char msg[320];
            snprintf(msg, sizeof(msg), "a view cannot be stored in a heap object ('%s')",
                     iron_type_to_string(it, ctx->arena));
            report(ctx, IRON_ERR_VIEW_ESCAPE, n->span, msg,
                   "a view only borrows its source for the block it lives in: bind the view "
                   "itself (`val v = xs.view()`), or put a copy on the heap");
            break;
        }
        case IRON_NODE_ARRAY_LIT:
        case IRON_NODE_CONSTRUCT:
            check_type_pos(ctx, expr_type(n), n->span, "this value");
            break;
        /* A value of a generic enum made where no declared type names it
         * (`match Opt.Some(xs.view()) { ... }`, #2615). A variant without
         * a payload wraps nothing: the type it is given to is the error. */
        case IRON_NODE_ENUM_CONSTRUCT:
            if (((Iron_EnumConstruct *)n)->arg_count > 0)
                check_type_pos(ctx, expr_type(n), n->span, "this value");
            break;
        default:
            break;
    }
    return true;
}

static bool has_lambda_visit(Iron_Visitor *v, Iron_Node *n) {
    bool *hit = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA) *hit = true;
    return !*hit;
}

/* The type positions inside the lambdas of a global's initializer. */
static bool global_lambda_visit(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind != IRON_NODE_LAMBDA) return true;
    Iron_Visitor tv = { .ctx = v->ctx, .visit_node = typepos_visit, .post_visit = NULL };
    if (((Iron_LambdaExpr *)n)->body) iron_ast_walk(((Iron_LambdaExpr *)n)->body, &tv);
    return false;
}

/* The type positions of a global's initializer outside its lambdas. */
static bool global_outside_visit(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_LAMBDA) return false;
    return typepos_visit(v, n);
}

/* Does the annotation of an enum payload write a view type, at the top or
 * inside it (`View[T]`, `[Bytes]`, `(Int, ViewMut[T])`, `Opt[View[T]]`)?
 * Read from the annotation, so that the declaration of a generic enum is
 * judged once, before any instance exists. The names are the built-in
 * ones unless the program declares a type, an enum or an interface of
 * that name, or the enum has a type parameter of that name, as
 * resolve_type_annotation decides. A
 * function type stores no view: its parameter and result are not walked. */
static bool ann_writes_view(const Iron_Node *n, const Iron_EnumDecl *ed, Iron_Scope *globals,
                            int depth) {
    if (!n || n->kind != IRON_NODE_TYPE_ANNOTATION || depth > 24) return false;
    const Iron_TypeAnnotation *a = (const Iron_TypeAnnotation *)n;
    if (a->is_func) return false;
    if (a->is_tuple) {
        for (int i = 0; i < a->tuple_elem_count; i++)
            if (ann_writes_view(a->tuple_elems[i], ed, globals, depth + 1)) return true;
        return false;
    }
    if (a->is_pointer) return ann_writes_view(a->pointer_pointee, ed, globals, depth + 1);
    if (a->is_weak_rc) return ann_writes_view(a->weak_rc_inner, ed, globals, depth + 1);
    if (a->is_rc)      return ann_writes_view(a->rc_inner, ed, globals, depth + 1);
    if (a->array_elem_ann && ann_writes_view(a->array_elem_ann, ed, globals, depth + 1)) return true;
    for (int i = 0; i < a->generic_arg_count; i++)
        if (ann_writes_view(a->generic_args[i], ed, globals, depth + 1)) return true;
    if (!a->name) return false;
    if (strcmp(a->name, "View") != 0 && strcmp(a->name, "ViewMut") != 0 &&
        strcmp(a->name, "Bytes") != 0)
        return false;
    for (int i = 0; i < ed->generic_param_count; i++) {
        const Iron_Ident *gp = (const Iron_Ident *)ed->generic_params[i];
        if (gp && gp->name && strcmp(gp->name, a->name) == 0) return false;
    }
    /* Only a declared type shadows the built-in name: a function, a
     * global or an enum variant of that spelling (MysqlValue.Bytes) does
     * not, exactly as in resolve_type_annotation. */
    Iron_Symbol *sym = globals ? iron_scope_lookup(globals, a->name) : NULL;
    return !(sym && (sym->sym_kind == IRON_SYM_TYPE || sym->sym_kind == IRON_SYM_ENUM ||
                     sym->sym_kind == IRON_SYM_INTERFACE));
}

/* A view kept as the payload of an enum value (#2615). The hold of a view
 * ends where the view is wrapped, so the enum would carry it past a change
 * of its source: the declaration is the error, as a field of that type is. */
static void check_enum_payloads(ViewCtx *ctx, Iron_EnumDecl *ed, Iron_Scope *globals) {
    Iron_Type *et = NULL;
    if (globals && ed->name && ed->generic_param_count == 0) {
        Iron_Symbol *sym = iron_scope_lookup(globals, ed->name);
        if (sym && sym->type && sym->type->kind == IRON_TYPE_ENUM && sym->type->enu.decl == ed)
            et = sym->type;
    }
    for (int j = 0; j < ed->variant_count; j++) {
        Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
        if (!ev) continue;
        for (int k = 0; k < ev->payload_count; k++) {
            Iron_Node *ann = ev->payload_type_anns ? ev->payload_type_anns[k] : NULL;
            /* The resolved type where there is one (a plain enum), the
             * annotation as written otherwise (a generic one). */
            const Iron_Type *pt = (et && et->enu.variant_payload_types &&
                                   et->enu.variant_payload_types[j])
                                      ? et->enu.variant_payload_types[j][k] : NULL;
            bool view = pt ? (is_view(pt) || nested_view(pt, 0))
                           : ann_writes_view(ann, ed, globals, 0);
            if (!view) continue;
            char msg[320];
            snprintf(msg, sizeof(msg), "a payload of '%s.%s' cannot hold a view",
                     ed->name ? ed->name : "?", ev->name ? ev->name : "?");
            report(ctx, IRON_ERR_VIEW_ESCAPE, ann ? ann->span : ev->span, msg,
                   "a view only borrows its source for the block it lives in: "
                   "keep the source (a list or String) and positions instead");
        }
    }
}

void iron_view_live(Iron_Program *program, Iron_Node *root, Iron_Arena *arena,
                    const Iron_ViewLive *client) {
    if (!program || !root || !client) return;
    ViewCtx ctx = { 0 };
    ctx.program = program;
    ctx.arena = arena;
    ctx.live = client;
    /* What the callees leave in their `var` view parameters is the same
     * for every function of the program: the caller keeps it. */
    ctx.memo = client->memo;
    FnCtx f = { 0 };
    f.ctx = &ctx;
    check_flow(&f, root);
    if (client->memo) {
        free_unkept_outs(&ctx);
    } else {
        free_outs(&ctx);
    }
    iron_method_index_free(ctx.methods);
}

bool iron_view_var_param_keeps(Iron_Program *program, void **memo, const Iron_Node *callee,
                               const Iron_Node *param) {
    if (!program || !callee || !param) return false;
    Iron_Arena scratch = iron_arena_create(4096);
    ViewCtx ctx = { 0 };
    ctx.program = program;
    ctx.arena = &scratch;
    ctx.quiet = 1;
    ctx.memo = memo;
    bool known = false;
    OutPair *pairs = callee_outs(&ctx, callee, &known);
    bool keeps = known;
    for (ptrdiff_t i = 0; keeps && i < arrlen(pairs); i++)
        if (pairs[i].dst == param && (pairs[i].src != param || pairs[i].part)) keeps = false;
    if (memo) {
        free_unkept_outs(&ctx);
    } else {
        free_outs(&ctx);
    }
    iron_method_index_free(ctx.methods);
    iron_arena_free(&scratch);
    return keeps;
}

bool iron_view_var_param_from(Iron_Program *program, const Iron_Node *callee,
                              const Iron_Node *dst, const Iron_Node *src) {
    if (!program || !callee || !dst || !src) return true;
    Iron_Arena scratch = iron_arena_create(4096);
    ViewCtx ctx = { 0 };
    ctx.program = program;
    ctx.arena = &scratch;
    ctx.quiet = 1;
    bool known = false;
    OutPair *pairs = callee_outs(&ctx, callee, &known);
    bool from = !known;
    for (ptrdiff_t i = 0; !from && i < arrlen(pairs); i++)
        from = pairs[i].dst == dst && pairs[i].src == src;
    free_outs(&ctx);
    iron_method_index_free(ctx.methods);
    iron_arena_free(&scratch);
    return from;
}

void iron_view_check(Iron_Program *program, Iron_Scope *global_scope, Iron_Arena *arena,
                     Iron_DiagList *diags, const _Atomic bool *cancel_flag) {
    if (!program) return;
    ViewCtx ctx = { 0 };
    ctx.program = program;
    ctx.arena = arena;
    ctx.diags = diags;
    ctx.cancel = cancel_flag;
    for (int i = 0; i < program->decl_count; i++) {
        if (cancel_flag && atomic_load_explicit(cancel_flag, memory_order_relaxed)) break;
        Iron_Node *d = program->decls[i];
        if (!d || iron_check_reuse_skip(d, diags)) continue;
        switch ((int)d->kind) {
            case IRON_NODE_OBJECT_DECL: {
                Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
                for (int k = 0; k < od->field_count; k++) {
                    Iron_Field *fld = (Iron_Field *)od->fields[k];
                    if (!fld) continue;
                    Iron_Type *ft = fld->resolved_type ? fld->resolved_type : fld->field_type_cached;
                    if (is_view(ft) || nested_view(ft, 0)) {
                        char msg[320];
                        snprintf(msg, sizeof(msg), "field '%s' cannot hold a view ('%s')",
                                 fld->name ? fld->name : "?", iron_type_to_string(ft, arena));
                        report(&ctx, IRON_ERR_VIEW_ESCAPE, fld->span, msg,
                               "a view only borrows its source for the block it lives in: "
                               "store the source (a list or String) and positions instead");
                    }
                }
                break;
            }
            case IRON_NODE_ENUM_DECL:
                check_enum_payloads(&ctx, (Iron_EnumDecl *)d, global_scope);
                break;
            case IRON_NODE_VAL_DECL:
            case IRON_NODE_VAR_DECL: {
                Iron_Type *t = expr_type(d);
                if (is_view(t) || nested_view(t, 0)) {
                    report(&ctx, IRON_ERR_VIEW_ESCAPE, d->span,
                           "a global cannot hold a view",
                           "a view only borrows its source for the block it lives in");
                }
                /* A lambda in the initializer of a global is a function body
                 * no function or method holds: it is checked here (#2640). */
                Iron_Node *init = d->kind == IRON_NODE_VAL_DECL ? ((Iron_ValDecl *)d)->init
                                                                : ((Iron_VarDecl *)d)->init;
                bool lambda = false;
                TypePosCtx tp = { &ctx, is_view(t) || nested_view(t, 0) ? init : NULL };
                Iron_Visitor lv = { .ctx = &lambda, .visit_node = has_lambda_visit, .post_visit = NULL };
                if (init) iron_ast_walk(init, &lv);
                if (init && !lambda) {
                    /* An initializer without a lambda is code no function
                     * holds either: its flow and its values are checked as
                     * a statement of a function is (#2639). */
                    FnCtx plain = { 0 };
                    plain.ctx = &ctx;
                    check_flow(&plain, d);
                    Iron_Visitor pv = { .ctx = &tp, .visit_node = typepos_visit, .post_visit = NULL };
                    iron_ast_walk(init, &pv);
                }
                if (!lambda) break;
                FnCtx f = { 0 };
                f.ctx = &ctx;
                check_flow(&f, d);
                Iron_Visitor gv = { .ctx = &tp, .visit_node = global_lambda_visit, .post_visit = NULL };
                iron_ast_walk(init, &gv);
                /* And the values written around the lambdas (#2639). */
                Iron_Visitor ov = { .ctx = &tp, .visit_node = global_outside_visit, .post_visit = NULL };
                iron_ast_walk(init, &ov);
                break;
            }
            case IRON_NODE_FUNC_DECL: {
                Iron_FuncDecl *fd = (Iron_FuncDecl *)d;
                if (fd->generic_param_count > 0) break;   /* checked per instance */
                check_function(&ctx, d, fd->name, fd->params, fd->param_count, 0,
                               fd->resolved_return_type, fd->return_type, fd->body, fd->span);
                if (fd->body) {
                    TypePosCtx tp = { &ctx, NULL };
                    Iron_Visitor tv = { .ctx = &tp, .visit_node = typepos_visit, .post_visit = NULL };
                    iron_ast_walk(fd->body, &tv);
                }
                break;
            }
            case IRON_NODE_METHOD_DECL: {
                Iron_MethodDecl *md = (Iron_MethodDecl *)d;
                if (md->generic_param_count > 0) break;
                int first = iron_method_recv_count(md);
                check_function(&ctx, d, md->method_name, md->params, md->param_count, first,
                               md->resolved_return_type, md->return_type, md->body, md->span);
                if (md->body) {
                    TypePosCtx tp = { &ctx, NULL };
                    Iron_Visitor tv = { .ctx = &tp, .visit_node = typepos_visit, .post_visit = NULL };
                    iron_ast_walk(md->body, &tv);
                }
                break;
            }
            default:
                break;
        }
    }
    (void)iron_check_reuse_skip(NULL, diags);
    free_outs(&ctx);
    hmfree(ctx.heap_refused);
    iron_method_index_free(ctx.methods);
}

/* ── Compiler hints that cannot be honored ─────────────────────────────── */

typedef struct { Iron_Node *self; bool hit; } SelfCall;
static bool self_call_visit(Iron_Visitor *v, Iron_Node *n) {
    SelfCall *sc = (SelfCall *)v->ctx;
    if (sc->hit) return false;
    if (n->kind == IRON_NODE_CALL) {
        Iron_CallExpr *ce = (Iron_CallExpr *)n;
        if (ce->callee && ce->callee->kind == IRON_NODE_IDENT) {
            Iron_Symbol *s = ((Iron_Ident *)ce->callee)->resolved_sym;
            if (s && s->decl_node == sc->self) sc->hit = true;
        }
    }
    return true;
}

void iron_hint_check(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags) {
    if (!program) return;
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_FUNC_DECL || iron_check_reuse_skip(d, diags)) continue;
        Iron_FuncDecl *fd = (Iron_FuncDecl *)d;
        if (!(fd->hints & IRON_HINT_INLINE) || !fd->body) continue;
        SelfCall sc = { d, false };
        Iron_Visitor v = { .ctx = &sc, .visit_node = self_call_visit, .post_visit = NULL };
        iron_ast_walk(fd->body, &v);
        if (!sc.hit) continue;
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "`//iron:inline` cannot be honored: '%s' calls itself",
                 fd->name ? fd->name : "?");
        iron_diag_emit(diags, arena, IRON_DIAG_WARNING, IRON_WARN_INLINE_NOT_HONORED, fd->span,
                       iron_arena_strdup(arena, msg, strlen(msg)),
                       "a recursive function is inlined at most one level; remove the hint");
    }
    (void)iron_check_reuse_skip(NULL, diags);
}

/* ── //iron:align ──────────────────────────────────────────────────────────
 * E0368: an alignment below the natural one of what it applies to, or an
 * over-aligned (above 16 bytes) value in storage that cannot honor it yet.
 * Closure and spawn
 * environments, interface payloads and Map / Set tables return 16-byte
 * aligned memory. Stack values, fields, fixed
 * arrays and list storage honor any alignment now. */

static unsigned stated_align(uint16_t a) {
    return a == IRON_ALIGN_CACHELINE ? 128u : (unsigned)a;   /* the larger cacheline */
}

static unsigned type_align(const Iron_Type *t, Iron_TypeSeen *seen);

static unsigned object_align(const Iron_ObjectDecl *od, Iron_TypeSeen *seen) {
    if (!od) return 8;
    unsigned a = stated_align(od->align);
    if (a < 1) a = 1;
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        if (!f) continue;
        Iron_Type *ft = f->resolved_type ? f->resolved_type : f->field_type_cached;
        unsigned fa = type_align(ft, seen);
        if (stated_align(f->align) > fa) fa = stated_align(f->align);
        if (fa > a) a = fa;
    }
    return a;
}

/* Alignment of a value of type t as Iron lays it out (an estimate that is
 * exact for the cases the checks need: scalars and over-aligned objects). */
static unsigned type_align(const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(unsigned, seen, type_align(t, &start));
    if (!t) return 1;
    switch ((int)t->kind) {
        case IRON_TYPE_BOOL: case IRON_TYPE_INT8: case IRON_TYPE_UINT8: return 1;
        case IRON_TYPE_INT16: case IRON_TYPE_UINT16: return 2;
        case IRON_TYPE_INT32: case IRON_TYPE_UINT32: case IRON_TYPE_FLOAT32: return 4;
        case IRON_TYPE_OBJECT:
            if (t->object.elem) return 8;   /* runtime containers: handles */
            /* (what it asks for was counted where it was met first) */
            if (!iron_type_enter(seen, t)) return 1;
            return object_align(t->object.decl, seen);
        case IRON_TYPE_ARRAY:
            return t->array.size >= 0 ? type_align(t->array.elem, seen) : 8;
        case IRON_TYPE_NULLABLE: return type_align(t->nullable.inner, seen);
        case IRON_TYPE_TUPLE: {
            unsigned a = 1;
            for (int i = 0; i < t->tuple.elem_count; i++) {
                unsigned e = type_align(t->tuple.elem_types[i], seen);
                if (e > a) a = e;
            }
            return a;
        }
        default:
            return 8;
    }
}

unsigned iron_natural_alignment(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_SIMD)
        return t->simd.lanes * iron_simd_lane_bits(t->simd.elem->kind) / 8;
    return type_align(t, 0);
}

static bool over_aligned(const Iron_Type *t) { return type_align(t, 0) > 16; }

/* Does a type hold an over-aligned value by value inside storage the
 * runtime allocates (Map / Set entries, enum payloads)? */
static bool over_aligned_in_container(const Iron_Type *t, int depth) {
    if (!t || depth > 16) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_OBJECT:
            if (t->object.elem && t->object.decl && t->object.decl->name &&
                (strcmp(t->object.decl->name, "Map") == 0 || strcmp(t->object.decl->name, "Set") == 0 ||
                 strcmp(t->object.decl->name, "Box") == 0 || strcmp(t->object.decl->name, "Mutex") == 0 ||
                 strcmp(t->object.decl->name, "Channel") == 0 || strcmp(t->object.decl->name, "RWLock") == 0))
                return over_aligned(t->object.elem) || (t->object.elem2 && over_aligned(t->object.elem2));
            return false;
        case IRON_TYPE_ARRAY:    return over_aligned_in_container(t->array.elem, depth + 1);
        case IRON_TYPE_NULLABLE: return over_aligned_in_container(t->nullable.inner, depth + 1);
        case IRON_TYPE_ENUM:
            for (int i = 0; i < t->enu.type_arg_count; i++)
                if (over_aligned(t->enu.type_args[i])) return true;
            return false;
        default:
            return false;
    }
}

static void align_unsupported(Iron_Arena *arena, Iron_DiagList *diags, Iron_Span span,
                              const Iron_Type *t, const char *where) {
    char msg[320];
    snprintf(msg, sizeof(msg),
             "'%s' is aligned above 16 bytes, which %s cannot provide yet",
             iron_type_to_string(t, arena), where);
    iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_ALIGN_VALUE, span,
                   iron_arena_strdup(arena, msg, strlen(msg)),
                   "keep it on the stack, in a field of a stack value, in a fixed array "
                   "or in a list, or lower its //iron:align to 16");
}

typedef struct { Iron_Arena *arena; Iron_DiagList *diags; } AlignCtx;

static bool align_visit(Iron_Visitor *v, Iron_Node *n) {
    AlignCtx *ac = (AlignCtx *)v->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_LAMBDA: {
            Iron_LambdaExpr *le = (Iron_LambdaExpr *)n;
            for (int i = 0; i < le->capture_count; i++)
                if (le->captures && over_aligned(le->captures[i].type)) {
                    align_unsupported(ac->arena, ac->diags, n->span, le->captures[i].type,
                                      "a closure environment");
                    break;
                }
            break;
        }
        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *ss = (Iron_SpawnStmt *)n;
            for (int i = 0; i < ss->capture_count; i++)
                if (ss->captures && over_aligned(ss->captures[i].type)) {
                    align_unsupported(ac->arena, ac->diags, n->span, ss->captures[i].type,
                                      "a spawn environment");
                    break;
                }
            break;
        }
        case IRON_NODE_VAL_DECL:
        case IRON_NODE_VAR_DECL: {
            Iron_Type *t = expr_type(n);
            uint16_t a = n->kind == IRON_NODE_VAL_DECL ? ((Iron_ValDecl *)n)->align
                                                       : ((Iron_VarDecl *)n)->align;
            if (a && a != IRON_ALIGN_CACHELINE && t && (unsigned)a < type_align(t, 0)) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "//iron:align=%u is below the natural alignment of '%s' (%u)",
                         (unsigned)a, iron_type_to_string(t, ac->arena), type_align(t, 0));
                iron_diag_emit(ac->diags, ac->arena, IRON_DIAG_ERROR, IRON_ERR_ALIGN_VALUE, n->span,
                               iron_arena_strdup(ac->arena, msg, strlen(msg)),
                               "an alignment hint only raises alignment");
            }
            if (t && over_aligned_in_container(t, 0))
                align_unsupported(ac->arena, ac->diags, n->span, t, "this container");
            break;
        }
        default:
            break;
    }
    return true;
}

void iron_align_check(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags) {
    if (!program) return;
    AlignCtx ac = { arena, diags };
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || iron_check_reuse_skip(d, diags)) continue;
        if (d->kind == IRON_NODE_OBJECT_DECL) {
            Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
            unsigned natural = 1;
            for (int k = 0; k < od->field_count; k++) {
                Iron_Field *f = (Iron_Field *)od->fields[k];
                if (!f) continue;
                Iron_Type *ft = f->resolved_type ? f->resolved_type : f->field_type_cached;
                unsigned fa = type_align(ft, 0);
                if (f->align && f->align != IRON_ALIGN_CACHELINE && (unsigned)f->align < fa) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "//iron:align=%u is below the natural alignment of field '%s' (%u)",
                             (unsigned)f->align, f->name ? f->name : "?", fa);
                    iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_ALIGN_VALUE, f->span,
                                   iron_arena_strdup(arena, msg, strlen(msg)),
                                   "an alignment hint only raises alignment");
                }
                if (stated_align(f->align) > fa) fa = stated_align(f->align);
                if (fa > natural) natural = fa;
                if (ft && over_aligned_in_container(ft, 0))
                    align_unsupported(arena, diags, f->span, ft, "this container");
            }
            if (od->align && od->align != IRON_ALIGN_CACHELINE && (unsigned)od->align < natural) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "//iron:align=%u is below the natural alignment of '%s' (%u)",
                         (unsigned)od->align, od->name ? od->name : "?", natural);
                iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_ALIGN_VALUE, od->span,
                               iron_arena_strdup(arena, msg, strlen(msg)),
                               "an alignment hint only raises alignment");
            }
            if (od->implements_count > 0 && object_align(od, 0) > 16) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "'%s' is aligned above 16 bytes, which an interface value cannot hold yet",
                         od->name ? od->name : "?");
                iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_ALIGN_VALUE, od->span,
                               iron_arena_strdup(arena, msg, strlen(msg)),
                               "lower its //iron:align to 16, or do not implement interfaces");
            }
            continue;
        }
        Iron_Node *body = d->kind == IRON_NODE_FUNC_DECL ? ((Iron_FuncDecl *)d)->body
                        : d->kind == IRON_NODE_METHOD_DECL ? ((Iron_MethodDecl *)d)->body : NULL;
        if (!body) continue;
        Iron_Visitor v = { .ctx = &ac, .visit_node = align_visit, .post_visit = NULL };
        iron_ast_walk(body, &v);
    }
    (void)iron_check_reuse_skip(NULL, diags);
}

/* ── The slice in the header of a `for` loop (#2357) ─────────────────────── */

static bool header_slice_place(const Iron_Node *e) {
    for (int depth = 0; e && depth < 32; depth++) {
        if (e->kind == IRON_NODE_IDENT) return true;
        if (e->kind != IRON_NODE_FIELD_ACCESS) return false;
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)e;
        if (fa->is_enum_candidate) return false;
        e = fa->object;
    }
    return false;
}

static bool header_slice_bound(const Iron_Node *e, int depth) {
    if (!e || depth > 16) return false;
    const Iron_Type *t = expr_type((Iron_Node *)e);
    if (!t || t->kind != IRON_TYPE_INT) return false;
    switch ((int)e->kind) {
    case IRON_NODE_INT_LIT:
        return true;
    case IRON_NODE_IDENT:
    case IRON_NODE_FIELD_ACCESS:
        return header_slice_place(e);
    case IRON_NODE_BINARY: {
        const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)e;
        int op = (int)b->op;
        if (op != IRON_TOK_PLUS && op != IRON_TOK_MINUS && op != IRON_TOK_STAR &&
            op != IRON_TOK_SLASH && op != IRON_TOK_PERCENT)
            return false;
        return header_slice_bound(b->left, depth + 1) && header_slice_bound(b->right, depth + 1);
    }
    case IRON_NODE_UNARY: {
        const Iron_UnaryExpr *u = (const Iron_UnaryExpr *)e;
        return (int)u->op == IRON_TOK_MINUS && header_slice_bound(u->operand, depth + 1);
    }
    case IRON_NODE_METHOD_CALL: {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
        if (mc->arg_count != 0 || !header_slice_place(mc->object)) return false;
        const Iron_Type *rt = expr_type(mc->object);
        if (mc->intrinsic == IRON_INTR_VIEW_LEN) return is_view(rt);
        return mc->is_builtin_len && rt && rt->kind == IRON_TYPE_ARRAY;
    }
    default:
        return false;
    }
}

const Iron_MethodCallExpr *iron_for_header_slice(const Iron_Node *e) {
    if (!e || e->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
    if (mc->intrinsic != IRON_INTR_VIEW_SLICE || mc->arg_count != 2 || !mc->object ||
        !header_slice_bound(mc->args[0], 0) || !header_slice_bound(mc->args[1], 0))
        return NULL;
    return mc;
}
